// Runs the REAL button_injector.cpp and tublemetry_display.cpp against a
// simulated Balboa panel, for tests/test_injector_firmware.py.
//
// Frames go in as encoded 24-bit words through TublemetryDisplay::loop(), so
// the checksum, 7-segment decode, partial-frame drop and 3-frame stability
// filter are all in the loop. Only the clock interrupt is bypassed.
//
// Panel model, from HA history (2026-12-12..19, millisecond timestamps):
//   - idle: shows the water temperature, steadily
//   - the first press only wakes it into set mode; later presses move 1F
//   - set mode alternates blank / setpoint every ~0.5 s on a free-running
//     clock (the first blank after a press was seen anywhere from 0.13 to 0.39 s)
//   - set mode ends ~4.25 s after the last press
//
// Usage:
//   injector_harness script        read commands from stdin (see run_script)
//   injector_harness sweep KNOWN [STEP]  grid over setpoint, target, water, press
//                                  latency and blink phase (every STEP ms)
//   injector_harness fuzz N FAULT  N random command chains with a panel fault

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "esphome/core/component.h"
#include "esphome/core/gpio.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/number/number.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"

#define protected public  // the ISR buffer has no public writer
#include "tublemetry_display.h"
#undef protected

uint32_t g_now = 1000;

using namespace esphome;
using namespace esphome::tublemetry_display;

static std::mt19937 rng(1);
static int rnd(int lo, int hi) { return lo + static_cast<int>(rng() % static_cast<uint32_t>(hi - lo + 1)); }
static bool chance(int percent) { return percent > 0 && rnd(1, 100) <= percent; }

static const uint32_t LOOP_MS = 16;
// Below this the new setpoint was on the display for fewer frames than the
// firmware's stability filter needs, so no firmware could have noticed it.
static const uint32_t VISIBLE_MS = 80;

struct Faults {
  int lost_press{0};     // % of set-mode presses the panel ignores
  int lost_wake{0};      // % of wake presses the panel ignores
  int double_step{0};    // % of presses that move 2F
  int dropout{0};        // % chance per second of 50-2500 ms without frames
  int stray_blank{0};    // % chance per second of a 40-900 ms blank
  int stall{0};          // % chance per second the main loop stalls 50-900 ms
  bool economy{false};   // idle display alternates Ec / water
  bool economy_blank{false};  // ... with a 200 ms blank between them
};

struct Panel {
  int setpoint, water;
  uint32_t reg_ms{70}, half_ms{500}, hold_ms{4250}, phase{0};
  Faults faults;
  bool heater{true};

  bool set_mode{false};
  uint32_t last_press{0};
  int pending{0};
  uint32_t pending_at{0};
  int presses{0}, lowest, highest;
  uint32_t blank_until{0}, silent_until{0};
  bool blanking{false}, silent{false};
  uint32_t visible_ms{100000};  // how long the current setpoint has been on the display

  Panel(int sp, int w) : setpoint(sp), water(w), lowest(sp), highest(sp) {}

  void press(int dir) {
    presses++;
    pending = dir;
    pending_at = g_now + reg_ms;
  }
  void tick() {
    if (pending != 0 && static_cast<int32_t>(g_now - pending_at) >= 0) {
      const int dir = pending;
      pending = 0;
      if (!set_mode) {
        if (!chance(faults.lost_wake)) {
          set_mode = true;
          last_press = g_now;
        }
      } else {
        last_press = g_now;
        if (!chance(faults.lost_press)) {
          const int before = setpoint;
          setpoint += dir * (chance(faults.double_step) ? 2 : 1);
          setpoint = std::max(80, std::min(104, setpoint));
          if (setpoint != before) visible_ms = 0;
          lowest = std::min(lowest, setpoint);
          highest = std::max(highest, setpoint);
        }
      }
    }
    if (set_mode && g_now - last_press > hold_ms) set_mode = false;
    if (set_mode && text() != "   ") visible_ms++;
    if (blanking && static_cast<int32_t>(g_now - blank_until) >= 0) blanking = false;
    if (silent && static_cast<int32_t>(g_now - silent_until) >= 0) silent = false;
    if (g_now % 1000 == 0) {
      if (chance(faults.dropout)) silent = true, silent_until = g_now + rnd(50, 2500);
      if (chance(faults.stray_blank)) blank(rnd(40, 900));
    }
  }
  void blank(uint32_t ms) { blanking = true, blank_until = g_now + ms; }

