// The pure rules behind wave 2B: the Linux clip player's late first picture and 4:2:0 chroma sizes.
// Included by engine_tests.cpp after check(), like the other *_cases.h headers; call test_linux_wave2b() from main().
#pragma once

#include <cstdio>

#include "../src/platform/linux/clip_player_math.h"

inline void test_linux_wave2b() {
  using namespace bx::ui;
  std::printf("linux clip player: late first picture and odd picture sizes\n");

  check(frame_snaps(false, true, 33.4, 0.0), "a first picture that starts late is shown at once");
  check(frame_snaps(false, true, 5100.0, 5000.0), "a seek that lands past its target moves the clock onto the picture");
  check(!frame_snaps(false, true, 0.0, 0.0) && !frame_snaps(false, true, 4990.0, 5000.0) &&
            !frame_snaps(false, true, 5000.5, 5000.0),
        "a seek picture at or before the clock is taken as a due one");
  check(!frame_snaps(false, false, 33.4, 0.0), "a playing picture waits for its time");
  check(frame_snaps(true, false, 33.4, 0.0) && frame_snaps(true, true, 0.0, 100.0), "a frame step always snaps");

  check(chroma_size(1920) == 960 && chroma_size(1080) == 540, "even sizes halve");
  check(chroma_size(1921) == 961 && chroma_size(1081) == 541, "a last odd column or row has its own chroma sample");
  check(chroma_size(1) == 1 && chroma_size(2) == 1 && chroma_size(0) == 0, "tiny sizes");
  check(2 * chroma_size(853) == 854, "an odd width's NV12 chroma row holds both samples of the last column");
}
