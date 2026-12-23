// H6 pure video color metadata cases (src/engine/media_color.h).
// Include after check() in tests/engine_tests.cpp and call test_media_color() from main().
#pragma once

#include <cstring>

#include "../src/engine/media_color.h"

namespace media_color_test {

struct Row {
  const char* name;
  int bit_depth;
  bx::ColorPrimaries primaries;
  bx::ColorTransfer transfer;
  bx::ColorMatrix matrix;
  bx::ColorRange range;
  bx::VideoColorClass expected;
};

inline bx::VideoColorInfo facts(int bit_depth, bx::ColorPrimaries primaries, bx::ColorTransfer transfer,
                                 bx::ColorMatrix matrix, bx::ColorRange range) {
  bx::VideoColorInfo info;
  info.bit_depth = bit_depth;
  info.primaries = primaries;
  info.transfer = transfer;
  info.matrix = matrix;
  info.range = range;
  return info;
}

template <typename T>
struct NameRow {
  const char* label;
  T value;
  const char* text;
};

inline bool same_name(const char* actual, const char* expected) {
  return actual && expected && std::strcmp(actual, expected) == 0;
}

}  // namespace media_color_test

void test_media_color() {
  using namespace bx;
  using namespace media_color_test;

  VideoColorInfo empty;
  check(empty.bit_depth == 0 && empty.primaries == ColorPrimaries::unknown &&
            empty.transfer == ColorTransfer::unknown && empty.matrix == ColorMatrix::unknown &&
            empty.range == ColorRange::unknown && empty.classification == VideoColorClass::ambiguous &&
            !empty.conflict,
        "default color facts are explicit unknowns, not SDR");

  const Row rows[] = {
      {"HDR10 PQ is classified PQ", 10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
       ColorRange::limited, VideoColorClass::pq},
      {"HLG is classified HLG", 10, ColorPrimaries::bt2020, ColorTransfer::hlg, ColorMatrix::bt2020_ncl,
       ColorRange::limited, VideoColorClass::hlg},
      {"8-bit SDR is classified SDR", 8, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709,
       ColorRange::limited, VideoColorClass::sdr},
      {"10-bit SDR stays SDR, not HDR", 10, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709,
       ColorRange::limited, VideoColorClass::sdr},
      {"10-bit BT.2020 with an SDR transfer is SDR", 10, ColorPrimaries::bt2020, ColorTransfer::bt709,
       ColorMatrix::bt2020_ncl, ColorRange::limited, VideoColorClass::sdr},
      {"BT.2020 primaries alone do not classify HDR", 10, ColorPrimaries::bt2020, ColorTransfer::unknown,
       ColorMatrix::unknown, ColorRange::unknown, VideoColorClass::ambiguous},
      {"10-bit depth alone does not classify HDR", 10, ColorPrimaries::unknown, ColorTransfer::unknown,
       ColorMatrix::unknown, ColorRange::unknown, VideoColorClass::ambiguous},
      {"missing tags are ambiguous", 0, ColorPrimaries::unknown, ColorTransfer::unknown, ColorMatrix::unknown,
       ColorRange::unknown, VideoColorClass::ambiguous},
      {"SDR transfer remains SDR while other tags are unknown", 8, ColorPrimaries::unknown, ColorTransfer::bt709,
       ColorMatrix::unknown, ColorRange::unknown, VideoColorClass::sdr},
      {"linear transfer is not assumed SDR", 16, ColorPrimaries::unknown, ColorTransfer::linear,
       ColorMatrix::unknown, ColorRange::unknown, VideoColorClass::ambiguous},
      {"RGB matrix with SDR transfer stays SDR", 8, ColorPrimaries::bt709, ColorTransfer::srgb, ColorMatrix::rgb,
       ColorRange::full, VideoColorClass::sdr},
  };
  for (const Row& row : rows) {
    const VideoColorInfo info = facts(row.bit_depth, row.primaries, row.transfer, row.matrix, row.range);
    check(classify_video_color(info) == row.expected, row.name);
  }

  VideoColorInfo marked = facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                                ColorRange::limited);
  marked.conflict = true;
  check(classify_video_color(marked) == VideoColorClass::ambiguous,
        "a marked conflict is ambiguous even when the tags say PQ");

  check(resolve_video_bit_depth(10, 8) == 10, "pixel descriptor depth wins over raw sample bits");
  check(resolve_video_bit_depth(0, 10) == 10, "raw sample bits fill an unknown pixel depth");
  check(resolve_video_bit_depth(0, 0) == 0 && resolve_video_bit_depth(-1, -1) == 0,
        "missing bit depth stays unknown");

  const VideoColorInfo pq = facts(10, ColorPrimaries::bt2020, ColorTransfer::pq, ColorMatrix::bt2020_ncl,
                                  ColorRange::limited);
  const VideoColorInfo same = merge_video_color(pq, pq);
  check(!same.conflict && same.classification == VideoColorClass::pq && same.bit_depth == 10 &&
            same.transfer == ColorTransfer::pq,
        "matching stream and frame facts remain a confirmed PQ signal");

  const VideoColorInfo unknown_stream;
  const VideoColorInfo filled = merge_video_color(unknown_stream, pq);
  check(!filled.conflict && filled.classification == VideoColorClass::pq && filled.bit_depth == 10 &&
            filled.primaries == ColorPrimaries::bt2020 && filled.transfer == ColorTransfer::pq &&
            filled.matrix == ColorMatrix::bt2020_ncl && filled.range == ColorRange::limited,
        "a decoded frame fills unknown stream tags without inventing a conflict");

  const VideoColorInfo hlg_frame = facts(10, ColorPrimaries::bt2020, ColorTransfer::hlg,
                                         ColorMatrix::bt2020_ncl, ColorRange::limited);
  const VideoColorInfo transfer_conflict = merge_video_color(pq, hlg_frame);
  check(transfer_conflict.conflict && transfer_conflict.classification == VideoColorClass::ambiguous &&
            transfer_conflict.transfer == ColorTransfer::hlg,
        "conflicting stream and frame transfers are ambiguous and prefer the frame fact");

  const VideoColorInfo sdr8 = facts(8, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709,
                                    ColorRange::limited);
  const VideoColorInfo sdr10 = facts(10, ColorPrimaries::bt709, ColorTransfer::bt709, ColorMatrix::bt709,
                                     ColorRange::limited);
  const VideoColorInfo depth_conflict = merge_video_color(sdr8, sdr10);
  check(depth_conflict.conflict && depth_conflict.classification == VideoColorClass::ambiguous &&
            depth_conflict.bit_depth == 10,
        "conflicting stream and frame bit depths are marked as a conflict");

  const VideoColorInfo primaries_conflict = merge_video_color(
      sdr10, facts(10, ColorPrimaries::bt2020, ColorTransfer::bt709, ColorMatrix::bt709, ColorRange::limited));
  check(primaries_conflict.conflict && primaries_conflict.classification == VideoColorClass::ambiguous &&
            primaries_conflict.primaries == ColorPrimaries::bt2020,
        "conflicting stream and frame primaries are marked as a conflict");

  VideoColorInfo partial = pq;
  partial.range = ColorRange::unknown;
  const VideoColorInfo frame_range = facts(0, ColorPrimaries::unknown, ColorTransfer::unknown,
                                           ColorMatrix::unknown, ColorRange::full);
  const VideoColorInfo range_merge = merge_video_color(partial, frame_range);
  check(!range_merge.conflict && range_merge.range == ColorRange::full && range_merge.transfer == ColorTransfer::pq &&
            range_merge.primaries == ColorPrimaries::bt2020 && range_merge.classification == VideoColorClass::pq,
        "an unknown stream field is filled from the frame while known fields are kept");

  VideoColorInfo frame_marked = pq;
  frame_marked.conflict = true;
  const VideoColorInfo conflict_kept = merge_video_color(unknown_stream, frame_marked);
  check(conflict_kept.conflict && conflict_kept.classification == VideoColorClass::ambiguous,
        "a conflict already marked on a frame fact is preserved");

  check(same_name(video_color_class_name(VideoColorClass::sdr), "sdr") &&
            same_name(video_color_class_name(VideoColorClass::pq), "pq") &&
            same_name(video_color_class_name(VideoColorClass::hlg), "hlg") &&
            same_name(video_color_class_name(VideoColorClass::ambiguous), "ambiguous"),
        "classification names are stable protocol strings");

  const NameRow<ColorPrimaries> primaries[] = {
      {"primary unknown is named", ColorPrimaries::unknown, "unknown"},
      {"primary bt709 is bt709", ColorPrimaries::bt709, "bt709"},
      {"primary bt2020 is bt2020", ColorPrimaries::bt2020, "bt2020"},
      {"primary bt601 525 uses FFmpeg smpte170m", ColorPrimaries::bt601_525, "smpte170m"},
      {"primary bt601 625 uses FFmpeg bt470bg", ColorPrimaries::bt601_625, "bt470bg"},
      {"primary bt470m is bt470m", ColorPrimaries::bt470m, "bt470m"},
      {"primary smpte240m is smpte240m", ColorPrimaries::smpte240m, "smpte240m"},
      {"primary film is film", ColorPrimaries::film, "film"},
      {"primary smpte428 is smpte428", ColorPrimaries::smpte428, "smpte428"},
      {"primary smpte431 is smpte431", ColorPrimaries::smpte431, "smpte431"},
      {"primary smpte432 is smpte432", ColorPrimaries::smpte432, "smpte432"},
      {"primary ebu3213 is ebu3213", ColorPrimaries::ebu3213, "ebu3213"},
  };
  for (const auto& row : primaries) check(same_name(color_primaries_name(row.value), row.text), row.label);

  const NameRow<ColorTransfer> transfers[] = {
      {"transfer unknown is named", ColorTransfer::unknown, "unknown"},
      {"transfer bt709 is bt709", ColorTransfer::bt709, "bt709"},
      {"transfer smpte170m is smpte170m", ColorTransfer::smpte170m, "smpte170m"},
      {"transfer smpte240m is smpte240m", ColorTransfer::smpte240m, "smpte240m"},
      {"transfer gamma22 uses FFmpeg bt470m", ColorTransfer::gamma22, "bt470m"},
      {"transfer gamma28 uses FFmpeg bt470bg", ColorTransfer::gamma28, "bt470bg"},
      {"transfer linear is linear", ColorTransfer::linear, "linear"},
      {"transfer log is log100", ColorTransfer::log, "log100"},
      {"transfer log sqrt is log316", ColorTransfer::log_sqrt, "log316"},
      {"transfer iec61966 2 4 is conventional", ColorTransfer::iec61966_2_4, "iec61966-2-4"},
      {"transfer bt1361 ecg is bt1361e", ColorTransfer::bt1361_ecg, "bt1361e"},
      {"transfer srgb is iec61966-2-1", ColorTransfer::srgb, "iec61966-2-1"},
      {"transfer bt2020 10 is bt2020-10", ColorTransfer::bt2020_10, "bt2020-10"},
      {"transfer bt2020 12 is bt2020-12", ColorTransfer::bt2020_12, "bt2020-12"},
      {"transfer pq is smpte2084", ColorTransfer::pq, "smpte2084"},
      {"transfer hlg is arib-std-b67", ColorTransfer::hlg, "arib-std-b67"},
      {"transfer smpte428 is smpte428", ColorTransfer::smpte428, "smpte428"},
      {"transfer vlog is vlog", ColorTransfer::vlog, "vlog"},
  };
  for (const auto& row : transfers) check(same_name(color_transfer_name(row.value), row.text), row.label);

  const NameRow<ColorMatrix> matrices[] = {
      {"matrix unknown is named", ColorMatrix::unknown, "unknown"},
      {"matrix rgb uses FFmpeg gbr", ColorMatrix::rgb, "gbr"},
      {"matrix bt709 is bt709", ColorMatrix::bt709, "bt709"},
      {"matrix bt601 525 uses smpte170m", ColorMatrix::bt601_525, "smpte170m"},
      {"matrix bt601 625 uses bt470bg", ColorMatrix::bt601_625, "bt470bg"},
      {"matrix fcc is fcc", ColorMatrix::fcc, "fcc"},
      {"matrix smpte240m is smpte240m", ColorMatrix::smpte240m, "smpte240m"},
      {"matrix ycgco is ycgco", ColorMatrix::ycgco, "ycgco"},
      {"matrix bt2020 ncl is bt2020nc", ColorMatrix::bt2020_ncl, "bt2020nc"},
      {"matrix bt2020 cl is bt2020c", ColorMatrix::bt2020_cl, "bt2020c"},
      {"matrix smpte2085 is smpte2085", ColorMatrix::smpte2085, "smpte2085"},
      {"matrix chroma derived ncl is conventional", ColorMatrix::chroma_derived_ncl, "chroma-derived-nc"},
      {"matrix chroma derived cl is conventional", ColorMatrix::chroma_derived_cl, "chroma-derived-c"},
      {"matrix ictcp is ictcp", ColorMatrix::ictcp, "ictcp"},
      {"matrix ipt c2 is conventional", ColorMatrix::ipt_c2, "ipt-c2"},
      {"matrix ycgco re is conventional", ColorMatrix::ycgco_re, "ycgco-re"},
      {"matrix ycgco ro is conventional", ColorMatrix::ycgco_ro, "ycgco-ro"},
  };
  for (const auto& row : matrices) check(same_name(color_matrix_name(row.value), row.text), row.label);

  check(same_name(color_range_name(ColorRange::unknown), "unknown") &&
            same_name(color_range_name(ColorRange::limited), "limited") &&
            same_name(color_range_name(ColorRange::full), "full"),
        "range names use unknown, limited and full");

  check(same_name(color_primaries_name(static_cast<ColorPrimaries>(999)), "unknown") &&
            same_name(color_transfer_name(static_cast<ColorTransfer>(999)), "unknown") &&
            same_name(color_matrix_name(static_cast<ColorMatrix>(999)), "unknown") &&
            same_name(color_range_name(static_cast<ColorRange>(999)), "unknown") &&
            same_name(video_color_class_name(static_cast<VideoColorClass>(999)), "ambiguous"),
        "invalid values fall back to stable unknown names");
}
