// Deterministic HDR test pattern shared by buffrx-present-loop and CPU reference tests.
//
// Layout is defined on a 1920x1080 reference canvas. A rectangle scales to a target window by
// floor(edge * width / 1920) horizontally and floor(edge * height / 1080) vertically.
//
// Pixel encoding:
//   pq    - DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
//           full-range ST.2084 (PQ) RGB in BT.2020 primaries, 10 bits per channel, alpha 3.
//   scrgb - DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
//           linear RGB in BT.709 primaries, 1.0 = 80 nits, IEEE binary16, alpha 1.0.
// Controlled colour patches carry native linear RGB channel nits in each mode's declared
// primaries. Neutral patches, the ramp and the marker have equal channels, so their neutral
// chromaticity is D65 in both modes. The ramp is absolute luminance linear from 0 to 1000 nits.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace bx::hdr_fixture {

inline constexpr int kRefWidth = 1920;
inline constexpr int kRefHeight = 1080;
inline constexpr double kPqPeakNits = 10000.0;
inline constexpr double kScrgbWhiteNits = 80.0;
inline constexpr int kMarkerPeriodFrames = 600;

enum class Pattern { pq, scrgb };

inline bool parse_pattern(const char* text, Pattern& out) {
  if (!text) return false;
  if (std::strcmp(text, "pq") == 0) {
    out = Pattern::pq;
    return true;
  }
  if (std::strcmp(text, "scrgb") == 0) {
    out = Pattern::scrgb;
    return true;
  }
  return false;
}

struct Rect {
  int x0;
  int y0;
  int x1;
  int y1;
  constexpr bool operator==(const Rect&) const = default;
};

inline Rect scale_rect(const Rect& ref, int width, int height) {
  auto sx = [width](int x) { return static_cast<int>((static_cast<int64_t>(x) * width) / kRefWidth); };
  auto sy = [height](int y) { return static_cast<int>((static_cast<int64_t>(y) * height) / kRefHeight); };
  return {sx(ref.x0), sy(ref.y0), sx(ref.x1), sy(ref.y1)};
}

inline constexpr Rect inset_quarter(const Rect& r) {
  const int dx = (r.x1 - r.x0) / 4;
  const int dy = (r.y1 - r.y0) / 4;
  return {r.x0 + dx, r.y0 + dy, r.x1 - dx, r.y1 - dy};
}

// Top row: nine neutral patches, 184x204 reference pixels, 18-pixel gaps, from x=60 to x=1860.
inline constexpr int kNeutralCount = 9;
inline constexpr double kNeutralNits[kNeutralCount] = {0.0, 0.05, 80.0, 100.0, 203.0, 300.0, 400.0, 600.0, 1000.0};

inline constexpr Rect neutral_patch_ref(int index) {
  const int x = 60 + index * (184 + 18);
  return {x, 48, x + 184, 252};
}

inline Rect neutral_patch(int width, int height, int index) {
  return scale_rect(neutral_patch_ref(index), width, height);
}

inline constexpr Rect neutral_sample_ref(int index) { return inset_quarter(neutral_patch_ref(index)); }

inline Rect neutral_sample(int width, int height, int index) {
  return scale_rect(neutral_sample_ref(index), width, height);
}

// Second row: seven controlled colours, 240x204 reference pixels, 20-pixel gaps, from x=60 to x=1860.
inline constexpr int kColorCount = 7;

struct ColorPatch {
  const char* name;
  double r;
  double g;
  double b;
};

inline constexpr ColorPatch kColors[kColorCount] = {
    {"red", 203.0, 0.0, 0.0},
    {"green", 0.0, 203.0, 0.0},
    {"blue", 0.0, 0.0, 203.0},
    {"cyan", 0.0, 203.0, 203.0},
    {"magenta", 203.0, 0.0, 203.0},
    {"yellow", 203.0, 203.0, 0.0},
    {"skin", 100.0, 50.0, 25.0},
};

inline constexpr Rect color_patch_ref(int index) {
  const int x = 60 + index * (240 + 20);
  return {x, 276, x + 240, 480};
}

inline Rect color_patch(int width, int height, int index) {
  return scale_rect(color_patch_ref(index), width, height);
}

inline constexpr Rect color_sample_ref(int index) { return inset_quarter(color_patch_ref(index)); }

inline Rect color_sample(int width, int height, int index) {
  return scale_rect(color_sample_ref(index), width, height);
}

// Smooth neutral ramp: 1800x288 reference pixels, 0 to 1000 nits linear across absolute luminance.
inline constexpr Rect kRampRef = {60, 504, 1860, 792};
inline constexpr double kRampMinNits = 0.0;
inline constexpr double kRampMaxNits = 1000.0;

inline Rect ramp_rect(int width, int height) { return scale_rect(kRampRef, width, height); }

inline double ramp_nits_at_offset(int offset, int span) {
  if (span <= 0) return kRampMinNits;
  const double u = std::clamp((static_cast<double>(offset) + 0.5) / static_cast<double>(span), 0.0, 1.0);
  return kRampMinNits + (kRampMaxNits - kRampMinNits) * u;
}

inline double ramp_nits_for_pixel(int x, int width, int height) {
  const Rect ramp = ramp_rect(width, height);
  if (x < ramp.x0 || x >= ramp.x1) return kRampMinNits;
  return ramp_nits_at_offset(x - ramp.x0, ramp.x1 - ramp.x0);
}

