// Lane D: Auto dynamic range decisions (hdr_policy.h hdr_auto_decide).
// Include after check(); call test_hdr_auto() from main().
#pragma once

#include "../src/engine/hdr_policy.h"

#include <string>

inline void test_hdr_auto() {
  using namespace bx;

  auto input = [](const char* mode, HdrAutoScreen screen, bool effective_hdr, bool codec_can_hdr,
                  uint64_t since_ms = 0) {
    HdrAutoInput in;
    in.mode = mode;
    in.screen = screen;
    in.effective_hdr = effective_hdr;
    in.codec_can_hdr = codec_can_hdr;
    in.now_ms = 3000;
    in.screen_since_ms = since_ms;
    return in;
  };

  {
    HdrAutoDecision d = hdr_auto_decide(input("sdr", HdrAutoScreen::hdr, true, true));
    check(!d.switch_due && d.want_hdr && d.reason.empty(), "auto decision never switches outside auto mode (sdr)");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("hdr", HdrAutoScreen::sdr, false, true));
    check(!d.switch_due && !d.want_hdr && !d.reason.empty(), "explicit hdr on an SDR screen records SDR with a reason");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("", HdrAutoScreen::hdr, false, true));
    check(!d.switch_due && !d.want_hdr && d.reason.empty(), "empty legacy mode is not auto");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::unknown, true, true));
    check(d.want_hdr && !d.switch_due && d.reason.empty(), "unknown screen keeps effective HDR and does not switch");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::unknown, false, true));
    check(!d.want_hdr && !d.switch_due && d.reason.empty(), "unknown screen keeps effective SDR and does not switch");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::sdr, true, true));
    check(!d.want_hdr && d.switch_due && d.reason.empty(), "HDR screen turning SDR switches after debounce");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::sdr, true, false));
    check(!d.want_hdr && d.switch_due && d.reason.empty(), "SDR screen with H.264 switches off HDR");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::sdr, false, true));
    check(!d.want_hdr && !d.switch_due && d.reason.empty(), "SDR screen already SDR does not switch");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::hdr, false, true));
    check(d.want_hdr && d.switch_due && d.reason.empty(), "HDR screen with an HDR-capable codec switches to HDR");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::hdr, true, true));
    check(d.want_hdr && !d.switch_due && d.reason.empty(), "HDR screen already HDR does not switch");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::hdr, false, false));
    check(!d.want_hdr && !d.switch_due &&
              d.reason == "The captured screen is in HDR, but H.264 cannot record HDR. Recording in SDR.",
          "HDR screen without HDR codec stays SDR with the H.264 reason");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("auto", HdrAutoScreen::hdr, true, false));
    check(!d.want_hdr && d.switch_due &&
              d.reason == "The captured screen is in HDR, but H.264 cannot record HDR. Recording in SDR.",
          "HDR screen losing the HDR codec switches to SDR with the reason");
  }

  // Explicit HDR follows the screen like Auto; unknown keeps trying HDR.
  {
    HdrAutoDecision d = hdr_auto_decide(input("hdr", HdrAutoScreen::sdr, true, true));
    check(!d.want_hdr && d.switch_due && d.reason == kHdrAutoSdrScreenReason,
          "explicit hdr on an SDR screen switches off HDR with the SDR-screen reason after debounce");
  }
  {
    HdrAutoDecision on = hdr_auto_decide(input("hdr", HdrAutoScreen::unknown, true, true));
    HdrAutoDecision off = hdr_auto_decide(input("hdr", HdrAutoScreen::unknown, false, true));
    check(on.want_hdr && !on.switch_due && off.want_hdr == false && !off.switch_due,
          "explicit hdr with an unknown screen keeps effective HDR and does not switch");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("hdr", HdrAutoScreen::hdr, false, true));
    check(d.want_hdr && d.switch_due && d.reason.empty(),
          "explicit hdr on an HDR screen with an HDR-capable codec switches to HDR");
  }
  {
    HdrAutoInput in = input("hdr", HdrAutoScreen::sdr, true, true);
    in.manual_recording = true;
    HdrAutoDecision d = hdr_auto_decide(in);
    check(!d.want_hdr && !d.switch_due && d.reason == kHdrAutoSdrScreenReason,
          "explicit hdr on an SDR screen does not switch during a manual recording");
  }
  {
    HdrAutoDecision d = hdr_auto_decide(input("sdr", HdrAutoScreen::hdr, false, true));
    check(!d.want_hdr && !d.switch_due && d.reason.empty(), "sdr mode never switches");
  }

  // Debounce edges: 2999 ms waits, 3000 ms switches.
  {
    HdrAutoInput in = input("auto", HdrAutoScreen::hdr, false, true, 1000);
    in.now_ms = 1000 + 2999;
    HdrAutoDecision early = hdr_auto_decide(in);
    in.now_ms = 1000 + 3000;
    HdrAutoDecision due = hdr_auto_decide(in);
    check(!early.switch_due && due.switch_due, "auto switch waits the full 3 s debounce (2999 vs 3000)");
  }
  {
    HdrAutoInput in = input("auto", HdrAutoScreen::sdr, true, true, 1000);
    in.now_ms = 1000 + 2999;
    HdrAutoDecision early = hdr_auto_decide(in);
    in.now_ms = 1000 + 3000;
    HdrAutoDecision due = hdr_auto_decide(in);
    check(!early.switch_due && due.switch_due, "auto switch back to SDR waits the full 3 s debounce");
  }

  // Each blocker holds the switch until it clears.
  {
    HdrAutoInput in = input("auto", HdrAutoScreen::hdr, false, true, 1000);
    in.now_ms = 10000;
    in.manual_recording = true;
    HdrAutoDecision blocked = hdr_auto_decide(in);
    in.manual_recording = false;
    HdrAutoDecision free = hdr_auto_decide(in);
    check(blocked.want_hdr && !blocked.switch_due && free.switch_due, "a manual recording blocks the auto switch");
  }
  {
    HdrAutoInput in = input("auto", HdrAutoScreen::hdr, false, true, 1000);
    in.now_ms = 10000;
    in.rebuilding = true;
    HdrAutoDecision blocked = hdr_auto_decide(in);
    in.rebuilding = false;
    HdrAutoDecision free = hdr_auto_decide(in);
    check(blocked.want_hdr && !blocked.switch_due && free.switch_due, "a rebuild blocks the auto switch");
  }
  {
    HdrAutoInput in = input("auto", HdrAutoScreen::sdr, true, true, 1000);
    in.now_ms = 10000;
    in.capture_handoff = true;
    HdrAutoDecision blocked = hdr_auto_decide(in);
    in.capture_handoff = false;
    HdrAutoDecision free = hdr_auto_decide(in);
    check(!blocked.want_hdr && !blocked.switch_due && free.switch_due, "a capture handoff blocks the auto switch");
  }
  {
    HdrAutoInput in = input("auto", HdrAutoScreen::hdr, false, false, 1000);
    in.now_ms = 10000;
    in.manual_recording = true;
    check(!hdr_auto_decide(in).switch_due, "an H.264 fallback never becomes a switch even when unblocked");
  }
  {
    // An HDR encoder that died twice in ten minutes: no H.264 rung (it would drop HDR silently and fight the
    // saved choice); the session runs SDR, and a later death in SDR takes the ordinary ladder.
    const HdrDeathFallback explicit_running = hdr_death_fallback(true, true);
    check(explicit_running.sdr_layer && !explicit_running.auto_failed, "explicit HDR that keeps dying runs SDR as a layer");
    const HdrDeathFallback auto_running = hdr_death_fallback(true, false);
    check(auto_running.auto_failed && !auto_running.sdr_layer, "Auto HDR that keeps dying marks Auto failed, not a layer");
    const HdrDeathFallback sdr_running = hdr_death_fallback(false, true);
    check(!sdr_running.sdr_layer && !sdr_running.auto_failed, "an SDR session (HDR already layered off) takes the ladder");
    check(!hdr_death_fallback(false, false).sdr_layer && !hdr_death_fallback(false, false).auto_failed,
          "plain SDR takes the ladder");
  }

  // Two monitors: which one's HDR state counts.
  int foreground_queries = 0;
  const auto foreground = [&] {
    ++foreground_queries;
    return std::string("B");
  };
  check(hdr_captured_display("A", "C;", foreground) == "A", "the captured window's own display counts first");
  check(hdr_captured_display("", "A;", foreground) == "A", "a click on the other display does not move the reading");
  check(foreground_queries == 0, "a resolved target or remembered display skips the foreground query");
  check(hdr_captured_display("", "", foreground) == "B", "the window in front is the first guess when nothing is known");
  check(hdr_captured_display("", ";", foreground) == "B", "a display that had no name is not a known one");
  check(hdr_captured_display("", "A;B;", foreground) == "B", "the stitched picture's list is not one display");
  check(foreground_queries == 3, "unresolved targets query the foreground once per read");
}
