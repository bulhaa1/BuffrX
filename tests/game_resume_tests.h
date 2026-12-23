#pragma once

#include "../src/engine/game_only.h"
#include "../src/engine/game_watch.h"
#include "../src/engine/capture_follow.h"
#include "../src/engine/capture_enum.h"

void test_windowed_runescape_detection() {
  check(bx::game_windowed_eligible("RuneScape.exe", {}, {}) &&
            bx::game_windowed_eligible("RS2CLIENT.EXE", {}, {}) &&
            bx::game_windowed_eligible("osclient.exe", {}, {}),
        "Games only recognizes the official RuneScape and Old School clients in a fresh profile");
  check(!bx::game_windowed_eligible("JagexLauncher.exe", {}, {}) &&
            !bx::game_windowed_eligible("runescape-launcher.exe", {}, {}) &&
            !bx::game_windowed_eligible("javaw.exe", {}, {}),
        "windowed RuneScape detection does not admit launchers or shared Java processes");
  check(!bx::game_windowed_eligible("RuneScape.exe", {}, {"runescape"}),
        "a user exclusion overrides built-in windowed game detection");
  check(bx::game_windowed_eligible("CustomGame.exe", {"customgame"}, {}) &&
            !bx::game_windowed_eligible("CustomGame.exe", {}, {}),
        "other windowed games can still be admitted by an explicit inclusion");
}

