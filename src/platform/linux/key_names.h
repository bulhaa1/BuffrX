// The engine's key numbers (hotkey_chord.h) as X11's keysyms and as the names the shortcuts portal reads. Pure.
#pragma once

#include <cstdint>
#include <string>

#include "../../engine/hotkey_chord.h"

namespace bx {

struct LinuxKey {
  uint32_t keysym = 0;
  std::string name;  // as in xkbcommon-keysyms.h, without XKB_KEY_
};

inline LinuxKey linux_key(uint32_t virtual_key) {
  if (virtual_key >= 'A' && virtual_key <= 'Z') return {virtual_key + 32, std::string(1, static_cast<char>(virtual_key + 32))};
  if (virtual_key >= '0' && virtual_key <= '9') return {virtual_key, std::string(1, static_cast<char>(virtual_key))};
  if (virtual_key >= key::f1 && virtual_key <= key::f24) return {0xffbe + virtual_key - key::f1, "F" + std::to_string(virtual_key - key::f1 + 1)};
  if (virtual_key >= key::numpad0 && virtual_key <= key::numpad9)
    return {0xffb0 + virtual_key - key::numpad0, "KP_" + std::to_string(virtual_key - key::numpad0)};
  switch (virtual_key) {
    case key::space: return {0x20, "space"};
    case key::tab: return {0xff09, "Tab"};
    case key::enter: return {0xff0d, "Return"};
    case key::escape: return {0xff1b, "Escape"};
    case key::backspace: return {0xff08, "BackSpace"};
    case key::insert: return {0xff63, "Insert"};
    case key::del: return {0xffff, "Delete"};
    case key::home: return {0xff50, "Home"};
    case key::end: return {0xff57, "End"};
    case key::page_up: return {0xff55, "Page_Up"};
    case key::page_down: return {0xff56, "Page_Down"};
    case key::left: return {0xff51, "Left"};
    case key::up: return {0xff52, "Up"};
    case key::right: return {0xff53, "Right"};
    case key::down: return {0xff54, "Down"};
    case key::print_screen: return {0xff61, "Print"};
    case key::scroll_lock: return {0xff14, "Scroll_Lock"};
    case key::pause: return {0xff13, "Pause"};
    case key::multiply: return {0xffaa, "KP_Multiply"};
    case key::add: return {0xffab, "KP_Add"};
    case key::subtract: return {0xffad, "KP_Subtract"};
    case key::decimal: return {0xffae, "KP_Decimal"};
    case key::divide: return {0xffaf, "KP_Divide"};
    case key::comma: return {0x2c, "comma"};
    case key::period: return {0x2e, "period"};
    case key::left_bracket: return {0x5b, "bracketleft"};
    case key::right_bracket: return {0x5d, "bracketright"};
    default: return {};
  }
}

// "CTRL+ALT+F8", the way the XDG shortcuts specification writes a key. Empty when the key has no name there.
inline std::string portal_trigger(uint32_t modifiers, uint32_t virtual_key) {
  const std::string name = linux_key(virtual_key).name;
  if (name.empty()) return std::string();
  std::string out;
  if (modifiers & mod::control) out += "CTRL+";
  if (modifiers & mod::alt) out += "ALT+";
  if (modifiers & mod::shift) out += "SHIFT+";
  if (modifiers & mod::win) out += "LOGO+";
  return out + name;
}

}  // namespace bx
