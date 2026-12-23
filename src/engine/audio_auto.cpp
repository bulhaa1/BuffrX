// The automatic routing policy. See audio_auto.h for the rules; nothing here touches Windows audio.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "audio_auto.h"
#include "audio_router.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>

#include "audio_watch.h"

namespace bx {
namespace {

std::string lower_ascii(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

std::string file_name_of(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string narrow(const wchar_t* text) {
  if (!text) return std::string();
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
  if (size <= 1) return std::string();
  std::string out(static_cast<size_t>(size - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
  return out;
}

struct Group {
  std::string key;
  std::string exe;
  std::string name;
  std::vector<AutoAudioRoot> roots;  // every disjoint process tree of this executable
  bool active = false;
  uint64_t changed_ms = 0;
  bool device_recorded = false;
  AutoAudioPref pref;
};

std::string state_of(bool active) { return active ? "connected" : "waiting"; }

// A parent PID can be recycled while its original child is still alive. Such a process cannot be the
// child's parent if it was created later; when Windows denies either timestamp retain the existing rule.
bool valid_parent(const AutoProcessNode& child, const AutoProcessNode& parent) {
  return child.created_ms == 0 || parent.created_ms == 0 || parent.created_ms <= child.created_ms;
}

bool pid_in_tree(const std::map<uint32_t, AutoProcessNode>& nodes, uint32_t root, uint32_t pid) {
  for (int depth = 0; depth < 64 && pid != 0; ++depth) {
    if (pid == root) return true;
    const auto found = nodes.find(pid);
    if (found == nodes.end() || found->second.parent_pid == pid) break;
    const auto parent = nodes.find(found->second.parent_pid);
    if (parent == nodes.end() || !valid_parent(found->second, parent->second)) break;
    pid = found->second.parent_pid;
  }
  return false;
}

// The first process below `root` whose sound this capture must not carry: a blocked target (BuffrX's own
// playback, the Windows audio host or a known audio router), or an excluded program. A process-loopback
// source takes the whole tree below its root and Windows cannot subtract one descendant from it
// (audio_auto.h), so the root is refused rather than recording it.
struct BlockedDescendant {
  const AutoProcessNode* node = nullptr;
  AudioTargetKind kind = AudioTargetKind::allowed;
  std::string router;
};

BlockedDescendant forbidden_descendant(const std::map<uint32_t, AutoProcessNode>& nodes,
                                       const std::map<uint32_t, std::vector<uint32_t>>& children,
                                       const AutoAudioPrefs& prefs, uint32_t root) {
  std::vector<uint32_t> stack = children.count(root) != 0 ? children.at(root) : std::vector<uint32_t>();
  std::set<uint32_t> seen;
  while (!stack.empty()) {
    const uint32_t pid = stack.back();
    stack.pop_back();
    if (!seen.insert(pid).second) continue;
    const auto found = nodes.find(pid);
    if (found == nodes.end()) continue;
    const AudioTargetKind kind = audio_target_kind(found->second.exe);
    if (kind != AudioTargetKind::allowed) {
      BlockedDescendant out;
      out.node = &found->second;
      out.kind = kind;
      if (kind == AudioTargetKind::virtual_mixer) out.router = audio_router_name(found->second.exe);
      return out;
    }
    const auto pref = prefs.find(auto_pref_key(found->second.exe));
    if (pref != prefs.end() && pref->second.excluded) {
      BlockedDescendant out;
      out.node = &found->second;
      return out;
    }
    const auto below = children.find(pid);
    if (below != children.end()) stack.insert(stack.end(), below->second.begin(), below->second.end());
  }
  return {};
}

}  // namespace

bool auto_pid_in_tree(const std::map<uint32_t, AutoProcessNode>& nodes, uint32_t root, uint32_t pid) {
  return pid_in_tree(nodes, root, pid);
}

uint32_t auto_spare_leave_out(const std::vector<AutoProcessNode>& processes, const std::set<std::string>& excluded,
                              uint32_t self) {
  if (excluded.empty()) return 0;
  std::map<uint32_t, AutoProcessNode> nodes;
  for (const AutoProcessNode& node : processes) nodes[node.pid] = node;
  uint32_t found = 0;
  for (const AutoProcessNode& node : processes) {
    const std::string key = audio_exe_key(node.exe);
    if (!excluded.count(key)) continue;
    const auto parent = nodes.find(node.parent_pid);
    if (parent != nodes.end() && parent->first != node.pid && valid_parent(node, parent->second) &&
        audio_exe_key(parent->second.exe) == key)
      continue;  // not the top of its tree
    if (found) return 0;
    found = node.pid;
  }
  if (!found || pid_in_tree(nodes, found, self)) return 0;
  // Leaving a tree out leaves out everything under it: a launcher's games must not go with the launcher.
  const std::string key = audio_exe_key(nodes[found].exe);
  for (const AutoProcessNode& node : processes) {
    if (audio_exe_key(node.exe) != key && pid_in_tree(nodes, found, node.pid)) return 0;
  }
  return found;
}

std::string auto_pref_key(const std::string& exe) { return audio_exe_key(exe); }

double auto_volume(double value) {
  if (!std::isfinite(value)) return 1.0;
  return std::clamp(value, 0.0, 1.0);
}

std::string auto_display_name(const std::string& exe) {
  std::string name = file_name_of(exe);
  const std::string lower = lower_ascii(name);
  if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".exe") == 0) name.resize(name.size() - 4);
  if (name.empty()) name = "Application";
  return name;
}

bool auto_own_executable(const std::string& exe) { return audio_own_exe(exe); }

bool auto_own_process(const AutoProcessNode& node, const std::map<uint32_t, AutoProcessNode>& nodes) {
  uint32_t pid = node.pid;
  for (int depth = 0; depth < 64 && pid != 0; ++depth) {
    const auto found = nodes.find(pid);
    if (found == nodes.end()) break;
    if (audio_own_exe(found->second.exe)) return true;
    if (found->second.parent_pid == pid) break;
    const auto parent = nodes.find(found->second.parent_pid);
    if (parent == nodes.end() || !valid_parent(found->second, parent->second)) break;
    pid = found->second.parent_pid;
  }
  return audio_own_exe(node.exe);
}

bool auto_error_is_unsupported(const std::string& error) {
  const std::string lower = lower_ascii(error);
  return lower.find("not supported") != std::string::npos || lower.find("notimpl") != std::string::npos ||
         lower.find("0x8000000e") != std::string::npos || lower.find("0x80004002") != std::string::npos ||
         lower.find("unsupported") != std::string::npos;
}

std::string auto_bus_source(int track) { return "auto:bus:" + std::to_string(track); }

bool auto_bus_track(const std::string& source, int& track) {
  const std::string prefix = "auto:bus:";
  if (source.rfind(prefix, 0) != 0) return false;
  const std::string tail = source.substr(prefix.size());
  if (tail.empty() || tail.size() > 2) return false;
  for (char c : tail) {
    if (c < '0' || c > '9') return false;
  }
  const int value = std::stoi(tail);
  if (value < 3 || value > 6) return false;
  track = value;
  return true;
}

std::vector<AutoProcessNode> auto_process_snapshot() {
  std::vector<AutoProcessNode> out;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return out;
  PROCESSENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  if (Process32First(snapshot, &entry)) {
    do {
      AutoProcessNode node;
      node.pid = entry.th32ProcessID;
      node.parent_pid = entry.th32ParentProcessID;
      node.exe = narrow(entry.szExeFile);
      // Creation time is the identity a reused process id cannot fake. It is read only for the snapshot
      // the grouping already takes, never on a timer of its own.
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, node.pid);
      if (process) {
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (GetProcessTimes(process, &creation, &exit, &kernel, &user)) {
          ULARGE_INTEGER ticks{};
          ticks.LowPart = creation.dwLowDateTime;
          ticks.HighPart = creation.dwHighDateTime;
          node.created_ms = ticks.QuadPart / 10000ULL;
        }
        CloseHandle(process);
      }
      out.push_back(std::move(node));
    } while (Process32Next(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return out;
}

std::vector<std::string> auto_session_identities(const std::vector<AutoAudioSession>& sessions) {
  std::vector<std::string> out;
  out.reserve(sessions.size());
  for (const AutoAudioSession& session : sessions) {
    if (session.system_sounds) continue;
    out.push_back(session.key + "|" + std::to_string(session.pid) + "|" + auto_pref_key(session.exe));
  }
  std::sort(out.begin(), out.end());
  return out;
}

bool auto_snapshot_due(const std::vector<AutoAudioSession>& sessions,
                       const std::vector<std::string>& snapshot_for, bool have_snapshot,
                       const std::vector<AutoProcessNode>& processes) {
  if (!have_snapshot) return true;
  if (auto_session_identities(sessions) != snapshot_for) return true;
  // A program that has just started can have a session before it is in the table. Its process is the one
  // thing this pass needs and does not have, so one more walk is worth it - and only while it is active.
  for (const AutoAudioSession& session : sessions) {
    if (!session.active || session.system_sounds || session.pid == 0) continue;
    bool found = false;
    for (const AutoProcessNode& node : processes) {
      if (node.pid == session.pid) {
        found = true;
        break;
      }
    }
    if (!found) return true;
  }
  return false;
}

uint64_t auto_tick64(uint32_t low_ms, uint64_t now_ms) {
  if (now_ms < 0x100000000ull) return low_ms;  // the 32-bit clock has not wrapped yet
  uint64_t value = (now_ms & ~0xFFFFFFFFull) | low_ms;
  if (value > now_ms) value -= 0x100000000ull;  // a value ahead of now belongs to the previous wrap
  return value;
}

AutoAudioPlan plan_auto_audio(const AutoAudioInputs& inputs, AutoLaneMemory& memory) {
  AutoAudioPlan plan;
  plan.on = true;

  std::map<uint32_t, AutoProcessNode> nodes;
  for (const AutoProcessNode& node : inputs.processes) nodes[node.pid] = node;
  std::map<uint32_t, std::vector<uint32_t>> children;
  for (const AutoProcessNode& node : inputs.processes) {
    const auto parent = nodes.find(node.parent_pid);
    if (node.parent_pid != 0 && node.parent_pid != node.pid && parent != nodes.end() &&
        valid_parent(node, parent->second)) children[node.parent_pid].push_back(node.pid);
  }

  // One group per executable. Two sessions of one program are one row and one bus, because a second
  // capture of the same tree would record the same PCM twice. Two disjoint process trees of one program
  // (two browser profiles) are both kept, as two captures under that one row.
  std::map<std::string, Group> grouped;
  for (const AutoAudioSession& session : inputs.sessions) {
    if (session.system_sounds || session.pid == 0) continue;
    if (!watched_session_visible(session.active, session.changed_ms, inputs.now_ms, inputs.grace_ms)) continue;
    std::string exe = session.exe;
    const auto found_node = nodes.find(session.pid);
    // The session names the program at creation time. If the PID in the snapshot now runs another
    // executable, the id was reused: never attach the old session to the new process.
    if (!session.exe.empty() && found_node != nodes.end() && !found_node->second.exe.empty() &&
        auto_pref_key(session.exe) != auto_pref_key(found_node->second.exe)) {
      continue;
    }
    if (exe.empty() && found_node != nodes.end()) exe = found_node->second.exe;
    if (exe.empty()) continue;
    // A router's own exe is the replay source, not another app to capture. It gets no group, no lane and no
    // place in Other audio; the page names it so the doubled sound is explained (audio_router.h). The
    // Windows audio host and BuffrX's own players are skipped without a lane, warning or router report.
    const AudioTargetKind target = audio_target_kind(exe);
    if (target == AudioTargetKind::virtual_mixer) {
      const std::string name = audio_router_name(exe);
      if (std::find(plan.left_out_routers.begin(), plan.left_out_routers.end(), name) ==
          plan.left_out_routers.end()) {
        plan.left_out_routers.push_back(name);
      }
      continue;
    }
    if (target != AudioTargetKind::allowed) continue;
    const std::string key = auto_pref_key(exe);
    if (key.empty()) continue;
    AutoProcessNode node = found_node != nodes.end() ? found_node->second : AutoProcessNode{session.pid, 0, exe, 0};
    if (auto_own_process(node, nodes)) continue;

    // The root is the topmost ancestor with the same executable. Climbing into a different program is
    // what would combine a launcher, Explorer or another app's sound into one lane.
    uint32_t root = session.pid;
    for (int depth = 0; depth < 64; ++depth) {
      const auto current = nodes.find(root);
      if (current == nodes.end()) break;
      const auto parent = nodes.find(current->second.parent_pid);
      if (parent == nodes.end() || parent->second.pid == root) break;
      if (!valid_parent(current->second, parent->second)) break;
      if (auto_pref_key(parent->second.exe) != key) break;
      if (auto_own_process(parent->second, nodes)) break;
      root = parent->second.pid;
    }

    const auto pref_it = inputs.prefs.find(key);
    if (pref_it != inputs.prefs.end() && pref_it->second.excluded) continue;

    Group& group = grouped[key];
    if (group.key.empty()) {
      group.key = key;
      group.exe = exe;
      group.name = auto_display_name(exe);
      group.changed_ms = session.changed_ms;
    }
    if (inputs.group_layout && !session.endpoint_id.empty() &&
        std::find(inputs.device_endpoints.begin(), inputs.device_endpoints.end(), session.endpoint_id) !=
            inputs.device_endpoints.end()) {
      group.device_recorded = true;
    }
    group.active = group.active || session.active;
    group.changed_ms = std::min(group.changed_ms, session.changed_ms);
    AutoAudioRoot one;
    one.pid = root;
    const auto root_node = nodes.find(root);
    one.created_ms = root_node != nodes.end() ? root_node->second.created_ms : 0;
    if (std::find(group.roots.begin(), group.roots.end(), one) == group.roots.end()) group.roots.push_back(one);
    group.pref = pref_it != inputs.prefs.end() ? pref_it->second : AutoAudioPref{};
  }

  // One root per tree. A root already inside another root of the same program is the same PCM, and the
  // outer capture already takes it.
  for (auto& [key, group] : grouped) {
    (void)key;
    std::sort(group.roots.begin(), group.roots.end(),
              [](const AutoAudioRoot& left, const AutoAudioRoot& right) { return left.pid < right.pid; });
    std::vector<AutoAudioRoot> kept;
    for (size_t index = 0; index < group.roots.size(); ++index) {
      bool covered = false;
      for (size_t other = 0; other < group.roots.size() && !covered; ++other) {
        if (other != index) covered = pid_in_tree(nodes, group.roots[other].pid, group.roots[index].pid);
      }
      if (!covered) kept.push_back(group.roots[index]);
    }
    group.roots = std::move(kept);
  }

  if (inputs.group_layout) {
    for (auto& [key, group] : grouped) {
      (void)key;
      if (group.device_recorded) group.roots.clear();
    }
  }
  std::vector<Group> groups;
  groups.reserve(grouped.size());
  for (auto& [key, group] : grouped) {
    (void)key;
    if (!group.roots.empty() || (inputs.group_layout && group.device_recorded)) groups.push_back(std::move(group));
  }
  std::stable_sort(groups.begin(), groups.end(), [](const Group& left, const Group& right) {
    if (left.changed_ms != right.changed_ms) return left.changed_ms < right.changed_ms;
    return left.key < right.key;
  });

  // A tree known to hold a blocked target, an excluded program or one of BuffrX's own players is not
  // captured: Windows' process loopback cannot subtract one descendant. A newly spawned child can be
  // heard until the next snapshot discovers it; the API cannot enforce this decision atomically.
  std::set<std::string> blocked;
  for (Group& group : groups) {
    std::vector<AutoAudioRoot> kept;
    for (const AutoAudioRoot& root : group.roots) {
      const BlockedDescendant leak = forbidden_descendant(nodes, children, inputs.prefs, root.pid);
      if (!leak.node) {
        kept.push_back(root);
        continue;
      }
      if (blocked.insert(group.key).second) {
        AutoAudioUncaptured entry;
        entry.exe = group.exe;
        entry.name = group.name;
        entry.state = "blocked";
        switch (leak.kind) {
          case AudioTargetKind::own:
            entry.error = "Not captured: BuffrX's own playback runs inside its process tree";
            break;
          case AudioTargetKind::windows_audio_host:
            entry.error = "Not captured: Windows audio host (audiodg.exe) runs inside this process tree";
            break;
          case AudioTargetKind::virtual_mixer:
            entry.error = "Not captured: " + leak.router + " replays every app's sound inside this process tree";
            break;
          case AudioTargetKind::allowed:
            entry.error = "Not captured: " + auto_display_name(leak.node->exe) +
                          " is excluded and runs inside its process tree";
            break;
        }
        plan.uncaptured.push_back(std::move(entry));
      }
    }
    group.roots = std::move(kept);
  }
  groups.erase(std::remove_if(groups.begin(), groups.end(),
                              [&inputs](const Group& group) {
                                return group.roots.empty() && !(inputs.group_layout && group.device_recorded);
                              }),
               groups.end());

  // Two process captures must never carry the same PCM. A process-loopback source takes the whole tree
  // below its root, so a root inside another group's tree is already recorded by that group. Only the
  // covered root leaves; a program with another tree of its own keeps that tree and its sound.
  for (Group& group : groups) {
    std::vector<AutoAudioRoot> kept;
    for (const AutoAudioRoot& root : group.roots) {
      bool covered = false;
      for (const Group& other : groups) {
        if (&other == &group) continue;
        for (const AutoAudioRoot& outer : other.roots) {
          if (outer.pid != root.pid && pid_in_tree(nodes, outer.pid, root.pid)) {
            covered = true;
            break;
          }
        }
        if (covered) break;
      }
      if (!covered) kept.push_back(root);
    }
    group.roots = std::move(kept);
  }
  groups.erase(std::remove_if(groups.begin(), groups.end(),
                              [&inputs](const Group& group) {
                                return group.roots.empty() && !(inputs.group_layout && group.device_recorded);
                              }),
               groups.end());

  if (inputs.group_layout) {
    const auto visible_session = [&inputs](const AutoAudioSession& session) {
      return watched_session_visible(session.active, session.changed_ms, inputs.now_ms, inputs.grace_ms);
    };
    const auto state_for_key = [&inputs, &visible_session, &nodes](const std::string& key) -> std::string {
      bool visible = false;
      bool active = false;
      for (const AutoAudioSession& session : inputs.sessions) {
        if (!visible_session(session)) continue;
        std::string exe = session.exe;
        if (exe.empty()) {
          const auto found = nodes.find(session.pid);
          if (found != nodes.end()) exe = found->second.exe;
        }
        const bool matches = key == kWindowsSoundsKey
                                 ? session.system_sounds
                                 : (!session.system_sounds && session.pid != 0 && auto_pref_key(exe) == key);
        if (!matches) continue;
        visible = true;
        if (session.active) {
          active = true;
          break;
        }
      }
      if (active) return "connected";
      return visible ? "waiting" : "closed";
    };

    for (const auto& [key, pref] : inputs.prefs) {
      if (!pref.excluded) continue;
      AutoAudioApp entry;
      entry.key = key;
      entry.exe = key == kWindowsSoundsKey ? std::string() : key;
      entry.name = key == kWindowsSoundsKey ? std::string("Windows sounds") : auto_display_name(key);
      entry.state = state_for_key(key);
      plan.removed.push_back(std::move(entry));
    }
    std::sort(plan.removed.begin(), plan.removed.end(),
              [](const AutoAudioApp& left, const AutoAudioApp& right) { return left.key < right.key; });

    const auto make_lane_app = [&inputs](const Group& group, double volume, bool muted) {
      AutoAudioApp app;
      app.key = group.key;
      app.game = !inputs.game_exe.empty() && group.key == auto_pref_key(inputs.game_exe);
      app.exe = group.exe;
      app.name = group.name;
      app.state = state_of(group.active);
      app.pid = group.roots.empty() ? 0 : group.roots.front().pid;
      app.volume = volume;
      app.muted = muted;
      app.roots = group.roots;
      app.capturable = !group.device_recorded;
      if (group.device_recorded) app.note = "Recorded with its output device";
      return app;
    };

    const Group* game_lane = nullptr;
    const std::string game_key = inputs.game_exe.empty() ? std::string() : auto_pref_key(inputs.game_exe);
    if (inputs.group_game_track && !game_key.empty()) {
      for (const Group& group : groups) {
        if (group.device_recorded) continue;
        if (group.key == game_key && group.pref.place != "desktop") {
          game_lane = &group;
          break;
        }
      }
    }
    const Group* own_lane = nullptr;
    for (const Group& group : groups) {
      if (!inputs.group_app_track) break;
      if (group.device_recorded) continue;
      if (&group == game_lane || group.pref.place != "own") continue;
      if (own_lane == nullptr || group.key < own_lane->key) own_lane = &group;
    }
    const AutoAudioPref* closed_own = nullptr;
    std::string closed_own_key;
    if (inputs.group_app_track && own_lane == nullptr) {
      for (const auto& [key, pref] : inputs.prefs) {
        if (pref.excluded || pref.place != "own") continue;
        bool has_group = false;
        for (const Group& group : groups) {
          if (group.key == key) {
            has_group = true;
            break;
          }
        }
        if (!has_group) {
          closed_own = &pref;
          closed_own_key = key;
          break;
        }
      }
    }

    bool sounds_visible = false;
    bool sounds_active = false;
    for (const AutoAudioSession& session : inputs.sessions) {
      if (!session.system_sounds || !visible_session(session)) continue;
      sounds_visible = true;
      if (session.active) sounds_active = true;
    }
    const auto sounds_it = inputs.prefs.find(kWindowsSoundsKey);
    const bool sounds_excluded = sounds_it != inputs.prefs.end() && sounds_it->second.excluded;
    const auto make_sounds_app = [&inputs, &sounds_it]() {
      AutoAudioApp app;
      app.key = kWindowsSoundsKey;
      app.name = "Windows sounds";
      app.capturable = false;
      if (sounds_it != inputs.prefs.end()) {
        app.volume = auto_volume(sounds_it->second.volume);
        app.muted = sounds_it->second.muted;
      }
      return app;
    };

    AutoAudioLane desktop;
    desktop.track = 3;
    desktop.name = "Desktop";
    desktop.other = true;
    desktop.volume = auto_volume(inputs.other_volume);
    desktop.muted = inputs.other_muted;
    for (const Group& group : groups) {
      if (!group.device_recorded && (&group == game_lane || &group == own_lane)) continue;
      AutoAudioApp app = make_lane_app(group, auto_volume(group.pref.volume), group.pref.muted);
      if (!group.device_recorded && group.pref.place == "own" && inputs.group_app_track)
        app.note = "Only one app can have its own track";
      desktop.apps.push_back(std::move(app));
    }
    if (sounds_visible && !sounds_excluded) {
      AutoAudioApp app = make_sounds_app();
      app.state = sounds_active ? "connected" : "waiting";
      desktop.apps.push_back(std::move(app));
    }
    std::set<std::string> group_keys;
    for (const Group& group : groups) group_keys.insert(group.key);
    for (const auto& [key, pref] : inputs.prefs) {
      if (pref.excluded || (pref.place == "own" ? inputs.group_app_track : !pref.pinned)) continue;
      if (group_keys.count(key) != 0) continue;
      AutoAudioApp app;
      app.key = key;
      app.exe = key == kWindowsSoundsKey ? std::string() : key;
      app.name = key == kWindowsSoundsKey ? std::string("Windows sounds") : auto_display_name(key);
      app.state = "closed";
      app.volume = auto_volume(pref.volume);
      app.muted = pref.muted;
      desktop.apps.push_back(std::move(app));
    }
    if (!inputs.desktop_on) {
      for (AutoAudioApp& app : desktop.apps) {
        if (app.state == "closed") continue;
        if (app.key != kWindowsSoundsKey) {
          const auto pref = inputs.prefs.find(app.key);
          if (pref != inputs.prefs.end() && pref->second.place == "selected") continue;
        }
        app.roots.clear();
        app.pid = 0;
        app.capturable = false;
        app.state = "off";
        app.note = "Sound is off";
      }
    }
    bool any_connected = false;
    bool any_roots = false;
    for (const AutoAudioApp& app : desktop.apps) {
      any_connected = any_connected || app.state == "connected";
      any_roots = any_roots || !app.roots.empty();
    }
    desktop.state = any_connected ? "connected" : (any_roots ? "waiting" : "closed");
    plan.lanes.push_back(std::move(desktop));

    const auto add_group_lane = [&plan, &make_lane_app](const Group& group, int track) {
      AutoAudioLane lane;
      lane.track = track;
      lane.exe = group.exe;
      lane.name = group.name;
      lane.state = state_of(group.active);
      lane.pid = group.roots.front().pid;
      lane.roots = group.roots;
      lane.volume = auto_volume(group.pref.volume);
      lane.muted = group.pref.muted;
      lane.other = false;
      lane.apps.push_back(make_lane_app(group, lane.volume, lane.muted));
      plan.lanes.push_back(std::move(lane));
    };
    if (game_lane != nullptr) add_group_lane(*game_lane, 4);
    if (own_lane != nullptr) {
      add_group_lane(*own_lane, 5);
    } else if (closed_own != nullptr) {
      AutoAudioLane lane;
      lane.track = 5;
      lane.exe = closed_own_key == kWindowsSoundsKey ? std::string() : closed_own_key;
      lane.name = closed_own_key == kWindowsSoundsKey ? std::string("Windows sounds")
                                                       : auto_display_name(closed_own_key);
      lane.state = "closed";
      lane.volume = auto_volume(closed_own->volume);
      lane.muted = closed_own->muted;
      lane.other = false;
      AutoAudioApp app;
      app.key = closed_own_key;
      app.exe = lane.exe;
      app.name = lane.name;
      app.state = "closed";
      app.volume = lane.volume;
      app.muted = lane.muted;
      lane.apps.push_back(std::move(app));
      plan.lanes.push_back(std::move(lane));
    }
    return plan;
  }

  // Forgetting a program that is gone frees its lane for the next arrival. A program still present keeps
  // its lane; nothing already captured is moved because another program started.
  std::set<std::string> present;
  for (const Group& group : groups) present.insert(group.key);
  for (auto it = memory.lane_of.begin(); it != memory.lane_of.end();) {
    if (present.count(it->first) == 0) it = memory.lane_of.erase(it);
    else ++it;
  }

  std::vector<int> free_lanes{3, 4, 5};
  std::map<std::string, int> assigned;
  for (const Group& group : groups) {
    const auto kept = memory.lane_of.find(group.key);
    if (kept == memory.lane_of.end()) continue;
    const auto lane = std::find(free_lanes.begin(), free_lanes.end(), kept->second);
    if (lane == free_lanes.end()) continue;
    assigned[group.key] = *lane;
    free_lanes.erase(lane);
  }
  const auto take_lane = [&](const Group& group) {
    if (assigned.count(group.key) != 0 || free_lanes.empty()) return;
    assigned[group.key] = free_lanes.front();
    free_lanes.erase(free_lanes.begin());
  };
  if (!inputs.game_exe.empty()) {
    const std::string game = auto_pref_key(inputs.game_exe);
    for (const Group& group : groups) {
      if (group.key == game) {
        take_lane(group);
        break;
      }
    }
  }
  for (const Group& group : groups) take_lane(group);

  memory.lane_of.clear();
  std::map<int, const Group*> lanes;
  std::vector<const Group*> other;
  for (const Group& group : groups) {
    const auto lane = assigned.find(group.key);
    if (lane == assigned.end()) {
      other.push_back(&group);
      continue;
    }
    memory.lane_of[group.key] = lane->second;
    lanes[lane->second] = &group;
  }

  for (const auto& [track, group] : lanes) {
    AutoAudioLane lane;
    lane.track = track;
    lane.exe = group->exe;
    lane.name = group->name;
    lane.state = state_of(group->active);
    lane.pid = group->roots.front().pid;
    lane.roots = group->roots;
    lane.volume = auto_volume(group->pref.volume);
    lane.muted = group->pref.muted;
    lane.other = false;
    AutoAudioApp app;
    app.key = group->key;
    app.exe = group->exe;
    app.name = group->name;
    app.state = lane.state;
    app.pid = lane.pid;
    app.volume = lane.volume;
    app.muted = lane.muted;
    app.roots = group->roots;
    lane.apps.push_back(std::move(app));
    plan.lanes.push_back(std::move(lane));
  }

  if (!other.empty()) {
    AutoAudioLane lane;
    lane.track = 6;
    lane.name = "Other audio";
    lane.other = true;
    lane.volume = auto_volume(inputs.other_volume);
    lane.muted = inputs.other_muted;
    bool any_active = false;
    bool any_waiting = false;
    for (const Group* group : other) {
      AutoAudioApp app;
      app.key = group->key;
      app.exe = group->exe;
      app.name = group->name;
      app.state = state_of(group->active);
      app.pid = group->roots.front().pid;
      app.volume = auto_volume(group->pref.volume * auto_volume(inputs.other_volume));
      app.muted = group->pref.muted || inputs.other_muted;
      app.roots = group->roots;
      any_active = any_active || group->active;
      any_waiting = any_waiting || !group->active;
      lane.apps.push_back(std::move(app));
    }
    lane.state = any_active ? "connected" : "waiting";
    (void)any_waiting;
    plan.lanes.push_back(std::move(lane));
  }

  // An excluded program is deliberately absent, not uncaptured. Everything supported is on a bus: the
  // isolated lanes or Other audio, so the finite number of encoders never drops a program's sound.
  return plan;
}

void AutoJournal::observe(const AutoAudioPlan& plan, uint64_t now_ms) {
  std::map<int, std::string> next;
  for (const AutoAudioLane& lane : plan.lanes) {
    if (lane.track < 3 || lane.track > 6) continue;
    // A track kept for an app that is not running carries no sound: a clip must not name it.
    if (!lane.other && lane.state == "closed") continue;
    std::string name = lane.name;
    if (lane.other && !lane.apps.empty()) {
      // Other audio's title stays one name; its members are reported by the status, not the sidecar.
      name = "Other audio";
    }
    if (!name.empty()) next[lane.track] = name;
  }
  for (auto it = current_.begin(); it != current_.end();) {
    if (next.count(it->first) != 0) {
      ++it;
      continue;
    }
    for (Entry& entry : entries_) {
      if (entry.track == it->first && entry.end_ms == 0) entry.end_ms = now_ms;
    }
    it = current_.erase(it);
  }
  for (const auto& [track, name] : next) {
    const auto current = current_.find(track);
    if (current != current_.end() && current->second == name) continue;
    if (current != current_.end()) {
      for (Entry& entry : entries_) {
        if (entry.track == track && entry.end_ms == 0) entry.end_ms = now_ms;
      }
    }
    Entry entry;
    entry.track = track;
    entry.name = name;
    entry.start_ms = now_ms;
    entries_.push_back(std::move(entry));
    if (output_) {
      std::vector<std::string>& names = summary_[track];
      if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
    }
    current_[track] = name;
  }
}

void AutoJournal::start_output(uint64_t now_ms) {
  output_ = true;
  summary_.clear();
  for (Entry& entry : entries_) {
    if (entry.end_ms == 0) entry.end_ms = now_ms;
  }
  current_.clear();
}

void AutoJournal::end_output(uint64_t now_ms) {
  for (Entry& entry : entries_) {
    if (entry.end_ms == 0) entry.end_ms = now_ms;
  }
  current_.clear();
  output_ = false;
}

std::vector<std::string> AutoJournal::names_in_span(int track, uint64_t start_ms, uint64_t end_ms) const {
  if (end_ms < start_ms) std::swap(start_ms, end_ms);
  std::vector<std::string> names;
  for (const Entry& entry : entries_) {
    if (entry.track != track) continue;
    const uint64_t entry_end = entry.end_ms == 0 ? UINT64_MAX : entry.end_ms;
    if (entry.start_ms > end_ms || entry_end < start_ms) continue;
    if (std::find(names.begin(), names.end(), entry.name) == names.end()) names.push_back(entry.name);
  }
  return names;
}

std::vector<std::string> AutoJournal::output_names(int track) const {
  const auto found = summary_.find(track);
  return found == summary_.end() ? std::vector<std::string>() : found->second;
}

void AutoJournal::prune(uint64_t now_ms, uint64_t keep_ms) {
  const uint64_t floor = now_ms > keep_ms ? now_ms - keep_ms : 0;
  entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                [floor](const Entry& entry) {
                                  return entry.end_ms != 0 && entry.end_ms < floor;
                                }),
                 entries_.end());
}

void AutoJournal::clear() {
  entries_.clear();
  current_.clear();
  summary_.clear();
  output_ = false;
}

}  // namespace bx
