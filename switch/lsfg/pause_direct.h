#pragma once

#include <cstdint>

namespace rsx::lsfg {

// The renderer stops reusing paused scene data as soon as the player makes a
// selection. Presentation can keep sending fresh real images throughout the
// same pause. A paused clock by itself (loads and cutscenes) cannot start it.
class PauseDirect {
 public:
  bool Observe(uint64_t guest_serial, uint32_t input_frame, unsigned confirmed_epoch) {
    const bool continuing = last_serial_ && guest_serial == last_serial_ + 1 &&
                            input_frame == last_input_frame_ + 1;
    const bool active = guest_serial && input_frame && (confirmed_epoch || continuing);
    last_serial_ = active ? guest_serial : 0;
    last_input_frame_ = active ? input_frame : 0;
    return active;
  }

 private:
  uint64_t last_serial_ = 0;
  uint32_t last_input_frame_ = 0;
};

}  // namespace rsx::lsfg