  std::string text() const {
    int value = water;
    const uint32_t clock = g_now + phase;
    if (blanking) return "   ";
    if (set_mode) {
      if ((clock / half_ms) % 2 == 1) return "   ";
      value = setpoint;
    } else if (faults.economy) {
      const uint32_t k = clock % 2000;
      if (k < 1000) return " Ec";
      if (faults.economy_blank && (k < 1200 || k > 1800)) return "   ";
    }
    char buf[8];
    snprintf(buf, sizeof(buf), "%3d", value);
    return buf;
  }
  uint32_t frame() const {
    const std::string s = text();
    uint32_t seg[3];
    for (int i = 0; i < 3; i++) {
      seg[i] = 0;
      for (const SegEntry &e : SEVEN_SEG_TABLE)
        if (e.character == s[i]) {
          seg[i] = e.segments;
          break;
        }
    }
    if (heater) seg[0] |= P1_HEATER_BIT;
    return (seg[0] << 17) | (seg[1] << 10) | (seg[2] << 3) | 0x04;  // pump on
  }
};

// The firmware side. Destroying and recreating it is a reboot.
struct Firmware {
  InternalGPIOPin up, down, clock_pin, data_pin;
  number::Number number;
  text_sensor::TextSensor phase, result;
  sensor::Sensor detected, water;
  ButtonInjector injector;
  TublemetryDisplay display;

  explicit Firmware(Panel &panel) {
    up.on_write = [&panel](bool v) {
      if (v) panel.press(+1);
    };
    down.on_write = [&panel](bool v) {
      if (v) panel.press(-1);
    };
    number.state = NAN;
    detected.state = NAN;
    water.state = NAN;
    injector.set_temp_up_pin(&up);
    injector.set_temp_down_pin(&down);
    injector.set_injection_phase_sensor(&phase);
    injector.set_last_command_result_sensor(&result);
    injector.set_setpoint_number(&number);
    display.set_clock_pin(&clock_pin);
    display.set_data_pin(&data_pin);
    display.set_button_injector(&injector);
    display.set_detected_setpoint_sensor(&detected);
    display.set_temperature_sensor(&water);
    display.setup();
  }
};

struct Sim {
  Panel panel;
  std::unique_ptr<Firmware> fw;
  std::vector<std::string> phases;
  std::string last_phase, last_text;
  int blanks{0};
  uint32_t stalled_until{0};
  bool stalled{false};

  Sim(int sp, int water) : panel(sp, water), fw(new Firmware(panel)) {}

  void reboot() {
    fw.reset(new Firmware(panel));
    last_phase.clear();
  }
  void step() {
    g_now++;
    panel.tick();
    if (g_now % 1000 == 0 && chance(panel.faults.stall)) stalled = true, stalled_until = g_now + rnd(50, 900);
    if (stalled && static_cast<int32_t>(g_now - stalled_until) >= 0) stalled = false;
    if (g_now % LOOP_MS != 0 || stalled) return;
    const std::string shown = panel.text();
    if (shown == "   " && last_text != shown) blanks++;
    last_text = shown;
    if (!panel.silent) {
      fw->display.isr_data_.last_frame = panel.frame();
      fw->display.isr_data_.frame_ready = true;
    }
    fw->display.loop();
    if (fw->phase.state != last_phase) {
      last_phase = fw->phase.state;
      phases.push_back(last_phase);
    }
  }
  void run(uint32_t ms) {
    for (uint32_t i = 0; i < ms; i++) step();
  }
  bool command(int target) {
    phases.clear();
    blanks = 0;
    panel.presses = 0;
    panel.lowest = panel.highest = panel.setpoint;
    fw->injector.set_last_confirmed_setpoint(fw->number.state);  // as TublemetrySetpoint::control does
    const bool ok = fw->injector.request_temperature(static_cast<float>(target));
    if (ok && fw->phase.state != last_phase) {
      last_phase = fw->phase.state;
      phases.push_back(last_phase);
    }
    return ok;
  }
  uint32_t wait(uint32_t max_ms = 300000) {
    uint32_t n = 0;
    while (fw->injector.is_busy() && n < max_ms) step(), n++;
    return n;
  }
  bool ok() const { return fw->result.state == "success"; }
};

