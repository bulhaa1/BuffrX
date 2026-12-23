// H3/H10 deterministic HDR fixture CPU reference checks (src/tools/hdr_fixture.h).
// Include after check() in tests/engine_tests.cpp and call test_hdr_fixture() from main().
#pragma once

#include "../src/tools/hdr_fixture.h"

#include <cmath>
#include <cstdint>

namespace hdr_fixture_test {

bool approx(double a, double b) { return std::fabs(a - b) < 1e-9; }

bool overlaps(const bx::hdr_fixture::Rect& a, const bx::hdr_fixture::Rect& b) {
  return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

bool contains(const bx::hdr_fixture::Rect& outer, const bx::hdr_fixture::Rect& inner) {
  return inner.x0 >= outer.x0 && inner.y0 >= outer.y0 && inner.x1 <= outer.x1 && inner.y1 <= outer.y1;
}

bool nonempty(const bx::hdr_fixture::Rect& r) { return r.x0 < r.x1 && r.y0 < r.y1; }

}  // namespace hdr_fixture_test

void test_hdr_fixture() {
  using namespace bx::hdr_fixture;
  using namespace hdr_fixture_test;

  Pattern parsed = Pattern::pq;
  check(parse_pattern("pq", parsed) && parsed == Pattern::pq, "hdr fixture parses pq");
  check(parse_pattern("scrgb", parsed) && parsed == Pattern::scrgb, "hdr fixture parses scrgb");
  check(!parse_pattern("", parsed) && !parse_pattern("PQ", parsed) && !parse_pattern("sdr", parsed) &&
            !parse_pattern(nullptr, parsed),
        "hdr fixture rejects unknown or missing pattern names");

  // Reference layout at 1920x1080: neutral row, colour row, ramp, marker track.
  const Rect n0 = neutral_patch_ref(0);
  const Rect n8 = neutral_patch_ref(kNeutralCount - 1);
  check(n0 == Rect{60, 48, 244, 252}, "first neutral patch sits at the top-left reference margin");
  check(n8 == Rect{1676, 48, 1860, 252}, "last neutral patch ends at the right reference margin");
  bool neutral_spacing = true;
  for (int i = 1; i < kNeutralCount; ++i) {
    if (neutral_patch_ref(i).x0 - neutral_patch_ref(i - 1).x1 != 18) neutral_spacing = false;
  }
  check(neutral_spacing, "neutral patches have 18-pixel reference gaps");
  check(neutral_sample_ref(0) == Rect{106, 99, 198, 201},
        "neutral sample box is inset by one quarter of its patch");
  check(approx(kNeutralNits[0], 0.0) && approx(kNeutralNits[1], 0.05) && approx(kNeutralNits[2], 80.0) &&
            approx(kNeutralNits[3], 100.0) && approx(kNeutralNits[4], 203.0) && approx(kNeutralNits[5], 300.0) &&
            approx(kNeutralNits[6], 400.0) && approx(kNeutralNits[7], 600.0) && approx(kNeutralNits[8], 1000.0),
        "neutral levels are 0, 0.05, 80, 100, 203, 300, 400, 600 and 1000 nits");

  const Rect c0 = color_patch_ref(0);
  const Rect c6 = color_patch_ref(kColorCount - 1);
  check(c0 == Rect{60, 276, 300, 480}, "first colour patch sits below the neutral row");
  check(c6 == Rect{1620, 276, 1860, 480}, "last colour patch ends at the right reference margin");
  bool color_spacing = true;
  for (int i = 1; i < kColorCount; ++i) {
    if (color_patch_ref(i).x0 - color_patch_ref(i - 1).x1 != 20) color_spacing = false;
  }
  check(color_spacing, "colour patches have 20-pixel reference gaps");
  check(color_sample_ref(0) == Rect{120, 327, 240, 429},
        "colour sample box is inset by one quarter of its patch");
  check(kColors[6].name[0] == 's' && approx(kColors[6].r, 100.0) && approx(kColors[6].g, 50.0) &&
            approx(kColors[6].b, 25.0),
        "the controlled skin patch is linear 100, 50 and 25 nits");

  check(kRampRef == Rect{60, 504, 1860, 792}, "smooth ramp sits below the colour row");
  check(ramp_sample_ref(0) == Rect{228, 600, 252, 696} &&
            ramp_sample_ref(4) == Rect{1668, 600, 1692, 696},
        "five ramp sample boxes span the ramp");
  check(approx(ramp_nits_at_offset(0, 1800), 1000.0 * 0.5 / 1800.0) &&
            approx(ramp_nits_at_offset(1799, 1800), 1000.0 * 1799.5 / 1800.0),
        "ramp luminance uses pixel centres from 0 to 1000 nits");
  const double ramp_expected[kRampSampleCount] = {100.27777777777777, 300.27777777777777, 500.2777777777778,
                                                  700.2777777777778, 900.2777777777777};
  const uint16_t ramp_codes[kRampSampleCount] = {520, 636, 692, 729, 757};
  for (int i = 0; i < kRampSampleCount; ++i) {
    const double nits = ramp_sample_nits(kRefWidth, kRefHeight, i);
    check(approx(nits, ramp_expected[i]) && pq_code(nits) == ramp_codes[i],
          "reference ramp sample has its expected nits and PQ code");
  }

  // CPU PQ and scRGB reference values.
  const uint16_t neutral_pq[kNeutralCount] = {0, 47, 497, 520, 594, 636, 668, 712, 769};
  const uint16_t neutral_half[kNeutralCount] = {0x0000, 0x111f, 0x3c00, 0x3d00, 0x4113,
                                                0x4380, 0x4500, 0x4780, 0x4a40};
  for (int i = 0; i < kNeutralCount; ++i) {
    const double nits = kNeutralNits[i];
    check(pq_code(nits) == neutral_pq[i], "neutral patch has its expected 10-bit PQ code");
    check(float_to_half(static_cast<float>(scrgb_value(nits))) == neutral_half[i],
          "neutral patch has its expected binary16 scRGB value");
  }
  check(approx(pq_oetf(10000.0), 1.0) && pq_code(10000.0) == 1023 && pq_code(-1.0) == 0,
        "PQ reference clamps black and peak to 10-bit full range");
  check(approx(scrgb_value(80.0), 1.0) && approx(scrgb_value(1000.0), 12.5) && scrgb_value(-1.0) == 0.0,
        "scRGB reference maps 80 nits to 1.0 and 1000 nits to 12.5");

  const uint32_t pq_words[kColorCount] = {0xc0000252u, 0xc0094800u, 0xe5200000u, 0xe5294800u,
                                          0xe5200252u, 0xc0094a52u, 0xd8170a08u};
  const uint64_t scrgb_words[kColorCount] = {0x3c00000000004113ull, 0x3c00000041130000ull,
                                             0x3c00411300000000ull, 0x3c00411341130000ull,
                                             0x3c00411300004113ull, 0x3c00000041134113ull,
                                             0x3c00350039003d00ull};
  for (int i = 0; i < kColorCount; ++i) {
    const ColorPatch& c = kColors[i];
    check(encode_pq_pixel(c.r, c.g, c.b) == pq_words[i],
          "controlled colour packs the expected R10G10B10A2 PQ pixel");
    check(encode_scrgb_pixel(c.r, c.g, c.b) == scrgb_words[i],
          "controlled colour packs the expected R16G16B16A16_FLOAT scRGB pixel");
  }

  // Sample rectangles never overlap each other, and the marker track stays clear of every sample.
  Rect samples[kNeutralCount + kColorCount + kRampSampleCount];
  int sample_count = 0;
  for (int i = 0; i < kNeutralCount; ++i) samples[sample_count++] = neutral_sample_ref(i);
  for (int i = 0; i < kColorCount; ++i) samples[sample_count++] = color_sample_ref(i);
  for (int i = 0; i < kRampSampleCount; ++i) samples[sample_count++] = ramp_sample_ref(i);
  bool samples_ok = true;
  for (int i = 0; i < sample_count; ++i) {
    if (!nonempty(samples[i]) || !contains(Rect{0, 0, kRefWidth, kRefHeight}, samples[i])) samples_ok = false;
    if (overlaps(samples[i], kMarkerTrackRef)) samples_ok = false;
    for (int j = i + 1; j < sample_count; ++j) {
      if (overlaps(samples[i], samples[j])) samples_ok = false;
    }
  }
  for (int i = 0; i < kNeutralCount; ++i) {
    if (!contains(neutral_patch_ref(i), neutral_sample_ref(i))) samples_ok = false;
  }
  for (int i = 0; i < kColorCount; ++i) {
    if (!contains(color_patch_ref(i), color_sample_ref(i))) samples_ok = false;
  }
  for (int i = 0; i < kRampSampleCount; ++i) {
    if (!contains(kRampRef, ramp_sample_ref(i))) samples_ok = false;
  }
  check(samples_ok, "sample boxes are nonempty, disjoint, inside their patches and outside the marker track");

  const Rect m0 = marker_ref(0);
  const Rect m300 = marker_ref(300);
  const Rect m599 = marker_ref(kMarkerPeriodFrames - 1);
  check(kMarkerTrackRef == Rect{60, 816, 1860, 1008}, "marker track sits below the ramp");
  check(m0 == Rect{72, 876, 144, 948}, "marker starts at the left track margin");
  check(m300 == Rect{924, 876, 996, 948}, "marker is centred in the track at half its period");
  check(m599 == Rect{1773, 876, 1845, 948} && marker_ref(kMarkerPeriodFrames) == m0,
        "marker stays inside the right margin and loops every 600 frames");
  bool marker_ok = marker_ref(1).x0 > m0.x0;
  for (int frame = 0; frame < kMarkerPeriodFrames; ++frame) {
    const Rect m = marker_ref(frame);
    if (m.x1 - m.x0 != kMarkerSizeRef || m.y1 - m.y0 != kMarkerSizeRef) marker_ok = false;
    if (!contains(kMarkerTrackRef, m)) marker_ok = false;
    for (int i = 0; i < sample_count; ++i) {
      if (overlaps(m, samples[i])) marker_ok = false;
    }
  }
  check(marker_ok, "moving marker stays within its track and never overlaps a sample");

  // Default 1280x720 window scales the reference layout down and keeps samples clear.
  check(neutral_patch(1280, 720, 0) == Rect{40, 32, 162, 168}, "1280x720 scales the first neutral patch");
  check(neutral_sample(1280, 720, 0) == Rect{70, 66, 132, 134},
        "1280x720 scales the first neutral sample box");
  check(ramp_rect(1280, 720) == Rect{40, 336, 1240, 528} &&
            marker_track(1280, 720) == Rect{40, 544, 1240, 672},
        "1280x720 scales the ramp and marker track");
  check(marker_rect(1280, 720, 0) == Rect{48, 584, 96, 632},
        "1280x720 scales the marker at its starting position");
  check(approx(ramp_sample_nits(1280, 720, 0), 1000.0 * 120.5 / 1200.0),
        "scaled ramp reference follows the actual pixel centre");
  const Rect track720 = marker_track(1280, 720);
  bool scaled_ok = true;
  for (int i = 0; i < kNeutralCount; ++i) {
    if (!contains(neutral_patch(1280, 720, i), neutral_sample(1280, 720, i))) scaled_ok = false;
  }
  for (int i = 0; i < kColorCount; ++i) {
    if (!contains(color_patch(1280, 720, i), color_sample(1280, 720, i))) scaled_ok = false;
  }
  for (int i = 0; i < kRampSampleCount; ++i) {
    if (!contains(ramp_rect(1280, 720), ramp_sample(1280, 720, i))) scaled_ok = false;
  }
  for (int frame = 0; frame < kMarkerPeriodFrames; ++frame) {
    if (!contains(track720, marker_rect(1280, 720, frame))) scaled_ok = false;
  }
  check(scaled_ok, "1280x720 sample boxes and every marker position stay inside their regions");
}
