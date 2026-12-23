// Video color fact extraction from FFmpeg stream parameters and decoded frames.
#include "media_color.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

namespace bx {
namespace {

ColorPrimaries color_primaries_from_av(enum AVColorPrimaries value) {
  switch (value) {
    case AVCOL_PRI_BT709:
      return ColorPrimaries::bt709;
    case AVCOL_PRI_BT2020:
      return ColorPrimaries::bt2020;
    case AVCOL_PRI_SMPTE170M:
      return ColorPrimaries::bt601_525;
    case AVCOL_PRI_BT470BG:
      return ColorPrimaries::bt601_625;
    case AVCOL_PRI_BT470M:
      return ColorPrimaries::bt470m;
    case AVCOL_PRI_SMPTE240M:
      return ColorPrimaries::smpte240m;
    case AVCOL_PRI_FILM:
      return ColorPrimaries::film;
    case AVCOL_PRI_SMPTE428:
      return ColorPrimaries::smpte428;
    case AVCOL_PRI_SMPTE431:
      return ColorPrimaries::smpte431;
    case AVCOL_PRI_SMPTE432:
      return ColorPrimaries::smpte432;
    case AVCOL_PRI_EBU3213:
      return ColorPrimaries::ebu3213;
    default:
      return ColorPrimaries::unknown;
  }
}

ColorTransfer color_transfer_from_av(enum AVColorTransferCharacteristic value) {
  switch (value) {
    case AVCOL_TRC_BT709:
      return ColorTransfer::bt709;
    case AVCOL_TRC_SMPTE170M:
      return ColorTransfer::smpte170m;
    case AVCOL_TRC_SMPTE240M:
      return ColorTransfer::smpte240m;
    case AVCOL_TRC_GAMMA22:
      return ColorTransfer::gamma22;
    case AVCOL_TRC_GAMMA28:
      return ColorTransfer::gamma28;
    case AVCOL_TRC_LINEAR:
      return ColorTransfer::linear;
    case AVCOL_TRC_LOG:
      return ColorTransfer::log;
    case AVCOL_TRC_LOG_SQRT:
      return ColorTransfer::log_sqrt;
    case AVCOL_TRC_IEC61966_2_4:
      return ColorTransfer::iec61966_2_4;
    case AVCOL_TRC_BT1361_ECG:
      return ColorTransfer::bt1361_ecg;
    case AVCOL_TRC_IEC61966_2_1:
      return ColorTransfer::srgb;
    case AVCOL_TRC_BT2020_10:
      return ColorTransfer::bt2020_10;
    case AVCOL_TRC_BT2020_12:
      return ColorTransfer::bt2020_12;
    case AVCOL_TRC_SMPTE2084:
      return ColorTransfer::pq;
    case AVCOL_TRC_ARIB_STD_B67:
      return ColorTransfer::hlg;
    case AVCOL_TRC_SMPTE428:
      return ColorTransfer::smpte428;
    case AVCOL_TRC_V_LOG:
      return ColorTransfer::vlog;
    default:
      return ColorTransfer::unknown;
  }
}

ColorMatrix color_matrix_from_av(enum AVColorSpace value) {
  switch (value) {
    case AVCOL_SPC_RGB:
      return ColorMatrix::rgb;
    case AVCOL_SPC_BT709:
      return ColorMatrix::bt709;
    case AVCOL_SPC_SMPTE170M:
      return ColorMatrix::bt601_525;
    case AVCOL_SPC_BT470BG:
      return ColorMatrix::bt601_625;
    case AVCOL_SPC_FCC:
      return ColorMatrix::fcc;
    case AVCOL_SPC_SMPTE240M:
      return ColorMatrix::smpte240m;
    case AVCOL_SPC_YCGCO:
      return ColorMatrix::ycgco;
    case AVCOL_SPC_BT2020_NCL:
      return ColorMatrix::bt2020_ncl;
    case AVCOL_SPC_BT2020_CL:
      return ColorMatrix::bt2020_cl;
    case AVCOL_SPC_SMPTE2085:
      return ColorMatrix::smpte2085;
    case AVCOL_SPC_CHROMA_DERIVED_NCL:
      return ColorMatrix::chroma_derived_ncl;
    case AVCOL_SPC_CHROMA_DERIVED_CL:
      return ColorMatrix::chroma_derived_cl;
    case AVCOL_SPC_ICTCP:
      return ColorMatrix::ictcp;
    case AVCOL_SPC_IPT_C2:
      return ColorMatrix::ipt_c2;
    case AVCOL_SPC_YCGCO_RE:
      return ColorMatrix::ycgco_re;
    case AVCOL_SPC_YCGCO_RO:
      return ColorMatrix::ycgco_ro;
    default:
      return ColorMatrix::unknown;
  }
}

ColorRange color_range_from_av(enum AVColorRange value) {
  switch (value) {
    case AVCOL_RANGE_MPEG:
      return ColorRange::limited;
    case AVCOL_RANGE_JPEG:
      return ColorRange::full;
    default:
      return ColorRange::unknown;
  }
}

int pixel_format_depth(int format) {
  if (format == AV_PIX_FMT_NONE) return 0;
  const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(format));
  if (!descriptor || descriptor->nb_components == 0) return 0;
  int depth = 0;
  for (int i = 0; i < descriptor->nb_components; ++i) {
    if (descriptor->comp[i].depth > depth) depth = descriptor->comp[i].depth;
  }
  return depth;
}

}  // namespace

VideoColorInfo media_color_from_codecpar(const AVCodecParameters* parameters) {
  VideoColorInfo color;
  if (parameters) {
    color.bit_depth =
        resolve_video_bit_depth(pixel_format_depth(parameters->format), parameters->bits_per_raw_sample);
    color.primaries = color_primaries_from_av(parameters->color_primaries);
    color.transfer = color_transfer_from_av(parameters->color_trc);
    color.matrix = color_matrix_from_av(parameters->color_space);
    color.range = color_range_from_av(parameters->color_range);
  }
  color.classification = classify_video_color(color);
  return color;
}

VideoColorInfo media_color_from_frame(const AVFrame* frame) {
  VideoColorInfo color;
  if (frame) {
    color.bit_depth = resolve_video_bit_depth(pixel_format_depth(frame->format), 0);
    color.primaries = color_primaries_from_av(frame->color_primaries);
    color.transfer = color_transfer_from_av(frame->color_trc);
    color.matrix = color_matrix_from_av(frame->colorspace);
    color.range = color_range_from_av(frame->color_range);
  }
  color.classification = classify_video_color(color);
  return color;
}

}  // namespace bx
