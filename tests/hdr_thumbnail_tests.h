// H6 HDR thumbnail conversion through real swscale (src/engine/hdr_thumbnail.h).
// Builds synthetic frames in memory, no files and no decoder. Include after check() in
// tests/hdr_thumbnail_main.cpp and call test_hdr_thumbnail() from main().
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "../src/engine/hdr_thumbnail.h"

namespace hdr_thumbnail_test {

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

inline int delta(int actual, int expected) { return actual - expected; }

inline bool near_byte(int actual, int expected, int tolerance = 2) {
  const int d = delta(actual, expected);
  return d >= -tolerance && d <= tolerance;
}

inline int limited_y_code(double signal) {
  const double clamped = signal < 0.0 ? 0.0 : (signal > 1.0 ? 1.0 : signal);
  return 64 + static_cast<int>(std::lround(clamped * (940.0 - 64.0)));
}

inline double limited_signal(int code) { return (code - 64.0) / (940.0 - 64.0); }

inline const char* format_name(AVPixelFormat format) {
  return format == AV_PIX_FMT_P010LE ? "P010LE" : "YUV420P10LE";
}

inline void store_sample(uint8_t* row, int index, int code, int shift) {
  const uint16_t value = static_cast<uint16_t>(code << shift);
  row[index * 2] = static_cast<uint8_t>(value & 0xff);
  row[index * 2 + 1] = static_cast<uint8_t>(value >> 8);
}

inline AVFrame* make_frame(AVPixelFormat format, int width, int height, int y_code, int u_code, int v_code) {
  AVFrame* frame = av_frame_alloc();
  if (!frame) return nullptr;
  frame->format = format;
  frame->width = width;
  frame->height = height;
  if (av_frame_get_buffer(frame, 32) < 0) {
    av_frame_free(&frame);
    return nullptr;
  }
  if (format == AV_PIX_FMT_YUV420P) {
    for (int y = 0; y < height; ++y) {
      std::memset(frame->data[0] + static_cast<size_t>(y) * frame->linesize[0], static_cast<uint8_t>(y_code),
                  static_cast<size_t>(width));
    }
    for (int y = 0; y < height / 2; ++y) {
      std::memset(frame->data[1] + static_cast<size_t>(y) * frame->linesize[1], static_cast<uint8_t>(u_code),
                  static_cast<size_t>(width / 2));
      std::memset(frame->data[2] + static_cast<size_t>(y) * frame->linesize[2], static_cast<uint8_t>(v_code),
                  static_cast<size_t>(width / 2));
    }
    return frame;
  }
  const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(format);
  const int shift = descriptor ? descriptor->comp[0].shift : 0;
  for (int y = 0; y < height; ++y) {
    uint8_t* row = frame->data[0] + static_cast<size_t>(y) * frame->linesize[0];
    for (int x = 0; x < width; ++x) store_sample(row, x, y_code, shift);
  }
  if (format == AV_PIX_FMT_P010LE) {
    for (int y = 0; y < height / 2; ++y) {
      uint8_t* row = frame->data[1] + static_cast<size_t>(y) * frame->linesize[1];
      for (int x = 0; x < width; ++x) store_sample(row, x, (x & 1) == 0 ? u_code : v_code, shift);
    }
  } else {
    for (int y = 0; y < height / 2; ++y) {
      uint8_t* u_row = frame->data[1] + static_cast<size_t>(y) * frame->linesize[1];
      uint8_t* v_row = frame->data[2] + static_cast<size_t>(y) * frame->linesize[2];
      for (int x = 0; x < width / 2; ++x) {
        store_sample(u_row, x, u_code, shift);
        store_sample(v_row, x, v_code, shift);
      }
    }
  }
  return frame;
}

inline const uint8_t* pixel(const bx::HdrThumbnailResult& result, int x, int y) {
  return result.bgra.data() + (static_cast<size_t>(y) * result.width + static_cast<size_t>(x)) * 4;
}

}  // namespace hdr_thumbnail_test

