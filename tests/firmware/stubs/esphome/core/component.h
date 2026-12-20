#pragma once
#include <cmath>
#include <string>
#include "hal.h"
namespace esphome {
struct Component {
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual float get_setup_priority() const { return 0; }
  void mark_failed() {}
};
}  // namespace esphome
