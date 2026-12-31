// Hotkey chords as text and as numbers, the same on every system. The numbers are Windows' virtual-key and modifier values, which
// the settings and the interface were built on; a Linux backend translates them to its own when it takes a key.
#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace bx {

namespace key {
inline constexpr uint32_t backspace = 0x08;
inline constexpr uint32_t tab = 0x09;
inline constexpr uint32_t enter = 0x0D;
inline constexpr uint32_t any_shift = 0x10, any_control = 0x11, any_alt = 0x12;
inline constexpr uint32_t pause = 0x13;
inline constexpr uint32_t escape = 0x1B;
inline constexpr uint32_t space = 0x20;
inline constexpr uint32_t page_up = 0x21;
inline constexpr uint32_t page_down = 0x22;
inline constexpr uint32_t end = 0x23;
inline constexpr uint32_t home = 0x24;
inline constexpr uint32_t left = 0x25;
inline constexpr uint32_t up = 0x26;
inline constexpr uint32_t right = 0x27;
inline constexpr uint32_t down = 0x28;
inline constexpr uint32_t print_screen = 0x2C;
inline constexpr uint32_t insert = 0x2D;
inline constexpr uint32_t del = 0x2E;
inline constexpr uint32_t left_win = 0x5B, right_win = 0x5C;
inline constexpr uint32_t numpad0 = 0x60;
inline constexpr uint32_t numpad1 = 0x61;
inline constexpr uint32_t numpad2 = 0x62;
inline constexpr uint32_t numpad3 = 0x63;
inline constexpr uint32_t numpad4 = 0x64;
inline constexpr uint32_t numpad5 = 0x65;
inline constexpr uint32_t numpad6 = 0x66;
inline constexpr uint32_t numpad7 = 0x67;
inline constexpr uint32_t numpad8 = 0x68;
inline constexpr uint32_t numpad9 = 0x69;
inline constexpr uint32_t multiply = 0x6A;
inline constexpr uint32_t add = 0x6B;
inline constexpr uint32_t subtract = 0x6D;
inline constexpr uint32_t decimal = 0x6E;
inline constexpr uint32_t divide = 0x6F;
inline constexpr uint32_t f1 = 0x70;
inline constexpr uint32_t f8 = 0x77;
inline constexpr uint32_t f10 = 0x79;
inline constexpr uint32_t f12 = 0x7B, f13 = 0x7C;
inline constexpr uint32_t f24 = 0x87;
inline constexpr uint32_t scroll_lock = 0x91;
inline constexpr uint32_t left_shift = 0xA0, right_shift = 0xA1, left_control = 0xA2, right_control = 0xA3, left_alt = 0xA4, right_alt = 0xA5;
inline constexpr uint32_t comma = 0xBC;
inline constexpr uint32_t period = 0xBE;
inline constexpr uint32_t left_bracket = 0xDB;
inline constexpr uint32_t right_bracket = 0xDD;
}  // namespace key

namespace mod {
inline constexpr uint32_t alt = 0x0001;
inline constexpr uint32_t control = 0x0002;
inline constexpr uint32_t shift = 0x0004;
inline constexpr uint32_t win = 0x0008;
inline constexpr uint32_t no_repeat = 0x4000;
}  // namespace mod

// A desktop that runs a command for a key, or tells a portal, does it again and again while the key is held. Those are one press:
// each comes sooner after the last than the keyboard's repeat delay. Pure.
class HeldKeys {
 public:
  // Whether this is the same key still down. `at` is when it was pressed, and two may arrive in the wrong order.
  bool repeated(const std::string& action, uint64_t at, uint64_t delay_ms) {
    const auto [last, first] = last_.try_emplace(action, at);
    const bool again = !first && (at > last->second ? at - last->second : last->second - at) < delay_ms;
    if (at > last->second) last->second = at;
    return again;
  }
  void released(const std::string& action) { last_.erase(action); }

 private:
  std::map<std::string, uint64_t> last_;
};

struct HotkeyBinding {
  std::string action;
  std::string chord;
  uint32_t modifiers = 0;
  uint32_t virtual_key = 0;
  bool registered = false;
  bool valid = false;
  std::string problem;

  // WM_HOTKEY identifies an action by slot. A press queued before a rebind still has the same slot.
  bool matches(uint32_t mods, uint32_t key) const {
    return registered && virtual_key == key && (modifiers & ~mod::no_repeat) == (mods & ~mod::no_repeat);
  }
};

// Parses a chord like "Alt+C", "Ctrl+Shift+F10" or "F8" into modifiers and a virtual key.
bool parse_chord(const std::string& chord, uint32_t& modifiers, uint32_t& virtual_key, std::string& problem);
// A hotkey with no modifier fires in every app, gaming included. Only keys that are not part of typing may be
// bound alone: F1-F24, Pause, Scroll Lock, Insert, Home/End/PageUp/PageDown/Delete, the numpad (not its Enter) and . , [ ]. The recorder and the engine share this one rule.
bool lone_key_allowed(uint32_t virtual_key);
// What a lone key costs, for the line under it in the recorder: `none` is a key that may not stand alone.
enum class LoneKeyKind { none, function, idle, insert, editing, keypad, character };
LoneKeyKind lone_key_kind(uint32_t virtual_key);
std::string format_chord(uint32_t modifiers, uint32_t virtual_key);

// The command line that presses an action's key: "buffrx --save". Both are empty for what is not one. Quit has a line and no key.
std::string action_switch(const std::string& action);
std::string switch_action(const std::string& argument);
std::string switch_help();  // what "buffrx --help" prints

}  // namespace bx
