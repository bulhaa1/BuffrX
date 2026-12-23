// Games whose capture hook delivered nothing, remembered so a later capture can start on the window for a while and
// then give the hook another try (hook_memory.json in the data root, entries expire after 7 days).
//
// One failure is a loading screen or a slow injection; the same executable failing in two separate captures is the
// game (anti-cheat, a renderer the hook does not know). A skip is never permanent: an entry remembers which build of
// the game missed (size:last-write FILETIME of the executable), a new build starts over, and after four skips the fifth
// capture goes to the hook again. An exclusive-fullscreen game is never skipped: nothing else can capture it.
// Decided without libobs.

#ifndef BUFFRX_HOOK_MEMORY_H
#define BUFFRX_HOOK_MEMORY_H

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#include "capacity_memory.h"

namespace buffrx {

constexpr int64_t kHookMemoryExpiryS = 7 * 24 * 3600;
constexpr int kHookMemoryFailures = 2;
constexpr int kHookMemoryRetryEvery = 5;
// A remembered game is skipped for four captures out of five, then retried on its hook. The stamp and the 7-day
// expiry clear stale entries (including misses from before the 2026-11-14 hook staging fix), and an unknown stamp
// never skips. Exclusive-fullscreen games are never skipped because no other capture can show them.
constexpr bool kHookMemorySkips = true;

struct HookEntry {
  std::string exe;    // lower case
  int failures = 0;
  int64_t last_s = 0;
  std::string stamp;  // "<size>:<last-write FILETIME>" of the game exe; empty when unknown
  int skipped = 0;    // captures skipped since the last hook retry
  bool crashed = false;  // R2: this game died under the hook; never expires, only the person's undo clears it
};

inline std::string hook_exe_of(const std::string& window_id) {
  // The id is "title:class:exe": the executable is after the last colon.
  const size_t colon = window_id.rfind(':');
  std::string exe = colon == std::string::npos ? window_id : window_id.substr(colon + 1);
  std::transform(exe.begin(), exe.end(), exe.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return exe;
}

// A crash block is permanent until undone; the seven-day expiry is only for missed hooks.
inline bool hook_entry_expired(const HookEntry& entry, int64_t now_s) {
  return !entry.crashed && now_s - entry.last_s >= kHookMemoryExpiryS;
}

// A hook that delivered nothing in one capture of `exe`. A stale entry starts over. An empty `stamp` keeps the entry's
// stamp; a stamp that changes means the game was updated, so its earlier misses belong to another build.
inline void hook_memory_record(std::vector<HookEntry>& memory, const std::string& exe, const std::string& stamp,
                               int64_t now_s) {
  if (exe.empty()) return;
  memory.erase(std::remove_if(memory.begin(), memory.end(), [&](const HookEntry& e) { return hook_entry_expired(e, now_s); }),
               memory.end());
  for (HookEntry& entry : memory) {
    if (entry.exe != exe) continue;
    if (!entry.stamp.empty() && !stamp.empty() && entry.stamp != stamp) {
      entry.failures = 1;  // new build: the misses that remembered it do not apply
      entry.skipped = 0;
      entry.stamp = stamp;
    } else {
      if (entry.stamp.empty() && !stamp.empty()) {
        // The old entry had no stamp: treat its misses as unknown too, so the game must fail twice again.
        entry.stamp = stamp;
        entry.failures = 1;
        entry.skipped = 0;
      } else {
        ++entry.failures;  // an empty stamp argument keeps the entry's stamp and still counts a miss
      }
    }
    entry.last_s = now_s;
    return;
  }
  memory.push_back({exe, 1, now_s, stamp, 0});
}

// The hook delivered a frame for `exe`: its earlier misses were a slow start, not a hook that cannot work. True when an
// entry went, so the caller writes the file only then. Without this, a game that loads slowly twice lost its hook for
// a week, and an exclusive-fullscreen game has nothing else that can capture it.
inline bool hook_memory_forget(std::vector<HookEntry>& memory, const std::string& exe) {
  const size_t before = memory.size();
  // A game that delivered a frame and then crashed is exactly the case a crash block is for: keep that entry.
  memory.erase(std::remove_if(memory.begin(), memory.end(), [&](const HookEntry& e) { return e.exe == exe && !e.crashed; }),
               memory.end());
  return memory.size() != before;
}

// The games the hook is being skipped for after misses (crash blocks have their own list): what "Try again" clears.
inline std::vector<std::string> hook_memory_skipped(const std::vector<HookEntry>& memory, int64_t now_s) {
  std::vector<std::string> names;
  for (const HookEntry& entry : memory) {
    if (!entry.crashed && entry.failures >= kHookMemoryFailures && !hook_entry_expired(entry, now_s)) names.push_back(entry.exe);
  }
  return names;
}

// R2: the game died under the hook. Create or upgrade the entry, keep its build stamp and make the block permanent.
// An empty stamp argument keeps the entry's stamp, the same as an ordinary miss.
// One spelling for a game in crash memory: lower case, no ".exe". The record comes from a window id ("game.exe"), the
// policy from a process name and the Undo from a Settings list, and they must all mean the same game.
inline std::string hook_crash_key(std::string exe) {
  std::transform(exe.begin(), exe.end(), exe.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  // A name can carry more than one ".exe" (a launcher's own spelling); strip them all so normalising twice is a no-op.
  while (exe.size() > 4 && exe.compare(exe.size() - 4, 4, ".exe") == 0) exe.erase(exe.size() - 4);
  return exe;
}

inline void hook_memory_record_crash(std::vector<HookEntry>& memory, const std::string& exe, const std::string& stamp,
                                     int64_t now_s) {
  if (exe.empty()) return;
  memory.erase(std::remove_if(memory.begin(), memory.end(), [&](const HookEntry& e) { return hook_entry_expired(e, now_s); }),
               memory.end());
  for (HookEntry& entry : memory) {
    if (hook_crash_key(entry.exe) != hook_crash_key(exe)) continue;
    entry.crashed = true;
    entry.failures = std::max(entry.failures, kHookMemoryFailures);
    if (!stamp.empty()) entry.stamp = stamp;
    entry.last_s = now_s;
    return;
  }
  HookEntry entry;
  entry.exe = exe;
  entry.failures = kHookMemoryFailures;
  entry.last_s = now_s;
  entry.stamp = stamp;
  entry.crashed = true;
  memory.push_back(entry);
}

inline bool hook_memory_crashed(const std::vector<HookEntry>& memory, const std::string& exe) {
  if (exe.empty()) return false;
  for (const HookEntry& entry : memory) {
    if (entry.crashed && hook_crash_key(entry.exe) == hook_crash_key(exe)) return true;
  }
  return false;
}

// The undo: remove the crashed entry entirely (including its misses). Plain misses are left for the R1 retry path.
inline bool hook_memory_clear_crash(std::vector<HookEntry>& memory, const std::string& exe) {
  if (exe.empty()) return false;
  const size_t before = memory.size();
  memory.erase(std::remove_if(memory.begin(), memory.end(), [&](const HookEntry& e) { return e.crashed && hook_crash_key(e.exe) == hook_crash_key(exe); }),
               memory.end());
  return memory.size() != before;
}

// Pure rule: should this capture of `exe` start straight on the window instead of trying the hook? Never for an
// exclusive-fullscreen game, a game without two recorded misses, an expired entry, or an unknown or changed stamp.
inline bool hook_memory_skips_hook(const std::vector<HookEntry>& memory, const std::string& exe, const std::string& stamp,
                                   int64_t now_s, bool exclusive) {
  if (exclusive || exe.empty() || stamp.empty()) return false;
  for (const HookEntry& entry : memory) {
    if (entry.exe != exe) continue;
    if (entry.failures < kHookMemoryFailures || hook_entry_expired(entry, now_s)) return false;
    return !entry.stamp.empty() && entry.stamp == stamp;
  }
  return false;
}

struct HookSkipResult {
  bool skip = false;     // skip the hook on this capture
  bool retried = false;  // a remembered game was given its hook back on this capture
  bool changed = false;  // the memory was mutated; the caller should save the file
};

// The mutating step. When the pure rule says skip, count the skip; on the fifth capture (four counted skips) return the
// hook and start the count over. `changed` lets the caller write the file only when something actually moved.
inline HookSkipResult hook_memory_note_capture(std::vector<HookEntry>& memory, const std::string& exe,
                                               const std::string& stamp, int64_t now_s, bool exclusive) {
  HookSkipResult result;
  if (!hook_memory_skips_hook(memory, exe, stamp, now_s, exclusive)) return result;
  for (HookEntry& entry : memory) {
    if (entry.exe != exe) continue;
    result.retried = entry.skipped >= kHookMemoryRetryEvery - 1;
    if (result.retried) {
      entry.skipped = 0;
    } else {
      ++entry.skipped;
      result.skip = true;
    }
    result.changed = true;
    return result;
  }
  return result;
}

inline std::vector<HookEntry> hook_memory_load(const std::string& path, int64_t now_s, const std::string& app = std::string()) {
  std::vector<HookEntry> memory;
  bx::Json json;
  if (!bx::capacity_parse_file(path, json) || !json["games"].is_array()) return memory;
  // Another BuffrX build hooks differently: the misses it recorded do not apply to this one. Crash blocks stay.
  const bool other_build = !app.empty() && json["app"].as_string() != app;
  for (const bx::Json& item : json["games"].items()) {
    HookEntry entry;
    entry.exe = item["exe"].as_string();
    entry.failures = static_cast<int>(item["failures"].as_int(0));
    entry.last_s = item["last"].as_int(0);
    entry.stamp = item["stamp"].as_string();  // missing in files written before this rule: stays empty
    entry.skipped = static_cast<int>(item["skipped"].as_int(0));
    entry.crashed = item["crashed"].as_bool(false);  // absent in files written before this rule
    if (!entry.exe.empty() && !hook_entry_expired(entry, now_s) && (entry.crashed || !other_build)) memory.push_back(entry);
  }
  return memory;
}

inline void hook_memory_save(const std::string& path, const std::vector<HookEntry>& memory, const std::string& app = std::string()) {
  if (path.empty()) return;
  bx::Json games = bx::Json::array();
  for (const HookEntry& entry : memory) {
    bx::Json item = bx::Json::object();
    item.set("exe", bx::Json(entry.exe));
    item.set("failures", bx::Json(entry.failures));
    item.set("last", bx::Json(entry.last_s));
    item.set("stamp", bx::Json(entry.stamp));
    item.set("skipped", bx::Json(entry.skipped));
    item.set("crashed", bx::Json(entry.crashed));
    games.push(item);
  }
  bx::Json json = bx::Json::object();
  json.set("games", games);
  if (!app.empty()) json.set("app", bx::Json(app));
  bx::write_file_atomic(path, json.dump(2));
}

}  // namespace buffrx

#endif  // BUFFRX_HOOK_MEMORY_H
