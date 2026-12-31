#include "hotkey_chord.h"
#include "../shared/system_words.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <vector>

namespace bx {
namespace {

uint32_t virtual_key_from_name(const std::string& name, bool& ok) {
  ok = true;
  if (name.size() == 1) {
    char c = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
    if (c >= 'A' && c <= 'Z') return static_cast<uint32_t>(c);
    if (c >= '0' && c <= '9') return static_cast<uint32_t>(c);
    ok = false;
    return 0;
  }
  if (name.size() >= 2 && name.size() <= 3 && (name[0] == 'F' || name[0] == 'f') &&
      std::all_of(name.begin() + 1, name.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
    int number = std::atoi(name.c_str() + 1);
    if (number >= 1 && number <= 24) return static_cast<uint32_t>(key::f1 + number - 1);
  }
  struct Entry {
    const char* name;
    uint32_t key;
  };
  static const Entry entries[] = {
      {"SPACE", key::space},       {"TAB", key::tab},         {"ENTER", key::enter},    {"ESC", key::escape},
      {"ESCAPE", key::escape},     {"BACKSPACE", key::backspace},  {"INSERT", key::insert},   {"DELETE", key::del},
      {"HOME", key::home},         {"END", key::end},         {"PAGEUP", key::page_up},    {"PAGEDOWN", key::page_down},
      {"UP", key::up},             {"DOWN", key::down},       {"LEFT", key::left},       {"RIGHT", key::right},
      {"PRINTSCREEN", key::print_screen}, {"SCROLLLOCK", key::scroll_lock}, {"PAUSE", key::pause},
      {"NUM0", key::numpad0}, {"NUM1", key::numpad1}, {"NUM2", key::numpad2}, {"NUM3", key::numpad3}, {"NUM4", key::numpad4},
      {"NUMMUL", key::multiply}, {"NUMDIV", key::divide}, {"NUMADD", key::add}, {"NUMSUB", key::subtract}, {"NUMDOT", key::decimal},
      {"PERIOD", key::period}, {"COMMA", key::comma}, {"LBRACKET", key::left_bracket}, {"RBRACKET", key::right_bracket},
      {"NUM5", key::numpad5}, {"NUM6", key::numpad6}, {"NUM7", key::numpad7}, {"NUM8", key::numpad8}, {"NUM9", key::numpad9},
  };
  std::string upper;
  for (char c : name) upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  for (const auto& entry : entries) {
    if (upper == entry.name) return entry.key;
  }
  ok = false;
  return 0;
}

std::string key_name_from_virtual(uint32_t key) {
  if (key >= 'A' && key <= 'Z') return std::string(1, static_cast<char>(key));
  if (key >= '0' && key <= '9') return std::string(1, static_cast<char>(key));
  if (key >= key::f1 && key <= key::f24) return "F" + std::to_string(key - key::f1 + 1);
  // Every name virtual_key_from_name accepts comes back out, so a recorded chord always parses.
  if (key >= key::numpad0 && key <= key::numpad9) return "Num" + std::to_string(key - key::numpad0);
  switch (key) {
    case key::print_screen: return "PrintScreen";
    case key::scroll_lock: return "ScrollLock";
    case key::pause: return "Pause";
    case key::space: return "Space";
    case key::tab: return "Tab";
    case key::enter: return "Enter";
    case key::escape: return "Esc";
    case key::backspace: return "Backspace";
    case key::insert: return "Insert";
    case key::del: return "Delete";
    case key::home: return "Home";
    case key::end: return "End";
    case key::page_up: return "PageUp";
    case key::page_down: return "PageDown";
    case key::up: return "Up";
    case key::down: return "Down";
    case key::left: return "Left";
    case key::right: return "Right";
    case key::multiply: return "NumMul";
    case key::divide: return "NumDiv";
    case key::add: return "NumAdd";
    case key::subtract: return "NumSub";
    case key::decimal: return "NumDot";
    case key::period: return "Period";
    case key::comma: return "Comma";
    case key::left_bracket: return "LBracket";
    case key::right_bracket: return "RBracket";
    default: return "?";
  }
}

}  // namespace

bool parse_chord(const std::string& chord, uint32_t& modifiers, uint32_t& virtual_key, std::string& problem) {
  modifiers = 0;
  virtual_key = 0;
  problem.clear();
  std::vector<std::string> tokens;
  std::string current;
  for (char c : chord) {
    if (c == '+' || c == '-') {
      tokens.push_back(current);
      current.clear();
    } else if (c != ' ') {
      current.push_back(c);
    }
  }
  if (!current.empty()) tokens.push_back(current);
  else if (!tokens.empty()) {
    problem = "a hotkey needs a key after the separator";
    return false;
  }
  // One token is a key on its own: allowed only for the keys lone_key_allowed names, judged below.
  if (tokens.empty()) {
    problem = "a hotkey needs a key";
    return false;
  }
  for (size_t i = 0; i < tokens.size() - 1; ++i) {
    std::string token;
    for (char c : tokens[i]) token.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    if (token == "CTRL" || token == "CONTROL") modifiers |= mod::control;
    else if (token == "ALT") modifiers |= mod::alt;
    else if (token == "SHIFT") modifiers |= mod::shift;
    else if (token == "WIN" || (!kOnWindows && token == "SUPER")) modifiers |= mod::win;
    else {
      problem = "unknown modifier: " + tokens[i];
      return false;
    }
  }
  bool ok = false;
  virtual_key = virtual_key_from_name(tokens.back(), ok);
  if (!ok) {
    problem = "unknown key: " + tokens.back();
    return false;
  }
  if (modifiers == 0 && !lone_key_allowed(virtual_key)) {
    problem = "a lone key needs Ctrl, Alt or Shift";
    return false;
  }
  modifiers |= mod::no_repeat;
  return true;
}

LoneKeyKind lone_key_kind(uint32_t virtual_key) {
  if (virtual_key >= key::f1 && virtual_key <= key::f24) return LoneKeyKind::function;
  if (virtual_key == key::pause || virtual_key == key::scroll_lock) return LoneKeyKind::idle;
  if (virtual_key == key::insert) return LoneKeyKind::insert;
  switch (virtual_key) {
    case key::home: case key::end: case key::page_up: case key::page_down: case key::del: return LoneKeyKind::editing;
    case key::multiply: case key::divide: case key::add: case key::subtract: case key::decimal: return LoneKeyKind::keypad;
    case key::period: case key::comma: case key::left_bracket: case key::right_bracket: return LoneKeyKind::character;
    default: break;
  }
  if (virtual_key >= key::numpad0 && virtual_key <= key::numpad9) return LoneKeyKind::keypad;
  return LoneKeyKind::none;
}

bool lone_key_allowed(uint32_t virtual_key) {
  // Letters, digits, Space, Tab, Enter, Esc, Backspace and the arrows stay out: they belong to every chat box. What
  // stands alone is chosen by the owner (2026-11-15): the F-keys, Pause, Scroll Lock, Insert, the editing keys (Home,
  // End, PageUp, PageDown, Delete), the numpad's digits and operators, and . , [ ]. Numpad Enter is not here:
  // RegisterHotKey cannot tell it from Enter. `lone_key_kind` says what each one costs.
  return lone_key_kind(virtual_key) != LoneKeyKind::none;
}

std::string format_chord(uint32_t modifiers, uint32_t virtual_key) {
  std::string out;
  if (modifiers & mod::control) out += "Ctrl+";
  if (modifiers & mod::alt) out += "Alt+";
  if (modifiers & mod::shift) out += "Shift+";
  if (modifiers & mod::win) out += per_system("Win+", "Super+");
  out += key_name_from_virtual(virtual_key);
  return out;
}

namespace {
constexpr const char* kSwitches[][2] = {{"save_replay", "--save"}, {"quick_clip", "--quick"}, {"screenshot", "--screenshot"}, {"toggle_record", "--record"},
                                        {"toggle_ui", "--panel"}, {"view_clip", "--timeline"}, {"add_marker", "--marker"},
                                        {"expand_notification", "--notification"}, {"quit", "--quit"}};
}  // namespace

std::string action_switch(const std::string& action) {
  for (const auto& [name, argument] : kSwitches) {
    if (action == name) return argument;
  }
  return std::string();
}

std::string switch_action(const std::string& argument) {
  for (const auto& [name, text] : kSwitches) {
    if (argument == text) return name;
  }
  return std::string();
}

std::string switch_help() {
  std::string out = "Start BuffrX with no arguments, or press one of its keys from a script or a desktop shortcut while it runs:\n";
  for (const auto& [name, argument] : kSwitches) {
    std::string words = name;
    std::replace(words.begin(), words.end(), '_', ' ');
    if (words == "toggle ui") words = "open or close the panel";
    if (words == "view clip") words = "open the Timeline";
    std::string line = std::string("  ") + argument;
    line.resize(20, ' ');
    out += line + words + "\n";
  }
  return out + "  --version         show the version\n";
}

}  // namespace bx
