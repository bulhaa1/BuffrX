// H6 shared pure HDR-to-SDR color math (no FFmpeg or libobs call). The values and operation order
// follow OBS Studio 33.0.3 libobs/data/color.effect, format_conversion.effect and default.effect:
// 300-nit SDR white, 1000-nit nominal peak, linearize, move to BT.2020 if needed, OBS Reinhard,
// convert BT.2020 linear to BT.709 linear, then encode full-range sRGB for SDR BGRA output.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "media_color.h"

namespace bx {

constexpr double kHdrSdrWhiteNits = 300.0;
constexpr double kHdrNominalPeakNits = 1000.0;
constexpr double kPqMaxNits = 10000.0;

struct Rgb {
  double r = 0.0;
  double g = 0.0;
  double b = 0.0;
};

struct Bgra8 {
  uint8_t b = 0;
  uint8_t g = 0;
  uint8_t r = 0;
  uint8_t a = 255;
};

enum class HdrConversionDecision {
  convert,         // confirmed compatible HDR; convert once and encode as SDR BGRA
  not_applicable,  // confirmed SDR; leave the frame to the existing SDR path
  unsupported,     // ambiguous, conflicting or unsupported HDR; report the reason, never guess
};

struct HdrConversionPlan {
  HdrConversionDecision decision = HdrConversionDecision::unsupported;
  VideoColorInfo color;  // merged stream + decoded facts
  ColorTransfer transfer = ColorTransfer::unknown;
  ColorPrimaries primaries = ColorPrimaries::unknown;
  ColorMatrix matrix = ColorMatrix::unknown;
  bool source_full_range = false;
  const char* reason = "";
};

// NaN, negative and out-of-range inputs all map to a finite clamped value.
inline double hdr_clamp01(double value) {
  if (!(value > 0.0)) return 0.0;
  return value > 1.0 ? 1.0 : value;
}

inline Rgb hdr_clamp_rgb(const Rgb& value) {
  return {hdr_clamp01(value.r), hdr_clamp01(value.g), hdr_clamp01(value.b)};
}

inline double hdr_srgb_eotf(double nonlinear) {
  const double u = hdr_clamp01(nonlinear);
  return u <= 0.04045 ? u / 12.92 : std::pow((u + 0.055) / 1.055, 2.4);
}

inline double hdr_srgb_oetf(double linear) {
  const double u = hdr_clamp01(linear);
  return u <= 0.0031308 ? 12.92 * u : 1.055 * std::pow(u, 1.0 / 2.4) - 0.055;
}

// SMPTE ST 2084 (PQ). ST2084 EOTF output is normalized so 1.0 is 10000 nits, matching OBS.
namespace hdr_tonemap_detail {

constexpr double kPqM1 = 2610.0 / 16384.0;
constexpr double kPqM2 = 2523.0 / 4096.0 * 128.0;
constexpr double kPqC1 = 3424.0 / 4096.0;
constexpr double kPqC2 = 2413.0 / 4096.0 * 32.0;
constexpr double kPqC3 = 2392.0 / 4096.0 * 32.0;

constexpr double kHlgA = 0.17883277;
constexpr double kHlgB = 0.28466892;
constexpr double kHlgC = 0.55991073;

// OBS color.effect reinhard(): v/(v+1), saturate, pow(1/2.4), then sRGB EOTF.
inline double reinhard_channel(double value) {
  double curved = 0.0;
  if (std::isfinite(value)) {
    const double positive = value > 0.0 ? value : 0.0;
    curved = positive / (positive + 1.0);
  } else if (value > 0.0) {
    curved = 1.0;
  }
  return hdr_srgb_eotf(std::pow(hdr_clamp01(curved), 1.0 / 2.4));
}

}  // namespace hdr_tonemap_detail

inline double hdr_st2084_eotf(double signal) {
  using namespace hdr_tonemap_detail;
  const double u = hdr_clamp01(signal);
  const double p = std::pow(u, 1.0 / kPqM2);
  const double numerator = std::max(p - kPqC1, 0.0);
  const double denominator = kPqC2 - kPqC3 * p;
  if (!(denominator > 0.0)) return 1.0;
  return std::pow(numerator / denominator, 1.0 / kPqM1);
}

inline double hdr_st2084_oetf(double linear) {
  using namespace hdr_tonemap_detail;
  const double y = hdr_clamp01(linear);
  const double p = std::pow(y, kPqM1);
  return std::pow((kPqC1 + kPqC2 * p) / (1.0 + kPqC3 * p), kPqM2);
}

inline double hdr_pq_signal_to_nits(double signal) { return hdr_st2084_eotf(signal) * kPqMaxNits; }

inline double hdr_pq_nits_to_signal(double nits) { return hdr_st2084_oetf(nits / kPqMaxNits); }

// ARIB STD-B67 HLG inverse OETF (per channel), matching OBS color.effect.
inline double hdr_hlg_inverse_oetf(double signal) {
  using namespace hdr_tonemap_detail;
  const double u = hdr_clamp01(signal);
  if (u <= 0.5) return (u * u) / 3.0;
  return (std::exp((u - kHlgC) / kHlgA) + kHlgB) / 12.0;
}

// OBS color.effect linear primaries matrices.
inline Rgb hdr_rec709_to_rec2020(const Rgb& v) {
  return {
      0.62740389593469903 * v.r + 0.32928303837788370 * v.g + 0.043313065687417225 * v.b,
      0.069097289358232075 * v.r + 0.91954039507545871 * v.g + 0.011362315566309178 * v.b,
      0.016391438875150280 * v.r + 0.088013307877225749 * v.g + 0.89559525324762401 * v.b,
  };
}

inline Rgb hdr_rec2020_to_rec709(const Rgb& v) {
  return {
      1.6604910021084345 * v.r - 0.58764113878854951 * v.g - 0.072849863319884883 * v.b,
      -0.12455047452159074 * v.r + 1.1328998971259603 * v.g - 0.0083494226043694768 * v.b,
      -0.018150763354905303 * v.r - 0.10057889800800739 * v.g + 1.1187296613629127 * v.b,
  };
}

// OBS reinhard() operates in linear BT.2020 with values relative to the 300-nit SDR white.
inline Rgb hdr_reinhard_bt2020(const Rgb& v) {
  return {hdr_tonemap_detail::reinhard_channel(v.r), hdr_tonemap_detail::reinhard_channel(v.g),
          hdr_tonemap_detail::reinhard_channel(v.b)};
}

inline uint8_t hdr_linear_to_srgb_byte(double linear) {
  const double encoded = hdr_srgb_oetf(linear);
  const double value = std::floor(hdr_clamp01(encoded) * 255.0 + 0.5);
  return static_cast<uint8_t>(value);
}

// Classifies the merged stream + decoded frame facts. Conversion is attempted only with positive
// HDR evidence (a PQ or HLG transfer on either side); untagged/SDR sources stay not-applicable so
// the existing SDR path runs. HDR evidence that cannot be honoured returns unsupported.
inline HdrConversionPlan plan_hdr_to_sdr(const VideoColorInfo& stream, const VideoColorInfo& decoded) {
  HdrConversionPlan plan;
  plan.color = merge_video_color(stream, decoded);
  plan.transfer = plan.color.transfer;
  plan.primaries = plan.color.primaries;
  plan.matrix = plan.color.matrix;

  const bool hdr_evidence = stream.transfer == ColorTransfer::pq || stream.transfer == ColorTransfer::hlg ||
                            decoded.transfer == ColorTransfer::pq || decoded.transfer == ColorTransfer::hlg;
  if (!hdr_evidence) {
    plan.decision = HdrConversionDecision::not_applicable;
    plan.reason = "no PQ or HLG transfer evidence";
    return plan;
  }
  if (plan.color.conflict) {
    plan.decision = HdrConversionDecision::unsupported;
    plan.reason = "stream and decoded HDR color facts conflict";
    return plan;
  }
  if (plan.color.classification == VideoColorClass::sdr) {
    plan.decision = HdrConversionDecision::not_applicable;
    plan.reason = "source is SDR";
    return plan;
  }
  if (plan.color.classification == VideoColorClass::ambiguous) {
    plan.decision = HdrConversionDecision::unsupported;
    plan.reason = "HDR color facts are incomplete or ambiguous";
    return plan;
  }
  if (plan.color.bit_depth < 10 || plan.color.bit_depth > 16) {
    plan.decision = HdrConversionDecision::unsupported;
    plan.reason = "HDR conversion needs 10 to 16 bits per component";
    return plan;
  }
  if (plan.primaries != ColorPrimaries::bt2020 && plan.primaries != ColorPrimaries::bt709) {
    plan.decision = HdrConversionDecision::unsupported;
    plan.reason = "HDR primaries are not BT.2020 or BT.709";
    return plan;
  }
  if (plan.matrix != ColorMatrix::bt2020_ncl && plan.matrix != ColorMatrix::bt709 &&
      plan.matrix != ColorMatrix::rgb) {
    plan.decision = HdrConversionDecision::unsupported;
    plan.reason = "HDR color matrix is not BT.2020 non-constant, BT.709 or RGB";
    return plan;
  }
  if (plan.color.range != ColorRange::limited && plan.color.range != ColorRange::full) {
    plan.decision = HdrConversionDecision::unsupported;
    plan.reason = "HDR source range is unknown";
    return plan;
  }

  plan.source_full_range = plan.color.range == ColorRange::full;
  plan.decision = HdrConversionDecision::convert;
  plan.reason = "";
  return plan;
}

// Converts one decoded RGB signal triple (normalized PQ/HLG code values after swscale converted
// the source to full-range RGB) to full-range 8-bit SDR BGRA. Returns false for SDR transfers or
// unsupported primaries and leaves `out` untouched, so callers cannot double-convert SDR pixels.
inline bool hdr_signal_to_sdr_bgra(const Rgb& signal, ColorTransfer transfer, ColorPrimaries primaries,
                                   Bgra8& out) {
  if (primaries != ColorPrimaries::bt2020 && primaries != ColorPrimaries::bt709) return false;
  if (transfer != ColorTransfer::pq && transfer != ColorTransfer::hlg) return false;

  Rgb linear2020;
  if (transfer == ColorTransfer::pq) {
    // OBS PSDrawTonemapPQ: st2084_to_linear * (10000 / sdr_white), then Reinhard, then
    // rec2020_to_rec709. BT.709 primaries enter BT.2020 linear before Reinhard.
    const double scale = kPqMaxNits / kHdrSdrWhiteNits;
    Rgb linear = {hdr_st2084_eotf(signal.r) * scale, hdr_st2084_eotf(signal.g) * scale,
                  hdr_st2084_eotf(signal.b) * scale};
    linear2020 = primaries == ColorPrimaries::bt709 ? hdr_rec709_to_rec2020(linear) : linear;
  } else {
    // OBS hlg_to_linear(v, exponent) with BT.2408 peak capped at 1000 nits. At the 1000-nit
    // nominal peak the exponent is 0.2 and yuv-to-SDR scaling is 1000/300. A BT.709-linear
    // source is moved to BT.2020 before applying the BT.2020 luma OOTF.
    const double peak_nits = std::min(kHdrNominalPeakNits, 1000.0);
    const double exponent = 0.2 + 0.42 * std::log10(std::max(peak_nits, 1.0) / 1000.0);
    Rgb scene = {hdr_hlg_inverse_oetf(signal.r), hdr_hlg_inverse_oetf(signal.g),
                 hdr_hlg_inverse_oetf(signal.b)};
    if (primaries == ColorPrimaries::bt709) scene = hdr_rec709_to_rec2020(scene);
    const double luma = 0.2627 * scene.r + 0.678 * scene.g + 0.0593 * scene.b;
    const double ootf = luma > 0.0 ? std::pow(luma, exponent) : 0.0;
    const double scale = peak_nits / kHdrSdrWhiteNits;
    linear2020 = {scene.r * ootf * scale, scene.g * ootf * scale, scene.b * ootf * scale};
  }

  const Rgb tonemapped = hdr_reinhard_bt2020(linear2020);
  const Rgb sdr709 = hdr_rec2020_to_rec709(tonemapped);
  out.b = hdr_linear_to_srgb_byte(sdr709.b);
  out.g = hdr_linear_to_srgb_byte(sdr709.g);
  out.r = hdr_linear_to_srgb_byte(sdr709.r);
  out.a = 255;
  return true;
}

}  // namespace bx
