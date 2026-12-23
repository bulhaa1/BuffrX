// H6 pure HDR to SDR color math and conversion policy cases (src/engine/hdr_tonemap.h).
// Include after check() in tests/engine_tests.cpp and call test_hdr_tonemap() from main().
// FFmpeg decode/scale integration is covered by tests/hdr_thumbnail_tests.h; these cases stay pure.
#pragma once

#include <cmath>
#include <cstdint>
#include <limits>

#include "../src/engine/hdr_tonemap.h"

namespace hdr_tonemap_test {

inline bx::VideoColorInfo facts(int bit_depth, bx::ColorPrimaries primaries, bx::ColorTransfer transfer,
                                bx::ColorMatrix matrix, bx::ColorRange range) {
  bx::VideoColorInfo info;
  info.bit_depth = bit_depth;
  info.primaries = primaries;
  info.transfer = transfer;
  info.matrix = matrix;
  info.range = range;
  info.classification = bx::classify_video_color(info);
  return info;
}

inline bool near(double actual, double expected, double tolerance) {
  return std::isfinite(actual) && std::fabs(actual - expected) <= tolerance;
}

inline bool near_byte(uint8_t actual, int expected, int tolerance = 1) {
  const int delta = static_cast<int>(actual) - expected;
  return delta >= -tolerance && delta <= tolerance;
}

inline bool has_reason(const bx::HdrConversionPlan& plan) {
  return plan.reason && plan.reason[0] != '\0';
}

struct PqRow {
  const char* name;
  double nits;
  double signal;
  int byte;
};

struct HlgRow {
  const char* name;
  double signal;
  int byte;
};

}  // namespace hdr_tonemap_test

