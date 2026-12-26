// Screenshots: one frame of the capture source, converted and written as PNG or JPEG.
//
// The frame comes from libobs as NV12 on the CPU (a rare, explicit copy — screenshots are user
// initiated, not per-frame), and the encoder is the one the system or the engine already has:
// WIC on Windows, FFmpeg on Linux.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct obs_source;

namespace bx {

// One rendered frame, copied into memory the caller owns outright. `capture_screenshot_pixels`
// fills it under the graphics lock; everything after that (the encode, filing, the clipboard)
// needs no libobs state and must not hold the engine lock while it runs.
struct CapturedScreenshot {
  std::vector<uint8_t> bgra;
  uint32_t width = 0;
  uint32_t height = 0;
  std::string path;
  bool jpeg = false;
};

// Renders the source into a texture, stages it down and copies the pixels out. No file work.
bool capture_screenshot_pixels(obs_source* source, CapturedScreenshot& shot, std::string& error);

// Encodes a captured frame to its path. A failed encode leaves no file behind.
bool write_captured_screenshot(const CapturedScreenshot& shot, std::string& error);

// Captures the source's current frame and writes it to `path`. Returns false with a reason on
// failure; a missing file is never left behind.
bool write_screenshot(obs_source* source, const std::string& path, bool jpeg, std::string& error);

// Encodes a BGRA buffer. Exposed because the editor reuses it for frame previews.
bool encode_image(const uint8_t* bgra, int width, int height, const std::string& path, bool jpeg,
                      std::string& error);

}  // namespace bx
