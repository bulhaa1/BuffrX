// The pure rules behind round 2B: clip rotation, low-frame-rate audio wakeups and CQP-only VA-API quality.
// Included by engine_tests.cpp after check(), like the other *_cases.h headers; call test_linux_r2b() from main().
#pragma once

#include <cstdio>

#include "../src/engine/encoder_settings.h"
#include "../src/platform/linux/clip_player_math.h"

inline void test_linux_r2b() {
  using namespace bx;
  using namespace bx::ui;
  std::printf("linux clip rotation, audio wakeups and VA-API CQP\n");

  // av_display_rotation_get returns the counterclockwise angle; the player stores clockwise degrees.
  check(normalize_rotation_deg(0.0) == 0, "zero rotation stays zero");
  check(normalize_rotation_deg(-90.0) == 90, "FFmpeg's -90 display matrix becomes 90 degrees clockwise");
  check(normalize_rotation_deg(90.0) == 270, "FFmpeg's 90 display matrix becomes 270 degrees clockwise");
  check(normalize_rotation_deg(180.0) == 180 && normalize_rotation_deg(-180.0) == 180, "a half turn stays 180");
  check(normalize_rotation_deg(450.0) == 270 && normalize_rotation_deg(-450.0) == 90, "angles normalize modulo 360");
  check(normalize_rotation_deg(NAN) == 0 && normalize_rotation_deg(INFINITY) == 0, "non-finite angles draw upright");

  const ClipUvQuad flat = clip_rotation_uvs(0);
  check(flat.top_left.u == 0.0f && flat.top_left.v == 0.0f && flat.top_right.u == 1.0f &&
            flat.top_right.v == 0.0f && flat.bottom_right.u == 1.0f && flat.bottom_right.v == 1.0f &&
            flat.bottom_left.u == 0.0f && flat.bottom_left.v == 1.0f,
        "0 degrees keeps texture corners upright");
  const ClipUvQuad cw90 = clip_rotation_uvs(90);
  check(cw90.top_left.u == 0.0f && cw90.top_left.v == 1.0f && cw90.top_right.u == 0.0f &&
            cw90.top_right.v == 0.0f && cw90.bottom_right.u == 1.0f && cw90.bottom_right.v == 0.0f &&
            cw90.bottom_left.u == 1.0f && cw90.bottom_left.v == 1.0f,
        "90 degrees clockwise draws the source bottom-left at the top left");
  const ClipUvQuad half = clip_rotation_uvs(180);
  check(half.top_left.u == 1.0f && half.top_left.v == 1.0f && half.top_right.u == 0.0f &&
            half.top_right.v == 1.0f && half.bottom_right.u == 0.0f && half.bottom_right.v == 0.0f &&
            half.bottom_left.u == 1.0f && half.bottom_left.v == 0.0f,
        "180 degrees turns the texture upside down");
  const ClipUvQuad cw270 = clip_rotation_uvs(270);
  check(cw270.top_left.u == 1.0f && cw270.top_left.v == 0.0f && cw270.top_right.u == 1.0f &&
            cw270.top_right.v == 1.0f && cw270.bottom_right.u == 0.0f && cw270.bottom_right.v == 1.0f &&
            cw270.bottom_left.u == 0.0f && cw270.bottom_left.v == 0.0f,
        "270 degrees clockwise draws the source top-right at the top left");

  check(clip_wait_cap_ms(1000, true, true) == 40, "playing with audio wakes at least every 40 ms");
  check(clip_wait_cap_ms(16, true, true) == 16, "a nearer video frame keeps its earlier wakeup");
  check(clip_wait_cap_ms(1000, false, true) == 1000, "a paused clip keeps its long wait");
  check(clip_wait_cap_ms(1000, true, false) == 1000, "a silent clip keeps its long wait");

  check(vaapi_cqp_for_quality("high") == 18, "high quality maps to QP 18");
  check(vaapi_cqp_for_quality("standard") == 22, "standard quality maps to QP 22");
  check(vaapi_cqp_for_quality("compact") == 26, "compact quality maps to QP 26");
  check(vaapi_cqp_for_quality("unknown") == 22, "an unknown quality keeps the standard QP");
}
