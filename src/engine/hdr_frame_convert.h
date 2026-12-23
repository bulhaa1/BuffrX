// Lane C: fast HDR-to-SDR frame conversion for export. A decoded 10-bit PQ or HLG frame becomes
// limited-range BT.709 YUV420P, using the same math as hdr_tonemap.h. PQ uses two lookup tables
// (per-channel PQ+Reinhard and linear-to-sRGB) to keep a 1440p export frame cheap; HLG has its own
// three, because its OOTF depends on the pixel's luma. Any other mix takes the exact per-pixel helper.
// The caller owns media_lock().
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "hdr_tonemap.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace bx {

// 16-bit PQ code -> linear BT.2020 after St2084 EOTF, 10000/300 scaling and OBS Reinhard.
inline const std::array<float, 65536>& hdr_pq_code_lut() {
  static const std::array<float, 65536> table = [] {
    std::array<float, 65536> values{};
    const double scale = kPqMaxNits / kHdrSdrWhiteNits;
    for (int code = 0; code < 65536; ++code) {
      values[static_cast<size_t>(code)] = static_cast<float>(
          hdr_tonemap_detail::reinhard_channel(hdr_st2084_eotf(code / 65535.0) * scale));
    }
    return values;
  }();
  return table;
}

// linear [0,1] -> sRGB-encoded 8-bit byte, round half up, as hdr_linear_to_srgb_byte.
inline const std::array<uint8_t, 65536>& hdr_srgb_byte_lut() {
  static const std::array<uint8_t, 65536> table = [] {
    std::array<uint8_t, 65536> values{};
    for (int step = 0; step < 65536; ++step) {
      values[static_cast<size_t>(step)] = hdr_linear_to_srgb_byte(step / 65535.0);
    }
    return values;
  }();
  return table;
}

inline uint8_t hdr_linear_lut_byte(double linear) {
  const double clamped = hdr_clamp01(linear);
  const int index = static_cast<int>(clamped * 65535.0 + 0.5);
  return hdr_srgb_byte_lut()[static_cast<size_t>(index > 65535 ? 65535 : index)];
}

// The separable PQ path for one 16-bit RGB signal triple: LUT_A, the BT.2020 -> BT.709 matrix,
// then LUT_B. Exposed so the tests can compare it against hdr_signal_to_sdr_bgra directly.
inline void hdr_pq_lut_to_srgb8(uint16_t r16, uint16_t g16, uint16_t b16, uint8_t& r, uint8_t& g,
                                uint8_t& b) {
  const auto& pq = hdr_pq_code_lut();
  const float lr = pq[r16];
  const float lg = pq[g16];
  const float lb = pq[b16];
  const double out_r = 1.6604910021084345 * lr - 0.58764113878854951 * lg - 0.072849863319884883 * lb;
  const double out_g = -0.12455047452159074 * lr + 1.1328998971259603 * lg - 0.0083494226043694768 * lb;
  const double out_b = -0.018150763354905303 * lr - 0.10057889800800739 * lg + 1.1187296613629127 * lb;
  r = hdr_linear_lut_byte(out_r);
  g = hdr_linear_lut_byte(out_g);
  b = hdr_linear_lut_byte(out_b);
}

// The HLG path's tables: 16-bit code -> scene light, luma -> its OOTF gain, display light -> OBS Reinhard. The last two are
// read at the square root of the value, which keeps the dark end as exact as the bright one.
struct HdrHlgLuts {
  static constexpr double kMaxLight = kHdrNominalPeakNits / kHdrSdrWhiteNits;
  std::array<float, 65536> scene{};
  std::array<float, 65536> gain{};
  std::array<float, 65536> tone{};
  HdrHlgLuts() {
    for (int step = 0; step < 65536; ++step) {
      const double u = step / 65535.0;
      const auto index = static_cast<size_t>(step);
      scene[index] = static_cast<float>(hdr_hlg_inverse_oetf(u));
      gain[index] = static_cast<float>(std::pow(u * u, 0.2));
      tone[index] = static_cast<float>(hdr_tonemap_detail::reinhard_channel(u * u * kMaxLight));
    }
  }
};

inline const HdrHlgLuts& hdr_hlg_luts() {
  static const HdrHlgLuts tables;
  return tables;
}