// Games only start and waiting-resume safety: a refused, stale or disappearing target must not let a start
// fall through to the target already in config (the display). A manual stop, turning the mode off, a manual
// recording and the bounded retry gap stay in charge.
void test_game_only_resume() {
  using namespace buffrx;

  test_windowed_runescape_detection();
  const std::vector<std::string> included = {" WindowedGame.EXE ", "explorer.exe"};
  check(bx::game_process_included("windowedgame.exe", included, {}),
        "Games only can explicitly include a windowed game by executable name");
  check(!bx::game_process_included("windowedgame-launcher.exe", included, {}),
        "including a game does not include a similarly named launcher");
  check(!bx::game_process_included("windowedgame.exe", included, {"windowedgame"}) &&
            !bx::game_process_included("explorer.exe", included, {}),
        "user and built-in exclusions take precedence over a Games only inclusion");
  check(bx::game_can_auto_remember("NewGame.exe", included, {}, {}),
        "a newly captured game can be remembered by executable name");
  check(!bx::game_can_auto_remember("WINDOWEDGAME.exe", included, {}, {}) &&
            !bx::game_can_auto_remember("NewGame.exe", {}, {"newgame"}, {}) &&
            !bx::game_can_auto_remember("NewGame.exe", {}, {}, {"newgame.exe"}) &&
            !bx::game_can_auto_remember("explorer.exe", {}, {}, {}),
        "automatic remembering respects existing entries, exclusions and Forget");
  bx::Config config;
  check(config.game_inclusions.empty(), "older and new profiles have no Games only inclusions by default");
  config.game_inclusions = included;
  config.game_inclusion_labels.set("windowedgame", bx::Json("Windowed Game"));
  config.game_auto_remember_ignored = {"newgame"};
  bx::Config loaded;
  bx::config_from_json(bx::config_to_json(config), loaded);
  check(loaded.game_inclusions == included, "Games only inclusions survive a config round trip");
  check(loaded.game_inclusion_labels["windowedgame"].as_string() == "Windowed Game",
        "remembered game titles survive a config round trip");
  check(loaded.game_auto_remember_ignored == config.game_auto_remember_ignored,
        "forgetting a game prevents automatic re-adding after restart");
  const std::vector<std::string> after_remember =
      bx::game_auto_remember_cleared(loaded.game_auto_remember_ignored, "NewGame.EXE");
  check(after_remember.empty(), "explicitly remembering a forgotten game clears its suppression");
  check(bx::game_auto_remember_cleared({"other", "newgame", "third"}, "newgame") ==
            std::vector<std::string>{"other", "third"},
        "clearing one suppression leaves every other forgotten game suppressed");
  bx::GameCaptureState remember_watch;
  check(bx::game_capture_observe(remember_watch, 1000, "NewGame.exe", "New Game", true, false, true) ==
            bx::GameCaptureDecision::none,
        "a newly opened game starts its remember settle clock");
  check(bx::game_capture_observe(remember_watch, 1499, "NewGame.exe", "New Game", true, false, true) ==
            bx::GameCaptureDecision::none,
        "a new game is not remembered before the settle time");
  check(bx::game_capture_observe(remember_watch, 1500, "NewGame.exe", "New Game", true, false, true) ==
            bx::GameCaptureDecision::enter,
        "a detected game is remembered once it holds the foreground through the settle time");
  check(bx::game_capture_observe(remember_watch, 1750, "NewGame.exe", "New Game", true, false, true) ==
            bx::GameCaptureDecision::none,
        "the same running game is not announced again for remembering");
  check(bx::capture_follow_target(true, true, true, false, true) == bx::CaptureTarget::leave,
        "Games only keeps its game source when Timeline is on and the game loses focus");
  bx::WindowInfo choice;
  choice.title = "Fixture:Game:windowedgame.exe";
  choice.label = "Fixture";
  choice.exe = "windowedgame.exe";
  choice.hwnd = 1;
  check(bx::game_picker_window_allowed(choice, {}), "the game chooser accepts an ordinary visible game window");
  check(!bx::game_picker_window_allowed(choice, {"windowedgame"}), "the game chooser respects user exclusions");
  choice.minimized = true;
  check(!bx::game_picker_window_allowed(choice, {}), "the game chooser omits minimized windows until they are restored");
  choice.minimized = false;
  choice.exe = "unknown";
  check(!bx::game_picker_window_allowed(choice, {}), "the game chooser requires a known executable to remember");

  // Fresh starts (startup, buffer.start, the tray toggle) ask start_on_running_game first.
  check(game_only_start_decide(true, false) == GameOnlyStart::wait,
        "games only holds a fresh start when no valid game target was found");
  check(game_only_start_decide(true, true) == GameOnlyStart::start,
        "games only starts a fresh buffer once a valid game target was found");
  check(game_only_start_decide(false, false) == GameOnlyStart::start,
        "with games only off a fresh start is not held for a game");
  check(game_only_start_decide(false, true) == GameOnlyStart::start,
        "with games only off a fresh start works with or without a game");

  // A waiting-buffer resume: start_on_running_game is asked again and its false return is respected.
  check(game_only_resume_decide(false, true, true) == GameOnlyResume::none,
        "a manual stop cancels a queued resume even when a game target exists");
  check(game_only_resume_decide(false, false, false) == GameOnlyResume::none,
        "a manual stop does not restart the buffer when the mode is turned off");
  check(game_only_resume_decide(true, false, false) == GameOnlyResume::start,
        "turning games only off releases a waiting buffer on its own target without a game");
  check(game_only_resume_decide(true, false, true) == GameOnlyResume::start,
        "turning games only off releases a waiting buffer even when a game was found");
  check(game_only_resume_decide(true, true, true) == GameOnlyResume::start,
        "a valid live game target starts the waiting buffer");
  check(game_only_resume_decide(true, true, false) == GameOnlyResume::wait,
        "a refused, stale, disappearing or hook-denied target keeps the buffer waiting instead of starting on the display");

  // The return target saved for leaving the game survives revalidation, handover and a refused retry.
  check(game_only_return_target(false, false, false, false, false, false) == GameOnlyReturnTarget::keep,
        "a refused first start changes no saved return target");
  check(game_only_return_target(false, false, false, false, false, true) == GameOnlyReturnTarget::keep,
        "a refused retry of an already pinned game keeps the saved return target");
  check(game_only_return_target(false, true, false, false, false, true) == GameOnlyReturnTarget::keep,
        "a refused revalidation of a live game keeps the original return target");
  check(game_only_return_target(true, true, false, false, false, true) == GameOnlyReturnTarget::keep,
        "revalidating the same live game keeps the original return target");
  check(game_only_return_target(true, true, false, false, false, false) == GameOnlyReturnTarget::keep,
        "a handover between captured games keeps the original return target");
  check(game_only_return_target(true, false, true, false, false, false) == GameOnlyReturnTarget::keep,
        "a game held by Games only keeps the original return target on the next start");
  check(game_only_return_target(true, false, false, true, true, false) == GameOnlyReturnTarget::keep,
        "replacing a dead captured game while config still points to it keeps the original return target");
  check(game_only_return_target(false, false, false, true, true, false) == GameOnlyReturnTarget::keep,
        "a refused replacement of a dead captured game keeps the original return target");
  check(game_only_return_target(true, false, false, true, false, false) == GameOnlyReturnTarget::current,
        "a manual target change after the captured game died snapshots the configured target");
  check(game_only_return_target(true, false, false, true, false, true) == GameOnlyReturnTarget::display,
        "a manual move to a pinned game after the captured game died returns to the display");
  check(game_only_return_target(true, false, false, false, false, true) == GameOnlyReturnTarget::display,
        "starting on a pinned game already in config returns to the display");
  check(game_only_return_target(true, false, false, false, false, false) == GameOnlyReturnTarget::current,
        "starting on a fresh game snapshots the configured target");

  // Whether config still points at the game that was auto-captured: mode and executable match, not a manual change.
  check(game_only_config_points_to_captured_game("game", "Title:Class:Game.exe", "game.exe"),
        "config still points at the captured game when its executable matches");
  check(!game_only_config_points_to_captured_game("display", "Title:Class:Game.exe", "game.exe"),
        "a manual move to the display is not still pointing at the captured game");
  check(!game_only_config_points_to_captured_game("game", "Title:Class:Other.exe", "game.exe"),
        "a manual move to another game is not still pointing at the captured game");
  check(!game_only_config_points_to_captured_game("game", "bare-title", "game.exe"),
        "a configured target without an executable does not match the captured game");

  // A start succeeds only after the patch returns this game and the actual config selected it.
  check(game_only_target_applied(true, "game", "title:class:game.exe", "title:class:game.exe"),
        "the applied result matches the chosen game target");
  check(!game_only_target_applied(false, "game", "title:class:game.exe", "title:class:game.exe"),
        "a refused patch is not success even when the fields read as the game");
  check(!game_only_target_applied(true, "display", "title:class:game.exe", "title:class:game.exe"),
        "a result still on the display is not starting on the game");
  check(!game_only_target_applied(true, "game", "other:class:other.exe", "title:class:game.exe"),
        "a result on another game title is not starting on the chosen game");

  // Remembered exact window id and pid resolution: a stale same-exe window is not remembered, and a window
  // that disappears while its pid is read cannot pass with pid 0.
  std::vector<GameOnlyWindowRef> stale_same_exe = {{"New:Class:game.exe", true, 222}};
  GameOnlyWindowPick pick = game_only_choose_window(stale_same_exe, "Old:Class:game.exe");
  check(pick.index == 0 && !pick.remembered,
        "a different window of the same program is not the remembered game; the fresh eligible window is chosen");
  std::vector<GameOnlyWindowRef> exact = {{"Other:Class:game.exe", true, 111},
                                         {"Old:Class:game.exe", true, 222}};
  pick = game_only_choose_window(exact, "Old:Class:game.exe");
  check(pick.index == 1 && pick.remembered,
        "the remembered game is chosen only when its exact window id still resolves to a live pid");
  std::vector<GameOnlyWindowRef> vanished = {{"Old:Class:game.exe", true, 0},
                                             {"Fresh:Class:game.exe", true, 333}};
  pick = game_only_choose_window(vanished, "Old:Class:game.exe");
  check(pick.index == 1 && !pick.remembered,
        "a remembered window that disappears when its pid is read falls through to a fresh eligible window");
  std::vector<GameOnlyWindowRef> all_gone = {{"Old:Class:game.exe", true, 0},
                                             {"NoHwnd:Class:game.exe", false, 444}};
  pick = game_only_choose_window(all_gone, "Old:Class:game.exe");
  check(pick.index == -1 && !game_only_window_target_valid(true, 0) &&
            !game_only_window_target_valid(false, 444),
        "a disappearing window with pid 0 or no HWND cannot start the buffer");

  // A refused resume records a give-up, so the waiting retry gap grows from 30 s to its 4 min ceiling.
  uint32_t gave_up_ms = 0;
  int gave_up_in_a_row = 0;
  game_only_note_give_up(0, gave_up_ms, gave_up_in_a_row);
  check(gave_up_ms == 1 && gave_up_in_a_row == 1, "a refused resume records its give-up even at clock zero");
  GameOnlyView retry;
  retry.enabled = true;
  retry.waiting = true;
  retry.game_here = true;
  retry.gave_up_in_a_row = gave_up_in_a_row;
  retry.since_gave_up_ms = 1000 - gave_up_ms;
  check(game_only_decide(retry) == GameOnlyAction::none,
        "a refused target is not retried before the first retry gap");
  retry.since_gave_up_ms = kGameOnlyRetryMs;
  check(game_only_decide(retry) == GameOnlyAction::resume,
        "the refused target is tried again after the first retry gap");
  game_only_note_give_up(2000, gave_up_ms, gave_up_in_a_row);
  check(gave_up_ms == 2000 && gave_up_in_a_row == 2, "a second refusal records another give-up");
  retry.gave_up_in_a_row = 2;
  retry.since_gave_up_ms = game_only_retry_ms(2) - 1;
  check(game_only_decide(retry) == GameOnlyAction::none, "the second refusal waits its longer gap");
  retry.since_gave_up_ms = game_only_retry_ms(2);
  check(game_only_decide(retry) == GameOnlyAction::resume, "the refused target retries after the longer gap");
  retry.gave_up_in_a_row = 99;
  retry.since_gave_up_ms = kGameOnlyRetryMs * 8 - 1;
  check(game_only_decide(retry) == GameOnlyAction::none, "the retry gap does not grow past four minutes");
  retry.since_gave_up_ms = kGameOnlyRetryMs * 8;
  check(game_only_decide(retry) == GameOnlyAction::resume, "the bounded retry gap is capped at four minutes");

  // Turning the mode off while waiting still asks for the resume at once.
  GameOnlyView off_waiting;
  off_waiting.waiting = true;
  check(game_only_decide(off_waiting) == GameOnlyAction::resume,
        "turning the mode off while waiting requests the resume without a game");

  // A manual recording is never paused or ended, including during the first-frame timeout.
  GameOnlyView recording;
  recording.enabled = true;
  recording.buffer_wanted = true;
  recording.game_here = true;
  recording.frame_wait_ms = kGameOnlyFrameWaitMs;
  recording.recording_busy = true;
  check(game_only_decide(recording) == GameOnlyAction::none,
        "a manual recording keeps the first-frame timeout from pausing the buffer");
  recording.game_here = false;
  recording.frame_wait_ms = 0;
  recording.no_game_ms = kGameOnlyPauseMs;
  check(game_only_decide(recording) == GameOnlyAction::none,
        "a manual recording is never ended when the game leaves");
}
