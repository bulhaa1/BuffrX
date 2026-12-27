// The windows this Wayland session shows, and the one in front, for game detection and clip folders. Hyprland answers over
// its request socket; KDE Plasma through a script in KWin (kwin_windows.cpp); other wlr compositors (Sway, river, Wayfire, labwc) through wlr-foreign-toplevel-management-unstable-v1.
// XWayland windows keep the X11 path and are left out of these answers. The reading rules are pure and checked by tests.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "../../engine/audio_auto.h"
#include "../../shared/json.h"

namespace bx {

struct WaylandWindow {
  uintptr_t id = 0;  // high bit set, so it can never be an X11 window id
  uint32_t pid = 0;
  std::string title, app_id, exe;
  int x = 0, y = 0, width = 0, height = 0;
  std::string monitor;
  bool fullscreen = false, maximized = false, minimized = false;
  bool xwayland = false;
};

struct WaylandSnapshot {
  std::vector<WaylandWindow> windows;  // native Wayland windows only
  bool has_front = false;
  WaylandWindow front;
};

constexpr uintptr_t kWaylandWindowBit = static_cast<uintptr_t>(1) << (sizeof(uintptr_t) * 8 - 1);

inline bool is_wayland_window_id(uintptr_t id) { return (id & kWaylandWindowBit) != 0; }

// A stable number for one Wayland window: a Hyprland address or a per-connection counter, with the high bit set.
inline uintptr_t wayland_window_id(uint64_t token) {
  return (static_cast<uintptr_t>(token) & ~kWaylandWindowBit) | kWaylandWindowBit;
}

inline bool wayland_equal_ci(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char left = a[i], right = b[i];
    if (left >= 'A' && left <= 'Z') left = static_cast<char>(left - 'A' + 'a');
    if (right >= 'A' && right <= 'Z') right = static_cast<char>(right - 'A' + 'a');
    if (left != right) return false;
  }
  return true;
}

// The process behind an app id: exact program name first, then the last part of a reversed-domain id, both without case.
inline const AutoProcessNode* wayland_find_process(const std::string& app_id, const std::vector<AutoProcessNode>& processes) {
  if (app_id.empty()) return nullptr;
  for (const AutoProcessNode& node : processes) {
    if (wayland_equal_ci(node.exe, app_id)) return &node;
  }
  const size_t dot = app_id.find_last_of('.');
  if (dot == std::string::npos) return nullptr;
  const std::string leaf = app_id.substr(dot + 1);
  if (leaf.empty() || leaf.size() == app_id.size()) return nullptr;
  for (const AutoProcessNode& node : processes) {
    if (wayland_equal_ci(node.exe, leaf)) return &node;
  }
  return nullptr;
}

// 0 when none of the person's processes matches.
inline uint32_t wayland_app_pid(const std::string& app_id, const std::vector<AutoProcessNode>& processes) {
  const AutoProcessNode* found = wayland_find_process(app_id, processes);
  return found ? found->pid : 0;
}

// The program name to file under: the matched process's name, or the app id when none matched.
inline std::string wayland_app_program(const std::string& app_id, const std::vector<AutoProcessNode>& processes,
                                       uint32_t* pid = nullptr) {
  const AutoProcessNode* found = wayland_find_process(app_id, processes);
  if (pid) *pid = found ? found->pid : 0;
  return found ? found->exe : app_id;
}

inline uint64_t wayland_parse_address(const std::string& address) {
  size_t at = address.compare(0, 2, "0x") == 0 || address.compare(0, 2, "0X") == 0 ? 2 : 0;
  uint64_t value = 0;
  bool digit = false;
  for (; at < address.size(); ++at) {
    const char c = address[at];
    unsigned int part = 0;
    if (c >= '0' && c <= '9') part = static_cast<unsigned int>(c - '0');
    else if (c >= 'a' && c <= 'f') part = static_cast<unsigned int>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') part = static_cast<unsigned int>(c - 'A' + 10);
    else break;
    value = (value << 4) | part;
    digit = true;
  }
  return digit ? value : 0;
}

