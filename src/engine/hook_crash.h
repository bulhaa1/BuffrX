// R2 crash breaker: a game that dies with an NTSTATUS-class exit code soon after the hook attached is remembered on
// this PC, without expiry, so it is captured through its window from then on. Pure policy: no libobs, Win32 or game.
// An exclusive-fullscreen game is never watched: no window capture could show it (the R1 skip rule).

#ifndef BUFFRX_HOOK_CRASH_H
#define BUFFRX_HOOK_CRASH_H

#include <cstdint>

namespace buffrx {

constexpr uint32_t kHookCrashWindowMs = 60000;
constexpr uint32_t kStatusControlCExit = 0xC000013Au;

// A 0xC... NTSTATUS failure is a crash, except a console break: that is a person closing a console window, not a
// game dying under the hook. Normal exits, C++ exceptions (0xE06D7363) and other status classes are not hook crashes.
inline bool exit_code_is_hook_crash(uint32_t code) {
  return (code & 0xF0000000u) == 0xC0000000u && code != kStatusControlCExit;
}

struct HookWatch {
  bool armed = false;
  uint32_t pid = 0;
  uint32_t attached_ms = 0;
  bool exclusive = false;
  bool judged = false;
};

// Only started from the first frame of a real game_capture source, on a live process and never on an exclusive game.
inline void hook_watch_arm(HookWatch& watch, uint32_t pid, uint32_t now_ms, bool exclusive) {
  watch = HookWatch{};
  watch.exclusive = exclusive;
  if (exclusive || pid == 0) return;
  watch.armed = true;
  watch.pid = pid;
  watch.attached_ms = now_ms;
}

enum class HookWatchAction { none, crashed, expired };

// One judgement per watch. The handle is opened only while armed and closed by the caller on either verdict, so no
// process handle is held for the whole game. Times are GetTickCount values; unsigned subtraction handles their wrap.
inline HookWatchAction hook_watch_step(HookWatch& watch, uint32_t now_ms, bool process_exited, uint32_t exit_code) {
  if (!watch.armed || watch.judged) return HookWatchAction::none;
  const uint32_t elapsed = now_ms - watch.attached_ms;
  if (process_exited) {
    watch.judged = true;
    if (exit_code_is_hook_crash(exit_code) && elapsed <= kHookCrashWindowMs) return HookWatchAction::crashed;
    return HookWatchAction::expired;
  }
  if (elapsed > kHookCrashWindowMs) {
    watch.judged = true;
    return HookWatchAction::expired;
  }
  return HookWatchAction::none;
}

}  // namespace buffrx

#endif  // BUFFRX_HOOK_CRASH_H