// One BT.2020 HLG signal triple, the same steps as hdr_signal_to_sdr_bgra.
inline void hdr_hlg_lut_to_srgb8(const HdrHlgLuts& hlg, uint16_t r16, uint16_t g16, uint16_t b16, uint8_t& r, uint8_t& g,
                                 uint8_t& b) {
  const auto at = [](float value) { return static_cast<size_t>(std::sqrt(std::clamp(value, 0.0f, 1.0f)) * 65535.0f + 0.5f); };
  const float sr = hlg.scene[r16];
  const float sg = hlg.scene[g16];
  const float sb = hlg.scene[b16];
  const float gain = hlg.gain[at(0.2627f * sr + 0.678f * sg + 0.0593f * sb)];
  const Rgb sdr = hdr_rec2020_to_rec709({hlg.tone[at(sr * gain)], hlg.tone[at(sg * gain)], hlg.tone[at(sb * gain)]});
  r = hdr_linear_lut_byte(sdr.r);
  g = hdr_linear_lut_byte(sdr.g);
  b = hdr_linear_lut_byte(sdr.b);
}

class HdrToSdrConverter {
 public:
  HdrToSdrConverter() = default;
  ~HdrToSdrConverter() { release(); }
  HdrToSdrConverter(const HdrToSdrConverter&) = delete;
  HdrToSdrConverter& operator=(const HdrToSdrConverter&) = delete;

  // Refuses anything that is not a 10-bit PQ or HLG frame with a usable colour layout.
  bool init(int width, int height, AVPixelFormat input_format, const VideoColorInfo& stream_color,
            std::string& error);
  // Converts one software frame to AV_PIX_FMT_YUV420P, BT.709 limited, keeping its pts.
  bool convert(const AVFrame* in, AVFrame* out_yuv420p, std::string& error);

 private:
  void release();
  SwsContext* scaler(AVPixelFormat from, AVPixelFormat to) const;
  bool map_rows(int first, int last) const;

  int width_ = 0;
  int height_ = 0;
  AVPixelFormat input_format_ = AV_PIX_FMT_NONE;
  VideoColorInfo stream_color_;
  ColorTransfer transfer_ = ColorTransfer::unknown;
  ColorPrimaries primaries_ = ColorPrimaries::unknown;
  bool source_full_range_ = false;
  bool pq_lut_path_ = false;
  bool hlg_lut_path_ = false;
  SwsContext* to_rgba64_ = nullptr;
  SwsContext* to_yuv420p_ = nullptr;
  AVFrame* rgba64_ = nullptr;
  AVFrame* rgba8_ = nullptr;
};

// How many threads one frame's mapping is spread over. Half the machine at most: a game may be running.
inline int hdr_convert_threads() {
  return static_cast<int>(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u));
}

// libswscale spreads its own work over slices when it is asked before it is initialised.
inline SwsContext* HdrToSdrConverter::scaler(AVPixelFormat from, AVPixelFormat to) const {
  SwsContext* context = sws_alloc_context();
  if (!context) return nullptr;
  av_opt_set_int(context, "srcw", width_, 0);
  av_opt_set_int(context, "srch", height_, 0);
  av_opt_set_pixel_fmt(context, "src_format", from, 0);
  av_opt_set_int(context, "dstw", width_, 0);
  av_opt_set_int(context, "dsth", height_, 0);
  av_opt_set_pixel_fmt(context, "dst_format", to, 0);
  av_opt_set_int(context, "sws_flags", SWS_BILINEAR, 0);
  av_opt_set_int(context, "threads", hdr_convert_threads(), 0);
  if (sws_init_context(context, nullptr, nullptr) < 0) {
    sws_freeContext(context);
    return nullptr;
  }
  return context;
}

inline void HdrToSdrConverter::release() {
  av_frame_free(&rgba64_);
  av_frame_free(&rgba8_);
  sws_freeContext(to_rgba64_);
  to_rgba64_ = nullptr;
  sws_freeContext(to_yuv420p_);
  to_yuv420p_ = nullptr;
  width_ = 0;
  height_ = 0;
  input_format_ = AV_PIX_FMT_NONE;
  transfer_ = ColorTransfer::unknown;
  primaries_ = ColorPrimaries::unknown;
  source_full_range_ = false;
  pq_lut_path_ = false;
  hlg_lut_path_ = false;
}

