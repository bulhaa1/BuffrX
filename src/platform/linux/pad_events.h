// The kernel's controller events as XInput's buttons and triggers. Pure, with the kernel's numbers written out, so every system's
// tests check it.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include "../../engine/pad_reader.h"

namespace bx {

// Whether a device has this key, from the list anyone may read (/sys/class/input/event*/device/capabilities/key): hexadecimal words
// of 64 bits, the highest first. It tells a controller from a keyboard without opening either.
inline bool listed_key(const std::string& words, size_t bit) {
  std::istringstream in(words);
  std::vector<std::string> word;
  for (std::string one; in >> one;) word.push_back(one);
  const size_t at = bit / 64;
  return at < word.size() && ((std::strtoull(word[word.size() - 1 - at].c_str(), nullptr, 16) >> (bit % 64)) & 1);
}

class PadEvents {
 public:
  // Sony swaps the upper buttons; Nintendo swaps both pairs, keeping each label where its pad has it.
  explicit PadEvents(uint16_t vendor = 0) : sony_(vendor == 0x054c), nintendo_(vendor == 0x057e) {}

  void set_range(uint16_t axis, int least, int most) {
    if (axis < 32 && most > least) {
      least_[axis] = least;
      most_[axis] = most;
    }
  }
  // Triggers are the brake and gas axes on a pad that has them; its Z axes are then the right stick.
  void has_gas_and_brake() { left_axis_ = 0x0a, right_axis_ = 0x09; }

  void button(uint16_t code, bool down) {
    switch (code) {
      case 0x138: digital_left_ = down; break;   // BTN_TL2
      case 0x139: digital_right_ = down; break;  // BTN_TR2
      default: set(bit_of(code), down); return;
    }
    triggers();
  }
  void axis(uint16_t code, int value) {
    if (code == 0x10) {  // ABS_HAT0X
      set(0x0004, value < 0);
      set(0x0008, value > 0);
    } else if (code == 0x11) {  // ABS_HAT0Y
      set(0x0001, value < 0);
      set(0x0002, value > 0);
    } else if (code == left_axis_) {
      left_ = scaled(code, value);
      triggers();
    } else if (code == right_axis_) {
      right_ = scaled(code, value);
      triggers();
    } else if (code == 0x00) {
      stick(reading_.thumb_lx, code, value, false);
    } else if (code == 0x01) {
      stick(reading_.thumb_ly, code, value, true);
    } else if (code == (left_axis_ == 0x02 ? 0x03 : 0x02)) {
      stick(reading_.thumb_rx, code, value, false);
    } else if (code == (left_axis_ == 0x02 ? 0x04 : 0x05)) {
      stick(reading_.thumb_ry, code, value, true);
    }
  }
  const PadReading& reading() const { return reading_; }

 private:
  uint16_t bit_of(uint16_t code) const {
    switch (code) {
      case 0x130: return nintendo_ ? 0x2000 : 0x1000;  // BTN_SOUTH: A, or B on Nintendo
      case 0x131: return nintendo_ ? 0x1000 : 0x2000;  // BTN_EAST: B, or A on Nintendo
      case 0x133: return sony_ ? 0x8000 : 0x4000;      // BTN_NORTH: Y by its place on Sony, X elsewhere
      case 0x134: return sony_ ? 0x4000 : 0x8000;      // BTN_WEST: X by its place on Sony, Y elsewhere
      case 0x136: return 0x0100;                      // BTN_TL
      case 0x137: return 0x0200;                      // BTN_TR
      case 0x13a: return 0x0020;                      // BTN_SELECT
      case 0x13b: return 0x0010;                      // BTN_START
      case 0x13d: return 0x0040;                      // BTN_THUMBL
      case 0x13e: return 0x0080;                      // BTN_THUMBR
      case 0x220: return 0x0001;                      // BTN_DPAD_UP
      case 0x221: return 0x0002;
      case 0x222: return 0x0004;
      case 0x223: return 0x0008;
      default: return 0;
    }
  }
  void set(uint16_t bit, bool on) {
    const auto next = static_cast<uint16_t>(on ? reading_.buttons | bit : reading_.buttons & ~bit);
    if (next == reading_.buttons) return;
    reading_.buttons = next;
    ++reading_.packet;
  }
  uint8_t scaled(uint16_t axis, int value) const {
    const int range = most_[axis] - least_[axis];
    return range <= 0 ? 0 : static_cast<uint8_t>(std::clamp<int64_t>((static_cast<int64_t>(value) - least_[axis]) * 255 / range, 0, 255));
  }
  // The kernel counts a stick downwards, XInput upwards.
  void stick(int16_t& thumb, uint16_t axis, int value, bool upside_down) {
    const int64_t range = static_cast<int64_t>(most_[axis]) - least_[axis];
    if (range <= 0) return;
    int64_t at = std::clamp<int64_t>((static_cast<int64_t>(value) - least_[axis]) * 65535 / range, 0, 65535);
    if (upside_down) at = 65535 - at;
    const auto next = static_cast<int16_t>(at - 32768);
    if (next == thumb) return;
    thumb = next;
    ++reading_.packet;
  }
  // Some pads have the trigger as an axis, some as a button, some as both: the axis counts where it says anything.
  void triggers() {
    const uint8_t left = left_ ? left_ : digital_left_ && most_[left_axis_] <= least_[left_axis_] ? 255 : 0;
    const uint8_t right = right_ ? right_ : digital_right_ && most_[right_axis_] <= least_[right_axis_] ? 255 : 0;
    if (left == reading_.left_trigger && right == reading_.right_trigger) return;
    reading_.left_trigger = left;
    reading_.right_trigger = right;
    ++reading_.packet;
  }

  bool sony_, nintendo_;
  uint16_t left_axis_ = 0x02, right_axis_ = 0x05;  // ABS_Z, ABS_RZ
  int least_[32] = {}, most_[32] = {};
  uint8_t left_ = 0, right_ = 0;
  bool digital_left_ = false, digital_right_ = false;
  PadReading reading_;
};

}  // namespace bx
