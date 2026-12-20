#pragma once
// Host stand-ins for the few ESPHome APIs the tub component uses. Time is the
// simulated clock g_now, so tests run as fast as the CPU allows.
#include <cstdint>
#include <cstring>

#define IRAM_ATTR
#define portDISABLE_INTERRUPTS()
#define portENABLE_INTERRUPTS()

typedef int gpio_num_t;
extern uint32_t g_now;
inline int gpio_get_level(gpio_num_t) { return 0; }

namespace esphome {
inline uint32_t millis() { return g_now; }
inline uint32_t micros() { return g_now * 1000; }
namespace setup_priority {
constexpr float DATA = 600;
}
}  // namespace esphome
