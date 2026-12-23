// Which programs are playing sound, from Windows' own audio session events.
//
// The picker used to enumerate every session four times a second and read its meter. That says what is
// audible but costs a device walk and a meter read on every ask, and it cannot say when a session
// appeared: a program that starts playing between two samples is a quarter second late. This watcher is
// event driven instead. A worker in an MTA apartment registers for render-endpoint notifications and for
// each session's own events, and the host asks for a snapshot only when the engine wakes.
//
// Nothing here is a libobs source and nothing polls IAudioMeterInformation. A session's `active` is
// AudioSessionStateActive: a stream is running. It does not mean the program is audible.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace bx {

// The rule a snapshot applies to one session. Kept here (not in the .cpp) so it can be checked without
// Windows audio: an active session is always visible; an inactive one stays visible through `grace_ms`
// after it changed, so a brief pause does not tear a capture down and up again.
inline bool watched_session_visible(bool active, uint64_t changed_ms, uint64_t now_ms, uint32_t grace_ms) {
  if (active) return true;
  if (now_ms <= changed_ms) return true;  // a clock that stepped back must not hide everything
  return now_ms - changed_ms <= static_cast<uint64_t>(grace_ms);
}

// Inactive sessions can start again without a new session-created event. Keep their subscriptions until
// Windows expires them or their process exits, even after they disappear from the visible snapshot.
inline bool watched_session_remove(bool active, uint64_t changed_ms, bool process_exited) {
  return process_exited || (!active && changed_ms == 0);
}

inline bool watched_repair_due(uint64_t now_ms, uint64_t deadline_ms) {
  return deadline_ms != 0 && now_ms >= deadline_ms;
}

inline constexpr float kAudiblePeak = 0.001f;  // -60 dBFS
inline constexpr uint64_t kSamplePeriodMs = 250;

struct AudibleSpan {
  std::string key;          // the session key
  uint32_t pid = 0;
  std::string exe;
  bool system_sounds = false;
  uint64_t start_ms = 0;    // first audible sample
  uint64_t end_ms = 0;      // last audible sample + one sample period
  bool turned_down = false;  // muted or at zero in the Windows volume mixer when last sampled
};

class AudibleTracker {
 public:
  // One meter sample for a session at `now_ms`. Audible = peak >= kAudiblePeak (0.001f, -60 dBFS).
  void feed(const std::string& key, uint32_t pid, const std::string& exe, bool system_sounds, float peak, uint64_t now_ms,
            bool turned_down = false);
  // Closed spans since the last take, plus every open span reported as [start, now_ms] (open spans stay open).
  std::vector<AudibleSpan> take(uint64_t now_ms);
  // Forget a session (no longer metered); an open span is closed at its last audible sample + one period and kept for the next take.
  void forget(const std::string& key);

 private:
  struct State {
    AudibleSpan span;
    uint64_t last_audible_ms = 0;
  };
  std::map<std::string, State> open_;
  std::vector<AudibleSpan> closed_;
};

struct WatchedSession {
  // Stable per session instance (the session's instance identifier, or a process fallback). Two
  // sessions of one process have different keys.
  std::string key;
  uint32_t pid = 0;
  std::string exe;  // the process image's file name, empty when it cannot be read
  bool system_sounds = false;
  bool active = false;
  // GetTickCount64 when this session was first seen or last changed state. Monotonic, 64-bit.
  uint64_t changed_ms = 0;
  std::string endpoint_id;  // the IMMDevice id of the render endpoint the session was found on
};

inline void AudibleTracker::feed(const std::string& key, uint32_t pid, const std::string& exe, bool system_sounds,
                                 float peak, uint64_t now_ms, bool turned_down) {
  auto it = open_.find(key);
  // More than 750 ms since its last audible sample closes an open span; end at the last audible sample + one period.
  if (it != open_.end() && now_ms > it->second.last_audible_ms &&
      now_ms - it->second.last_audible_ms > 3 * kSamplePeriodMs) {
    AudibleSpan closed = it->second.span;
    closed.end_ms = it->second.last_audible_ms + kSamplePeriodMs;
    closed_.push_back(std::move(closed));
    open_.erase(it);
    it = open_.end();
  }
  if (peak < kAudiblePeak) return;
  if (it == open_.end()) {
    State state;
    state.span.key = key;
    state.span.pid = pid;
    state.span.exe = exe;
    state.span.system_sounds = system_sounds;
    state.span.start_ms = now_ms;
    state.span.turned_down = turned_down;
    state.span.end_ms = now_ms + kSamplePeriodMs;
    state.last_audible_ms = now_ms;
    open_[key] = std::move(state);
    return;
  }
  it->second.span.pid = pid;
  it->second.span.exe = exe;
  it->second.span.system_sounds = system_sounds;
  it->second.span.turned_down = turned_down;
  it->second.last_audible_ms = now_ms;
}

inline std::vector<AudibleSpan> AudibleTracker::take(uint64_t now_ms) {
  std::vector<AudibleSpan> out;
  out.swap(closed_);
  for (const auto& [key, state] : open_) {
    (void)key;
    AudibleSpan span = state.span;
    span.end_ms = now_ms;
    out.push_back(std::move(span));
  }
  return out;
}

inline void AudibleTracker::forget(const std::string& key) {
  const auto found = open_.find(key);
  if (found == open_.end()) return;
  AudibleSpan closed = found->second.span;
  closed.end_ms = found->second.last_audible_ms + kSamplePeriodMs;
  closed_.push_back(std::move(closed));
  open_.erase(found);
}

// One worker thread owns the device and session COM objects. Callbacks post an immutable event and
// Nothing else: no registration, no libobs call and no host work runs on a COM thread.
class AudioSessionWatcher {
 public:
  using Wake = std::function<void()>;

  AudioSessionWatcher();
  ~AudioSessionWatcher();
  AudioSessionWatcher(const AudioSessionWatcher&) = delete;
  AudioSessionWatcher& operator=(const AudioSessionWatcher&) = delete;

  // Starts the worker and returns once it has bound the devices, so the first snapshot is meaningful.
  // False with error() set when COM or the device enumerator cannot be opened. Calling it while it runs
  // does nothing and returns true. A caller that must not block (the engine tick) uses begin and reads
  // ready() once it is set; start is begin plus that bounded wait, for tests and one-shot callers.
  bool start(Wake wake);
  // Starts the worker without waiting for it to bind the devices. False only when the thread or its wake
  // event cannot be created; true while binding is still in progress.
  bool begin(Wake wake);
  // True once begin's worker has finished binding (successfully or not), so sessions() and error() are
  // meaningful. A watcher that failed to start reports false here and error() says why.
  bool ready() const;
  // Stops the worker and joins it. Bounded: every wait the worker does is interrupted by the stop flag.
  void stop();
  bool running() const;

  // Every session visible under the grace rule. `now_ms` is GetTickCount64 from the caller's clock.
  std::vector<WatchedSession> sessions(uint64_t now_ms, uint32_t grace_ms = 1500) const;

  // Replaces the set of session keys whose peak meter the worker samples every 250 ms.
  // Returns true when the set changed and the worker was notified.
  bool set_metered(std::vector<std::string> keys);
  // Closed audible spans since the last call, plus open spans as [start, now_ms].
  std::vector<AudibleSpan> take_audible_spans(uint64_t now_ms);

  // Bumped whenever a session appears, disappears or changes state, so a host can skip a snapshot.
  uint64_t generation() const;
  std::string error() const;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace bx
