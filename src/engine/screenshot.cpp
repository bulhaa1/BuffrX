#include "screenshot.h"

#include <obs.h>

#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "../shared/log.h"

namespace bx {
bool capture_screenshot_pixels(obs_source* source, CapturedScreenshot& shot, std::string& error) {
  if (!source) {
    error = "no capture source";
    return false;
  }
  const uint32_t width = obs_source_get_width(source);
  const uint32_t height = obs_source_get_height(source);
  if (width == 0 || height == 0) {
    error = "the capture source has no frame yet";
    return false;
  }

  std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4);
  bool captured = false;

  // One GPU pass: render the source into a texture, stage it down to CPU memory, copy it out. The
  // copy is the only readback in the product and it happens once per user-initiated screenshot.
  BX_LOG_INFO("screenshot: entering graphics (%ux%u)", width, height);
  obs_enter_graphics();
  BX_LOG_INFO("screenshot: graphics entered");
  gs_texrender_t* texrender = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
  gs_stagesurf_t* stagesurface = nullptr;
  if (texrender) {
    gs_texrender_reset(texrender);
    if (gs_texrender_begin(texrender, width, height)) {
      struct vec4 clear{};
      vec4_zero(&clear);
      clear.w = 1.0f;
      gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
      gs_ortho(0.0f, static_cast<float>(width), 0.0f, static_cast<float>(height), -100.0f, 100.0f);
      obs_source_video_render(source);
      gs_texrender_end(texrender);
      BX_LOG_INFO("screenshot: source rendered");

      stagesurface = gs_stagesurface_create(width, height, GS_BGRA);
      if (stagesurface) {
        gs_stage_texture(stagesurface, gs_texrender_get_texture(texrender));
        BX_LOG_INFO("screenshot: texture staged");
        uint8_t* data = nullptr;
        uint32_t linesize = 0;
        if (gs_stagesurface_map(stagesurface, &data, &linesize) && data) {
          BX_LOG_INFO("screenshot: staged surface mapped");
          for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(&bgra[static_cast<size_t>(y) * width * 4], data + static_cast<size_t>(y) * linesize,
                        static_cast<size_t>(width) * 4);
          }
          gs_stagesurface_unmap(stagesurface);
          captured = true;
        }
      }
    }
  }
  if (stagesurface) gs_stagesurface_destroy(stagesurface);
  if (texrender) gs_texrender_destroy(texrender);
  obs_leave_graphics();

  if (!captured) {
    error = "the frame could not be read back";
    return false;
  }
  shot.bgra = std::move(bgra);
  shot.width = width;
  shot.height = height;
  return true;
}

bool write_captured_screenshot(const CapturedScreenshot& shot, std::string& error) {
  if (shot.bgra.empty() || shot.width == 0 || shot.height == 0) {
    error = "no image data";
    return false;
  }
  return encode_image(shot.bgra.data(), static_cast<int>(shot.width), static_cast<int>(shot.height), shot.path,
                          shot.jpeg, error);
}

bool write_screenshot(obs_source* source, const std::string& path, bool jpeg, std::string& error) {
  CapturedScreenshot shot;
  shot.path = path;
  shot.jpeg = jpeg;
  if (!capture_screenshot_pixels(source, shot, error)) return false;
  return write_captured_screenshot(shot, error);
}

}  // namespace bx
