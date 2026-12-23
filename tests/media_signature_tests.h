// H5 pure stream-signature checks (src/engine/media_math.h): color metadata, mastering and
// content-light metadata, codec initialization, and the mixed-color join guard.
// Include after check() in tests/engine_tests.cpp and call test_media_signature() from main().
#pragma once

#include <cstdio>
#include <vector>

#include "../src/engine/media_math.h"

namespace media_signature_test {

inline bx::StreamSignature base_signature() {
  bx::StreamSignature signature;
  signature.codec_id = 27;  // AV_CODEC_ID_H264, as an int: the tests link no FFmpeg
  signature.width = 1920;
  signature.height = 1080;
  signature.pix_fmt = 190;  // NV12
  signature.frame_rate = {60, 1};
  signature.sample_rate = 48000;
  signature.channel_layout = 0x3;
  signature.time_base = {1, 60000};
  signature.audio_streams = 2;
  signature.profile = 100;  // High
  signature.level = 42;
  signature.codec_extradata = {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e};
  signature.color.bit_depth = 8;
  signature.color.primaries = bx::ColorPrimaries::bt709;
  signature.color.transfer = bx::ColorTransfer::bt709;
  signature.color.matrix = bx::ColorMatrix::bt709;
  signature.color.range = bx::ColorRange::limited;
  signature.chroma_location = 1;  // AVCHROMA_LOC_LEFT
  return signature;
}

inline bx::StreamSignature mastered_signature() {
  bx::StreamSignature signature = base_signature();
  signature.mastering.has_primaries = true;
  signature.mastering.has_luminance = true;
  signature.mastering.primaries[0][0] = {1, 2};
  signature.mastering.primaries[0][1] = {1, 3};
  signature.mastering.primaries[1][0] = {1, 4};
  signature.mastering.primaries[1][1] = {1, 5};
  signature.mastering.primaries[2][0] = {1, 6};
  signature.mastering.primaries[2][1] = {1, 7};
  signature.mastering.white_point[0] = {1, 8};
  signature.mastering.white_point[1] = {1, 9};
  signature.mastering.min_luminance = {0, 1};
  signature.mastering.max_luminance = {1000, 1};
  signature.content_light.present = true;
  signature.content_light.max_cll = 1000;
  signature.content_light.max_fall = 400;
  return signature;
}

}  // namespace media_signature_test

