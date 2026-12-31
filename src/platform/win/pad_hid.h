// The reports of the controllers Windows does not hand to XInput: PlayStation 4 and 5, and the Switch Pro over Bluetooth. Turned into
// XInput's buttons and triggers. Pure, so the tests check it without a controller. Layouts as in Linux's hid-playstation and
// hid-nintendo drivers.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "../../engine/pad_reader.h"

namespace bx {

enum class PadModel { none, dualshock4, dualsense, switch_pro };

// Read from the device's path, so no other device is ever opened: "hid#vid_054c&pid_0ce6#…" on a cable,
// "hid#{00001124-…}_vid&0002054c_pid&0ce6#…" over Bluetooth, where the first digits name who gave out the number.
inline PadModel pad_model(std::string path) {
  std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const auto number = [&path](const char* name) {
    const size_t at = path.find(name);
    if (at == std::string::npos) return 0ul;
    std::string digits;
    for (size_t i = at + 4; i < path.size() && std::isxdigit(static_cast<unsigned char>(path[i])); ++i) digits += path[i];
    return std::strtoul(digits.substr(digits.size() > 4 ? digits.size() - 4 : 0).c_str(), nullptr, 16);
  };
  const unsigned long vendor = number("vid_") ? number("vid_") : number("vid&");
  const unsigned long product = number("pid_") ? number("pid_") : number("pid&");
  if (vendor == 0x054c && (product == 0x05c4 || product == 0x09cc || product == 0x0ba0)) return PadModel::dualshock4;
  if (vendor == 0x054c && (product == 0x0ce6 || product == 0x0df2)) return PadModel::dualsense;
  if (vendor == 0x057e && product == 0x2009) return PadModel::switch_pro;
  return PadModel::none;
}

// One report into `out`; its packet number moves only when something a person pressed did. False: not a report about buttons.
// `cable` tells two reports apart that share a number: a DualSense says less in its first report over Bluetooth.
inline bool pad_report(PadModel model, bool cable, const uint8_t* data, size_t size, PadReading& out) {
  PadReading next;
  // Eight steps clockwise from up; 8 and above is let go.
  const auto hat = [](uint8_t at) -> uint16_t {
    static const uint16_t kSteps[8] = {0x1, 0x9, 0x8, 0xa, 0x2, 0x6, 0x4, 0x5};
    return at < 8 ? kSteps[at] : 0;
  };
  const auto stick = [](uint8_t value, bool upside_down) {
    const int at = value * 257;
    return static_cast<int16_t>((upside_down ? 65535 - at : at) - 32768);
  };
  if (model == PadModel::dualshock4 || model == PadModel::dualsense) {
    size_t at = 0;
    bool full = false;  // the DualSense's own order, with the triggers before the buttons
    if (size < 10) return false;
    if (data[0] == 0x01) at = 1, full = model == PadModel::dualsense && cable;
    else if (data[0] == 0x31 && model == PadModel::dualsense) at = 2, full = true;
    else if (data[0] == 0x11 && model == PadModel::dualshock4) at = 3;
    else return false;
    if (size < at + 10) return false;
    const uint8_t* p = data + at;
    next.thumb_lx = stick(p[0], false);
    next.thumb_ly = stick(p[1], true);
    next.thumb_rx = stick(p[2], false);
    next.thumb_ry = stick(p[3], true);
    const uint8_t face = p[full ? 7 : 4], rest = p[full ? 8 : 5];
    next.left_trigger = p[full ? 4 : 7];
    next.right_trigger = p[full ? 5 : 8];
    next.buttons = hat(face & 0x0f);
    if (face & 0x10) next.buttons |= 0x4000;  // square: X by its place
    if (face & 0x20) next.buttons |= 0x1000;  // cross
    if (face & 0x40) next.buttons |= 0x2000;  // circle
    if (face & 0x80) next.buttons |= 0x8000;  // triangle
    if (rest & 0x01) next.buttons |= 0x0100;
    if (rest & 0x02) next.buttons |= 0x0200;
    if (rest & 0x10) next.buttons |= 0x0020;  // share, create
    if (rest & 0x20) next.buttons |= 0x0010;  // options
    if (rest & 0x40) next.buttons |= 0x0040;
    if (rest & 0x80) next.buttons |= 0x0080;
  } else if (model == PadModel::switch_pro && size >= 12 && data[0] == 0x3f) {
    const uint8_t face = data[1], rest = data[2];
    next.buttons = hat(data[3] & 0x0f);
    if (face & 0x01) next.buttons |= 0x2000;  // each label where the pad has it, as on Linux
    if (face & 0x02) next.buttons |= 0x1000;
    if (face & 0x04) next.buttons |= 0x8000;
    if (face & 0x08) next.buttons |= 0x4000;
    if (face & 0x10) next.buttons |= 0x0100;
    if (face & 0x20) next.buttons |= 0x0200;
    next.left_trigger = face & 0x40 ? 255 : 0;
    next.right_trigger = face & 0x80 ? 255 : 0;
    if (rest & 0x01) next.buttons |= 0x0020;
    if (rest & 0x02) next.buttons |= 0x0010;
    if (rest & 0x04) next.buttons |= 0x0040;
    if (rest & 0x08) next.buttons |= 0x0080;
    const auto wide = [&](size_t at, bool upside_down) {
      const int value = data[at] | data[at + 1] << 8;
      return static_cast<int16_t>((upside_down ? 65535 - value : value) - 32768);
    };
    next.thumb_lx = wide(4, false);
    next.thumb_ly = wide(6, true);
    next.thumb_rx = wide(8, false);
    next.thumb_ry = wide(10, true);
  } else if (model == PadModel::switch_pro && size >= 12 && data[0] == 0x30) {
    const uint8_t right = data[3], both = data[4], left = data[5];
    if (right & 0x01) next.buttons |= 0x8000;
    if (right & 0x02) next.buttons |= 0x4000;
    if (right & 0x04) next.buttons |= 0x2000;
    if (right & 0x08) next.buttons |= 0x1000;
    if (right & 0x40) next.buttons |= 0x0200;
    if (left & 0x40) next.buttons |= 0x0100;
    next.left_trigger = left & 0x80 ? 255 : 0;
    next.right_trigger = right & 0x80 ? 255 : 0;
    if (both & 0x01) next.buttons |= 0x0020;
    if (both & 0x02) next.buttons |= 0x0010;
    if (both & 0x04) next.buttons |= 0x0080;
    if (both & 0x08) next.buttons |= 0x0040;
    if (left & 0x01) next.buttons |= 0x0002;
    if (left & 0x02) next.buttons |= 0x0001;
    if (left & 0x04) next.buttons |= 0x0008;
    if (left & 0x08) next.buttons |= 0x0004;
    // Twelve bits an axis, up positive; a stick reaches about 1500 from the middle.
    const auto narrow = [&](size_t at, bool second) {
      const int value = second ? data[at + 1] >> 4 | data[at + 2] << 4 : data[at] | (data[at + 1] & 0x0f) << 8;
      return static_cast<int16_t>(std::clamp((value - 2048) * 32767 / 1500, -32768, 32767));
    };
    next.thumb_lx = narrow(6, false);
    next.thumb_ly = narrow(6, true);
    next.thumb_rx = narrow(9, false);
    next.thumb_ry = narrow(9, true);
  } else {
    return false;
  }
  next.packet = out.packet;
  if (next.buttons != out.buttons || next.left_trigger != out.left_trigger || next.right_trigger != out.right_trigger ||
      next.thumb_lx != out.thumb_lx || next.thumb_ly != out.thumb_ly || next.thumb_rx != out.thumb_rx || next.thumb_ry != out.thumb_ry)
    ++next.packet;
  out = next;
  return true;
}

}  // namespace bx
