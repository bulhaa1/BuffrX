// The excluded-process denylist and the focus-based capture policy. Pure policy: no Win32 and no libobs
// in here, so every decision is unit-tested; the tick feeds the foreground window in.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace bx {

// A process name as the lists hold it: trimmed, lowercase, without a trailing ".exe". "" for a blank.
std::string normalized_exe_name(const std::string& value);

// True when `path` (a process image path, either slash, or a bare name) names the executable `exe`: the file
// name alone, compared without case. "" names nothing.
bool process_path_is(const std::string& path, const std::string& exe);


// Processes that are never games even when fullscreen: a browser, editor, terminal, chat client,
// media player, overlay, launcher or shell process sitting fullscreen must not switch capture. Names
// are the process image name lowercased with ".exe" removed, which is how the check compares them.
bool game_process_excluded(const std::string& exe);
// The same check plus the user's own exclusion list (from config.game_exclusions).
bool game_process_excluded(const std::string& exe, const std::vector<std::string>& extra);
// Exact executable names can opt into Games only. Built-in and user exclusions still apply.
bool game_process_included(const std::string& exe, const std::vector<std::string>& included,
                           const std::vector<std::string>& excluded);
bool game_windowed_eligible(const std::string& exe, const std::vector<std::string>& included,
                            const std::vector<std::string>& excluded);
bool game_can_auto_remember(const std::string& exe, const std::vector<std::string>& included,
                           const std::vector<std::string>& excluded, const std::vector<std::string>& ignored);
// The suppression list after an explicit Remember/re-add of `exe`: Forget's entry is dropped, others stay.
std::vector<std::string> game_auto_remember_cleared(const std::vector<std::string>& ignored,
                                                    const std::string& exe);
// The per-game "never inject" list: same names and same normalisation as the game exclusions, but the game is still a
// game — it is captured through its window and the `game_capture` source is never created for it.
// `builtin_hook_off` are the preselected anti-cheat games. One marked `blocked` is off until the person allows it
// (`allowed`); every other one is hooked until the person blocks it (`names`).
struct HookOffGame {
  const char* title;
  std::vector<const char*> exes;  // normalised names, every variant the game ships
  bool blocked = false;
};
const std::vector<HookOffGame>& builtin_hook_off();
bool game_hook_off(const std::string& exe, const std::vector<std::string>& names,
                   const std::vector<std::string>& allowed = {});
// The preselected game an executable belongs to, or null.
const HookOffGame* hook_builtin_game(const std::string& exe);
// Whether a preselected game is without the hook right now, and the two lists after the person blocks or allows it.
bool hook_game_blocked(const HookOffGame& game, const std::vector<std::string>& names,
                       const std::vector<std::string>& allowed);
void hook_game_set(const HookOffGame& game, bool block, std::vector<std::string>& names, std::vector<std::string>& allowed);

// Name a fullscreen foreground game for a screenshot, independently of the selected capture source.
std::string screenshot_game_title(const std::string& exe, const std::string& title, bool fullscreen,
                                  const std::vector<std::string>& extra);
//
// Whether a name is one of the product's own entries rather than the user's. The panel shows both
// lists and must not offer to delete one of ours: it would come back at the next launch, because the
// denylist in game_watch.cpp is what decides.
bool exclusion_is_builtin(const std::string& name);

// The two lists as the panel renders them: the user's own first (the entries they just added), then
// the product's own in the order they are declared, with anything in both appearing once. Pure, so the
// page's ordering and its duplicate handling are testable without an interface.
std::vector<std::string> exclusion_entries(const std::vector<std::string>& user_names,
                                          const std::vector<std::string>& builtin_names);

// Rewind's denylist as it stands, in the order it is declared: the panel shows it so a person can see
// what the product already treats as "not a game" without opening a source file.
const std::vector<std::string>& builtin_exclusions();

// Focus-based game capture, decided on time rather than on poll counts. The caller samples the foreground
// every tick (250 ms) and hands it in with the tick clock: `exe`/`title` are the foreground window's process
// and title, `eligible_window` the caller's game-window verdict, `excluded` the user's own extra exclusions, `active_alive`
// whether the game being captured still has a window.
//   - An eligible game that has held the foreground for kGameEnterSettleMs enters. It used to take two polls
//     five seconds apart - five to ten seconds before the buffer was on the game - and a splash screen or a
//     launcher that flickers fullscreen still does not count: any sample that is not that game resets the clock.
//   - Once capturing, an alt-tab to something that is not a game keeps the game (Rewind's rule: the hook keeps
//     delivering it, and a clip of the moment before the alt-tab should still be the game).
//   - A different eligible game takes over directly - one `enter`, no trip back to the display - after the
//     longer kGameHandoverSettleMs, because leaving a live game for another window is not done on a glance.
//   - The game exiting leaves on the very next sample.
constexpr uint32_t kGameEnterSettleMs = 500;
constexpr uint32_t kGameHandoverSettleMs = 1500;

struct GameCaptureState {
  std::string candidate_exe;
  std::string candidate_title;
  uint32_t candidate_since_ms = 0;  // when the candidate first held the foreground; meaningful while candidate_exe is set
  bool capturing = false;
  std::string active_exe;
  std::string active_title;
};

enum class GameCaptureDecision { none, enter, leave };

// An automatic game that sends no picture and is not in front is as good as gone: minimised, closed to the tray, or
// left on another desktop. The capture goes back to what the person chose; the game is taken again when it is in front.
constexpr uint32_t kGamePictureLostMs = 5000;
inline bool game_capture_lost(bool alive, bool in_front, uint32_t without_picture_ms) {
  return !alive || (!in_front && without_picture_ms >= kGamePictureLostMs);
}

GameCaptureDecision game_capture_observe(GameCaptureState& state, uint32_t now_ms, const std::string& exe,
                                         const std::string& title, bool eligible_window, bool excluded, bool active_alive);

}  // namespace bx
