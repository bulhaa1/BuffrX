#include "engine/capture_recovery.h"

void test_capture_recovery() {
  using namespace bx;
  check(capture_recovery_method(0, 2) == 2, "auto capture accepts a recovery method");
  check(capture_recovery_method(1, 2) == 1 && capture_recovery_method(2, 1) == 2,
        "explicit capture methods ignore recovery overrides");
  check(capture_recovery_method(0, 0) == 0 && capture_recovery_method(0, 3) == 0,
        "invalid recovery methods leave auto unchanged");
  CaptureRecovery p;
  CaptureRecoveryFacts f;
  f.wanted = f.awake = f.available = true;
  f.wgc = f.dxgi = true;
  f.generation = 1;
  p.observe(f, 0);
  check(!p.offer(f, 4999).valid, "capture grace starts at clock zero");
  auto t = p.offer(f, 5000);
  check(t.valid && t.method == 2 && p.pending(), "auto queues WGC first");
  check(!p.offer(f, 5001).valid, "pending retry coalesces");
  p.refused(t);
  check(p.attempts() == 0, "queue refusal costs no attempt");
  t = p.offer(f, 5001);
  f.ready = true;
  check(!p.begin(t, f, 5002) && p.attempts() == 0, "ready before worker cancels");
  f.ready = false;
  p.observe(f, 5003);
  t = p.offer(f, 10003);
  check(p.begin(t, f, 10003), "worker consumes first attempt");
  p.adopt_generation(2);
  f.generation = 2;
  check(p.attempts() == 1, "recovery generation preserves budget");
  p.observe(f, 10004);
  t = p.offer(f, 15004);
  check(t.valid && t.method == 1 && p.begin(t, f, 15004), "auto then retries reachable DXGI");
  check(p.exhausted(f) && !p.backend_pending(f), "two attempts exhaust auto recovery");
  {
    // Issue #38: a buffer started after the PC was locked waited for ever once the two attempts were spent.
    CaptureRecovery locked = p;
    CaptureRecoveryFacts l = f;
    locked.adopt_generation(3); l.generation = 3;
    locked.observe(l, 20000);
    check(!locked.offer(l, 79999).valid, "after two attempts the next one waits a minute");
    auto again = locked.offer(l, 80000);
    check(again.valid && again.method == 2 && locked.begin(again, l, 80000), "a minute later it tries again, from the first method");
    again = locked.offer(l, 139999);
    check(!again.valid, "and stays at one a minute");
    again = locked.offer(l, 140000);
    check(again.valid && again.method == 1, "alternating between the two methods");
  }
  f.ready = true; p.observe(f, 16000); p.observe(f, 45999);
  f.ready = false; p.observe(f, 46000);
  check(p.attempts() == 2, "ready flicker cannot rearm");
  f.ready = true; p.observe(f, 47000); p.observe(f, 77000);
  check(p.attempts() == 0, "stable readiness rearms");
  f.ready = false; p.observe(f, 78000); t = p.offer(f, 83000);
  f.generation = 3;
  check(!p.begin(t, f, 83000), "stale generation rejected");
  p.observe(f, 83000); t = p.offer(f, 88000);
  f.target = 1;
  check(!p.begin(t, f, 88000), "stale target rejected");
  p.observe(f, 88000); f.available = false; p.observe(f, 100000);
  check(!p.offer(f, 200000).valid && p.attempts() == 0, "hidden target waits");
  f.available = true; f.wanted = false; p.observe(f, 200001);
  check(!p.offer(f, 300000).valid, "stopped capture owns no retry");
  f.wanted = true; f.awake = false; p.observe(f, 300000);
  check(!p.offer(f, 400000).valid, "deep idle waits");
  f.awake = true; f.method = 1; f.dxgi = false; p.observe(f, 400000);
  check(p.exhausted(f) && !p.offer(f, 405000).valid, "unreachable explicit DXGI is delegated");
  f.method = 2; p.observe(f, 410000); t = p.offer(f, 415000);
  check(t.valid && t.method == 2, "explicit WGC stays WGC");
  f.target = 2; f.window = true; f.method = 0; p.observe(f, 420000);
  t = p.offer(f, 425000);
  check(t.valid && t.method == 2, "window retries WGC only");
  f.wgc = false; p.observe(f, 425001);
  check(p.exhausted(f), "unsupported window method is actionable");
  CaptureRecovery q;
  CaptureRecoveryFacts a;
  a.wanted = a.awake = a.available = a.wgc = true;
  q.observe(a, 0);
  auto first = q.offer(a, 5000);
  check(first.method == 2 && q.begin(first, a, 5000), "auto begins with WGC when DXGI unreachable");
  q.adopt_generation(1); a.generation = 1; q.observe(a, 5001);
  auto second = q.offer(a, 10001);
  check(second.valid && second.method == 2, "auto can recreate WGC once when DXGI unreachable");
  a.rebuilding = true;
  check(!q.begin(second, a, 10001) && q.attempts() == 1, "worker rechecks rebuild gate");
  a.rebuilding = false; a.driver_backoff = true; q.observe(a, 10002);
  check(!q.offer(a, 20000).valid, "driver backoff suppresses retries");
  a.driver_backoff = false; a.ready = true; q.observe(a, 20000); q.observe(a, 60000);
  check(!q.offer(a, 60000).valid, "healthy source needs no pixel or image evidence");
  a.ready = false; a.wgc = false; a.dxgi = false; q.observe(a, 61000);
  check(q.exhausted(a) && !q.backend_pending(a), "auto without supported path is exhausted");
  a.dxgi = true; q.observe(a, 62000); first = q.offer(a, 66000);
  check(first.valid && first.method == 1, "auto uses reachable DXGI when WGC unavailable");
  q.explicit_retry();
  check(!q.begin(first, a, 66000) && q.attempts() == 0, "explicit retry invalidates ticket and rearms");

  CaptureRecovery identity;
  CaptureRecoveryFacts i;
  i.wanted = i.awake = i.available = i.wgc = true;
  identity.observe(i, 0);
  auto attempt = identity.offer(i, 5000);
  check(identity.begin(attempt, i, 5000), "identity test consumes an attempt");
  i.topology = 1;
  identity.observe(i, 5001);
  check(identity.attempts() == 0 && !identity.offer(i, 10000).valid,
        "topology change resets budget and grace");
  attempt = identity.offer(i, 10001);
  i.awake = false;
  check(!identity.begin(attempt, i, 10001) && identity.attempts() == 0,
        "pause before worker cancels without consuming a retry");
  i.awake = true;
  identity.observe(i, 10002);
  check(!identity.offer(i, 15001).valid && identity.offer(i, 15002).valid,
        "resume starts a fresh unready grace");
}
