// The launch pause: BuffrX leaves the graphics card alone while a new game loads, decided without libobs so it can be tested.
//
// An AMD tester's driver resets 11 to 21 s after a game is detected (engine.log, 2026-11-14 to 2026-12-27), with H.264 and AV1, with the
// hook and with window capture. Every one of them happened while BuffrX captured. A build with this on stops the buffer and lets go of the
// capture and the encoder for the first minute of every new game process: either the resets stop, or the log shows one without BuffrX in it.
//
// The same build also leaves out what ran at the resets:
//   the game hook and window capture: one or the other delivered the game at the resets whose log says which. This build never leaves
//   the display capture (ObsHost::follow_display_ is always on), so nothing is loaded into a game;
//   the texture encoder: the system-memory one runs instead, and the processor after a reset (tester_ladder_rung);
//   notification cards: not drawn over a fullscreen game, warnings excepted (kLaunchQuietBuild in main.cpp).
//
// Off in normal builds (BUFFRX_LAUNCH_QUIET in CMakeLists.txt), because the first minute of a game is not in the buffer.

#ifndef BUFFRX_LAUNCH_QUIET_H
#define BUFFRX_LAUNCH_QUIET_H

#include <cstdint>
#include <set>
#include <string>

#ifndef BUFFRX_LAUNCH_QUIET
#define BUFFRX_LAUNCH_QUIET 0
#endif

namespace buffrx {

inline constexpr bool kLaunchQuietBuild = BUFFRX_LAUNCH_QUIET != 0;
constexpr uint32_t kLaunchQuietMs = 60000;
// A queued step that never ran (the action queue was full) is asked for again after this long.
constexpr uint32_t kLaunchQuietAskAgainMs = 10000;

enum class LaunchQuietStep { none, begin, end };

// The encoder ladder's rung (encoder_ladder.h) this build starts on: at least the system-memory encoder on a Radeon.
inline int tester_ladder_rung(const std::string& gpu, int saved) {
  return saved < 1 && gpu.find("Radeon") != std::string::npos ? 1 : saved;
}

class LaunchQuiet {
 public:
  // True once per game process: the caller hands the game to this pause instead of capturing it.
  bool arm(uint32_t pid, const std::string& exe, uint32_t now_ms, uint32_t length_ms = kLaunchQuietMs) {
    if (active_ || pid == 0 || !seen_.insert(pid).second) return false;
    active_ = true;
    begun_ = pending_ = false;
    pid_ = pid;
    exe_ = exe;
    since_ms_ = now_ms;
    length_ms_ = length_ms;
    return true;
  }
  // A game that ran before the buffer did: a pause in the middle of it would help nobody.
  void know(uint32_t pid) { seen_.insert(pid); }
  // What the action worker has to do now. Asked every tick; each step is asked for once until it is answered or the ask-again time.
  LaunchQuietStep step(uint32_t now_ms, bool game_alive) {
    if (!active_ || (pending_ && now_ms - asked_ms_ < kLaunchQuietAskAgainMs)) return LaunchQuietStep::none;
    if (begun_ && game_alive && now_ms - since_ms_ < length_ms_) return LaunchQuietStep::none;
    pending_ = true;
    asked_ms_ = now_ms;
    return begun_ ? LaunchQuietStep::end : LaunchQuietStep::begin;
  }
  void begun() { begun_ = true; pending_ = false; }
  void retry() { pending_ = false; }  // the step could not run yet: the next tick asks again
  void cancel() { active_ = begun_ = pending_ = false; }
  bool active() const { return active_; }
  bool has_begun() const { return active_ && begun_; }
  uint32_t pid() const { return pid_; }
  const std::string& exe() const { return exe_; }
  uint32_t elapsed_ms(uint32_t now_ms) const { return now_ms - since_ms_; }

 private:
  bool active_ = false, begun_ = false, pending_ = false;
  uint32_t pid_ = 0, since_ms_ = 0, asked_ms_ = 0, length_ms_ = kLaunchQuietMs;
  std::string exe_;
  std::set<uint32_t> seen_;
};

}  // namespace buffrx

#endif  // BUFFRX_LAUNCH_QUIET_H
