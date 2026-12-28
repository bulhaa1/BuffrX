// Automatic app-audio routing: which programs get the isolated lanes, what falls into Other audio, and
// what a recorded lane is called after the fact.
//
// Automatic mode is the normal mode. Windows' own audio-session events say which programs are playing
// sound (audio_watch.h); this file turns that list into a stable six-track plan: track 1 the mix, track 2
// the microphone, tracks 3..5 up to three individually captured programs, track 6 every remaining
// program together ("Other audio"). Nothing here samples a meter or enumerates a device: it is a policy
// over a snapshot and a small memory of where each program was last placed.
//
// The rules that make it safe:
//  - A program's sound is captured once. Sessions of one executable are one group, so two browser
//    profiles never record the same program twice.
//  - A group is rooted at the topmost ancestor with the same executable. It never climbs into Explorer,
//    Steam or another program, because ascending to a different executable is how unrelated apps would
//    be combined. A group can hold several disjoint roots (two browser profiles, one exe): each root is
//    its own process tree, the group stays one row, one preference and one bus, and a tree already
//    inside another root is not captured a second time.
//  - BuffrX's own players (the engine, the editor, the sharing helper, the muxer, and the WebView2
//    children below the editor) are never captured, so a clip never records BuffrX playing a clip.
//  - A process-loopback capture takes the whole tree below its root, and Windows cannot subtract one
//    descendant from it. A root known to hold an excluded program or BuffrX player is blocked. A new
//    descendant can be captured until the next session event or periodic process snapshot detects it;
//    Windows process loopback cannot enforce descendant exclusions atomically.
//  - A lane assignment is sticky. A program arriving never moves one that is already captured; a freed
//    lane may be taken by the captured game first.
//  - An excluded program stays excluded even when it has no session; there is no desktop-loopback
//    fallback. If process audio is unsupported, the isolation is off and the status says why.
//  - Group layout (AutoAudioInputs::group_layout): track 3 is always the Desktop bus (every remaining
//    program, system sounds and pinned preferences with no session), track 4 is the captured game, track 5
//    is at most one program moved to its own track, and track 6 is a hidden spare copy. Preferences add
//    `place` ("own", "desktop") and `pinned`; this layout never reads or writes the lane memory.
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../shared/system_words.h"

