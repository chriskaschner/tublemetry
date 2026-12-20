#pragma once
#include <string>
namespace esphome {
namespace number {
struct Number {
  float state{};
  int publishes{0};
  void publish_state(float v) {
    state = v;
    publishes++;
  }
};
}  // namespace number
}  // namespace esphome