static void report(Sim &s, uint32_t ms) {
  std::ostringstream p;
  for (size_t i = 0; i < s.phases.size(); i++) p << (i ? "," : "") << s.phases[i];
  std::cout << "result=" << s.fw->result.state << " panel=" << s.panel.setpoint << " number=" << s.fw->number.state
            << " detected=" << s.fw->detected.state << " water=" << s.fw->water.state << " presses=" << s.panel.presses
            << " lowest=" << s.panel.lowest << " highest=" << s.panel.highest << " blanks=" << s.blanks
            << " visible_ms=" << s.panel.visible_ms << " busy=" << s.fw->injector.is_busy() << " ms=" << ms << " phases=" << p.str() << "\n";
}

// One command per line; see the Python tests for use.
static int run_script() {
  std::unique_ptr<Sim> s;
  std::string line, op;
  uint32_t waited = 0;
  while (std::getline(std::cin, line)) {
    std::istringstream in(line);
    if (!(in >> op)) continue;
    if (op == "clock") {
      in >> g_now;
    } else if (op == "panel") {
      int sp, water;
      in >> sp >> water;
      s.reset(new Sim(sp, water));
    } else if (!s) {
      std::cerr << "panel must come first\n";
      return 2;
    } else if (op == "set") {
      std::string key;
      int v;
      in >> key >> v;
      if (key == "phase") s->panel.phase = v;
      else if (key == "reg") s->panel.reg_ms = v;
      else if (key == "water") s->panel.water = v;
      else if (key == "lost_press") s->panel.faults.lost_press = v;
      else if (key == "economy") s->panel.faults.economy = v != 0;
      else if (key == "economy_blank") s->panel.faults.economy_blank = v != 0;
      else return 2;
    } else if (op == "run") {
      uint32_t ms;
      in >> ms;
      s->run(ms);
    } else if (op == "cmd") {
      int t;
      in >> t;
      std::cout << "accepted=" << s->command(t) << "\n";
    } else if (op == "wait") {
      waited = s->wait();
    } else if (op == "press") {
      std::string dir;
      in >> dir;
      s->panel.press(dir == "up" ? 1 : -1);
    } else if (op == "move") {  // setpoint changed without the firmware seeing it
      in >> s->panel.setpoint;
    } else if (op == "end_set") {
      s->panel.set_mode = false;
    } else if (op == "blank") {
      uint32_t ms;
      in >> ms;
      s->panel.blank(ms);
    } else if (op == "test_press") {
      std::string dir;
      in >> dir;
      s->fw->injector.press_once(dir == "up");
    } else if (op == "abort") {
      s->fw->injector.abort();
    } else if (op == "reboot") {
      s->reboot();
    } else if (op == "report") {
      report(*s, waited);
    } else {
      std::cerr << "unknown op " << op << "\n";
      return 2;
    }
  }
  return 0;
}

struct Tally {
  long runs{0}, false_success{0}, invisible{0}, failed{0}, wrong_final{0}, out_of_range{0}, stuck{0};
  int worst{0}, max_presses{0};
  uint32_t max_ms{0};

  void add(Sim &s, int start, int target, int slack, uint32_t ms) {
    runs++;
    const bool ok = s.ok();
    if (ok && s.panel.setpoint != target) (s.panel.visible_ms < VISIBLE_MS ? invisible : false_success)++;
    if (!ok) failed++;
    if (s.panel.setpoint != target) wrong_final++;
    if (s.fw->injector.is_busy()) stuck++;
    const int out = std::max(std::min(start, target) - slack - s.panel.lowest,
                             s.panel.highest - std::max(start, target));
    if (out > 0) out_of_range++;
    worst = std::max(worst, out);
    max_presses = std::max(max_presses, s.panel.presses);
    max_ms = std::max(max_ms, ms);
  }
  void print() const {
    std::cout << "runs=" << runs << " false_success=" << false_success << " invisible=" << invisible << " failed=" << failed
              << " wrong_final=" << wrong_final << " out_of_range=" << out_of_range << " worst=" << worst
              << " stuck=" << stuck << " max_presses=" << max_presses << " max_ms=" << max_ms << "\n";
  }
};

