// H6 inline FFmpeg helper for the media.cpp thumbnail/preview decode path.
// It performs no file IO or decoding and adds no library: the caller owns media_lock(), the decoded
// AVFrame and the decoded stream color facts. SDR frames return not_applicable so the existing SDR
// scaling path stays untouched. Confirmed compatible HDR is scaled with the explicit source matrix
// and range into full-range 16-bit RGBA64LE, then linearized, tone-mapped once and encoded to
// 8-bit SDR BGRA. Unsafe/conflicting HDR returns an explicit unsupported/error result.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "hdr_tonemap.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace bx {

enum class HdrThumbnailStatus {
  converted,       // result.bgra holds width * height * 4 SDR BGRA bytes
  not_applicable,  // confirmed SDR; caller uses the existing SDR decode/scale path
  unsupported,     // unsafe/conflicting or unsupported HDR; error explains why
  error,           // FFmpeg allocation, scale or color configuration failed
};

struct HdrThumbnailResult {
  HdrThumbnailStatus status = HdrThumbnailStatus::not_applicable;
  std::string error;
  VideoColorInfo color;  // merged stream + decoded facts used by the decision
  int width = 0;
  int height = 0;
  std::vector<uint8_t> bgra;
};

// `stream_color` comes from the stream probe (media_color_from_codecpar or equivalent).
// `frame` supplies the decoded frame facts through media_color_from_frame(frame) and its pixels.
// `out_width` and `out_height` are the thumbnail target size (e.g. from thumbnail_size()).
// Only a converted result allocates BGRA output; for every other status `bgra` is empty.
inline HdrThumbnailResult hdr_frame_to_sdr_bgra(const AVFrame* frame, const VideoColorInfo& stream_color,
                                                int out_width, int out_height) {
  HdrThumbnailResult result;
  if (!frame) {
    result.status = HdrThumbnailStatus::error;
    result.error = "no decoded frame";
    return result;
  }
  if (frame->width <= 0 || frame->height <= 0 || !frame->data[0]) {
    result.status = HdrThumbnailStatus::error;
    result.error = "the decoded frame has no usable pixels";
    return result;
  }
  if (out_width <= 0 || out_height <= 0) {
    result.status = HdrThumbnailStatus::error;
    result.error = "the thumbnail target size is invalid";
    return result;
  }

  const VideoColorInfo frame_color = media_color_from_frame(frame);
  const HdrConversionPlan plan = plan_hdr_to_sdr(stream_color, frame_color);
  result.color = plan.color;
  if (plan.decision == HdrConversionDecision::not_applicable) {
    result.status = HdrThumbnailStatus::not_applicable;
    return result;
  }
  if (plan.decision == HdrConversionDecision::unsupported) {
    result.status = HdrThumbnailStatus::unsupported;
    result.error = plan.reason;
    return result;
  }

  const AVPixelFormat format = static_cast<AVPixelFormat>(frame->format);
  const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(format);
  if (!descriptor || (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0) {
    result.status = HdrThumbnailStatus::error;
    result.error = "the HDR frame is not a software pixel format";
    return result;
  }
  if (descriptor->nb_components < 3) {
    result.status = HdrThumbnailStatus::unsupported;
    result.error = "the HDR pixel format is not three-component";
    return result;
  }
  const bool rgb_format = (descriptor->flags & AV_PIX_FMT_FLAG_RGB) != 0;
  if ((plan.matrix == ColorMatrix::rgb) != rgb_format) {
    result.status = HdrThumbnailStatus::unsupported;
    result.error = "the HDR color matrix fact disagrees with the decoded pixel format";
    return result;
  }

  // Explicit YUV matrix from the facts; BT.2020 non-constant luminance uses swscale's BT.2020
  // coefficients. Full-range 16-bit RGBA output means range/matrix conversion finishes before
  // any transfer-function processing in hdr_tonemap.h.
  const int matrix_cs =
      plan.matrix == ColorMatrix::bt2020_ncl ? SWS_CS_BT2020 : SWS_CS_ITU709;
  const int* source_coefficients = sws_getCoefficients(matrix_cs);
  const int* destination_coefficients = sws_getCoefficients(SWS_CS_ITU709);
  SwsContext* scaler =
      sws_getContext(frame->width, frame->height, format, out_width, out_height, AV_PIX_FMT_RGBA64LE,
                     SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (!scaler) {
    result.status = HdrThumbnailStatus::error;
    result.error = "the HDR frame could not be scaled to 16-bit RGB";
    return result;
  }

  const int configured =
      sws_setColorspaceDetails(scaler, source_coefficients, plan.source_full_range ? 1 : 0,
                               destination_coefficients, 1, 0, 1 << 16, 1 << 16);
  if (configured < 0) {
    sws_freeContext(scaler);
    result.status = HdrThumbnailStatus::error;
    result.error = "the HDR color matrix and source range could not be configured";
    return result;
  }

  AVFrame* high_precision = av_frame_alloc();
  if (!high_precision) {
    sws_freeContext(scaler);
    result.status = HdrThumbnailStatus::error;
    result.error = "out of memory staging the 16-bit RGB frame";
    return result;
  }
  high_precision->format = AV_PIX_FMT_RGBA64LE;
  high_precision->width = out_width;
  high_precision->height = out_height;
  if (av_frame_get_buffer(high_precision, 32) < 0) {
    av_frame_free(&high_precision);
    sws_freeContext(scaler);
    result.status = HdrThumbnailStatus::error;
    result.error = "out of memory allocating the 16-bit RGB frame";
    return result;
  }

  const int scaled_rows = sws_scale(scaler, frame->data, frame->linesize, 0, frame->height,
                                    high_precision->data, high_precision->linesize);
  sws_freeContext(scaler);
  scaler = nullptr;
  const int stride = high_precision->linesize[0];
  if (scaled_rows != out_height || stride <= 0) {
    av_frame_free(&high_precision);
    result.status = HdrThumbnailStatus::error;
    result.error = "the HDR frame could not be converted to 16-bit RGB";
    return result;
  }

  const size_t pixel_count = static_cast<size_t>(out_width) * static_cast<size_t>(out_height);
  result.bgra.assign(pixel_count * 4, 0);
  for (int y = 0; y < out_height; ++y) {
    const uint8_t* source_row = high_precision->data[0] + static_cast<size_t>(y) * stride;
    uint8_t* destination_row = result.bgra.data() + static_cast<size_t>(y) * out_width * 4;
    for (int x = 0; x < out_width; ++x) {
      // AV_PIX_FMT_RGBA64LE is packed little-endian 16:16:16:16 R, G, B, A.
      const uint8_t* packed = source_row + static_cast<size_t>(x) * 8;
      const uint16_t r16 = static_cast<uint16_t>(packed[0] | (packed[1] << 8));
      const uint16_t g16 = static_cast<uint16_t>(packed[2] | (packed[3] << 8));
      const uint16_t b16 = static_cast<uint16_t>(packed[4] | (packed[5] << 8));
      Bgra8 converted;
      if (!hdr_signal_to_sdr_bgra({r16 / 65535.0, g16 / 65535.0, b16 / 65535.0}, plan.transfer,
                                  plan.primaries, converted)) {
        av_frame_free(&high_precision);
        result.bgra.clear();
        result.status = HdrThumbnailStatus::error;
        result.error = "the HDR pixel transfer could not be converted";
        return result;
      }
      uint8_t* destination = destination_row + static_cast<size_t>(x) * 4;
      destination[0] = converted.b;
      destination[1] = converted.g;
      destination[2] = converted.r;
      destination[3] = converted.a;
    }
  }

  av_frame_free(&high_precision);
  result.status = HdrThumbnailStatus::converted;
  result.width = out_width;
  result.height = out_height;
  return result;
}

}  // namespace bx
