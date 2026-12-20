"""Tests for the setpoint injector, run against the REAL firmware source.

tests/firmware/injector_harness.cpp compiles button_injector.cpp and
tublemetry_display.cpp on the host and connects them to a simulated Balboa
panel, so what passes here is what ships. (test_button_injection.py and
test_injection_wake_press.py are Python mirrors of the logic, not this code.)

WHY THIS EXISTS (2026-12-19): pressing the button for 104 with the panel already
at 104 made the panel blink for ~90 s and latched last_command_result=failed.
Two defects:

1. A setpoint flash was passed to the injector only when it DIFFERED from the
   last detected setpoint, so "already there" could never be confirmed.
2. The retry probe read whatever number was on the display, which is the idle
   WATER temperature until the flash appears. Commanding 90 at 90 with the water
   at 100 could then walk the panel down to the 80F floor (seen live 2026-09-27).

The first fix considered, "already at the target = instant success", had its own
trap: any number between two blanks counts as a setpoint flash, including the
water temperature, so trusting the last flash reports success at the wrong
setpoint. Only a value the injector itself verified may be trusted, and only
until someone else touches the panel.

KNOWN LIMITS, all needing a person at the panel within ~5 s of a command (9 + 6
false successes in 32,000 commands of `fuzz 8000 people`, 2026-12-19):
- the same setpoint is commanded again before the panel has confirmed the hand
  change with a blank; the next command repairs it.
- the person leaves set mode (Light) before the new number has been on the display
  for ~80 ms (counted as `invisible`), or the new number equals the water
  temperature. Neither can be told apart from an untouched panel, so the old value
  stays trusted until the next blank, other change, or 12 h.
"""

from __future__ import annotations

import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
COMPONENT = ROOT / "esphome" / "components" / "tublemetry_display"
FIRMWARE_TESTS = Path(__file__).resolve().parent / "firmware"

HOUR_MS = 3_600_000
TRUST_MS = 12 * HOUR_MS

CXX = shutil.which("clang++") or shutil.which("g++")
pytestmark = pytest.mark.skipif(CXX is None, reason="no host C++ compiler")

FUZZ_FAULTS = [
    "none", "lost_press", "lost_press_30", "lost_wake", "double_step", "dropout", "stall",
    "stray_blank", "economy", "economy_blank", "dead_buttons", "people", "reboots",
]


@pytest.fixture(scope="module")
def harness(tmp_path_factory) -> Path:
    out = tmp_path_factory.mktemp("injector") / "injector_harness"
    subprocess.run(
        [CXX, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
         f"-I{FIRMWARE_TESTS / 'stubs'}", f"-I{COMPONENT}",
         str(FIRMWARE_TESTS / "injector_harness.cpp"),
         str(COMPONENT / "button_injector.cpp"),
         str(COMPONENT / "tublemetry_display.cpp"),
         "-o", str(out)],
        check=True, capture_output=True, text=True,
    )
    return out


def parse(line: str) -> dict:
    row = dict(field.split("=", 1) for field in line.split())
    for key, value in row.items():
        if key not in ("result", "phases"):
            row[key] = float(value)
    return row


@pytest.fixture
def play(harness):
    """Run a script; returns one dict per `cmd` / `report` line."""
    def run(script: str) -> list[dict]:
        res = subprocess.run([str(harness), "script"], input=script.replace(";", "\n"),
                             capture_output=True, text=True, check=True, timeout=120)
        return [parse(line) for line in res.stdout.splitlines()]
    return run


@pytest.fixture(scope="module")
def bulk(harness) -> dict[str, dict]:
    """The long runs, all at once (they are independent processes)."""
    jobs = {"sweep_unknown": ["sweep", "0", "250"], "sweep_known": ["sweep", "1", "250"]}
    jobs |= {f: ["fuzz", "600", f] for f in FUZZ_FAULTS}

    def run(args: list[str]) -> dict:
        res = subprocess.run([str(harness), *args], capture_output=True, text=True, check=True, timeout=300)
        return parse(res.stdout.strip())

    with ThreadPoolExecutor(max_workers=6) as pool:
        return dict(zip(jobs, pool.map(run, jobs.values())))