static void sweep(bool known, int phase_step) {
  Tally t;
  for (int sp : {80, 85, 90, 96, 101, 102, 103, 104})
    for (int target : {80, 81, 90, 91, 102, 103, 104})
      for (int water : {88, 90, 100, 102, 103, 104})
        for (int reg : {20, 70, 150, 250})
          for (int phase = 0; phase < 1000; phase += phase_step) {
            Sim s(sp, water);
            s.panel.reg_ms = reg;
            s.panel.phase = phase;
            s.run(3500);
            if (known) {  // learn the setpoint the way the tub does: one command
              s.command(sp);
              s.wait();
              s.run(7000);
              if (s.panel.setpoint != sp) s.panel.setpoint = sp;
            }
            s.command(target);
            const uint32_t ms = s.wait();
            t.add(s, sp, target, known ? 0 : 1, ms);
          }
  t.print();
}

static int fuzz(int n, const std::string &fault) {
  Faults f;
  bool people = false, reboots = false;
  if (fault == "none") {
  } else if (fault == "lost_press") f.lost_press = 5;
  else if (fault == "lost_press_30") f.lost_press = 30;
  else if (fault == "lost_wake") f.lost_wake = 30;
  else if (fault == "double_step") f.double_step = 5;
  else if (fault == "dropout") f.dropout = 30;
  else if (fault == "stall") f.stall = 30;
  else if (fault == "stray_blank") f.stray_blank = 5;
  else if (fault == "economy") f.economy = true;
  else if (fault == "economy_blank") f.economy = f.economy_blank = true;
  else if (fault == "dead_buttons") f.lost_press = 100;
  else if (fault == "people") people = true;
  else if (fault == "reboots") reboots = true;
  else return 2;

  Tally t;
  for (int i = 0; i < n; i++) {
    rng.seed(i + 1);
    const int sp = rnd(80, 104);
    Sim s(sp, rnd(0, 2) ? rnd(86, 105) : sp);
    s.panel.faults = f;
    s.panel.reg_ms = rnd(10, 150);
    s.panel.hold_ms = rnd(3900, 4600);
    s.panel.half_ms = rnd(450, 550);
    s.panel.phase = rnd(0, 999);
    s.run(rnd(3000, 4500));
    for (int k = 0; k < 4; k++) {
      const int pick = rnd(0, 3);
      const int target = pick == 0 ? s.panel.setpoint : pick == 1 ? s.panel.water : rnd(0, 1) ? rnd(80, 104) : 90;
      if (people && chance(60)) {  // someone adjusts the panel, sometimes cut short by Light
        const int dir = rnd(0, 1) ? 1 : -1;
        for (int p = rnd(1, 4); p > 0; p--) s.panel.press(dir), s.run(rnd(200, 600));
        if (chance(50)) s.run(rnd(0, 400)), s.panel.set_mode = false;
        s.run(rnd(0, 9000));
      }
      const int start = s.panel.setpoint;
      if (!s.command(std::max(80, std::min(104, target)))) {
        s.run(1500);
        continue;
      }
      if (reboots && chance(50)) {
        s.run(rnd(50, 9000));
        s.reboot();
        s.run(rnd(1500, 9000));
        continue;
      }
      const uint32_t ms = s.wait();
      t.add(s, start, std::max(80, std::min(104, target)), 1, ms);
      s.run(rnd(0, 1) ? rnd(0, 7000) : rnd(7000, 40000));
    }
  }
  t.print();
  return 0;
}

int main(int argc, char **argv) {
  const std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "script") return run_script();
  if (mode == "sweep" && (argc == 3 || argc == 4)) {
    const int step = argc == 4 ? std::atoi(argv[3]) : 125;
    if (step <= 0) return 2;
    sweep(std::strcmp(argv[2], "1") == 0, step);
    return 0;
  }
  if (mode == "fuzz" && argc == 4) return fuzz(std::atoi(argv[2]), argv[3]);
  std::cerr << "usage: injector_harness script | sweep 0|1 [STEP] | fuzz N FAULT\n";
  return 2;
}
