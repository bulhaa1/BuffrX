// The controllers as this system reads them, for the poller (gamepad_poll.cpp). In XInput's own terms on every system: the button
// bits and trigger range of XINPUT_GAMEPAD, so the rules and the saved chords are the same.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace bx {

inline constexpr size_t kPads = 8;  // XInput has four; the rest are for pads it does not know

struct PadReading {
  uint32_t packet = 0;  // another number each time something changed
  uint16_t buttons = 0;
  uint8_t left_trigger = 0, right_trigger = 0;
  int16_t thumb_lx = 0, thumb_ly = 0, thumb_rx = 0, thumb_ry = 0;  // up and right are positive
};

// Used by one thread.
class PadReader {
 public:
  virtual ~PadReader() = default;
  virtual bool read(size_t index, PadReading& out) = 0;  // false when no controller is there
};

std::unique_ptr<PadReader> open_pad_reader();  // null when this machine cannot read any

}  // namespace bx