inline bool HdrToSdrConverter::init(int width, int height, AVPixelFormat input_format,
                                    const VideoColorInfo& stream_color, std::string& error) {
  release();
  error.clear();
  if (width <= 0 || height <= 0) {
    error = "the HDR frame size is invalid";
    return false;
  }
  if (input_format != AV_PIX_FMT_P010LE && input_format != AV_PIX_FMT_YUV420P10LE) {
    error = "only 10-bit P010LE or YUV420P10LE HDR frames can be converted";
    return false;
  }
  VideoColorInfo decoded;
  decoded.bit_depth = 10;
  decoded.classification = classify_video_color(decoded);
  const HdrConversionPlan plan = plan_hdr_to_sdr(stream_color, decoded);
  if (plan.decision == HdrConversionDecision::not_applicable) {
    error = "the input is not HDR";
    return false;
  }
  if (plan.decision != HdrConversionDecision::convert) {
    error = plan.reason && plan.reason[0] ? plan.reason : "the HDR color facts are unsupported";
    return false;
  }
  if (plan.matrix == ColorMatrix::rgb) {
    error = "the HDR color matrix disagrees with the 10-bit YUV pixel format";
    return false;
  }

  width_ = width;
  height_ = height;
  input_format_ = input_format;
  stream_color_ = stream_color;
  transfer_ = plan.transfer;
  primaries_ = plan.primaries;
  source_full_range_ = plan.source_full_range;
  pq_lut_path_ = plan.transfer == ColorTransfer::pq && plan.primaries == ColorPrimaries::bt2020;
  hlg_lut_path_ = plan.transfer == ColorTransfer::hlg && plan.primaries == ColorPrimaries::bt2020;

  const int matrix_cs = plan.matrix == ColorMatrix::bt2020_ncl ? SWS_CS_BT2020 : SWS_CS_ITU709;
  to_rgba64_ = scaler(input_format_, AV_PIX_FMT_RGBA64LE);
  if (!to_rgba64_) {
    release();
    error = "the HDR frame could not be scaled to 16-bit RGB";
    return false;
  }
  if (sws_setColorspaceDetails(to_rgba64_, sws_getCoefficients(matrix_cs), source_full_range_ ? 1 : 0,
                               sws_getCoefficients(SWS_CS_ITU709), 1, 0, 1 << 16, 1 << 16) < 0) {
    release();
    error = "the HDR color matrix and source range could not be configured";
    return false;
  }
  to_yuv420p_ = scaler(AV_PIX_FMT_RGBA, AV_PIX_FMT_YUV420P);
  if (!to_yuv420p_) {
    release();
    error = "the SDR frame could not be converted to YUV420P";
    return false;
  }
  if (sws_setColorspaceDetails(to_yuv420p_, sws_getCoefficients(SWS_CS_ITU709), 1,
                               sws_getCoefficients(SWS_CS_ITU709), 0, 0, 1 << 16, 1 << 16) < 0) {
    release();
    error = "the SDR BT.709 limited output could not be configured";
    return false;
  }

  rgba64_ = av_frame_alloc();
  rgba8_ = av_frame_alloc();
  if (!rgba64_ || !rgba8_) {
    release();
    error = "out of memory staging the HDR conversion frames";
    return false;
  }
  rgba64_->format = AV_PIX_FMT_RGBA64LE;
  rgba64_->width = width_;
  rgba64_->height = height_;
  if (av_frame_get_buffer(rgba64_, 32) < 0) {
    release();
    error = "out of memory allocating the 16-bit RGB frame";
    return false;
  }
  rgba8_->format = AV_PIX_FMT_RGBA;
  rgba8_->width = width_;
  rgba8_->height = height_;
  if (av_frame_get_buffer(rgba8_, 32) < 0) {
    release();
    error = "out of memory allocating the 8-bit RGB frame";
    return false;
  }
  return true;
}