namespace bx {

// A program's saved controls, keyed by the lower-case executable name. Volume is 0..1; muted silences
// the capture; excluded keeps the program out of automatic capture entirely.
struct AutoAudioPref {
  double volume = 1.0;
  bool muted = false;
  bool excluded = false;
  std::string place;        // "" default | "own" | "desktop" | "selected" (record with Desktop off)
  bool pinned = false;
  bool operator==(const AutoAudioPref& other) const {
    return volume == other.volume && muted == other.muted && excluded == other.excluded &&
           place == other.place && pinned == other.pinned;
  }
  bool operator!=(const AutoAudioPref& other) const { return !(*this == other); }
};
using AutoAudioPrefs = std::map<std::string, AutoAudioPref>;
inline constexpr const char* kWindowsSoundsKey = "windows-sounds";
inline constexpr const char* kWindowsSoundsLabel = per_system("Windows sounds", "System sounds");

// The lower-case executable name a preference is keyed by ("Discord.exe" -> "discord.exe").
std::string auto_pref_key(const std::string& exe);
// A gain held finite and inside 0..1, so a hand-edited file cannot hand libobs a NaN.
double auto_volume(double value);
// "Discord.exe" -> "Discord": what a lane row is called.
std::string auto_display_name(const std::string& exe);

// One session as the watcher reports it (audio_watch.h WatchedSession, kept separate so this policy has
// no COM dependency).
struct AutoAudioSession {
  std::string key;
  uint32_t pid = 0;
  std::string exe;
  bool active = false;
  bool system_sounds = false;
  uint64_t changed_ms = 0;
  std::string endpoint_id;  // the render endpoint IMMDevice id the session was found on
};

// One process in the snapshot the grouping reads. `parent_pid` and `created_ms` identify the tree; a
// reused process id cannot pass itself off as an ancestor that was already gone.
struct AutoProcessNode {
  uint32_t pid = 0;
  uint32_t parent_pid = 0;
  std::string exe;
  uint64_t created_ms = 0;
};

// Whether `pid` is `root` or started under it.
bool auto_pid_in_tree(const std::map<uint32_t, AutoProcessNode>& nodes, uint32_t root, uint32_t pid);

// The one process tree the backup copy can leave out in place of BuffrX's: the only running tree of an excluded
// program, made of that program alone and not holding `self`. 0 when there is none or more than one.
uint32_t auto_spare_leave_out(const std::vector<AutoProcessNode>& processes, const std::set<std::string>& excluded,
                              uint32_t self);

// One process tree a group captures. `created_ms` is the identity of the process behind `pid`: a reused
// id with a new creation time is a different program, and the host replaces that capture rather than
// keeping a failed one.
struct AutoAudioRoot {
  uint32_t pid = 0;
  uint64_t created_ms = 0;
  bool operator==(const AutoAudioRoot& other) const {
    return pid == other.pid && created_ms == other.created_ms;
  }
  bool operator!=(const AutoAudioRoot& other) const { return !(*this == other); }
};

// Keep a live process capture if the identity still matches; an unavailable creation time is not evidence
// of PID reuse. Membership changes to other roots do not affect this decision.
inline bool auto_root_retain(const AutoAudioRoot& existing, const AutoAudioRoot& wanted) {
  return existing.pid == wanted.pid &&
         (existing.created_ms == 0 || wanted.created_ms == 0 || existing.created_ms == wanted.created_ms);
}

// A programme inside an Other audio lane, or an isolated lane's own app.
struct AutoAudioApp {
  std::string exe;
  std::string name;
  std::string state;  // connected | waiting | closed | failed
  uint32_t pid = 0;   // the first of the program's process trees, at this snapshot
  double volume = 1.0;
  bool muted = false;
  std::vector<AutoAudioRoot> roots;  // every disjoint process tree of this executable
  std::string key;                   // lower-case exe, or kWindowsSoundsKey
  bool capturable = true;
  std::string note;
  bool game = false;  // group layout: the captured game (track 4 unless placed in Desktop)
};

struct AutoAudioLane {
  int track = 0;          // 3..6; group layout on Linux also 7..16 (apps kept apart)
  std::string exe;        // the isolated program, empty for Other
  std::string name;       // "Discord", "Other audio"
  std::string state;      // connected | waiting | failed
  uint32_t pid = 0;
  double volume = 1.0;
  bool muted = false;
  bool other = false;     // track 6: every remaining program, mixed
  std::vector<AutoAudioRoot> roots;  // the process trees the lane's bus captures
  std::vector<AutoAudioApp> apps;
};

struct AutoAudioUncaptured {
  std::string exe;
  std::string name;
  std::string state;  // failed | unsupported | blocked
  std::string error;
};

struct AutoAudioPlan {
  bool on = false;       // automatic mode wants capture
  bool watching = false; // the session watcher is running (filled by the caller)
  bool unsupported = false;
  std::string error;
  std::vector<AutoAudioLane> lanes;            // only lanes that carry something now
  std::vector<AutoAudioApp> removed;           // group layout: excluded preference keys
  std::vector<AutoAudioUncaptured> uncaptured;
  // Known audio routers that had a session: their exe replays every other app, so they get no lane and
  // never join Other audio. Display names, in encounter order without duplicates.
  std::vector<std::string> left_out_routers;
};

// The lane each program was given, kept across snapshots so arrivals do not reshuffle the mixer.
struct AutoLaneMemory {
  std::map<std::string, int> lane_of;  // lower-case exe -> track 3..5
};

struct AutoAudioInputs {
  std::vector<AutoAudioSession> sessions;
  std::vector<AutoProcessNode> processes;
  AutoAudioPrefs prefs;
  uint64_t now_ms = 0;
  uint32_t grace_ms = 1500;      // an inactive session stays visible this long
  std::string game_exe;          // the captured game, preferred for a freed isolated lane
  // The group controls: applied to every Other audio member in addition to its own saved gain.
  double other_volume = 1.0;
  bool other_muted = false;
  bool group_layout = false;     // the redesigned Desktop/Game/own/spare layout
  bool desktop_on = true;        // group layout: the Desktop source is enabled
  std::vector<std::string> device_endpoints;  // render endpoint ids recorded by an extra output device
  bool group_game_track = true;
  bool group_app_track = true;
  std::vector<int> extra_own_tracks;  // group layout, Linux: tracks past 6 an app kept apart may take
};

// The plan a snapshot produces. Pure: no COM, no libobs, no device. `memory` is updated in place with
// the assignments this plan made.
AutoAudioPlan plan_auto_audio(const AutoAudioInputs& inputs, AutoLaneMemory& memory);

// The processes a grouping needs: every session's process plus its ancestors, from one Toolhelp
// snapshot. Only the executable name and parent are kept, which is all the policy reads.
std::vector<AutoProcessNode> auto_process_snapshot();
// The identity of the session set a process snapshot was taken for: one line per non-system session, with
// its key, pid and executable. A state change (playing / paused) does not change it; a program appearing,
// leaving or relaunching does. It is what decides whether another full process walk is worth its cost.
std::vector<std::string> auto_session_identities(const std::vector<AutoAudioSession>& sessions);
// Whether grouping needs a new process snapshot: the first time, when the session identities changed, or
// while an active session's process is not in the snapshot yet (a program that has just started). Grace
// expiry and state changes are answered from the snapshot already held.
bool auto_snapshot_due(const std::vector<AutoAudioSession>& sessions,
                       const std::vector<std::string>& snapshot_for, bool have_snapshot,
                       const std::vector<AutoProcessNode>& processes);
// Also refresh a stable tree periodically: a child can arrive without creating a new audio session.
inline bool auto_tree_refresh_due(uint64_t now_ms, uint64_t last_ms) {
  return now_ms < last_ms || now_ms - last_ms >= 5000;
}
// Places a Windows 32-bit tick (a session index's or a recording's own) on the 64-bit clock the journal
// uses. Every such span is minutes old at most, far inside one 32-bit wrap (49.7 days).
uint64_t auto_tick64(uint32_t low_ms, uint64_t now_ms);
// Whether an executable is one of BuffrX's own players and must never be captured.
bool auto_own_executable(const std::string& exe);
// Whether a process is below one of BuffrX's own players: the WebView2 children of the editor are the
// one case where the executable alone does not name the owner.
bool auto_own_process(const AutoProcessNode& node, const std::map<uint32_t, AutoProcessNode>& nodes);

// Whether a capture failure means "this Windows cannot do process audio" rather than "this program
// failed once": the status uses it to say unsupported instead of naming one app.
bool auto_error_is_unsupported(const std::string& error);

// A lane's process capture that failed (process_audio_source.cpp gives up after three quick tries) is made again when the
// failure can pass: a device switch, a wake from sleep, the audio service restarting. The delay grows to a cap and the
// retry never stops, so a lane that comes back late still comes back; each try costs one activation.
// Not retried: a failure the capture itself called permanent (an unsupported or refused activation, a process that cannot
// be opened, a program that exited - the plan drops its lane when its session goes). The capture decides, in one place
// (process_audio_source.cpp), so there is no second list of error texts to drift. `tries` is how many times this root was
// made again since it last worked; `last_try_ms` is when (0 for never).
inline uint64_t auto_capture_retry_delay_ms(int tries) {
  const int step = tries < 0 ? 0 : tries > 3 ? 3 : tries;
  return 3000ull << step;  // 3 s, 6 s, 12 s, then 24 s
}
inline bool auto_capture_retry_due(bool failed, bool permanent, int tries, uint64_t now_ms, uint64_t last_try_ms) {
  if (!failed || permanent) return false;
  return last_try_ms == 0 || now_ms < last_try_ms || now_ms - last_try_ms >= auto_capture_retry_delay_ms(tries);
}

// The stable source id of an automatic lane. A recorded file's sidecar names these, not a program that
// happened to be on the lane at one moment: the lane is what was recorded, and its title summarises who
// occupied it. `auto:bus:3` .. `auto:bus:6`.
std::string auto_bus_source(int track);
bool auto_bus_track(const std::string& source, int& track);

// The occupants of each lane over time. A lane can hold A, then B within one recording; the sidecar must
// name both ("A + B") and the mix must still decompose into the same bus ids, so the editor can level the
// lane without losing its honesty. The journal is bounded: ring saves read a window, a manual recording
// keeps its own complete summary until it stops, and old entries are pruned.
class AutoJournal {
 public:
  struct Entry {
    int track = 0;
    std::string name;
    uint64_t start_ms = 0;
    uint64_t end_ms = 0;  // 0 while the occupant is still there
  };

  // Applies one plan at `now_ms`: an occupant that left is closed, a new one starts.
  void observe(const AutoAudioPlan& plan, uint64_t now_ms);
  // A recording's own lifetime: the summary it keeps is reset and every current occupant starts now.
  void start_output(uint64_t now_ms);
  void end_output(uint64_t now_ms);
  // The names that were on `track` at any moment inside [start_ms, end_ms], oldest first and without
  // duplicates.
  std::vector<std::string> names_in_span(int track, uint64_t start_ms, uint64_t end_ms) const;
  // Every name this output has carried on `track` since start_output, even when the rolling journal has
  // already pruned it: a long manual recording keeps the names it actually recorded.
  std::vector<std::string> output_names(int track) const;
  // Forgets entries that ended before `now_ms - keep_ms`. An open occupant is never pruned.
  void prune(uint64_t now_ms, uint64_t keep_ms);
  void clear();

 private:
  std::vector<Entry> entries_;
  std::map<int, std::string> current_;                  // track -> current occupant name
  std::map<int, std::vector<std::string>> summary_;     // track -> names seen while an output runs
  bool output_ = false;
};

}  // namespace bx
