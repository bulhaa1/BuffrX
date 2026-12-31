// Clip integrity: what the engine checks before it tells the user a clip is saved.
//
// The save path had a failure where a file appeared and was not a clip, so "the file exists" is not
// good enough to announce. This reads the container back and proves it holds a video track and at
// least one keyframe. That is not a decode — it is the strongest check possible without a decoder in
// the runtime (the pinned OBS release ships none) — and it is the check that would have caught the
// original defect.
#pragma once

#include <cstdint>
#include <string>

namespace bx {

struct ClipCheck {
  bool ok = false;
  std::string reason;  // why not, when ok is false
  int64_t bytes = 0;
  bool has_video_track = false;
  bool has_keyframe = false;
};

// Matroska (mkv) and MP4 (mp4, mov) are the containers the engine can write. An AVI from somewhere else is never `ok`, but its
// `has_video_track` says whether it can be shown.
ClipCheck check_clip_file(const std::string& path);

// True only for a small fragmented MP4 that declares a video track and has fragments, none of them video: a
// Timeline piece that was cut before its first picture. Anything larger, unreadable or unfamiliar is false.
bool mp4_video_missing(const std::string& path);
// A whole MP4 header with nothing after it: the writer opened the file and stopped before its first frame.
bool mp4_header_only(const std::string& path);

}  // namespace bx
