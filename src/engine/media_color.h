// Video color facts reported by media probes. Classification is pure so the engine tests can
// check it without FFmpeg; extraction from codecpar/pixel descriptors lives in media.cpp.
// Codecpar tags are what FFmpeg reports, not an independent bitstream verification.
#pragma once

struct AVCodecParameters;
struct AVFrame;

namespace bx {

enum class ColorPrimaries {
  unknown,
  bt709,
  bt2020,
  bt601_525,
  bt601_625,
  bt470m,
  smpte240m,
  film,
  smpte428,
  smpte431,
  smpte432,
  ebu3213,
};

enum class ColorTransfer {
  unknown,
  bt709,
  smpte170m,
  smpte240m,
  gamma22,
  gamma28,
  linear,
  log,
  log_sqrt,
  iec61966_2_4,
  bt1361_ecg,
  srgb,
  bt2020_10,
  bt2020_12,
  pq,
  hlg,
  smpte428,
  vlog,
};

enum class ColorMatrix {
  unknown,
  rgb,
  bt709,
  bt601_525,
  bt601_625,
  fcc,
  smpte240m,
  ycgco,
  bt2020_ncl,
  bt2020_cl,
  smpte2085,
  chroma_derived_ncl,
  chroma_derived_cl,
  ictcp,
  ipt_c2,
  ycgco_re,
  ycgco_ro,
};

enum class ColorRange { unknown, limited, full };

// Dynamic-range classification only; primaries, matrix, bit depth and range stay explicit
// fields of their own. Missing or conflicting transfer information is ambiguous, not SDR.
enum class VideoColorClass { sdr, pq, hlg, ambiguous };

struct VideoColorInfo {
  int bit_depth = 0;  // bits per component; 0 when unknown
  ColorPrimaries primaries = ColorPrimaries::unknown;
  ColorTransfer transfer = ColorTransfer::unknown;
  ColorMatrix matrix = ColorMatrix::unknown;
  ColorRange range = ColorRange::unknown;
  VideoColorClass classification = VideoColorClass::ambiguous;
  bool conflict = false;  // stream tags and decoded frame facts disagree
};

// A video whose probe classified it as PQ or HLG is HDR. SDR and ambiguous/conflicting colour are not.
inline bool video_color_is_hdr(const VideoColorInfo& color) {
  return color.classification == VideoColorClass::pq || color.classification == VideoColorClass::hlg;
}

// Protocol strings: conventional FFmpeg names where FFmpeg defines them, with "limited"/"full"
// for range and "ambiguous" for a classification that is unresolved or conflicting.
inline const char* video_color_class_name(VideoColorClass value) {
  switch (value) {
    case VideoColorClass::sdr:
      return "sdr";
    case VideoColorClass::pq:
      return "pq";
    case VideoColorClass::hlg:
      return "hlg";
    case VideoColorClass::ambiguous:
      return "ambiguous";
  }
  return "ambiguous";
}

inline const char* color_primaries_name(ColorPrimaries value) {
  switch (value) {
    case ColorPrimaries::unknown:
      return "unknown";
    case ColorPrimaries::bt709:
      return "bt709";
    case ColorPrimaries::bt2020:
      return "bt2020";
    case ColorPrimaries::bt601_525:
      return "smpte170m";
    case ColorPrimaries::bt601_625:
      return "bt470bg";
    case ColorPrimaries::bt470m:
      return "bt470m";
    case ColorPrimaries::smpte240m:
      return "smpte240m";
    case ColorPrimaries::film:
      return "film";
    case ColorPrimaries::smpte428:
      return "smpte428";
    case ColorPrimaries::smpte431:
      return "smpte431";
    case ColorPrimaries::smpte432:
      return "smpte432";
    case ColorPrimaries::ebu3213:
      return "ebu3213";
  }
  return "unknown";
}

inline const char* color_transfer_name(ColorTransfer value) {
  switch (value) {
    case ColorTransfer::unknown:
      return "unknown";
    case ColorTransfer::bt709:
      return "bt709";
    case ColorTransfer::smpte170m:
      return "smpte170m";
    case ColorTransfer::smpte240m:
      return "smpte240m";
    case ColorTransfer::gamma22:
      return "bt470m";
    case ColorTransfer::gamma28:
      return "bt470bg";
    case ColorTransfer::linear:
      return "linear";
    case ColorTransfer::log:
      return "log100";
    case ColorTransfer::log_sqrt:
      return "log316";
    case ColorTransfer::iec61966_2_4:
      return "iec61966-2-4";
    case ColorTransfer::bt1361_ecg:
      return "bt1361e";
    case ColorTransfer::srgb:
      return "iec61966-2-1";
    case ColorTransfer::bt2020_10:
      return "bt2020-10";
    case ColorTransfer::bt2020_12:
      return "bt2020-12";
    case ColorTransfer::pq:
      return "smpte2084";
    case ColorTransfer::hlg:
      return "arib-std-b67";
    case ColorTransfer::smpte428:
      return "smpte428";
    case ColorTransfer::vlog:
      return "vlog";
  }
  return "unknown";
}

inline const char* color_matrix_name(ColorMatrix value) {
  switch (value) {
    case ColorMatrix::unknown:
      return "unknown";
    case ColorMatrix::rgb:
      return "gbr";
    case ColorMatrix::bt709:
      return "bt709";
    case ColorMatrix::bt601_525:
      return "smpte170m";
    case ColorMatrix::bt601_625:
      return "bt470bg";
    case ColorMatrix::fcc:
      return "fcc";
    case ColorMatrix::smpte240m:
      return "smpte240m";
    case ColorMatrix::ycgco:
      return "ycgco";
    case ColorMatrix::bt2020_ncl:
      return "bt2020nc";
    case ColorMatrix::bt2020_cl:
      return "bt2020c";
    case ColorMatrix::smpte2085:
      return "smpte2085";
    case ColorMatrix::chroma_derived_ncl:
      return "chroma-derived-nc";
    case ColorMatrix::chroma_derived_cl:
      return "chroma-derived-c";
    case ColorMatrix::ictcp:
      return "ictcp";
    case ColorMatrix::ipt_c2:
      return "ipt-c2";
    case ColorMatrix::ycgco_re:
      return "ycgco-re";
    case ColorMatrix::ycgco_ro:
      return "ycgco-ro";
  }
  return "unknown";
}

inline const char* color_range_name(ColorRange value) {
  switch (value) {
    case ColorRange::unknown:
      return "unknown";
    case ColorRange::limited:
      return "limited";
    case ColorRange::full:
      return "full";
  }
  return "unknown";
}

inline int resolve_video_bit_depth(int pixel_format_depth, int raw_sample_bits) {
  if (pixel_format_depth > 0) return pixel_format_depth;
  return raw_sample_bits > 0 ? raw_sample_bits : 0;
}

inline bool color_transfer_is_sdr(ColorTransfer transfer) {
  switch (transfer) {
    case ColorTransfer::bt709:
    case ColorTransfer::smpte170m:
    case ColorTransfer::smpte240m:
    case ColorTransfer::gamma22:
    case ColorTransfer::gamma28:
    case ColorTransfer::iec61966_2_4:
    case ColorTransfer::bt1361_ecg:
    case ColorTransfer::srgb:
    case ColorTransfer::bt2020_10:
    case ColorTransfer::bt2020_12:
      return true;
    case ColorTransfer::unknown:
    case ColorTransfer::linear:
    case ColorTransfer::log:
    case ColorTransfer::log_sqrt:
    case ColorTransfer::pq:
    case ColorTransfer::hlg:
    case ColorTransfer::smpte428:
    case ColorTransfer::vlog:
      return false;
  }
  return false;
}

inline VideoColorClass classify_video_color(const VideoColorInfo& color) {
  if (color.conflict) return VideoColorClass::ambiguous;
  if (color.transfer == ColorTransfer::pq) return VideoColorClass::pq;
  if (color.transfer == ColorTransfer::hlg) return VideoColorClass::hlg;
  if (color_transfer_is_sdr(color.transfer)) return VideoColorClass::sdr;
  return VideoColorClass::ambiguous;
}

namespace media_color_detail {

template <typename T>
inline void merge_color_fact(T& target, T source, bool& conflict) {
  if (source == T::unknown) return;
  if (target != T::unknown && target != source) conflict = true;
  target = source;
}

}  // namespace media_color_detail

// Stream tags are the base. A decoded frame fills unknown fields; when both are known and
// disagree, the frame fact wins and `conflict` marks the result ambiguous.
inline VideoColorInfo merge_video_color(const VideoColorInfo& stream, const VideoColorInfo& frame) {
  VideoColorInfo merged = stream;
  merged.conflict = stream.conflict || frame.conflict;
  if (frame.bit_depth > 0) {
    if (merged.bit_depth > 0 && merged.bit_depth != frame.bit_depth) merged.conflict = true;
    merged.bit_depth = frame.bit_depth;
  }
  media_color_detail::merge_color_fact(merged.primaries, frame.primaries, merged.conflict);
  media_color_detail::merge_color_fact(merged.transfer, frame.transfer, merged.conflict);
  media_color_detail::merge_color_fact(merged.matrix, frame.matrix, merged.conflict);
  media_color_detail::merge_color_fact(merged.range, frame.range, merged.conflict);
  merged.classification = classify_video_color(merged);
  return merged;
}

// Reports what FFmpeg's stream parameters and pixel-format descriptor state; no decode is run
// here and the tags are not independently verified against the bitstream.
VideoColorInfo media_color_from_codecpar(const AVCodecParameters* parameters);

// Facts from one decoded frame, for callers that already decoded a first frame.
VideoColorInfo media_color_from_frame(const AVFrame* frame);

}  // namespace bx
