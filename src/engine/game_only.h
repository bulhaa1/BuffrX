// "Games only" (Settings > Source), decided without libobs so it can be tested.
//
// The buffer is wanted, but only while a game is on screen: nothing is captured of the desktop. The engine
// pauses the buffer a few seconds after the game is gone and starts it again when the next game fills the
// screen. A paused buffer is an idle engine (sources released, canvas to 5 fps), so waiting costs nothing.

#ifndef BUFFRX_GAME_ONLY_H
#define BUFFRX_GAME_ONLY_H

#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#include "game_hook.h"

namespace buffrx {

// How long no game has to be there before the buffer pauses. Long enough that a loading screen, a launcher
// or an alt-tab that briefly hides the game does not drop the footage; short enough that the desktop is barely
// in the ring when the game is closed.
constexpr uint32_t kGameOnlyPauseMs = 5000;

// A buffer started on a game that never draws (a window that exists but is hidden, a launcher with the game's
// executable name, a hook that misses) sits in "starting" for ever. After this long it goes back to waiting for a
// game, so the person is told "waiting" instead of being left with a spinner. Longer than a slow game load and the
// game hook fallback: after kHookFallbackMs the window needs time to deliver and the tick to observe it.
constexpr uint32_t kGameOnlyFrameWaitMs = kHookFallbackMs + 5000;
// A game that was given up on is not tried again at once: a window that exists and never draws would otherwise
// start, wait, give up and start again in a loop. The gap doubles with each give-up in a row (30 s, 1 min, 2 min, then
// 4 min), and a buffer that gets its first frame forgets the count.
constexpr uint32_t kGameOnlyRetryMs = 30000;
inline uint32_t game_only_retry_ms(int gave_up_in_a_row) {
  const int step = gave_up_in_a_row <= 1 ? 0 : gave_up_in_a_row > 4 ? 3 : gave_up_in_a_row - 1;
  return kGameOnlyRetryMs << step;
}

enum class GameOnlyAction { none, pause, resume };

struct GameOnlyView {
  bool enabled = false;         // the setting is on and game detection is on
  bool buffer_wanted = false;   // the ring is running or waiting for its first frame
  bool waiting = false;         // this policy paused the buffer and has not resumed it
  bool game_here = false;       // a game is being captured, or one fills the screen now
  bool recording_busy = false;  // a manual recording runs: nothing here ends it
  uint32_t no_game_ms = 0;      // how long game_here has been false (0 while it is true)
  uint32_t frame_wait_ms = 0;   // how long the buffer has been starting with no first frame (0 once it has one)
  uint32_t since_gave_up_ms = UINT32_MAX;  // how long ago the policy last gave up on a game that never drew or was refused
  int gave_up_in_a_row = 0;     // how many give-ups since the buffer last got a first frame
};

inline GameOnlyAction game_only_decide(const GameOnlyView& view) {
  // Turned off while waiting: the buffer the person asked for comes back at once.
  if (view.waiting && !view.enabled) return GameOnlyAction::resume;
  if (!view.enabled) return GameOnlyAction::none;
  if (view.waiting) return view.game_here && view.since_gave_up_ms >= game_only_retry_ms(view.gave_up_in_a_row) ? GameOnlyAction::resume : GameOnlyAction::none;
  // The buffer is off by the person's own hand: that is not this policy's to change.
  if (!view.buffer_wanted) return GameOnlyAction::none;
  // A "game" that has not drawn a frame for this long is not one worth waiting on, however alive its window looks.
  if (view.frame_wait_ms >= kGameOnlyFrameWaitMs && !view.recording_busy) return GameOnlyAction::pause;
  if (view.game_here || view.recording_busy) return GameOnlyAction::none;
  return view.no_game_ms >= kGameOnlyPauseMs ? GameOnlyAction::pause : GameOnlyAction::none;
}

// Whether a fresh start (startup, buffer.start, the tray toggle) may start now or waits for a game.
// `enabled`: games only is on with game detection. `game_found`: start_on_running_game chose a valid target.
enum class GameOnlyStart { start, wait };
inline GameOnlyStart game_only_start_decide(bool enabled, bool game_found) {
  return enabled && !game_found ? GameOnlyStart::wait : GameOnlyStart::start;
}

// What a waiting-buffer resume does, after asking start_on_running_game for a target.
// A false return (refusal, stale or disappearing target) stays waiting; it never falls back to the display.
// Turning the mode off releases the waiting buffer on the person's own target, and a manual stop cleared the wait.
enum class GameOnlyResume { none, start, wait };
inline GameOnlyResume game_only_resume_decide(bool waiting, bool enabled, bool game_found) {
  if (!waiting) return GameOnlyResume::none;
  if (!enabled) return GameOnlyResume::start;
  return game_found ? GameOnlyResume::start : GameOnlyResume::wait;
}

// Records a give-up so the next waiting retry uses the growing gap (game_only_retry_ms).
inline void game_only_note_give_up(uint32_t now_ms, uint32_t& gave_up_ms, int& gave_up_in_a_row) {
  gave_up_ms = now_ms == 0 ? 1 : now_ms;
  ++gave_up_in_a_row;
}

// Whether the config still points at the game that was captured, rather than a manual target change.
// The configured game id ends with the captured executable name ("title:class:exe").
inline bool game_only_config_points_to_captured_game(const std::string& capture_mode, const std::string& game_title,
                                                     const std::string& captured_exe) {
  if (capture_mode != "game" || captured_exe.empty()) return false;
  const size_t separator = game_title.find_last_of(':');
  if (separator == std::string::npos || separator + 1 >= game_title.size()) return false;
  const std::string configured_exe = game_title.substr(separator + 1);
  if (configured_exe.size() != captured_exe.size()) return false;
  for (size_t i = 0; i < configured_exe.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(configured_exe[i])) !=
        std::tolower(static_cast<unsigned char>(captured_exe[i]))) {
      return false;
    }
  }
  return true;
}