inline bool parse_hyprland_window(const Json& item, const std::vector<std::pair<int, std::string>>& monitors,
                                  WaylandWindow& out) {
  if (!item.is_object()) return false;
  const uint64_t token = wayland_parse_address(item["address"].as_string());
  if (token == 0) return false;
  out = WaylandWindow();
  out.id = wayland_window_id(token);
  out.title = item["title"].as_string();
  out.app_id = item["class"].as_string();
  if (out.app_id.empty()) out.app_id = item["initialClass"].as_string();
  const int64_t pid = item["pid"].as_int(0);
  out.pid = pid > 0 ? static_cast<uint32_t>(pid > 0xffffffffll ? 0xffffffffll : pid) : 0;
  const Json& at = item["at"];
  if (at.is_array() && at.items().size() >= 2) {
    out.x = static_cast<int>(at.items()[0].as_int(0));
    out.y = static_cast<int>(at.items()[1].as_int(0));
  }
  const Json& size = item["size"];
  if (size.is_array() && size.items().size() >= 2) {
    out.width = static_cast<int>(size.items()[0].as_int(0));
    out.height = static_cast<int>(size.items()[1].as_int(0));
  }
  const int monitor = static_cast<int>(item["monitor"].as_int(-1));
  for (const auto& entry : monitors) {
    if (entry.first == monitor) {
      out.monitor = entry.second;
      break;
    }
  }
  out.xwayland = item["xwayland"].as_bool(false);
  const bool hidden = item["hidden"].as_bool(false);
  const bool mapped = item["mapped"].as_bool(true);
  out.minimized = hidden || !mapped;
  // Hyprland's counter: 0 none, 1 maximized, 2 fullscreen, 3 both.
  const int64_t fullscreen = item["fullscreen"].as_int(0);
  out.maximized = (fullscreen & 1) != 0;
  out.fullscreen = (fullscreen & 2) != 0;
  return true;
}

inline std::vector<std::pair<int, std::string>> parse_hyprland_monitors(const std::string& json) {
  std::vector<std::pair<int, std::string>> out;
  Json root;
  std::string error;
  if (!Json::parse(json, root, error) || !root.is_array()) return out;
  for (const Json& item : root.items()) {
    if (!item.is_object()) continue;
    out.emplace_back(static_cast<int>(item["id"].as_int(-1)), item["name"].as_string());
  }
  return out;
}

inline std::vector<WaylandWindow> parse_hyprland_clients(const std::string& json,
                                                         const std::vector<std::pair<int, std::string>>& monitors = {}) {
  std::vector<WaylandWindow> out;
  Json root;
  std::string error;
  if (!Json::parse(json, root, error) || !root.is_array()) return out;
  for (const Json& item : root.items()) {
    WaylandWindow window;
    if (parse_hyprland_window(item, monitors, window)) out.push_back(std::move(window));
  }
  return out;
}

inline bool parse_hyprland_active(const std::string& json, const std::vector<std::pair<int, std::string>>& monitors,
                                  WaylandWindow& out) {
  Json root;
  std::string error;
  if (!Json::parse(json, root, error) || !root.is_object()) return false;
  return parse_hyprland_window(root, monitors, out);
}

// What BuffrX's script in KWin tells: every ordinary window, XWayland's too, which are left out here like everywhere.
inline WaylandSnapshot parse_kwin_windows(const std::string& json) {
  WaylandSnapshot snapshot;
  Json root;
  std::string error;
  if (!Json::parse(json, root, error) || !root.is_array()) return snapshot;
  for (const Json& item : root.items()) {
    if (!item.is_object() || item["x11"].as_bool(false)) continue;
    WaylandWindow window;
    window.title = item["title"].as_string();
    window.app_id = item["app"].as_string();
    if (window.title.empty() && window.app_id.empty()) continue;
    window.id = wayland_window_id(std::hash<std::string>{}(item["id"].as_string()));
    window.pid = static_cast<uint32_t>(std::clamp<int64_t>(item["pid"].as_int(0), 0, 0xffffffffll));
    window.x = static_cast<int>(item["x"].as_int(0));
    window.y = static_cast<int>(item["y"].as_int(0));
    window.width = static_cast<int>(item["width"].as_int(0));
    window.height = static_cast<int>(item["height"].as_int(0));
    window.monitor = item["output"].as_string();
    window.fullscreen = item["fullscreen"].as_bool(false);
    window.minimized = item["minimized"].as_bool(false);
    if (item["front"].as_bool(false)) {
      snapshot.has_front = true;
      snapshot.front = window;
    }
    snapshot.windows.push_back(std::move(window));
  }
  return snapshot;
}

// The native Wayland windows and the window in front right now, cached for a moment. Empty when this is not a Wayland session.
WaylandSnapshot wayland_snapshot();

// A desktop whose windows are told some other way (kwin_windows.cpp) answers in place of the protocol.
void set_desktop_windows(bool (*answer)(WaylandSnapshot& out));

}  // namespace bx
