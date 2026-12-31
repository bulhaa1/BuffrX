// What BuffrX asks of OBS's game capture, stated once and in full.
//
// The injection itself is libobs's own win-capture module (the same code, the same signed graphics-hook, the same
// inject-helper that OBS Studio runs), so the way to behave like OBS is to ask it for what OBS asks it for. Until now only four
// of its settings were given and the rest came from the module's defaults; a default that changed in a later OBS would have
// changed what is loaded into a person's game without anyone choosing it. Every setting is named here with OBS's own default,
// and a test holds each one. The one that matters most to an anti-cheat is `anti_cheat_hook`: on, the hook is loaded into the game
// by Windows' hook mechanism (SetWindowsHookEx on a game thread), with no process handle, no remote thread and no write into the
// game's memory. Off, OBS opens the game with full access and injects with a remote thread.
//
// Pure, so it is tested without libobs.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "hook_files.h"
#include "hdr_policy.h"

namespace buffrx {

struct CaptureSetting {
  enum class Kind { text, number, flag };
  const char* key = "";
  Kind kind = Kind::text;
  std::string text;
  int64_t number = 0;
  bool flag = false;
};

inline CaptureSetting setting_text(const char* key, std::string value) {
  CaptureSetting item;
  item.key = key;
  item.kind = CaptureSetting::Kind::text;
  item.text = std::move(value);
  return item;
}
inline CaptureSetting setting_number(const char* key, int64_t value) {
  CaptureSetting item;
  item.key = key;
  item.kind = CaptureSetting::Kind::number;
  item.number = value;
  return item;
}
inline CaptureSetting setting_flag(const char* key, bool value) {
  CaptureSetting item;
  item.key = key;
  item.kind = CaptureSetting::Kind::flag;
  item.flag = value;
  return item;
}

// win-capture's window priority: 0 class, 1 title, 2 executable. The executable survives a game that changes its title.
inline constexpr int64_t kHookPriorityExe = 2;
// win-capture's hook rate: 0 slow, 1 normal, 2 fast, 3 fastest. Normal is OBS's default and what it ships.
inline constexpr int64_t kHookRateNormal = 1;

// The settings for OBS's `game_capture` source. `window` is the game's "title:class:exe" id, empty for "any fullscreen game".
// Which libobs lines about game capture reach engine.log at note level. INFO and DEBUG are normally stderr only, but
// the three facts a hook diagnosis needs — attach, the graphics API and the inject-helper's exit code — come out as
// INFO. The caller rate-limits them with the same limiter as warnings.
inline bool hook_log_is_noteworthy(const std::string& line) {
  std::string lower;
  lower.reserve(line.size());
  for (const char c : line) lower.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
  static const char* const marks[] = {"game_capture:", "inject-helper", "graphics-hook", "hook attach", "hook success",
                                      "hook failed", "failed to inject", "hook: "};
  for (const char* mark : marks) {
    if (lower.find(mark) != std::string::npos) return true;
  }
  return false;
}

// Why a game may never reach the hook source. Every one of these stops `obs_source_create("game_capture")`: a refused
// hook file, a game the person opted out of, and an exclusive-fullscreen game for which there is no real fallback
// (window and display capture cannot take it). The last one must be told to change the game's mode, never handed a
// window source that would record black.
// `exclusive_fullscreen` is a *status*, not a reason to refuse injection on its own: OBS hooks an exclusive game too, and
// we must match it. It is reported only when a real block (opt-out, bad files, elevation, crash policy or a hook miss)
// leaves no working fallback for an exclusive game, because window and display capture cannot take one.
enum class HookBlock {
  none, files_unverified, files_missing, opted_out, exclusive_fullscreen,
  needs_admin, crash_policy, hook_miss, broad_target_policy,
  not_used  // no game is hooked on this system: its window or its screen is captured, and nobody is told of a refusal
};

inline bool hook_block_stops_injection(HookBlock block) { return block != HookBlock::none; }

inline const char* hook_block_name(HookBlock block) {
  switch (block) {
    case HookBlock::none: return "none";
    case HookBlock::files_unverified: return "files_unverified";
    case HookBlock::files_missing: return "files_missing";
    case HookBlock::opted_out: return "opted_out";
    case HookBlock::exclusive_fullscreen: return "exclusive_fullscreen";
    case HookBlock::needs_admin: return "needs_admin";
    case HookBlock::crash_policy: return "crash_policy";
    case HookBlock::hook_miss: return "hook_miss";
    case HookBlock::broad_target_policy: return "broad_target_policy";
    case HookBlock::not_used: return "not_used";
  }
  return "none";
}

// The words a card, the status line and the log all use. `anti_cheat` is a hint from file names beside the game, never
// a claim about what it did.
inline std::string hook_block_reason(HookBlock block, const std::string& anti_cheat = std::string()) {
  std::string reason;
  switch (block) {
    case HookBlock::none:
    case HookBlock::not_used: return std::string();
    case HookBlock::files_unverified:
      reason = "The game hook files are not signed by OBS Project, LLC. BuffrX did not inject into this game.";
      break;
    case HookBlock::files_missing:
      reason = "The game hook files are missing. BuffrX did not inject into this game.";
      break;
    case HookBlock::opted_out:
      reason = "Never inject is on for this game. BuffrX captures its window instead.";
      break;
    case HookBlock::exclusive_fullscreen:
      reason = "This game is exclusive fullscreen, which nothing can capture through a window. Set it to Borderless Windowed; BuffrX did not inject.";
      break;
    case HookBlock::needs_admin:
      reason = "This game runs as administrator while BuffrX does not. Run BuffrX as administrator; BuffrX did not inject.";
      break;
    case HookBlock::crash_policy:
      reason = "This game crashed soon after the hook attached. BuffrX will not inject it again; undo in Settings.";
      break;
    case HookBlock::hook_miss:
      reason = "The hook delivered no frame for this game, so BuffrX did not inject.";
      break;
    case HookBlock::broad_target_policy:
      reason = "No game is chosen and per-game hook exclusions are set, so the any-fullscreen source cannot honour them. Choose the game on the Source page.";
      break;
  }
  if (!anti_cheat.empty()) reason += " The game is protected by " + anti_cheat + ".";
  return reason;
}

// The one hook decision, shared by the foreground poll, the launch path, source configuration and the fallback check.
// Exclusive fullscreen is a runtime fact here, never a UI flag: it only removes the window fallback. It never refuses a
// healthy hook, so an allowed exclusive game still hooks exactly as OBS hooks it.
struct HookDecisionInput {
  bool exclusive = false;        // Windows reports a Direct3D exclusive presentation for this target
  bool opted_out = false;       // this game is in the per-game "never inject" list
  bool broad_target = false;    // no title: OBS would select "any fullscreen game" itself
  bool has_optout_list = false; // a list exists that a broad source could not honour
  HookFileProblem files = HookFileProblem::none;
  bool hook_miss = false;        // the hook delivered no frame for this game before
  bool elevation_mismatch = false;
  bool crash_policy = false;
};

struct HookDecision {
  HookBlock block = HookBlock::none;  // why injection is refused; none means hook it
  const char* status = "none";        // named status for the protocol and the card
  bool inject = false;                // create the game_capture source
  bool fallback = false;              // a window (WGC) fallback can really capture this target
  bool borderless_notice = false;     // tell the person to use Borderless Windowed
};

inline HookDecision decide_game_capture(const HookDecisionInput& in) {
  HookDecision out;
  if (in.files == HookFileProblem::not_used) out.block = HookBlock::not_used;
  else if (in.opted_out) out.block = HookBlock::opted_out;
  else if (in.files == HookFileProblem::missing) out.block = HookBlock::files_missing;
  else if (in.files != HookFileProblem::none) out.block = HookBlock::files_unverified;
  else if (in.elevation_mismatch) out.block = HookBlock::needs_admin;
  else if (in.crash_policy) out.block = HookBlock::crash_policy;
  else if (in.hook_miss) out.block = HookBlock::hook_miss;
  // A broad source lets libobs pick the game. With a per-game exclusion list that choice could land on a game the
  // person opted out of, behind our back, so no broad source is made. With no list, ordinary any_fullscreen stays.
  else if (in.broad_target && in.has_optout_list) out.block = HookBlock::broad_target_policy;
  out.inject = out.block == HookBlock::none;
  out.fallback = !in.exclusive;
  out.borderless_notice = in.exclusive && out.block != HookBlock::none;
  out.status = out.borderless_notice ? "exclusive_fullscreen" : hook_block_name(out.block);
  return out;
}

// Whether a game is captured at all under this decision: through the hook, or through its window when the hook is
// blocked (never-inject, crash memory, needs administrator, a miss). Only a block with no window fallback (an
// exclusive-fullscreen game) captures nothing and is told why. The foreground poll and the launch path both use this.
inline bool decision_captures(const HookDecision& decision) { return decision.inject || decision.fallback; }

// Which method and readiness the status reports. During a swap the new source may still be empty while the old one
// delivers: name what actually delivers, not what was asked for, and say "pending"/"none" when nothing does.
struct CaptureDelivery {
  const char* method = "none";
  bool ready = false;
};

inline CaptureDelivery capture_delivery(bool current_ready, const char* current_method, bool old_ready,
                                        const char* old_method, bool source_exists) {
  if (current_ready) return CaptureDelivery{current_method, true};
  if (old_ready) return CaptureDelivery{old_method, true};
  return CaptureDelivery{source_exists ? "pending" : "none", false};
}

// F2: the same, with the standing window last. It is named "window" only while it really delivers, and the game source is
// never reported while it has no frame.
inline CaptureDelivery capture_delivery_with_backdrop(bool game_ready, const char* game_method, bool old_ready,
                                                      const char* old_method, bool backdrop_ready, bool source_exists) {
  if (game_ready) return CaptureDelivery{game_method, true};
  if (old_ready) return CaptureDelivery{old_method, true};
  if (backdrop_ready) return CaptureDelivery{"window", true};
  return CaptureDelivery{source_exists ? "pending" : "none", false};
}

// The method the status and the panel report, named from the source that was built, not from the setting that was asked
// for: a game target that fell back to a window is a window, and a refused hook never reads as a hook.
inline const char* capture_method_name(const std::string& source_id) {
  if (source_id == "game_capture") return "hook";
  if (source_id == "window_capture") return "window";
  return "display";
}

// H2: one explicit state for what the capture is doing with the hook. Pure, so the whole transition table is tested
// without libobs, Win32 or a game. `blocked_other` names every refusal with no more specific state; a source that
// really delivers through a fallback can still report that fallback instead of the refusal.
enum class HookState {
  idle, injecting, hooked, no_frame, window_fallback, display_fallback,
  disabled_by_user, disabled_by_crash, blocked_by_signature, blocked_other
};

inline const char* hook_state_name(HookState state) {
  switch (state) {
    case HookState::idle: return "idle";
    case HookState::injecting: return "injecting";
    case HookState::hooked: return "hooked";
    case HookState::no_frame: return "no_frame";
    case HookState::window_fallback: return "window_fallback";
    case HookState::display_fallback: return "display_fallback";
    case HookState::disabled_by_user: return "disabled_by_user";
    case HookState::disabled_by_crash: return "disabled_by_crash";
    case HookState::blocked_by_signature: return "blocked_by_signature";
    case HookState::blocked_other: return "blocked_other";
  }
  return "idle";
}

struct HookStateInput {
  HookBlock block = HookBlock::none;
  std::string source_id;  // "game_capture", "window_capture", "monitor_capture" or ""
  bool source_exists = false;
  bool frame_ready = false;
  uint32_t ms_since_created = 0;
  uint32_t grace_ms = 0;
  bool target_is_game = false;
  // F2: the standing window delivers while the hook is paused; the game source itself has no frame then.
  bool backdrop_delivering = false;
  bool standby_given_up = false;
};

inline HookState hook_state_of(const HookStateInput& in) {
  if (!in.target_is_game) return HookState::idle;
  // Any id that is not the game or the window source is a display source ("monitor_capture" today).
  const bool display_source =
      !in.source_id.empty() && in.source_id != "game_capture" && in.source_id != "window_capture";
  if (in.block == HookBlock::opted_out) return HookState::disabled_by_user;
  if (in.block == HookBlock::crash_policy) return HookState::disabled_by_crash;
  if (in.block == HookBlock::files_unverified || in.block == HookBlock::files_missing) {
    return HookState::blocked_by_signature;
  }
  if (in.block != HookBlock::none && in.block != HookBlock::not_used) {
    // A plain hook miss that delivers through a fallback is named by the fallback that works, not by the refusal.
    if (in.frame_ready && in.source_id == "window_capture" && in.block == HookBlock::hook_miss) {
      return HookState::window_fallback;
    }
    if (in.frame_ready && display_source) return HookState::display_fallback;
    return HookState::blocked_other;
  }
  if (!in.source_exists) return HookState::idle;
  if (in.source_id == "game_capture") {
    if (in.frame_ready) return HookState::hooked;
    if (in.standby_given_up && in.backdrop_delivering) return HookState::window_fallback;
    return in.ms_since_created < in.grace_ms ? HookState::injecting : HookState::no_frame;
  }
  if (in.source_id == "window_capture") return HookState::window_fallback;
  if (display_source) return HookState::display_fallback;
  return HookState::idle;
}

// OBS parity: libobs retries the hook inside the source (about every 2 s while it has no error), so BuffrX no longer
// destroys and recreates the source to retry. What is left is one decision: when to stop waiting for a frame and capture
// the game's window instead. Caution, from OBS's own game-capture.c: after a failed inject, or a window it cannot read,
// libobs sets error_acquiring and stops retrying until a settings update clears it. A stuck attach is ended here.
// Pure: the caller owns the clock, the frame and the capture gate.
// A normal attach takes about 2.6 s (measured on a trivial window); past kHookSlowAttachMs the state reads no_frame.
inline constexpr uint32_t kHookSlowAttachMs = 5000;
// No frame after this long: the window fallback. After a failed inject libobs will not retry on its own, so this is then the
// only way out. A refused swap waits instead (hook_fallback_step).
inline constexpr uint32_t kHookFallbackMs = 20000;

enum class HookFallbackAction { wait, fallback, delivered };

// A game behind another window or minimized may draw nothing: a wait it spent there says nothing about the hook. An
// unknown game process (0) and a hook test keep the old rule.
inline bool hook_game_in_front(uint32_t target_pid, uint32_t front_pid, bool testing) {
  return testing || target_pid == 0 || front_pid == target_pid;
}

// Only a source that really is the hook has a hook to wait for. A blocked game (never inject, needs administrator) is a window
// capture from the start: waiting on it recorded a "miss" for a hook that was never tried, and the game was skipped later.
inline bool hook_wait_runs(const std::string& source_id) { return source_id == "game_capture"; }

// A window fallback taken for one game is taken again after the sources were released, never for another game.
inline bool resume_window_fallback(bool fallback, const std::string& fallback_target, const std::string& title) {
  return fallback && fallback_target == title;
}

inline HookFallbackAction hook_fallback_step(bool frame_ready, bool swap_allowed, uint32_t ms_since_attach_start) {
  if (frame_ready) return HookFallbackAction::delivered;
  if (ms_since_attach_start < kHookFallbackMs) return HookFallbackAction::wait;
  if (!swap_allowed) return HookFallbackAction::wait;  // a refused swap never gives up
  return HookFallbackAction::fallback;
}

// F2: the gap-free fallback. While a game's hook has no frame, a window capture of the same game (the "standing window") sits
// under the game source and carries the picture. The standing window hides only once the game has delivered for a few seconds.
// At give-up the host keeps the working window and pauses the hook for the rest of the session.
inline constexpr uint32_t kBackdropStableMs = 3000;

struct BackdropState {
  bool ready_timing = false;  // the game has delivered since ready_since_ms without a break
  uint32_t ready_since_ms = 0;
};

// Whether the standing window is shown. Shown at once while the game has no frame; hidden only after the game has delivered for
// kBackdropStableMs without a break, so a flicker never hides it. Safe across the tick wrap (unsigned subtraction).
inline bool backdrop_visible(BackdropState& state, bool game_ready, uint32_t now_ms) {
  if (!game_ready) {
    state.ready_timing = false;
    return true;
  }
  if (!state.ready_timing) {
    state.ready_timing = true;
    state.ready_since_ms = now_ms;
  }
  return now_ms - state.ready_since_ms < kBackdropStableMs;
}

inline const char* backdrop_state_name(bool exists, bool shown) {
  if (!exists) return "none";
  return shown ? "shown" : "hidden";
}

// OBS parity: a settings change to the same game updates the live source in place, as OBS's game_capture_update does; it is
// not rebuilt. A rebuild retires the old source while that still holds the single-client hook pipe, so the new one waited for
// it (docs/hook-matrix.md, CS2). Only a game_capture built for this same title is updated in place.
inline bool can_update_capture_in_place(bool have_item, const std::string& previous_source_id,
                                        const std::string& new_source_id, const std::string& previous_game_title,
                                        const std::string& new_game_title) {
  return have_item && previous_source_id == "game_capture" && new_source_id == "game_capture" &&
         !previous_game_title.empty() && previous_game_title == new_game_title;
}

// H10: failure injection for driving the hook state machine without a game. The switch is only honoured on an
// isolated data root (BUFFRX_DATA_ROOT), so a stray variable can never change the owner's real engine.
enum class HookTestMode { none, no_frame, inject_fail, file_missing, unsigned_file, drop_after };

// F2: "drop-after-N": the hook delivers, then loses its frames after N seconds (N = 1..3600). Zero for anything else.
inline uint32_t hook_test_drop_seconds(const std::string& text) {
  std::string lower;
  lower.reserve(text.size());
  for (const char c : text) lower.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
  const std::string prefix = "drop-after-";
  if (lower.size() <= prefix.size() || lower.compare(0, prefix.size(), prefix) != 0) return 0;
  const std::string digits = lower.substr(prefix.size());
  if (digits.size() > 4) return 0;
  uint32_t value = 0;
  for (const char c : digits) {
    if (c < '0' || c > '9') return 0;
    value = value * 10 + static_cast<uint32_t>(c - '0');
  }
  return value >= 1 && value <= 3600 ? value : 0;
}

inline HookTestMode hook_test_mode_parse(const std::string& text) {
  std::string lower;
  lower.reserve(text.size());
  for (const char c : text) lower.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
  if (lower == "no-frame") return HookTestMode::no_frame;
  if (lower == "inject-fail") return HookTestMode::inject_fail;
  if (lower == "file-missing") return HookTestMode::file_missing;
  if (lower == "unsigned") return HookTestMode::unsigned_file;
  if (hook_test_drop_seconds(text) > 0) return HookTestMode::drop_after;
  return HookTestMode::none;
}

inline const char* hook_test_mode_name(HookTestMode mode) {
  switch (mode) {
    case HookTestMode::none: return "none";
    case HookTestMode::no_frame: return "no-frame";
    case HookTestMode::inject_fail: return "inject-fail";
    case HookTestMode::file_missing: return "file-missing";
    case HookTestMode::unsigned_file: return "unsigned";
    case HookTestMode::drop_after: return "drop-after";
  }
  return "none";
}

inline bool hook_test_mode_allowed(bool data_root_is_set) { return data_root_is_set; }

// win-capture 33 passes the texture format but no swap-chain colour space. Only RGB10A2 needs
// a hint. Use the game's screen as the default, even for an SDR recording: libobs must decode
// PQ before it can tone-map. The plugin handles 8-bit and linear scRGB independently.
inline const char* game_rgb10a2_space(bx::HdrAutoScreen screen) {
  return screen == bx::HdrAutoScreen::hdr ? "2100pq" : "srgb";
}

inline std::vector<CaptureSetting> game_capture_settings(const std::string& window, bool capture_cursor,
                                                         bx::HdrAutoScreen screen) {
  std::vector<CaptureSetting> out;
  if (window.empty()) {
    out.push_back(setting_text("capture_mode", "any_fullscreen"));
  } else {
    out.push_back(setting_text("capture_mode", "window"));
    out.push_back(setting_text("window", window));
  }
  out.push_back(setting_number("priority", kHookPriorityExe));
  out.push_back(setting_flag("capture_cursor", capture_cursor));
  // The rest are OBS Studio's own defaults, said out loud.
  out.push_back(setting_flag("anti_cheat_hook", true));
  out.push_back(setting_number("hook_rate", kHookRateNormal));
  out.push_back(setting_flag("capture_overlays", false));
  out.push_back(setting_flag("sli_compatibility", false));
  out.push_back(setting_flag("allow_transparency", false));
  out.push_back(setting_flag("premultiplied_alpha", false));
  out.push_back(setting_flag("limit_framerate", false));
  out.push_back(setting_text("rgb10a2_space", game_rgb10a2_space(screen)));
  return out;
}

}  // namespace buffrx
