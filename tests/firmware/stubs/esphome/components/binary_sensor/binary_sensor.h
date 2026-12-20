#pragma once
#include <string>
namespace esphome {
namespace binary_sensor {
struct BinarySensor {
  bool state{};
  int publishes{0};
  void publish_state(bool v) {
    state = v;
    publishes++;
  }
};
}  // namespace binary_sensor
}  // namespace esphome
