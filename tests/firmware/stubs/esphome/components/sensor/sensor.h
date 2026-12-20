#pragma once
#include <string>
namespace esphome {
namespace sensor {
struct Sensor {
  float state{};
  int publishes{0};
  void publish_state(float v) {
    state = v;
    publishes++;
  }
};
}  // namespace sensor
}  // namespace esphome
