#pragma once
#include <string>
namespace esphome {
namespace text_sensor {
struct TextSensor {
  std::string state{};
  int publishes{0};
  void publish_state(std::string v) {
    state = v;
    publishes++;
  }
};
}  // namespace text_sensor
}  // namespace esphome
