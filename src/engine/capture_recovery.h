#pragma once
#include <cstdint>

namespace bx {
// Only automatic display capture may be directed to a recovery backend.
inline int capture_recovery_method(int requested, int override_method) {
  return requested == 0 && (override_method == 1 || override_method == 2) ? override_method : requested;
}
// Two quick attempts, then one a minute for as long as something wants the picture: a screen that was locked,
// asleep or on a UAC prompt for hours comes back on its own time, and a buffer must not wait for a restart of BuffrX.
constexpr int kCaptureQuickAttempts = 2;
constexpr uint64_t kCaptureQuickGraceMs = 5000, kCaptureSlowRetryMs = 60000;
// Times are monotonic milliseconds. target and topology are caller-owned identity tokens.
struct CaptureRecoveryFacts {
  uint64_t target = 0, topology = 0, generation = 0;
  int method = 0; // display: auto 0, DXGI 1, WGC 2
  bool window = false, native_hook = false;
  bool wanted = false, awake = false, rebuilding = false, driver_backoff = false;
  bool available = false, ready = false, wgc = false, dxgi = false;
};
struct CaptureRecoveryTicket {
  uint64_t generation = 0, serial = 0;
  int method = 0;
  bool valid = false;
};
class CaptureRecovery {
 public:
  void observe(const CaptureRecoveryFacts& f, uint64_t now) {
    if (!initialized_ || f.target != identity_.target || f.topology != identity_.topology ||
        f.method != identity_.method || f.window != identity_.window || f.native_hook != identity_.native_hook) {
      identity_ = f; initialized_ = true; reset();
    } else if (f.generation != identity_.generation) {
      identity_.generation = f.generation; cancel(); timing_ = false;
    }
    if (!eligible(f)) { cancel(); timing_ = ready_timing_ = false; return; }
    if (f.ready) {
      cancel();
      if (!ready_timing_) { ready_timing_ = true; ready_since_ = now; }
      if (now - ready_since_ >= 30000) attempts_ = 0;
      timing_ = false;
    } else {
      ready_timing_ = false;
      if (!timing_) { timing_ = true; since_ = now; }
    }
  }
  CaptureRecoveryTicket offer(const CaptureRecoveryFacts& f, uint64_t now) {
    observe(f, now);
    if (!eligible(f) || f.ready || pending_ || !timing_ ||
        now - since_ < (attempts_ < kCaptureQuickAttempts ? kCaptureQuickGraceMs : kCaptureSlowRetryMs)) return {};
    int method = choose(f);
    if (!method) return {};
    pending_ = true;
    return {f.generation, ++serial_, method, true};
  }
  void refused(const CaptureRecoveryTicket& t) { if (matches(t)) cancel(); }
  bool begin(const CaptureRecoveryTicket& t, const CaptureRecoveryFacts& f, uint64_t now) {
    if (!matches(t)) return false;
    if (!same(f) || !eligible(f) || f.ready || choose(f) != t.method) { cancel(); observe(f, now); return false; }
    cancel(); ++attempts_; timing_ = true; since_ = now; ready_timing_ = false; return true;
  }
  // Call only after a recovery-created source has replaced the current source.
  void adopt_generation(uint64_t generation) { identity_.generation = generation; cancel(); timing_ = false; ready_timing_ = false; }
  void explicit_retry() { reset(); }
  int attempts() const { return attempts_; }
  bool pending() const { return pending_; }
  bool exhausted(const CaptureRecoveryFacts& f) const { return attempts_ >= kCaptureQuickAttempts || choose(f) == 0; }
  bool backend_pending(const CaptureRecoveryFacts& f) const {
    return !f.window && !f.native_hook && f.method == 0 && !exhausted(f);
  }
 private:
  bool eligible(const CaptureRecoveryFacts& f) const {
    return f.wanted && f.awake && !f.rebuilding && !f.driver_backoff && f.available && !f.native_hook;
  }
  int choose(const CaptureRecoveryFacts& f) const {
    if (f.native_hook) return 0;
    if (f.window) return f.wgc ? 2 : 0;
    if (f.method == 1) return f.dxgi ? 1 : 0;
    if (f.method == 2) return f.wgc ? 2 : 0;
    if (f.method != 0) return 0;
    if (attempts_ % 2 == 0 && f.wgc) return 2;
    if (f.dxgi) return 1;
    return f.wgc ? 2 : 0;
  }
  bool same(const CaptureRecoveryFacts& f) const {
    return initialized_ && f.target == identity_.target && f.topology == identity_.topology &&
      f.generation == identity_.generation && f.method == identity_.method && f.window == identity_.window && f.native_hook == identity_.native_hook;
  }
  bool matches(const CaptureRecoveryTicket& t) const { return t.valid && pending_ && t.serial == serial_ && t.generation == identity_.generation; }
  void cancel() { pending_ = false; }
  void reset() { cancel(); ++serial_; attempts_ = 0; timing_ = ready_timing_ = false; }
  CaptureRecoveryFacts identity_{};
  uint64_t serial_ = 0, since_ = 0, ready_since_ = 0;
  int attempts_ = 0;
  bool initialized_ = false, pending_ = false, timing_ = false, ready_timing_ = false;
};
}