// The capture target to return to after the game leaves. A revalidation, a handover or replacing a dead
// captured game while config still points at it keeps the original target saved by the first entry; a failed
// start changes nothing; a pinned game already in config goes back to the display; a fresh game snapshots what
// was configured before the switch.
enum class GameOnlyReturnTarget { keep, display, current };
inline GameOnlyReturnTarget game_only_return_target(bool succeeded, bool revalidating_game, bool game_held,
                                                    bool replacing_dead_captured_game,
                                                    bool config_points_to_dead_game, bool same_configured_game) {
  if (!succeeded) return GameOnlyReturnTarget::keep;
  if (revalidating_game || game_held || (replacing_dead_captured_game && config_points_to_dead_game)) {
    return GameOnlyReturnTarget::keep;
  }
  return same_configured_game ? GameOnlyReturnTarget::display : GameOnlyReturnTarget::current;
}

// Whether an applied game start really selected this game target, rather than merely returning without an error.
inline bool game_only_target_applied(bool patch_ok, const std::string& mode, const std::string& title,
                                     const std::string& game_id) {
  return patch_ok && mode == "game" && title == game_id;
}

// A live window and process resolved for a Games only start. Enumerated windows must still have both when
// the process id is read, or a window that disappeared must not pass as a game with pid 0.
inline bool game_only_window_target_valid(bool hwnd_present, uint32_t pid) {
  return hwnd_present && pid != 0;
}

struct GameOnlyWindowRef {
  std::string id;
  bool hwnd_present = false;
  uint32_t pid = 0;
};

struct GameOnlyWindowPick {
  int index = -1;
  bool remembered = false;
};

// Picks from the eligible Games only windows in enumeration order: the remembered exact full window id if it
// still resolves to a live window and pid, otherwise the first fresh live eligible window. A different window
// of the same executable is not the remembered one.
inline GameOnlyWindowPick game_only_choose_window(const std::vector<GameOnlyWindowRef>& windows,
                                                  const std::string& remembered_id) {
  if (!remembered_id.empty()) {
    for (size_t i = 0; i < windows.size(); ++i) {
      if (windows[i].id != remembered_id) continue;
      if (!game_only_window_target_valid(windows[i].hwnd_present, windows[i].pid)) continue;
      return {static_cast<int>(i), true};
    }
  }
  for (size_t i = 0; i < windows.size(); ++i) {
    if (game_only_window_target_valid(windows[i].hwnd_present, windows[i].pid)) {
      return {static_cast<int>(i), false};
    }
  }
  return {};
}

// How the quick panel and the title bar describe a buffer under this policy, from facts the status and the config
// already carry. One place, so the two windows cannot say different things about the same state.
enum class GameOnlyShow { off, armed, waiting, on_game };

// `enabled`: games only is on with detection on. `buffer_on`: the ring runs. `starting`: it waits for a first frame.
// `waiting`: the policy (or a start with no game) holds the buffer for the next game.
inline GameOnlyShow game_only_show(bool enabled, bool buffer_on, bool starting, bool waiting) {
  if (!enabled) return GameOnlyShow::off;
  if (waiting) return GameOnlyShow::waiting;
  if (buffer_on || starting) return GameOnlyShow::on_game;
  return GameOnlyShow::armed;  // on, but no buffer wanted: pressing start arms it
}

}  // namespace buffrx

#endif