// Rows first..last of the 16-bit picture to the 8-bit one. False when a pixel's transfer has no conversion.
inline bool HdrToSdrConverter::map_rows(int first, int last) const {
  for (int y = first; y < last; ++y) {
    const uint8_t* source_row = rgba64_->data[0] + static_cast<size_t>(y) * rgba64_->linesize[0];
    uint8_t* destination_row = rgba8_->data[0] + static_cast<size_t>(y) * rgba8_->linesize[0];
    if (pq_lut_path_) {
      const auto& pq = hdr_pq_code_lut();
      const auto& srgb = hdr_srgb_byte_lut();
      for (int x = 0; x < width_; ++x) {
        // AV_PIX_FMT_RGBA64LE is packed little-endian 16:16:16:16 R, G, B, A.
        const uint16_t* packed =
            reinterpret_cast<const uint16_t*>(source_row) + static_cast<size_t>(x) * 4;
        const float lr = pq[packed[0]];
        const float lg = pq[packed[1]];
        const float lb = pq[packed[2]];
        const double linear_r = 1.6604910021084345 * lr - 0.58764113878854951 * lg -
                                0.072849863319884883 * lb;
        const double linear_g = -0.12455047452159074 * lr + 1.1328998971259603 * lg -
                                0.0083494226043694768 * lb;
        const double linear_b = -0.018150763354905303 * lr - 0.10057889800800739 * lg +
                                1.1187296613629127 * lb;
        const int ir = static_cast<int>(hdr_clamp01(linear_r) * 65535.0 + 0.5);
        const int ig = static_cast<int>(hdr_clamp01(linear_g) * 65535.0 + 0.5);
        const int ib = static_cast<int>(hdr_clamp01(linear_b) * 65535.0 + 0.5);
        uint8_t* destination = destination_row + static_cast<size_t>(x) * 4;
        destination[0] = srgb[static_cast<size_t>(ir > 65535 ? 65535 : ir)];
        destination[1] = srgb[static_cast<size_t>(ig > 65535 ? 65535 : ig)];
        destination[2] = srgb[static_cast<size_t>(ib > 65535 ? 65535 : ib)];
        destination[3] = 255;
      }
    } else if (hlg_lut_path_) {
      const HdrHlgLuts& hlg = hdr_hlg_luts();
      const uint16_t* packed = reinterpret_cast<const uint16_t*>(source_row);
      uint8_t* destination = destination_row;
      for (int x = 0; x < width_; ++x, packed += 4, destination += 4) {
        hdr_hlg_lut_to_srgb8(hlg, packed[0], packed[1], packed[2], destination[0], destination[1], destination[2]);
        destination[3] = 255;
      }
    } else {
      for (int x = 0; x < width_; ++x) {
        const uint16_t* packed =
            reinterpret_cast<const uint16_t*>(source_row) + static_cast<size_t>(x) * 4;
        Bgra8 converted;
        if (!hdr_signal_to_sdr_bgra(
                {packed[0] / 65535.0, packed[1] / 65535.0, packed[2] / 65535.0}, transfer_,
                primaries_, converted)) {
          return false;
        }
        uint8_t* destination = destination_row + static_cast<size_t>(x) * 4;
        destination[0] = converted.r;
        destination[1] = converted.g;
        destination[2] = converted.b;
        destination[3] = 255;
      }
    }
  }
  return true;
}

inline bool HdrToSdrConverter::convert(const AVFrame* in, AVFrame* out_yuv420p, std::string& error) {
  if (!in || !out_yuv420p) {
    error = "no input or output frame";
    return false;
  }
  if (!to_rgba64_ || !to_yuv420p_ || !rgba64_ || !rgba8_) {
    error = "the HDR converter is not initialized";
    return false;
  }
  if (!in->data[0]) {
    error = "the HDR frame has no usable pixels";
    return false;
  }
  if (in->width != width_ || in->height != height_ || in->format != static_cast<int>(input_format_)) {
    error = "the HDR frame does not match the converter's size or pixel format";
    return false;
  }
  const HdrConversionPlan plan = plan_hdr_to_sdr(stream_color_, media_color_from_frame(in));
  if (plan.decision != HdrConversionDecision::convert) {
    error = plan.reason && plan.reason[0] ? plan.reason : "the HDR frame color facts are unsupported";
    return false;
  }

  if (sws_scale_frame(to_rgba64_, rgba64_, in) < 0) {
    error = "the HDR frame could not be converted to 16-bit RGB";
    return false;
  }

  std::atomic<bool> mapped{true};
  std::vector<std::thread> helpers;
  const int parts = std::clamp(height_ / 64, 1, hdr_convert_threads());
  const auto part = [&](int index) {
    if (!map_rows(height_ * index / parts, height_ * (index + 1) / parts)) mapped = false;
  };
  for (int index = 1; index < parts; ++index) helpers.emplace_back(part, index);
  part(0);
  for (std::thread& helper : helpers) helper.join();
  if (!mapped) {
    error = "the HDR pixel transfer could not be converted";
    return false;
  }

  if (out_yuv420p->format != AV_PIX_FMT_YUV420P || out_yuv420p->width != width_ ||
      out_yuv420p->height != height_ || !out_yuv420p->buf[0]) {
    av_frame_unref(out_yuv420p);
    out_yuv420p->format = AV_PIX_FMT_YUV420P;
    out_yuv420p->width = width_;
    out_yuv420p->height = height_;
    if (av_frame_get_buffer(out_yuv420p, 32) < 0) {
      error = "out of memory allocating the SDR output frame";
      return false;
    }
  } else if (av_frame_make_writable(out_yuv420p) < 0) {
    error = "the SDR output frame could not be written";
    return false;
  }
  if (sws_scale_frame(to_yuv420p_, out_yuv420p, rgba8_) < 0) {
    error = "the SDR frame could not be converted to YUV420P";
    return false;
  }
  out_yuv420p->pts = in->pts;
  out_yuv420p->duration = in->duration;
  out_yuv420p->color_range = AVCOL_RANGE_MPEG;
  out_yuv420p->colorspace = AVCOL_SPC_BT709;
  out_yuv420p->color_primaries = AVCOL_PRI_BT709;
  out_yuv420p->color_trc = AVCOL_TRC_BT709;
  return true;
}

}  // namespace bx