void test_hdr_tonemap() {
  using namespace bx;
  using namespace hdr_tonemap_test;

  check(near(kHdrSdrWhiteNits, 300.0, 1e-12) && near(kHdrNominalPeakNits, 1000.0, 1e-12) &&
            near(kPqMaxNits, 10000.0, 1e-12),
        "OBS reference levels are 300-nit SDR white, 1000-nit peak and 10000-nit PQ range");

  // ST2084 EOTF/OETF vectors are from ITU-R BT.2100, independent of the conversion code.
  const PqRow pq_rows[] = {
      {"PQ black stays black", 0.0, 0.0, 0},
      {"PQ 0.01-nit near black keeps a small nonzero value", 0.01, 0.02148621, 3},
      {"PQ 80 nits maps to its OBS Reinhard SDR value", 80.0, 0.48585677, 133},
      {"PQ 203 nits maps to its OBS Reinhard SDR value", 203.0, 0.58068888, 175},
      {"PQ 300 nits maps to its OBS Reinhard SDR value", 300.0, 0.62186284, 191},
      {"PQ 400 nits maps to its OBS Reinhard SDR value", 400.0, 0.65257860, 202},
      {"PQ 600 nits maps to its OBS Reinhard SDR value", 600.0, 0.69629409, 215},
      {"PQ 1000 nits maps to its OBS Reinhard SDR value", 1000.0, 0.75182710, 229},
  };
  for (const PqRow& row : pq_rows) {
    const double signal = row.nits > 0.0 ? hdr_pq_nits_to_signal(row.nits) : 0.0;
    Bgra8 pixel;
    check(near(signal, row.signal, 1e-6) &&
              hdr_signal_to_sdr_bgra({signal, signal, signal}, ColorTransfer::pq, ColorPrimaries::bt2020, pixel) &&
              pixel.b == pixel.g && pixel.g == pixel.r && pixel.a == 255 && near_byte(pixel.r, row.byte),
          row.name);
  }

  check(near(hdr_st2084_eotf(0.0), 0.0, 1e-12) && near(hdr_st2084_eotf(1.0), 1.0, 1e-12) &&
            near(hdr_pq_signal_to_nits(0.0), 0.0, 1e-9) && near(hdr_pq_signal_to_nits(1.0), 10000.0, 1e-6),
        "PQ transfer endpoints decode to 0 and 10000 nits");
  bool pq_roundtrip = true;
  for (double nits : {0.01, 80.0, 203.0, 300.0, 400.0, 600.0, 1000.0}) {
    pq_roundtrip = pq_roundtrip && near(hdr_pq_signal_to_nits(hdr_pq_nits_to_signal(nits)), nits, 0.002);
  }
  check(pq_roundtrip, "PQ signal and nits inverse transfers round-trip within tolerance");

  const HlgRow hlg_rows[] = {
      {"HLG black stays black", 0.0, 0},
      {"HLG 0.25 maps to its OBS constant-peak SDR value", 0.25, 60},
      {"HLG 0.5 maps to its OBS constant-peak SDR value", 0.5, 114},
      {"HLG 0.75 maps to its OBS constant-peak SDR value", 0.75, 175},
      {"HLG 1.0 peak maps to its OBS constant-peak SDR value", 1.0, 229},
  };
  for (const HlgRow& row : hlg_rows) {
    Bgra8 pixel;
    check(hdr_signal_to_sdr_bgra({row.signal, row.signal, row.signal}, ColorTransfer::hlg,
                                 ColorPrimaries::bt2020, pixel) &&
              pixel.b == pixel.g && pixel.g == pixel.r && pixel.a == 255 && near_byte(pixel.r, row.byte),
          row.name);
  }
  check(near(hdr_hlg_inverse_oetf(0.0), 0.0, 1e-12) && near(hdr_hlg_inverse_oetf(0.5), 1.0 / 12.0, 1e-9) &&
            near(hdr_hlg_inverse_oetf(1.0), 1.0, 1e-5),
        "HLG inverse OETF has the 0, 1/12 and 1.0 reference points");

  // OBS color.effect: reinhard maps 300-nit white (1.0 SDR-relative) to 0.52120388 linear.
  const Rgb reinhard_white = hdr_reinhard_bt2020({1.0, 1.0, 1.0});
  const Rgb reinhard_peak = hdr_reinhard_bt2020(
      {kHdrNominalPeakNits / kHdrSdrWhiteNits, kHdrNominalPeakNits / kHdrSdrWhiteNits,
       kHdrNominalPeakNits / kHdrSdrWhiteNits});
  check(near(reinhard_white.r, 0.52120388, 1e-6) && near(reinhard_white.g, 0.52120388, 1e-6) &&
            near(reinhard_white.b, 0.52120388, 1e-6),
        "OBS Reinhard maps 300-nit SDR white to its reference linear value");
  check(near(reinhard_peak.r, 0.78039566, 1e-6) && near(reinhard_peak.g, 0.78039566, 1e-6) &&
            near(reinhard_peak.b, 0.78039566, 1e-6),
        "OBS Reinhard maps the 1000-nit peak without a brightness boost");

  const Rgb neutral = hdr_rec709_to_rec2020({0.5, 0.5, 0.5});
  const Rgb roundtrip = hdr_rec2020_to_rec709(hdr_rec709_to_rec2020({0.8, 0.3, 0.1}));
  const Rgb wide_red = hdr_rec2020_to_rec709({1.0, 0.0, 0.0});
  check(near(neutral.r, 0.5, 1e-12) && near(neutral.g, 0.5, 1e-12) && near(neutral.b, 0.5, 1e-12),
        "BT.709 and BT.2020 linear matrices preserve neutral gray");
  check(near(roundtrip.r, 0.8, 1e-9) && near(roundtrip.g, 0.3, 1e-9) && near(roundtrip.b, 0.1, 1e-9),
        "BT.2020 to BT.709 linear conversion inverts BT.709 to BT.2020");
  check(near(wide_red.r, 1.6604910021084345, 1e-9) && near(wide_red.g, -0.12455047452159074, 1e-9) &&
            near(wide_red.b, -0.018150763354905303, 1e-9),
        "BT.2020 to BT.709 keeps negative out-of-gamut channels for clipping at output");

  // Primaries plus Reinhard ordering: BT.709 linear is mapped into BT.2020 before OBS Reinhard,
  // then BT.2020 is mapped to BT.709 before the sRGB output encoding.
  const double pq300 = hdr_pq_nits_to_signal(300.0);
  Bgra8 red709, red2020, green2020, green709;
  check(hdr_signal_to_sdr_bgra({pq300, 0.0, 0.0}, ColorTransfer::pq, ColorPrimaries::bt709, red709) &&
            near_byte(red709.r, 208) && near_byte(red709.g, 59) && near_byte(red709.b, 32),
        "BT.709 PQ red follows rec709-to-rec2020 before Reinhard and rec2020-to-rec709 after");
  check(hdr_signal_to_sdr_bgra({pq300, 0.0, 0.0}, ColorTransfer::pq, ColorPrimaries::bt2020, red2020) &&
            near_byte(red2020.r, 239) && near_byte(red2020.g, 0, 0) && near_byte(red2020.b, 0, 0),
        "BT.2020 PQ red clips negative BT.709 channels instead of wrapping");
  check(hdr_signal_to_sdr_bgra({0.0, pq300, 0.0}, ColorTransfer::pq, ColorPrimaries::bt2020, green2020) &&
            near_byte(green2020.r, 0, 0) && near_byte(green2020.g, 202) && near_byte(green2020.b, 0, 0),
        "BT.2020 PQ green clips out-of-gamut channels cleanly");
  check(hdr_signal_to_sdr_bgra({0.0, pq300, 0.0}, ColorTransfer::pq, ColorPrimaries::bt709, green709) &&
            near_byte(green709.r, 108) && near_byte(green709.g, 193) && near_byte(green709.b, 68),
        "BT.709 PQ green uses the same ordered gamut matrices with expected reference bytes");

  Bgra8 hlg_red, hlg_green;
  check(hdr_signal_to_sdr_bgra({1.0, 0.0, 0.0}, ColorTransfer::hlg, ColorPrimaries::bt2020, hlg_red) &&
            near_byte(hlg_red.r, 255) && hlg_red.g == 0 && hlg_red.b == 0,
        "HLG BT.2020 red clips cleanly at peak signal");
  check(hdr_signal_to_sdr_bgra({0.0, 1.0, 0.0}, ColorTransfer::hlg, ColorPrimaries::bt2020, hlg_green) &&
            hlg_green.r == 0 && near_byte(hlg_green.g, 240) && hlg_green.b == 0,
        "HLG BT.2020 green keeps its saturated reference byte");

  const VideoColorInfo pq_limited =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl, ColorRange::limited);
  const VideoColorInfo pq_full =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl, ColorRange::full);
  const VideoColorInfo hlg_limited =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::hlg, ColorMatrix::bt2020_ncl, ColorRange::limited);
  const VideoColorInfo sdr8 =
      facts(8, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709, ColorRange::limited);
  const VideoColorInfo sdr10 =
      facts(10, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709, ColorRange::limited);

  HdrConversionPlan plan = plan_hdr_to_sdr(pq_limited, pq_limited);
  check(plan.decision == HdrConversionDecision::convert && !plan.color.conflict &&
            plan.color.classification == VideoColorClass::pq && plan.transfer == ColorTransfer::pq &&
            plan.primaries == ColorPrimaries::bt2020 && plan.matrix == ColorMatrix::bt2020_ncl &&
            !plan.source_full_range,
        "confirmed BT.2020 PQ limited-range HDR is convertible");

  plan = plan_hdr_to_sdr(pq_full, pq_full);
  check(plan.decision == HdrConversionDecision::convert && plan.source_full_range,
        "confirmed BT.2020 PQ full-range HDR is convertible with full-range source flag");

  plan = plan_hdr_to_sdr(hlg_limited, hlg_limited);
  check(plan.decision == HdrConversionDecision::convert && plan.transfer == ColorTransfer::hlg,
        "confirmed BT.2020 HLG limited-range HDR is convertible");

  plan = plan_hdr_to_sdr(facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt709,
                               ColorRange::limited),
                         facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt709,
                               ColorRange::limited));
  check(plan.decision == HdrConversionDecision::convert && plan.matrix == ColorMatrix::bt709,
        "explicit BT.709 matrix is accepted with BT.2020 PQ primaries");

  plan = plan_hdr_to_sdr(facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::rgb,
                               ColorRange::full),
                         facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::rgb,
                               ColorRange::full));
  check(plan.decision == HdrConversionDecision::convert && plan.matrix == ColorMatrix::rgb,
        "confirmed full-range RGB PQ HDR is convertible");

  check(plan_hdr_to_sdr(sdr8, sdr8).decision == HdrConversionDecision::not_applicable,
        "confirmed 8-bit SDR is not-applicable, not converted");
  check(plan_hdr_to_sdr(sdr10, sdr10).decision == HdrConversionDecision::not_applicable,
        "confirmed 10-bit SDR is not-applicable, not converted");
  const VideoColorInfo sdr_wide =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::bt709, ColorMatrix::bt2020_ncl, ColorRange::limited);
  check(plan_hdr_to_sdr(sdr_wide, sdr_wide).decision == HdrConversionDecision::not_applicable,
        "10-bit BT.2020 SDR transfer is not-applicable, not HDR");

  plan = plan_hdr_to_sdr(pq_limited, facts(10, ColorPrimaries::bt2020, ColorTransfer::hlg,
                                           ColorMatrix::bt2020_ncl, ColorRange::limited));
  check(plan.decision == HdrConversionDecision::unsupported && plan.color.conflict && has_reason(plan),
        "stream and decoded transfer conflict is unsupported and has a reason");

  plan = plan_hdr_to_sdr(pq_limited, pq_full);
  check(plan.decision == HdrConversionDecision::unsupported && plan.color.conflict && has_reason(plan),
        "limited/full range conflict is unsupported and has a reason");

  plan = plan_hdr_to_sdr(pq_limited, sdr8);
  check(plan.decision == HdrConversionDecision::unsupported && plan.color.conflict,
        "SDR decoded facts beside a PQ stream are an unsafe conflict, not SDR");

  const VideoColorInfo unknown;
  plan = plan_hdr_to_sdr(unknown, unknown);
  check(plan.decision == HdrConversionDecision::not_applicable && has_reason(plan),
        "missing color facts are not-applicable, not assumed HDR");
  const VideoColorInfo primaries_only =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::unknown, ColorMatrix::unknown, ColorRange::unknown);
  plan = plan_hdr_to_sdr(primaries_only, primaries_only);
  check(plan.decision == HdrConversionDecision::not_applicable && has_reason(plan),
        "BT.2020 primaries without a known transfer are not-applicable");
  plan = plan_hdr_to_sdr(facts(8, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709,
                               ColorRange::limited),
                         facts(8, ColorPrimaries::bt709, ColorTransfer::smpte170m, ColorMatrix::bt709,
                               ColorRange::limited));
  check(plan.decision == HdrConversionDecision::not_applicable && has_reason(plan),
        "a conflict between two non-HDR transfers is not-applicable, not HDR");
  check(plan_hdr_to_sdr(facts(8, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                              ColorRange::limited),
                        facts(8, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                              ColorRange::limited))
                .decision == HdrConversionDecision::unsupported,
        "8-bit PQ is unsupported rather than silently tone-mapped from low precision");
  check(plan_hdr_to_sdr(facts(10, ColorPrimaries::bt601_525, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                              ColorRange::limited),
                        facts(10, ColorPrimaries::bt601_525, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                              ColorRange::limited))
                .decision == HdrConversionDecision::unsupported,
        "unsupported HDR primaries are rejected");
  check(plan_hdr_to_sdr(facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_cl,
                              ColorRange::limited),
                        facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_cl,
                              ColorRange::limited))
                .decision == HdrConversionDecision::unsupported,
        "BT.2020 constant-luminance matrix is unsupported");
  check(plan_hdr_to_sdr(facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::unknown,
                              ColorRange::limited),
                        facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::unknown,
                              ColorRange::limited))
                .decision == HdrConversionDecision::unsupported,
        "unknown HDR color matrix is unsupported");
  check(plan_hdr_to_sdr(facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                              ColorRange::unknown),
                        facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                              ColorRange::unknown))
                .decision == HdrConversionDecision::unsupported,
        "unknown HDR source range is unsupported");

  plan = plan_hdr_to_sdr(VideoColorInfo{}, pq_limited);
  check(plan.decision == HdrConversionDecision::convert && plan.transfer == ColorTransfer::pq &&
            plan.primaries == ColorPrimaries::bt2020 && plan.matrix == ColorMatrix::bt2020_ncl &&
            !plan.color.conflict,
        "decoded frame facts fill unknown stream tags without inventing a conflict");

  plan = plan_hdr_to_sdr(facts(10, ColorPrimaries::unknown, ColorTransfer::unknown, ColorMatrix::unknown,
                               ColorRange::limited),
                         pq_limited);
  check(plan.decision == HdrConversionDecision::convert && !plan.color.conflict &&
            plan.primaries == ColorPrimaries::bt2020 && plan.matrix == ColorMatrix::bt2020_ncl &&
            plan.source_full_range == false,
        "partial stream facts merge with decoded frame facts and keep the confirmed range");

  Bgra8 untouched{1, 2, 3, 4};
  check(!hdr_signal_to_sdr_bgra({0.5, 0.5, 0.5}, ColorTransfer::bt709, ColorPrimaries::bt709, untouched) &&
            untouched.b == 1 && untouched.g == 2 && untouched.r == 3 && untouched.a == 4,
        "HDR pixel converter refuses SDR transfer and does not double-convert the pixel");
  check(!hdr_signal_to_sdr_bgra({0.5, 0.5, 0.5}, ColorTransfer::pq, ColorPrimaries::bt601_525, untouched),
        "HDR pixel converter refuses unsupported primaries");
  check(plan_hdr_to_sdr(sdr10, sdr10).decision == HdrConversionDecision::not_applicable,
        "a tone-mapped output classified as SDR is not-applicable on a second pass");

  bool pq_monotone = true;
  int last = -1;
  for (int step = 0; step <= 512; ++step) {
    const double signal = static_cast<double>(step) / 512.0;
    Bgra8 pixel;
    if (!hdr_signal_to_sdr_bgra({signal, signal, signal}, ColorTransfer::pq, ColorPrimaries::bt2020, pixel) ||
        pixel.b != pixel.g || pixel.g != pixel.r || pixel.a != 255 || static_cast<int>(pixel.r) < last) {
      pq_monotone = false;
      break;
    }
    last = pixel.r;
  }
  check(pq_monotone, "PQ neutral sweep is monotone and finite across the full signal range");

  bool hlg_monotone = true;
  last = -1;
  for (int step = 0; step <= 512; ++step) {
    const double signal = static_cast<double>(step) / 512.0;
    Bgra8 pixel;
    if (!hdr_signal_to_sdr_bgra({signal, signal, signal}, ColorTransfer::hlg, ColorPrimaries::bt2020, pixel) ||
        pixel.b != pixel.g || pixel.g != pixel.r || pixel.a != 255 || static_cast<int>(pixel.r) < last) {
      hlg_monotone = false;
      break;
    }
    last = pixel.r;
  }
  check(hlg_monotone, "HLG neutral sweep is monotone and finite across the full signal range");

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  Bgra8 extreme;
  check(hdr_signal_to_sdr_bgra({nan, inf, -inf}, ColorTransfer::pq, ColorPrimaries::bt2020, extreme) &&
            extreme.a == 255,
        "PQ conversion keeps NaN, infinity and negative inputs finite and in range");
  check(std::isfinite(hdr_st2084_eotf(nan)) && std::isfinite(hdr_st2084_eotf(inf)) &&
            std::isfinite(hdr_hlg_inverse_oetf(nan)) && std::isfinite(hdr_hlg_inverse_oetf(inf)) &&
            std::isfinite(hdr_reinhard_bt2020({nan, inf, -inf}).r) &&
            std::isfinite(hdr_reinhard_bt2020({nan, inf, -inf}).g) &&
            std::isfinite(hdr_reinhard_bt2020({nan, inf, -inf}).b),
        "transfer and tone-map helpers produce finite doubles for non-finite inputs");
}
