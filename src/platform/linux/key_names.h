// The engine's key numbers (hotkey_chord.h) as X11's keysyms and as the names the shortcuts portal reads. Pure.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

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

// "CTRL ALT", and the key after it as `between` has it: Hyprland's Lua writes "CTRL + ALT + F8", its older language "CTRL ALT,F8".
inline std::string hyprland_chord(uint32_t modifiers, uint32_t virtual_key, const char* plus, const char* between) {
  const std::string name = linux_key(virtual_key).name;
  if (name.empty()) return std::string();
  std::string out;
  const auto add = [&](uint32_t one, const char* word) {
    if (modifiers & one) out += (out.empty() ? "" : plus) + std::string(word);
  };
  add(mod::control, "CTRL");
  add(mod::alt, "ALT");
  add(mod::shift, "SHIFT");
  add(mod::win, "SUPER");
  return out + (out.empty() && std::string(between) == plus ? "" : between) + name;
}

// One command that swaps the binds BuffrX made before for these. Hyprland forgets the list with the binds when it reloads.
inline std::string hyprland_lua(const std::vector<HotkeyBinding>& bindings, const std::string& app) {
  std::string out = "/eval for _, k in ipairs(buffrx_keys or {}) do pcall(k.remove, k) end buffrx_keys = {";
  for (const HotkeyBinding& binding : bindings) {
    const std::string chord = binding.valid ? hyprland_chord(binding.modifiers, binding.virtual_key, " + ", " + ") : std::string();
    if (!chord.empty()) out += "hl.bind(\"" + chord + "\", hl.dsp.global(\"" + app + ":" + binding.action + "\")),";
  }
  return out + "}";
}

inline std::string hyprland_keywords(const std::vector<HotkeyBinding>& before, const std::vector<HotkeyBinding>& bindings, const std::string& app) {
  std::string out = "[[BATCH]]";
  const auto chord = [](const HotkeyBinding& b) { return b.valid ? hyprland_chord(b.modifiers, b.virtual_key, " ", ",") : std::string(); };
  for (const HotkeyBinding& binding : before)
    if (const std::string keys = chord(binding); !keys.empty()) out += "/keyword unbind " + keys + ";";
  for (const HotkeyBinding& binding : bindings)
    if (const std::string keys = chord(binding); !keys.empty()) out += "/keyword bind " + keys + ",global," + app + ":" + binding.action + ";";
  return out;
}

}  // namespace bx