# Boot, then one command so the injector has verified the setpoint itself.
def settled(setpoint: int, water: int, extra: str = "") -> str:
    return f"panel {setpoint} {water}; {extra}; run 4000; cmd {setpoint}; wait; run 8000;"


# --- the reported bug: asking for the setpoint the panel already has ----------


@pytest.mark.parametrize("phase", range(0, 1000, 100))
@pytest.mark.parametrize("setpoint,water", [(104, 103), (90, 100), (102, 90)])
def test_command_for_current_setpoint_succeeds_without_touching_the_panel(play, setpoint, water, phase):
    r = play(settled(setpoint, water, f"set phase {phase}") + f"cmd {setpoint}; wait; report")[-1]
    assert r["result"] == "success"
    assert (r["panel"], r["number"]) == (setpoint, setpoint)
    assert (r["presses"], r["blanks"]) == (0, 0), "panel must not blink"
    assert "verifying" not in r["phases"]


@pytest.mark.parametrize("phase", range(0, 1000, 100))
@pytest.mark.parametrize("setpoint,water", [(104, 103), (90, 100), (102, 90), (80, 99)])
def test_first_command_after_boot_uses_one_revealing_press(play, setpoint, water, phase):
    """Nothing is known after a reboot, so it costs one flash, never a walk."""
    r = play(f"panel {setpoint} {water}; set phase {phase}; run 4000; cmd {setpoint}; wait; report")[-1]
    assert r["result"] == "success"
    assert (r["panel"], r["number"], r["detected"]) == (setpoint, setpoint, setpoint)
    assert r["presses"] == 1
    assert (r["lowest"], r["highest"]) == (setpoint, setpoint)


def test_water_temperature_is_never_taken_as_the_setpoint(play):
    """90 commanded at 90 with the water at 100 used to walk down to 80."""
    for phase in range(0, 1000, 50):
        r = play(f"panel 90 100; set phase {phase}; run 4000; cmd 90; wait; report")[-1]
        assert (r["lowest"], r["highest"], r["panel"]) == (90, 90, 90), f"phase {phase}"


# --- what may be trusted ------------------------------------------------------


def test_two_stray_blanks_do_not_make_the_water_temperature_trusted(play):
    r = play(settled(104, 100) + "blank 200; run 1200; blank 200; run 5000; cmd 100; wait; report")[-1]
    assert (r["result"], r["panel"], r["number"]) == ("success", 100, 100)


@pytest.mark.parametrize("gap", range(50, 450, 50))
def test_hand_adjustment_cut_short_by_light_is_not_missed(play, gap):
    """Warm x3, then Light ends set mode before the last value was confirmed."""
    script = settled(100, 98) + f"press up; run 400; press up; run 400; press up; run {gap}; end_set; run 8000;"
    r = play(script + "cmd 100; wait; report")[-1]
    assert (r["result"], r["panel"]) == ("success", 100)


@pytest.mark.parametrize("gap", range(100, 500, 50))
def test_hand_adjustment_right_after_a_command_is_not_missed(play, gap):
    """Still flashing from our own presses when someone adds one and taps Light."""
    caught = 0
    for delay in range(1000, 2000, 50):  # anywhere in the blink cycle
        before, after = play(
            f"panel 104 99; run 4000; cmd 90; wait; run {delay}; press down; run {gap}; end_set;"
            "report; run 8000; cmd 90; wait; report")[1::2]
        if before["visible_ms"] < 80:
            continue  # changed and left entirely within a blank: nobody could see it
        caught += 1
        assert (after["result"], after["panel"]) == ("success", 90), f"delay {delay}"
    assert caught or gap < 150


def test_wrong_flash_with_no_presses_left_restarts_instead_of_waiting(play):
    """Economy with blanks (hypothetical): the probe catches the water reading,
    then every real flash shows the setpoint is elsewhere."""
    for phase in range(0, 2000, 100):
        r = play(f"panel 83 99; set economy 1; set economy_blank 1; set phase {phase};"
                 "run 7000; cmd 99; wait; report")[-1]
        assert (r["result"], r["panel"]) == ("success", 99), f"phase {phase}"


def test_hand_adjustment_is_undone_when_the_old_setpoint_is_commanded(play):
    r = play(settled(104, 100) + "press down; run 500; press down; run 500; press down; run 9000;"
             "cmd 104; wait; report")[-1]
    assert (r["result"], r["panel"], r["number"]) == ("success", 104, 104)


