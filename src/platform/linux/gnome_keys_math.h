// GNOME's way of writing a key ("<Control><Alt>F8"), and whether two of them are the same. Pure.
#pragma once

#include <cstdint>
#include <string>

#include "key_names.h"

namespace bx {

// Empty when the key has no name there.
inline std::string gnome_accelerator(uint32_t modifiers, uint32_t virtual_key) {
  const std::string name = linux_key(virtual_key).name;
  if (name.empty()) return std::string();
  std::string out;
  if (modifiers & mod::control) out += "<Control>";
  if (modifiers & mod::alt) out += "<Alt>";
  if (modifiers & mod::shift) out += "<Shift>";
  if (modifiers & mod::win) out += "<Super>";
  return out + name;
}

// Whether a shortcut of the person's own already runs BuffrX (the path may be BuffrX.AppImage, not buffrx).
inline bool gnome_command_ours(const std::string& command, const std::string& option) {
  std::string lower;
  for (char c : command) lower += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  return lower.find("buffrx") != std::string::npos && lower.find(option) != std::string::npos;
}

// One spelling for every way GNOME accepts: "<Primary><Alt>T" and "<Alt><Control>t" are one key. Empty for no key.
inline std::string gnome_accelerator_key(const std::string& accelerator) {
  uint32_t modifiers = 0;
  std::string key;
  for (size_t at = 0; at < accelerator.size();) {
    const size_t end = accelerator[at] == '<' ? accelerator.find('>', at) : std::string::npos;
    std::string word = accelerator.substr(at, end == std::string::npos ? std::string::npos : end - at + 1);
    at += word.size();
    for (char& c : word) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (word == "<control>" || word == "<ctrl>" || word == "<ctl>" || word == "<primary>") modifiers |= mod::control;
    else if (word == "<alt>" || word == "<mod1>") modifiers |= mod::alt;
    else if (word == "<shift>" || word == "<shft>") modifiers |= mod::shift;
    else if (word == "<super>" || word == "<mod4>") modifiers |= mod::win;
    else key += word;
  }
  if (key.empty() || key == "disabled") return std::string();
  return std::to_string(modifiers) + " " + key;
}

}  // namespace bx
