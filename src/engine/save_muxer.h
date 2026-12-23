// Fast start for saved replay clips: an MP4/MOV whose `moov` box sits before `mdat` starts playing before the
// whole file has downloaded, which is what a shared clip needs. The person's own muxer settings always win.
// Room for the index is reserved at the start of the file and filled in at the end. Never `+faststart`: FFmpeg then moves the
// index by reading the file back, while obs-ffmpeg-mux's own writer thread still holds the last of it, and the clip lost its
// final frames (12 of 12 saves of a still screen, 2026-12-21; browsers stop there with a decode error).
// Pure rule (no Windows, no libobs), checked in tests/ring_save_tests.cpp.
#pragma once

#include <cstddef>
#include <string>

namespace bx {

// `packets` is how many the save writes. One takes at most 45 bytes of index (stts 8, ctts 8, stsz 4, stsc 12, co64 8, stss 4,
// sdtp 1); the rest of the reserve is for the track headers. Too little room fails the save, so this is a bound, not a guess.
inline std::string save_muxer_settings(const std::string& container, const std::string& user_settings, size_t packets) {
  if (!user_settings.empty()) return user_settings;
  if (container == "mp4" || container == "mov") return "moov_size=" + std::to_string(packets * 48 + 65536);
  return "";
}

}  // namespace bx
