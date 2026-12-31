// Pure Linux platform helpers, shared with unit tests so edge cases are verified on every build.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

#include "processes_math.h"

namespace bx {

// Whether the process behind the number a program claims is the one that plays `binary`. A sandboxed program claims the number
// it has inside, which here may be a kernel thread's or another user's: a process without a name never is. An empty name would
// otherwise be the start of every binary.
inline bool claimed_process_plays(const std::string& exe, const std::string& binary) {
  if (exe.empty()) return false;
  // Proton's programs are named after their Windows file, and the sound comes from the loader: any .exe is believed.
  return binary.empty() || exe == binary || ends_with_exe(exe) || exe.rfind(binary, 0) == 0 || binary.rfind(exe, 0) == 0;
}

// The same for the number the sound server saw itself: it counts unless it is the server's own relay.
inline bool seen_process_plays(const std::string& exe) {
  return !exe.empty() && exe.rfind("pipewire", 0) != 0 && exe.rfind("pulseaudio", 0) != 0;
}

// Whether BuffrX should make a systemd scope of its own, from /proc/self/cgroup. An older portal (before 1.20) names an app after
// its unit and remembers the shared screen under that name. A terminal's or an updater's scope would hide the answer from the next
// start. A service is left alone: systemd stops one whose program walks away.
inline bool needs_own_scope(std::string unit, const std::string& desktop_id) {
  while (!unit.empty() && unit.back() == '\n') unit.pop_back();
  unit.erase(0, unit.find_last_of('/') + 1);
  const std::string end = ".scope";
  return unit.size() > end.size() && unit.compare(unit.size() - end.size(), end.size(), end) == 0 &&
         unit.find(desktop_id) == std::string::npos;
}

// Lock screens that are a program of their own on Wayland and may tell logind nothing. `comm` as /proc has it.
inline bool is_screen_locker(const std::string& comm) {
  return comm == "swaylock" || comm == "gtklock" || comm == "waylock" || comm == "hyprlock";
}

// The session is locked while logind hints it or a watched lock screen says so. Often both do, one after the other.
struct SessionLock {
  bool hint = false, screen = false, locked = false;
  // True when what the two say together has changed: only that is news.
  bool changed() {
    if ((hint || screen) == locked) return false;
    locked = !locked;
    return true;
  }
};

// Mains and USB/USB-C PD chargers (Steam Deck, modern laptops) count as AC power; batteries and UPS do not.
inline bool is_ac_power_supply_type(const std::string& type) {
  return type == "Mains" || type == "USB" || type.rfind("USB_", 0) == 0;
}

// Extracts the trimmed, unquoted value from a line matching `key` (such as /etc/os-release or /proc/cpuinfo).
inline std::string parse_kv_line_value(const std::string& line, const std::string& key) {
  if (line.compare(0, key.size(), key) != 0) return std::string();
  const size_t from = line.find_first_not_of("\"\t :\r", key.size());
  if (from == std::string::npos) return std::string();
  const size_t to = line.find_last_not_of("\"\t \r");
  if (to == std::string::npos || to < from) return std::string();
  return line.substr(from, to - from + 1);
}

// Intel's i915 driver exposes HuC firmware status through I915_PARAM_HUC_STATUS (>= 1 means loaded); newer drivers
// (xe, amdgpu, etc.) do not use that ioctl and do not fail rate-control firmware checks for lacking i915.
inline bool vaapi_rate_firmware_ok(const char* drm_driver, int huc_status) {
  if (!drm_driver || !*drm_driver) return false;
  if (std::strcmp(drm_driver, "i915") == 0) return huc_status >= 1;
  return true;
}

// Progress fraction [0, 1] of an HTTP multipart upload; 0-byte files report 1.0 instead of dividing by zero.
inline double upload_progress_share(int64_t sent, int64_t head_size, int64_t file_size) {
  if (file_size <= 0) return 1.0;
  return static_cast<double>(std::clamp<int64_t>(sent - head_size, 0, file_size)) / static_cast<double>(file_size);
}

// Orders DRM names numerically: "card2" comes before "card10". Other names keep lexical order.
inline bool drm_card_name_less(const std::string& a, const std::string& b) {
  if (a.rfind("card", 0) == 0 && b.rfind("card", 0) == 0) {
    size_t ai = 4, bi = 4;
    uint64_t an = 0, bn = 0;
    bool ad = false, bd = false;
    while (ai < a.size() && a[ai] >= '0' && a[ai] <= '9') {
      an = an * 10 + static_cast<uint64_t>(a[ai] - '0');
      ad = true;
      ++ai;
    }
    while (bi < b.size() && b[bi] >= '0' && b[bi] <= '9') {
      bn = bn * 10 + static_cast<uint64_t>(b[bi] - '0');
      bd = true;
      ++bi;
    }
    if (ad && bd && an != bn) return an < bn;
  }
  return a < b;
}

}  // namespace bx