// Five 24x96 reference sample boxes, centred vertically in the ramp.
inline constexpr int kRampSampleCount = 5;
inline constexpr int kRampSampleCenterXRef[kRampSampleCount] = {240, 600, 960, 1320, 1680};

inline constexpr Rect ramp_sample_ref(int index) {
  const int x = kRampSampleCenterXRef[index];
  return {x - 12, 600, x + 12, 696};
}

inline Rect ramp_sample(int width, int height, int index) {
  return scale_rect(ramp_sample_ref(index), width, height);
}

inline double ramp_sample_nits(int width, int height, int index) {
  const Rect sample = ramp_sample(width, height, index);
  return ramp_nits_for_pixel((sample.x0 + sample.x1) / 2, width, height);
}

// Moving marker track: 1800x192 reference pixels below the ramp. The 72x72 marker is neutral 1000 nits
// and travels left-to-right with 12 reference pixels of margin, looping every 600 frames.
inline constexpr Rect kMarkerTrackRef = {60, 816, 1860, 1008};
inline constexpr int kMarkerSizeRef = 72;
inline constexpr int kMarkerMarginRef = 12;
inline constexpr double kMarkerNits = 1000.0;

inline Rect marker_track(int width, int height) { return scale_rect(kMarkerTrackRef, width, height); }

inline constexpr Rect marker_ref(int frame) {
  const int f = ((frame % kMarkerPeriodFrames) + kMarkerPeriodFrames) % kMarkerPeriodFrames;
  const int travel = (kMarkerTrackRef.x1 - kMarkerTrackRef.x0) - 2 * kMarkerMarginRef - kMarkerSizeRef;
  const int x = kMarkerTrackRef.x0 + kMarkerMarginRef + (f * travel) / kMarkerPeriodFrames;
  const int cy = (kMarkerTrackRef.y0 + kMarkerTrackRef.y1) / 2;
  return {x, cy - kMarkerSizeRef / 2, x + kMarkerSizeRef, cy + kMarkerSizeRef / 2};
}

inline Rect marker_rect(int width, int height, int frame) {
  return scale_rect(marker_ref(frame), width, height);
}

// ST.2084 inverse EOTF (OETF) and 10-bit full-range PQ code.
inline double pq_oetf(double nits) {
  if (!(nits > 0.0)) return 0.0;
  const double y = std::clamp(nits, 0.0, kPqPeakNits) / kPqPeakNits;
  const double m1 = 2610.0 / 16384.0;
  const double m2 = 2523.0 / 4096.0 * 128.0;
  const double c1 = 3424.0 / 4096.0;
  const double c2 = 2413.0 / 4096.0 * 32.0;
  const double c3 = 2392.0 / 4096.0 * 32.0;
  const double p = std::pow(y, m1);
  return std::pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

inline uint16_t pq_code(double nits) {
  const double signal = std::clamp(pq_oetf(nits), 0.0, 1.0);
  return static_cast<uint16_t>(std::floor(signal * 1023.0 + 0.5));
}

inline uint32_t encode_pq_pixel(double r_nits, double g_nits, double b_nits) {
  return static_cast<uint32_t>(pq_code(r_nits)) | (static_cast<uint32_t>(pq_code(g_nits)) << 10) |
         (static_cast<uint32_t>(pq_code(b_nits)) << 20) | (3u << 30);
}

// Linear scRGB (1.0 = 80 nits) and IEEE binary16 packing.
inline double scrgb_value(double nits) { return std::max(0.0, nits) / kScrgbWhiteNits; }

inline uint16_t float_to_half(float value) {
  uint32_t x = 0;
  std::memcpy(&x, &value, sizeof(x));
  const uint32_t sign = (x >> 16) & 0x8000u;
  const uint32_t exponent = (x >> 23) & 0xffu;
  const uint32_t mantissa = x & 0x007fffffu;
  if (exponent == 0xffu) return static_cast<uint16_t>(sign | (mantissa ? 0x7e00u : 0x7c00u));
  int half_exponent = static_cast<int>(exponent) - 127 + 15;
  if (half_exponent <= 0) {
    if (half_exponent < -10) return static_cast<uint16_t>(sign);
    const uint32_t full = mantissa | 0x00800000u;
    const int shift = 14 - half_exponent;
    uint32_t half = full >> shift;
    const uint32_t remainder = full & ((1u << shift) - 1u);
    const uint32_t midpoint = 1u << (shift - 1);
    if (remainder > midpoint || (remainder == midpoint && (half & 1u))) ++half;
    return static_cast<uint16_t>(sign | half);
  }
  if (half_exponent >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
  uint32_t half = mantissa >> 13;
  const uint32_t remainder = mantissa & 0x1fffu;
  if (remainder > 0x1000u || (remainder == 0x1000u && (half & 1u))) {
    ++half;
    if (half == 0x400u) {
      half = 0;
      ++half_exponent;
      if (half_exponent >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
    }
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(half_exponent) << 10) | half);
}

inline uint64_t encode_scrgb_pixel(double r_nits, double g_nits, double b_nits) {
  const uint64_t r = float_to_half(static_cast<float>(scrgb_value(r_nits)));
  const uint64_t g = float_to_half(static_cast<float>(scrgb_value(g_nits)));
  const uint64_t b = float_to_half(static_cast<float>(scrgb_value(b_nits)));
  return r | (g << 16) | (b << 32) | (static_cast<uint64_t>(0x3c00u) << 48);  // 1.0 alpha
}

}  // namespace bx::hdr_fixture