@pytest.mark.parametrize("real", [90, 100, 103])
def test_silently_wrong_belief_is_repaired_once_it_is_old(play, real):
    """`move` changes the panel without any flash reaching the firmware."""
    r = play(settled(104, 99) + f"move {real}; run {TRUST_MS}; cmd 104; wait; report")[-1]
    assert (r["result"], r["panel"], r["number"]) == ("success", 104, 104)


def test_trust_lasts_for_hours_not_just_seconds(play):
    r = play(settled(104, 103) + f"run {11 * HOUR_MS}; cmd 104; wait; report")[-1]
    assert (r["result"], r["presses"]) == ("success", 0)


def test_raw_test_press_drops_the_trust(play):
    r = play(settled(90, 100) + "test_press up; wait; run 200; test_press up; wait; run 6000;"
             "cmd 90; wait; report")[-1]
    assert (r["result"], r["panel"]) == ("success", 90)


def test_abort_drops_the_trust(play):
    r = play(settled(100, 98) + "cmd 104; run 1600; abort; run 8000; cmd 100; wait; report")[-1]
    assert (r["result"], r["panel"]) == ("success", 100)


# --- normal changes and safety ------------------------------------------------


@pytest.mark.parametrize("phase", range(0, 1000, 125))
@pytest.mark.parametrize("start,target", [(90, 104), (104, 90), (104, 102), (102, 104), (104, 103)])
def test_schedule_moves_land_first_time_without_a_retry(play, start, target, phase):
    r = play(settled(start, 99, f"set phase {phase}") + f"cmd {target}; wait; report")[-1]
    assert (r["result"], r["panel"], r["number"], r["detected"]) == ("success", target, target, target)
    assert "retrying" not in r["phases"]
    assert min(start, target) <= r["lowest"] and r["highest"] <= max(start, target)
    assert r["ms"] < 20_000


@pytest.mark.parametrize("target", [79, 105])
def test_out_of_range_targets_are_refused(play, target):
    assert play(settled(90, 99) + f"cmd {target}")[-1]["accepted"] == 0


def test_dead_buttons_report_failure_and_stop(play):
    r = play(settled(90, 99) + "set lost_press 100; cmd 104; wait; report")[-1]
    assert (r["result"], r["panel"], r["number"], r["busy"]) == ("failed", 90, 90, 0)


def test_millis_wraparound(play):
    """millis() wraps after 49.7 days; commands around it must still work."""
    for offset in range(1000, 40_000, 3000):
        rows = play(f"clock {2**32 - offset}; " + settled(90, 100) +
                    "cmd 90; wait; report; cmd 104; wait; report; run 8000; cmd 104; wait; report")
        reports = [r for r in rows if "panel" in r]
        assert [(r["result"], r["panel"]) for r in reports] == [
            ("success", 90), ("success", 104), ("success", 104)], f"offset {offset}"


# --- bulk runs ----------------------------------------------------------------


@pytest.mark.parametrize("run", ["sweep_known", "sweep_unknown"])
def test_sweep_is_clean(bulk, run):
    """Every setpoint/target/water/latency/phase combination in the grid.

    With an unknown setpoint the probe press may itself move the panel 1F, which
    the sweep allows; it must then be corrected.
    """
    r = bulk[run]
    assert r["runs"] > 5000
    assert {k: r[k] for k in ("false_success", "failed", "wrong_final", "out_of_range", "stuck")} == {
        "false_success": 0, "failed": 0, "wrong_final": 0, "out_of_range": 0, "stuck": 0}


@pytest.mark.parametrize("fault", FUZZ_FAULTS)
def test_faults_never_report_a_false_success_or_hang(bulk, fault):
    r = bulk[fault]
    assert r["runs"] > 500
    assert (r["false_success"], r["stuck"]) == (0, 0)


@pytest.mark.parametrize("fault", ["none", "lost_press", "double_step", "stall", "economy", "reboots"])
def test_ordinary_faults_are_recovered(bulk, fault):
    assert (bulk[fault]["failed"], bulk[fault]["wrong_final"]) == (0, 0)
