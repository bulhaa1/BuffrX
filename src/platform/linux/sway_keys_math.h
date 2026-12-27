// What BuffrX says to Sway and reads back from it (sway_keys.h): the i3-IPC framing, a chord in Sway's words, the command a key
// runs, and which keys the configuration has taken already. Pure.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../../shared/json.h"
#include "key_names.h"

namespace bx {

constexpr uint32_t kSwayRunCommand = 0, kSwaySubscribe = 2, kSwayGetConfig = 9, kSwayWorkspaceEvent = 0x80000000u;
constexpr size_t kSwayHeader = 14;  // "i3-ipc", the length, the type

// The numbers are in the machine's own byte order, as sway-ipc(7) has them.
inline std::string sway_message(uint32_t type, const std::string& payload) {
  const auto length = static_cast<uint32_t>(payload.size());
  char numbers[8];
  std::memcpy(numbers, &length, 4);
  std::memcpy(numbers + 4, &type, 4);
  return "i3-ipc" + std::string(numbers, 8) + payload;
}

// Takes one whole message off the front of what has arrived. False while there is none yet, or when `broken`: not Sway's framing,
// or longer than anything Sway sends.
inline bool sway_take_message(std::string& arrived, uint32_t& type, std::string& payload, bool& broken) {
  broken = false;
  if (arrived.size() < kSwayHeader) return false;
  uint32_t length = 0;
  std::memcpy(&length, arrived.data() + 6, 4);
  broken = arrived.compare(0, 6, "i3-ipc") != 0 || length > (4u << 20);
  if (broken || arrived.size() < kSwayHeader + length) return false;
  std::memcpy(&type, arrived.data() + 10, 4);
  payload = arrived.substr(kSwayHeader, length);
  arrived.erase(0, kSwayHeader + length);
  return true;
}

// The "change" of an event: "reload" once Sway has read its configuration again, which drops every key added since.
inline std::string sway_event_change(const std::string& payload) {
  Json event;
  std::string error;
  return Json::parse(payload, event, error) ? event["change"].as_string() : std::string();
}

inline std::string sway_config_text(const std::string& payload) {
  Json reply;
  std::string error;
  return Json::parse(payload, reply, error) ? reply["config"].as_string() : std::string();
}

// The answer to a command is a list with one entry for each command in it; all of them have to have worked.
inline bool sway_succeeded(const std::string& payload, std::string& why) {
  Json reply;
  why.clear();
  if (!Json::parse(payload, reply, why) || !reply.is_array() || reply.items().empty()) return false;
  for (const Json& one : reply.items()) {
    if (one["success"].as_bool()) continue;
    why = one["error"].as_string();
    return false;
  }
  return true;
}

// "Mod4+Control+Mod1+Shift+a": Sway's words for a chord. Empty when the key has no name there.
inline std::string sway_combo(uint32_t modifiers, uint32_t virtual_key) {
  const std::string name = linux_key(virtual_key).name;
  if (name.empty()) return std::string();
  std::string out;
  if (modifiers & mod::win) out += "Mod4+";
  if (modifiers & mod::control) out += "Control+";
  if (modifiers & mod::alt) out += "Mod1+";
  if (modifiers & mod::shift) out += "Shift+";
  return out + name;
}

// A path as one word of a shell command. One that needs no quotes gets none.
inline std::string shell_word(const std::string& text) {
  const auto plain = [](unsigned char c) { return std::isalnum(c) || std::strchr("/._-+", c); };
  if (!text.empty() && std::all_of(text.begin(), text.end(), plain)) return text;
  std::string out = "'";
  for (const char c : text) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return out + "'";
}

// `exec "'/path/buffrx' --save"`. Sway reads this when the key is bound and again when it is pressed, and a shell runs what is left:
// the double quotes hold it together for Sway, the single quotes hold the path for the shell. Empty for a path that cannot be
// written that way (a quote, a backslash, a dollar that Sway takes for a variable, a line break).
inline std::string sway_exec(const std::string& program, const std::string& argument) {
  if (program.empty() || argument.empty() || program.find_first_of("'\"\\$\n\r") != std::string::npos) return std::string();
  return "exec \"'" + program + "' " + argument + "\"";
}

// One spelling for a key combination, whatever order, case and modifier names it was written with.
inline std::string sway_combo_key(const std::string& combo) {
  std::vector<std::string> parts;
  std::istringstream in(combo);
  for (std::string part; std::getline(in, part, '+');) {
    for (char& c : part) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (part == "ctrl") part = "control";
    else if (part == "alt") part = "mod1";
    else if (part == "super" || part == "logo") part = "mod4";
    else if (part == "prior") part = "page_up";
    else if (part == "next") part = "page_down";
    parts.push_back(part);
  }
  std::sort(parts.begin(), parts.end());
  std::string out;
  for (const std::string& part : parts) out += (out.empty() ? "" : "+") + part;
  return out;
}

// The combinations (as sway_combo_key writes them) the configuration binds in its default mode. A bind added for one of them would
// take its place, and taking ours away again would leave the person with neither.
inline std::set<std::string> sway_bound_combos(const std::string& config) {
  std::set<std::string> bound;
  std::map<std::string, std::string> variables;
  const auto expanded = [&variables](const std::string& line) {
    std::string out;
    for (size_t at = 0; at < line.size();) {
      // The longest name that fits: "$modifier" is not "$mod" followed by "ifier".
      const std::pair<const std::string, std::string>* best = nullptr;
      for (const auto& one : variables)
        if (line.compare(at, one.first.size(), one.first) == 0 && (!best || one.first.size() > best->first.size())) best = &one;
      if (best) {
        out += best->second;
        at += best->first.size();
      } else {
        out += line[at++];
      }
    }
    return out;
  };
  enum class Block { binds, mode, other };
  std::vector<Block> blocks;
  Block opening = Block::other;  // what a "{" on a line of its own opens
  std::istringstream lines(config);
  for (std::string line; std::getline(lines, line);) {
    std::istringstream words(line);
    std::vector<std::string> word;
    for (std::string one; words >> one;) word.push_back(one);
    if (word.empty() || word[0][0] == '#') continue;
    if (word[0] == "}") {
      if (!blocks.empty()) blocks.pop_back();
      continue;
    }
    if (word[0] == "set" && word.size() > 2 && word[1][0] == '$') {
      std::string value = word[2];
      for (size_t i = 3; i < word.size(); ++i) value += " " + word[i];
      variables[word[1]] = expanded(value);
      continue;
    }
    const bool in_mode = std::find(blocks.begin(), blocks.end(), Block::mode) != blocks.end();
    const bool in_binds = !blocks.empty() && blocks.back() == Block::binds;
    const Block kind = word[0] == "bindsym" ? Block::binds : word[0] == "mode" ? Block::mode : Block::other;
    if (word.back() == "{") {
      blocks.push_back(word.size() == 1 ? opening : kind);
      continue;
    }
    opening = kind;
    if (in_mode || (!in_binds && word[0] != "bindsym")) continue;
    for (size_t i = in_binds && word[0] != "bindsym" ? 0 : 1; i < word.size(); ++i) {
      if (word[i].rfind("--", 0) == 0) continue;
      bound.insert(sway_combo_key(expanded(word[i])));
      break;
    }
  }
  return bound;
}

}  // namespace bx
