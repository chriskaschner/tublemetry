#pragma once
#include <functional>
namespace esphome {
namespace gpio {
enum InterruptType { INTERRUPT_RISING_EDGE };
}
struct GPIOPin {
  std::function<void(bool)> on_write;
  virtual ~GPIOPin() = default;
  virtual void setup() {}
  virtual void digital_write(bool v) {
    if (on_write) on_write(v);
  }
};
struct InternalGPIOPin : GPIOPin {
  int get_pin() { return 0; }
  template<class F, class T> void attach_interrupt(F, T *, gpio::InterruptType) {}
};
}  // namespace esphome
