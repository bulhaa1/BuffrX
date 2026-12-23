// Lane C: real swscale frame conversion for export (src/engine/hdr_frame_convert.h); runs in buffrx-hdr-thumbnail-tests.
// Include after check(); call test_hdr_frame_convert() from main().
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/engine/hdr_frame_convert.h"

namespace hdr_frame_convert_test {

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

inline int limited_y_code(double signal) {
  const double clamped = signal < 0.0 ? 0.0 : (signal > 1.0 ? 1.0 : signal);
  return 64 + static_cast<int>(std::lround(clamped * (940.0 - 64.0)));
}

inline double limited_signal(int code) { return (code - 64.0) / (940.0 - 64.0); }

inline void store_sample(uint8_t* row, int index, int code, int shift) {
  const uint16_t value = static_cast<uint16_t>(code << shift);
  row[index * 2] = static_cast<uint8_t>(value & 0xff);
  row[index * 2 + 1] = static_cast<uint8_t>(value >> 8);
}

inline AVFrame* make_hdr_frame(AVPixelFormat format, int width, int height, int y_code, int u_code,
                               int v_code) {
  AVFrame* frame = av_frame_alloc();
  if (!frame) return nullptr;
  frame->format = format;
  frame->width = width;
  frame->height = height;
  if (av_frame_get_buffer(frame, 32) < 0) {
    av_frame_free(&frame);
    return nullptr;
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

inline int y_at(const AVFrame* frame, int x, int y) {
  return frame->data[0][static_cast<size_t>(y) * frame->linesize[0] + static_cast<size_t>(x)];
}

inline int uv_at(const AVFrame* frame, int plane, int x, int y) {
  return frame->data[plane][static_cast<size_t>(y) * frame->linesize[plane] + static_cast<size_t>(x)];
}

}  // namespace hdr_frame_convert_test

inline void test_hdr_frame_convert() {
  using namespace bx;
  using namespace hdr_frame_convert_test;

  const VideoColorInfo pq_limited =
      facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl, ColorRange::limited);
  const VideoColorInfo sdr_limited =
      facts(10, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709, ColorRange::limited);

  // (a) The PQ lookup-table path matches the exact helper within one code per channel.
  {
    const std::vector<uint16_t> codes = {0,     1,     16,    64,    256,   1024,  2048,  4096,
                                         8192,  12288, 16384, 24576, 28672, 32768, 36864, 40960,
                                         45056, 49152, 53248, 57344, 61440, 63488, 65000, 65535};
    const std::vector<std::array<uint16_t, 3>> colours = {
        {65535, 65535, 65535}, {0, 0, 0},         {65535, 0, 0},         {0, 65535, 0},
        {0, 0, 65535},         {65535, 65535, 0}, {0, 65535, 65535},     {65535, 0, 65535},
        {30000, 10000, 5000},  {10000, 30000, 20000}, {5000, 20000, 30000}};
    int worst = 0;
    for (uint16_t code : codes) {
      for (const auto& rgb : colours) {
        uint8_t r = 0, g = 0, b = 0;
        hdr_pq_lut_to_srgb8(rgb[0], rgb[1], rgb[2], r, g, b);
        Bgra8 exact;
        hdr_signal_to_sdr_bgra({rgb[0] / 65535.0, rgb[1] / 65535.0, rgb[2] / 65535.0},
                               ColorTransfer::pq, ColorPrimaries::bt2020, exact);
        worst = std::max(worst, std::abs(static_cast<int>(r) - static_cast<int>(exact.r)));
        worst = std::max(worst, std::abs(static_cast<int>(g) - static_cast<int>(exact.g)));
        worst = std::max(worst, std::abs(static_cast<int>(b) - static_cast<int>(exact.b)));
      }
      uint8_t r = 0, g = 0, b = 0;
      hdr_pq_lut_to_srgb8(code, code, code, r, g, b);
      Bgra8 exact;
      hdr_signal_to_sdr_bgra({code / 65535.0, code / 65535.0, code / 65535.0}, ColorTransfer::pq,
                             ColorPrimaries::bt2020, exact);
      worst = std::max(worst, std::abs(static_cast<int>(r) - static_cast<int>(exact.r)));
      worst = std::max(worst, std::abs(static_cast<int>(g) - static_cast<int>(exact.g)));
      worst = std::max(worst, std::abs(static_cast<int>(b) - static_cast<int>(exact.b)));
    }
    check(worst <= 1, "HDR frame convert: PQ LUT path matches hdr_signal_to_sdr_bgra within 1 code");
  }

  // (a2) The same for HLG, over a grid of every channel mix with extra steps near black.
  {
    int worst = 0;
    const int steps[] = {0, 1, 40, 300, 900, 2000, 4000, 8000, 14000, 20000, 28000, 32767, 32768, 40000, 47000, 54000, 60000, 65535};
    for (int red : steps) {
      for (int green : steps) {
        for (int blue : steps) {
          uint8_t r = 0, g = 0, b = 0;
          hdr_hlg_lut_to_srgb8(hdr_hlg_luts(), static_cast<uint16_t>(red), static_cast<uint16_t>(green), static_cast<uint16_t>(blue), r, g, b);
          Bgra8 exact;
          hdr_signal_to_sdr_bgra({red / 65535.0, green / 65535.0, blue / 65535.0}, ColorTransfer::hlg, ColorPrimaries::bt2020, exact);
          worst = std::max({worst, std::abs(r - exact.r), std::abs(g - exact.g), std::abs(b - exact.b)});
        }
      }
    }
    check(worst <= 1, "HDR frame convert: HLG tables match hdr_signal_to_sdr_bgra within 1 code");
  }

  // (b) Neutral PQ patches at 0, 80, 300 and 1000 nits give BT.709 limited Y consistent with the
  // thumbnail's neutral sRGB result, and stay neutral in U/V.
  for (const AVPixelFormat format : {AV_PIX_FMT_P010LE, AV_PIX_FMT_YUV420P10LE}) {
    const char* label = format == AV_PIX_FMT_P010LE ? "P010LE" : "YUV420P10LE";
    HdrToSdrConverter converter;
    std::string error;
    const bool initialized = converter.init(64, 32, format, pq_limited, error);
    check(initialized, (std::string("HDR frame convert ") + label + ": init accepts 10-bit PQ").c_str());
    if (!initialized) continue;
    int previous_y = -1;
    bool neutral_ok = true;
    bool monotone_ok = true;
    bool range_ok = true;
    const int levels[] = {0, 80, 300, 1000};
    for (int nits : levels) {
      const double signal = hdr_pq_nits_to_signal(nits);
      const int code = limited_y_code(signal);
      AVFrame* frame = make_hdr_frame(format, 64, 32, code, 512, 512);
      AVFrame* out = av_frame_alloc();
      std::string convert_error;
      const bool converted = frame && out && converter.convert(frame, out, convert_error);
      if (!converted) {
        check(false, (std::string("HDR frame convert ") + label + ": neutral patch converts").c_str());
        av_frame_free(&frame);
        av_frame_free(&out);
        neutral_ok = false;
        break;
      }
      const double actual_signal = limited_signal(code);
      Bgra8 expected;
      hdr_signal_to_sdr_bgra({actual_signal, actual_signal, actual_signal}, ColorTransfer::pq,
                             ColorPrimaries::bt2020, expected);
      const int expected_y =
          16 + static_cast<int>(std::lround(expected.r / 255.0 * (235.0 - 16.0)));
      const int y = y_at(out, 32, 16);
      const int u = uv_at(out, 1, 16, 8);
      const int v = uv_at(out, 2, 16, 8);
      if (std::abs(y - expected_y) > 3 || std::abs(u - 128) > 3 || std::abs(v - 128) > 3) {
        neutral_ok = false;
        std::printf("  HDR frame convert %s %d nits: y=%d expected=%d u=%d v=%d\n", label, nits, y,
                    expected_y, u, v);
      }
      if (previous_y >= 0 && y <= previous_y) monotone_ok = false;
      if (y < 16 || y > 235) range_ok = false;
      previous_y = y;
      av_frame_free(&frame);
      av_frame_free(&out);
    }
    check(neutral_ok, (std::string("HDR frame convert ") + label +
                       ": neutral PQ patches match the thumbnail result within 3")
                          .c_str());
    check(monotone_ok && range_ok,
          (std::string("HDR frame convert ") + label +
           ": 0 < 80 < 300 < 1000 nits stay monotone and within limited range")
              .c_str());
  }

  // A tall frame is mapped in bands on several threads: every row must have been written.
  {
    HdrToSdrConverter converter;
    std::string error;
    AVFrame* frame = make_hdr_frame(AV_PIX_FMT_P010LE, 64, 1080, 512, 512, 512);
    AVFrame* out = av_frame_alloc();
    bool even = converter.init(64, 1080, AV_PIX_FMT_P010LE, pq_limited, error) && converter.convert(frame, out, error);
    for (int row = 0; even && row < 1080; ++row) even = y_at(out, 32, row) == y_at(out, 32, 0);
    check(even && y_at(out, 32, 0) > 16, "HDR frame convert: every row of a tall frame is mapped");
    av_frame_free(&frame);
    av_frame_free(&out);
  }

  // (c) Output frame format, size, colour tags and pts.
  {
    HdrToSdrConverter converter;
    std::string error;
    const bool initialized = converter.init(64, 32, AV_PIX_FMT_P010LE, pq_limited, error);
    AVFrame* frame = make_hdr_frame(AV_PIX_FMT_P010LE, 64, 32, 512, 512, 512);
    AVFrame* out = av_frame_alloc();
    bool converted = false;
    if (initialized && frame && out) {
      frame->pts = 424242;
      converted = converter.convert(frame, out, error);
    }
    check(initialized && converted && out && out->format == AV_PIX_FMT_YUV420P &&
              out->width == 64 && out->height == 32 && out->pts == 424242 &&
              out->color_range == AVCOL_RANGE_MPEG && out->colorspace == AVCOL_SPC_BT709 &&
              out->color_primaries == AVCOL_PRI_BT709 && out->color_trc == AVCOL_TRC_BT709,
          "HDR frame convert: output is limited BT.709 YUV420P with size and pts preserved");
    av_frame_free(&frame);
    av_frame_free(&out);
  }

  // (d) Refusal of SDR frames and formats that are not 10-bit PQ/HLG.
  {
    HdrToSdrConverter converter;
    std::string error;
    const bool sdr_refused =
        !converter.init(64, 32, AV_PIX_FMT_P010LE, sdr_limited, error) && !error.empty();
    check(sdr_refused, "HDR frame convert: an SDR stream is refused with a reason");
    std::string format_error;
    const bool format_refused =
        !converter.init(64, 32, AV_PIX_FMT_YUV420P, pq_limited, format_error) &&
        !format_error.empty();
    check(format_refused, "HDR frame convert: an 8-bit pixel format is refused with a reason");
  }

  // HLG takes its own tables and still yields a SDR frame.
  {
    const VideoColorInfo hlg_limited =
        facts(10, ColorPrimaries::bt2020, ColorTransfer::hlg, ColorMatrix::bt2020_ncl, ColorRange::limited);
    HdrToSdrConverter converter;
    std::string error;
    const bool initialized = converter.init(64, 32, AV_PIX_FMT_P010LE, hlg_limited, error);
    AVFrame* frame = make_hdr_frame(AV_PIX_FMT_P010LE, 64, 32, limited_y_code(0.75), 512, 512);
    AVFrame* out = av_frame_alloc();
    bool converted = false;
    if (initialized && frame && out) converted = converter.convert(frame, out, error);
    check(initialized && converted && out && out->format == AV_PIX_FMT_YUV420P &&
              y_at(out, 32, 16) >= 16 && y_at(out, 32, 16) <= 235,
          "HDR frame convert: HLG frames convert");
    av_frame_free(&frame);
    av_frame_free(&out);
  }

  // Informational: one 2560x1440 PQ frame through the whole converter. Not a pass/fail check.
  {
    HdrToSdrConverter converter;
    std::string error;
    AVFrame* frame = make_hdr_frame(AV_PIX_FMT_P010LE, 2560, 1440, 512, 512, 512);
    AVFrame* out = av_frame_alloc();
    if (frame && out && converter.init(2560, 1440, AV_PIX_FMT_P010LE, pq_limited, error)) {
      const auto started = std::chrono::steady_clock::now();
      const bool converted = converter.convert(frame, out, error);
      const auto finished = std::chrono::steady_clock::now();
      const double ms = std::chrono::duration<double, std::milli>(finished - started).count();
      if (converted) std::printf("HDR->SDR 2560x1440 PQ frame: %.2f ms\n", ms);
    }
    av_frame_free(&frame);
    av_frame_free(&out);
  }
}