void test_media_signature() {
  using namespace bx;
  using namespace media_signature_test;

  const StreamSignature base = base_signature();
  check(streams_compatible(base, base), "an identical stream signature is compatible");
  check(streams_color_compatible(base, base) && first_stream_color_mismatch({base, base}) == 2,
        "identical color layouts have no color mismatch");

  // Existing SDR files may carry no color tags at all. Both missing must stay compatible, while a
  // missing tag is never silently equated with a known tag.
  StreamSignature legacy;
  legacy.codec_id = 27;
  legacy.width = 1920;
  legacy.height = 1080;
  legacy.pix_fmt = 190;
  legacy.frame_rate = {60, 1};
  legacy.sample_rate = 48000;
  legacy.channel_layout = 0x3;
  legacy.time_base = {1, 60000};
  legacy.audio_streams = 2;
  StreamSignature legacy_other = legacy;
  check(streams_compatible(legacy, legacy_other),
        "two signatures with no color tags preserve the existing compatible SDR behavior");
  StreamSignature untagged = base;
  untagged.color = VideoColorInfo{};
  untagged.chroma_location = 0;
  check(!streams_compatible(base, untagged) && !streams_color_compatible(base, untagged),
        "an untagged stream does not match a tagged color layout");

  const auto differs = [&](const char* label, const StreamSignature& left, const StreamSignature& right) {
    check(!streams_compatible(left, right) && !streams_color_compatible(left, right), label);
  };

  StreamSignature other = base;
  other.color.transfer = ColorTransfer::pq;
  differs("equal codec, size and pixel format with a PQ transfer is refused", base, other);
  other = base;
  other.color.transfer = ColorTransfer::hlg;
  differs("equal codec, size and pixel format with an HLG transfer is refused", base, other);
  other = base;
  other.color.primaries = ColorPrimaries::bt2020;
  differs("a different color primaries set is refused", base, other);
  other = base;
  other.color.matrix = ColorMatrix::bt2020_ncl;
  differs("a different color matrix is refused", base, other);
  other = base;
  other.color.range = ColorRange::full;
  differs("a different color range is refused", base, other);
  other = base;
  other.color.bit_depth = 10;
  differs("a different bit depth is refused", base, other);
  other = base;
  other.chroma_location = 6;  // AVCHROMA_LOC_TOPLEFT
  differs("a different chroma sample location is refused", base, other);

  // Unspecified fields match only unspecified, never a concrete value.
  other = base;
  other.color.transfer = ColorTransfer::unknown;
  differs("an unknown transfer does not match BT.709", base, other);
  other = base;
  other.color.primaries = ColorPrimaries::unknown;
  differs("unknown primaries do not match BT.709", base, other);
  other = base;
  other.color.matrix = ColorMatrix::unknown;
  differs("an unknown matrix does not match BT.709", base, other);
  other = base;
  other.color.range = ColorRange::unknown;
  differs("an unknown range does not match limited", base, other);
  other = base;
  other.color.bit_depth = 0;
  differs("an unknown bit depth does not match 8-bit", base, other);
  other = base;
  other.chroma_location = 0;
  differs("an unspecified chroma location does not match left", base, other);
  check(streams_compatible(untagged, untagged) && streams_color_compatible(untagged, untagged),
        "two signatures with every color field unspecified remain compatible");

  // Mastering display metadata and content-light metadata are part of the copy contract.
  const StreamSignature mastered = mastered_signature();
  check(streams_compatible(mastered, mastered) && streams_color_compatible(mastered, mastered),
        "the same mastering and content-light metadata are compatible");
  StreamSignature changed = mastered;
  changed.mastering.primaries[2][1] = {1, 11};
  differs("changed mastering primaries are refused", mastered, changed);
  changed = mastered;
  changed.mastering.white_point[0] = {1, 10};
  differs("a changed mastering white point is refused", mastered, changed);
  changed = mastered;
  changed.mastering.min_luminance = {5, 100};
  differs("changed mastering minimum luminance is refused", mastered, changed);
  changed = mastered;
  changed.mastering.max_luminance = {800, 1};
  differs("changed mastering maximum luminance is refused", mastered, changed);
  changed = mastered;
  changed.mastering.has_primaries = false;
  differs("missing mastering primaries do not match present primaries", mastered, changed);
  changed = mastered;
  changed.mastering.has_luminance = false;
  differs("missing mastering luminance do not match present luminance", mastered, changed);
  StreamSignature equivalent = mastered;
  equivalent.mastering.primaries[0][0] = {2, 4};
  equivalent.mastering.max_luminance = {2000, 2};
  check(streams_compatible(mastered, equivalent),
        "mastering rationals compare by value, not reduced spelling");
  changed = mastered;
  changed.content_light.max_cll = 1200;
  differs("changed content light level is refused", mastered, changed);
  changed = mastered;
  changed.content_light.max_fall = 300;
  differs("changed content fall level is refused", mastered, changed);
  changed = mastered;
  changed.content_light.present = false;
  differs("missing content-light metadata does not match present metadata", mastered, changed);
  StreamSignature zero_light = base;
  zero_light.content_light.present = true;
  check(streams_compatible(base, zero_light),
        "all-zero content-light values are the same as absent metadata");

  // Codec initialization: profile, level and copied sequence headers / extradata.
  other = base;
  other.codec_extradata.push_back(0x7f);
  check(!streams_compatible(base, other), "a different codec extradata header is refused");
  check(trailing_compatible_run({base, other}, false) == 1,
        "an ordinary join splits on a different sequence header");
  other = base;
  other.codec_extradata.clear();
  check(!streams_compatible(base, other), "missing codec extradata does not match present extradata");
  other = base;
  other.profile = 4;
  check(!streams_compatible(base, other), "a different codec profile is refused");
  other = base;
  other.level = 31;
  check(!streams_compatible(base, other), "a different codec level is refused");
  other = base;
  other.profile = -99;
  StreamSignature unknown_profile = base;
  unknown_profile.profile = -99;
  check(streams_compatible(other, unknown_profile),
        "two unknown codec profiles remain compatible");

  // Controller swaps change the frame rate and time base of one encoder. Rate tolerance still
  // compares color and profile, and never bypasses a color mismatch.
  StreamSignature half = base;
  half.frame_rate = {30, 1};
  half.time_base = {1, 30000};
  check(trailing_compatible_run({base, half}, false) == 1, "a plain copy splits at a frame-rate change");
  check(trailing_compatible_run({base, half}, true) == 0,
        "a rate-tolerant controller swap still joins across a frame-rate change");
  check(first_stream_color_mismatch({base, half}) == 2,
        "a frame-rate change with the same color has no color mismatch");

  StreamSignature hdr = base;
  hdr.color.bit_depth = 10;
  hdr.color.primaries = ColorPrimaries::bt2020;
  hdr.color.transfer = ColorTransfer::pq;
  hdr.color.matrix = ColorMatrix::bt2020_ncl;
  StreamSignature half_hdr = hdr;
  half_hdr.frame_rate = {30, 1};
  half_hdr.time_base = {1, 30000};
  check(trailing_compatible_run({base, hdr}, true) == 1,
        "rate tolerance does not join different transfer functions");
  check(trailing_compatible_run({base, half_hdr}, true) == 1,
        "rate tolerance does not join a lower-rate PQ chunk to an SDR chunk");
  const std::vector<StreamSignature> mixed = {base, base, half_hdr};
  check(first_stream_color_mismatch(mixed) < mixed.size(),
        "a color mismatch is found before a dropped-head or rate-tolerant tail fallback");
  check(first_stream_color_mismatch({}) == 0 && first_stream_color_mismatch({half}) == 1,
        "fewer than two signatures have no color mismatch");

  // Gap: a rate-only swap can rewrite level/timing bytes in the sequence header. Those are
  // tolerated only under rate_may_differ; an ordinary join checks them strictly. Color and codec
  // profile remain checked in both modes.
  other = base;
  other.frame_rate = {30, 1};
  other.time_base = {1, 30000};
  other.level = 31;
  other.codec_extradata.push_back(0x7f);
  check(!streams_compatible(base, other),
        "an ordinary join refuses changed codec initialization after a rate change");
  check(trailing_compatible_run({base, other}, true) == 0,
        "a rate-only controller swap tolerates timing-dependent header bytes (known gap)");
  StreamSignature different_profile = other;
  different_profile.profile = 4;
  check(trailing_compatible_run({base, different_profile}, true) == 1,
        "a rate-only swap still refuses another codec profile");
}
