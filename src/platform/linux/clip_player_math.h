// The clip player's pure rules: seeks, letterboxing, frame timing, frame steps and looping. No FFmpeg, SDL or
// window is in here, so the checks in tests/engine_tests.cpp can hold them on any system. Times are milliseconds.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace bx::ui {

struct PlayerRect {
  double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
};

// A position inside the footage; a span that is not known yet parks at the start.
inline double clamp_seek_ms(double value_ms, double span_ms) {
  if (!std::isfinite(value_ms) || !std::isfinite(span_ms) || span_ms <= 0.0) return 0.0;
  return std::clamp(value_ms, 0.0, span_ms);
}

// The largest rectangle of the picture's shape that fits in the area, centred in it.
inline PlayerRect letterbox_rect(double x, double y, double w, double h, double picture_w, double picture_h) {
  if (!(w > 0.0) || !(h > 0.0) || !(picture_w > 0.0) || !(picture_h > 0.0)) return {x, y, 0.0, 0.0};
  const double scale = std::min(w / picture_w, h / picture_h);
  const double out_w = picture_w * scale, out_h = picture_h * scale;
  return {x + (w - out_w) * 0.5, y + (h - out_h) * 0.5, out_w, out_h};
}

// A frame is due once the clock reaches its presentation time. Half a millisecond absorbs clock rounding.
inline bool frame_is_due(double pts_ms, double clock_ms) { return pts_ms <= clock_ms + 0.5; }

// Whether the clock moves onto a picture and does not wait for it: a frame step always, and the first picture after a
// start, seek or loop when it lies past the clock. A first frame can start late (B-frames, imported files), and a
// stopped clock would never reach it.
inline bool frame_snaps(bool step, bool seek_result, double pts_ms, double clock_ms) {
  return step || (seek_result && !frame_is_due(pts_ms, clock_ms));
}

// The samples 4:2:0 chroma needs for this many luma samples: a last odd column or row has one of its own.
inline int chroma_size(int luma) { return (luma + 1) / 2; }

// When several queued frames are due at once, keep the newest and drop the older ones: the decoder fell behind.
inline std::size_t frames_to_drop(std::size_t due_count) { return due_count > 1 ? due_count - 1 : 0; }

// The frame a step of `delta` lands on in a sorted list of frame times. Variable frame times are why this looks
// at the list instead of adding a nominal frame duration. Before the first frame counts as the first, and both ends clamp.
inline double frame_step_target_ms(const std::vector<double>& times_ms, double current_ms, int delta) {
  if (times_ms.empty() || delta == 0) return current_ms;
  if (times_ms.size() == 1) return times_ms.front();
  constexpr double kToleranceMs = 0.5;
  const auto after = std::upper_bound(times_ms.begin(), times_ms.end(), current_ms + kToleranceMs);
  long index = static_cast<long>(after - times_ms.begin()) - 1;
  if (index < 0) return times_ms.front();
  const long count = static_cast<long>(times_ms.size());
  const long target = std::clamp(index + static_cast<long>(delta), 0L, count - 1);
  return times_ms[static_cast<std::size_t>(target)];
}

// Where playing wraps to at the end of a looping clip: the remainder inside the length, never negative.
inline double wrap_loop_ms(double position_ms, double duration_ms) {
  if (!(duration_ms > 0.0) || !std::isfinite(duration_ms) || !std::isfinite(position_ms)) return 0.0;
  double wrapped = std::fmod(position_ms, duration_ms);
  if (wrapped < 0.0) wrapped += duration_ms;
  return wrapped;
}

// FFmpeg's av_display_rotation_get returns the display matrix angle counterclockwise; the player needs the
// clockwise rotation (0, 90, 180 or 270 degrees) that turns the decoded picture upright.
inline int normalize_rotation_deg(double deg) {
  if (!std::isfinite(deg)) return 0;
  double turned = std::fmod(deg, 360.0);
  if (turned < 0.0) turned += 360.0;
  const int quarter = static_cast<int>(std::lround(turned / 90.0)) % 4;
  return ((4 - quarter) % 4) * 90;
}

struct ClipUvPoint {
  float u = 0.0f;
  float v = 0.0f;
};

struct ClipUvQuad {
  ClipUvPoint top_left;
  ClipUvPoint top_right;
  ClipUvPoint bottom_right;
  ClipUvPoint bottom_left;
};

// Texture coordinates for the four screen corners: rotating the UVs rotates the picture clockwise.
inline ClipUvQuad clip_rotation_uvs(int rotation_deg) {
  switch (((rotation_deg % 360) + 360) % 360) {
    case 90:
      return {{0.0f, 1.0f}, {0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}};
    case 180:
      return {{1.0f, 1.0f}, {0.0f, 1.0f}, {0.0f, 0.0f}, {1.0f, 0.0f}};
    case 270:
      return {{1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}, {0.0f, 0.0f}};
    default:
      return {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
  }
}

// A low-frame-rate clip still needs the panel tick often enough to keep the audio queue fed.
inline int clip_wait_cap_ms(int video_wait_ms, bool playing, bool has_audio) {
  if (!playing || !has_audio) return video_wait_ms;
  return std::min(video_wait_ms, 40);
}

}  // namespace bx::ui