void test_hdr_thumbnail() {
  using namespace bx;
  using namespace hdr_thumbnail_test;

  constexpr int kWidth = 64;
  constexpr int kHeight = 32;
  constexpr int kNeutral = 512;

  const VideoColorInfo pq_limited =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl, ColorRange::limited);
  const VideoColorInfo pq_full =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl, ColorRange::full);
  const VideoColorInfo sdr_limited =
      facts(10, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709, ColorRange::limited);
  const VideoColorInfo untagged =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::unknown, ColorMatrix::bt2020_ncl, ColorRange::limited);

  const int white300_code = limited_y_code(hdr_pq_nits_to_signal(kHdrSdrWhiteNits));
  const int peak1000_code = limited_y_code(hdr_pq_nits_to_signal(kHdrNominalPeakNits));
  const double white300_signal = limited_signal(white300_code);
  const double peak1000_signal = limited_signal(peak1000_code);

  Bgra8 expected_white300;
  const bool expected_white300_ok = hdr_signal_to_sdr_bgra(
      {white300_signal, white300_signal, white300_signal}, ColorTransfer::pq, ColorPrimaries::bt2020,
      expected_white300);
  Bgra8 expected_peak1000;
  const bool expected_peak1000_ok = hdr_signal_to_sdr_bgra(
      {peak1000_signal, peak1000_signal, peak1000_signal}, ColorTransfer::pq, ColorPrimaries::bt2020,
      expected_peak1000);
  check(expected_white300_ok && expected_peak1000_ok &&
            expected_peak1000.r > expected_white300.r && expected_peak1000.r < 255,
        "HDR thumbnail test setup: pure helper gives 300-nit white and a brighter sub-255 1000-nit peak");

  for (const AVPixelFormat format : {AV_PIX_FMT_P010LE, AV_PIX_FMT_YUV420P10LE}) {
    const std::string label = format_name(format);
    const std::string prefix = "HDR thumbnail " + label + ": ";

    // (a) PQ code for 0 nits: limited black Y=64, neutral chroma 512, gives near-zero BGRA.
    AVFrame* black = make_frame(format, kWidth, kHeight, 64, kNeutral, kNeutral);
    HdrThumbnailResult black_result;
    if (black) black_result = hdr_frame_to_sdr_bgra(black, pq_limited, kWidth, kHeight);
    bool black_near_zero = black && black_result.status == HdrThumbnailStatus::converted &&
                           black_result.width == kWidth && black_result.height == kHeight &&
                           black_result.bgra.size() == static_cast<size_t>(kWidth) * kHeight * 4;
    if (black_near_zero) {
      for (int y = 0; y < kHeight && black_near_zero; ++y) {
        for (int x = 0; x < kWidth; ++x) {
          const uint8_t* p = pixel(black_result, x, y);
          if (p[0] > 2 || p[1] > 2 || p[2] > 2 || p[3] != 255) {
            black_near_zero = false;
            break;
          }
        }
      }
    }
    check(black_near_zero, (prefix + "PQ 0-nit black converts to near-zero opaque BGRA").c_str());
    if (black) av_frame_free(&black);

    // (b) PQ code for 300-nit SDR white matches the pure helper within +-2 per channel.
    AVFrame* white300 = make_frame(format, kWidth, kHeight, white300_code, kNeutral, kNeutral);
    HdrThumbnailResult white300_result;
    if (white300) white300_result = hdr_frame_to_sdr_bgra(white300, pq_limited, kWidth, kHeight);
    bool white300_matches = white300 && white300_result.status == HdrThumbnailStatus::converted &&
                            white300_result.width == kWidth && white300_result.height == kHeight &&
                            white300_result.bgra.size() == static_cast<size_t>(kWidth) * kHeight * 4;
    if (white300_matches) {
      for (int y = 0; y < kHeight && white300_matches; ++y) {
        for (int x = 0; x < kWidth; ++x) {
          const uint8_t* p = pixel(white300_result, x, y);
          if (!near_byte(p[0], expected_white300.b) || !near_byte(p[1], expected_white300.g) ||
              !near_byte(p[2], expected_white300.r) || p[3] != 255) {
            white300_matches = false;
            break;
          }
        }
      }
    }
    check(white300_matches, (prefix + "PQ 300-nit white matches the pure helper within +-2").c_str());

    // (d) Neutral input stays neutral: |R-G| and |G-B| are at most 2.
    bool neutral_ok = white300_matches;
    if (neutral_ok) {
      for (int y = 0; y < kHeight && neutral_ok; ++y) {
        for (int x = 0; x < kWidth; ++x) {
          const uint8_t* p = pixel(white300_result, x, y);
          const int r = p[2], g = p[1], b = p[0];
          if (std::abs(r - g) > 2 || std::abs(g - b) > 2) {
            neutral_ok = false;
            break;
          }
        }
      }
    }
    check(neutral_ok, (prefix + "neutral PQ input stays neutral within +-2").c_str());

    const int white300_center_r =
        white300_matches ? static_cast<int>(pixel(white300_result, kWidth / 2, kHeight / 2)[2]) : -1;

    // (c) 1000 nits is brighter than 300 nits and still below 255, monotone.
    AVFrame* peak1000 = make_frame(format, kWidth, kHeight, peak1000_code, kNeutral, kNeutral);
    HdrThumbnailResult peak1000_result;
    if (peak1000) peak1000_result = hdr_frame_to_sdr_bgra(peak1000, pq_limited, kWidth, kHeight);
    bool peak_ok = peak1000 && peak1000_result.status == HdrThumbnailStatus::converted &&
                   peak1000_result.width == kWidth && peak1000_result.height == kHeight;
    if (peak_ok) {
      const uint8_t* p = pixel(peak1000_result, kWidth / 2, kHeight / 2);
      const int r = p[2], g = p[1], b = p[0];
      peak_ok = white300_center_r >= 0 && r > white300_center_r && r < 255 && g == r && b == r &&
                near_byte(r, expected_peak1000.r) && p[3] == 255;
    }
    check(peak_ok, (prefix + "PQ 1000-nit peak is brighter than 300-nit white, below 255 and monotone").c_str());
    if (peak1000) av_frame_free(&peak1000);

    // (e) Full-range flag changes the result for the same code values.
    AVFrame* range_frame = make_frame(format, kWidth, kHeight, white300_code, kNeutral, kNeutral);
    HdrThumbnailResult full_result;
    if (range_frame) full_result = hdr_frame_to_sdr_bgra(range_frame, pq_full, kWidth, kHeight);
    bool full_differs = range_frame && white300_matches && full_result.status == HdrThumbnailStatus::converted &&
                        full_result.width == kWidth && full_result.height == kHeight;
    if (full_differs) {
      const uint8_t* full_p = pixel(full_result, kWidth / 2, kHeight / 2);
      const int full_r = full_p[2];
      const uint8_t* limited_p = pixel(white300_result, kWidth / 2, kHeight / 2);
      const int limited_r = limited_p[2];
      full_differs = full_r != limited_r && full_r < limited_r && full_p[3] == 255;
    }
    check(full_differs, (prefix + "full-range flag changes the result for the same code values").c_str());
    if (range_frame) av_frame_free(&range_frame);
    if (white300) av_frame_free(&white300);

    // (f) SDR stream color returns not_applicable with empty BGRA.
    AVFrame* sdr_frame = make_frame(format, kWidth, kHeight, white300_code, kNeutral, kNeutral);
    HdrThumbnailResult sdr_result;
    if (sdr_frame) sdr_result = hdr_frame_to_sdr_bgra(sdr_frame, sdr_limited, kWidth, kHeight);
    check(sdr_frame && sdr_result.status == HdrThumbnailStatus::not_applicable && sdr_result.bgra.empty(),
          (prefix + "SDR stream color returns not_applicable with empty BGRA").c_str());
    if (sdr_frame) av_frame_free(&sdr_frame);

    // (g) Untagged color facts return not_applicable; conflicting HDR facts return unsupported.
    AVFrame* untagged_frame = make_frame(format, kWidth, kHeight, white300_code, kNeutral, kNeutral);
    HdrThumbnailResult untagged_result;
    if (untagged_frame) untagged_result = hdr_frame_to_sdr_bgra(untagged_frame, untagged, kWidth, kHeight);
    check(untagged_frame && untagged_result.status == HdrThumbnailStatus::not_applicable &&
              untagged_result.bgra.empty(),
          (prefix + "untagged color facts return not_applicable with empty BGRA").c_str());
    if (untagged_frame) av_frame_free(&untagged_frame);

    AVFrame* conflict_frame = make_frame(format, kWidth, kHeight, white300_code, kNeutral, kNeutral);
    if (conflict_frame) conflict_frame->color_trc = AVCOL_TRC_BT709;
    HdrThumbnailResult conflict_result;
    if (conflict_frame) conflict_result = hdr_frame_to_sdr_bgra(conflict_frame, pq_limited, kWidth, kHeight);
    check(conflict_frame && conflict_result.status == HdrThumbnailStatus::unsupported &&
              conflict_result.bgra.empty() && !conflict_result.error.empty(),
          (prefix + "conflicting stream and frame color facts return unsupported with a reason").c_str());
    if (conflict_frame) av_frame_free(&conflict_frame);
  }

  // An 8-bit untagged frame keeps the existing SDR path.
  AVFrame* untagged8 = make_frame(AV_PIX_FMT_YUV420P, kWidth, kHeight, 128, 128, 128);
  const VideoColorInfo untagged8_color =
      facts(8, ColorPrimaries::unknown, ColorTransfer::unknown, ColorMatrix::unknown, ColorRange::unknown);
  HdrThumbnailResult untagged8_result;
  if (untagged8) untagged8_result = hdr_frame_to_sdr_bgra(untagged8, untagged8_color, kWidth, kHeight);
  check(untagged8 && untagged8_result.status == HdrThumbnailStatus::not_applicable &&
            untagged8_result.bgra.empty(),
        "HDR thumbnail 8-bit untagged frame returns not_applicable with empty BGRA");
  if (untagged8) av_frame_free(&untagged8);
}
