// Pure Wayland/X11 display selection and wl_output orientation math for src/platform/linux/displays.cpp.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace bx {

// Whether display enumeration should talk to Wayland. Before obs_reset_video opens the graphics display,
// graphics_display_kind() is empty: fall back to WAYLAND_DISPLAY (or GAMESCOPE_WAYLAND_DISPLAY) so pure Wayland
// sessions without XWayland never cache an empty X11 screen list during startup planning.
inline bool displays_use_wayland(const char* graphics_kind, const char* wayland_display,
                                 const char* gamescope_wayland = nullptr) {
  if (graphics_kind && *graphics_kind) return std::strcmp(graphics_kind, "wayland") == 0;
  if (wayland_display && *wayland_display) return true;
  return gamescope_wayland && *gamescope_wayland;
}

// The picture's size of a wl_output after its wl_output_transform: odd values (90, 270, flipped-90, flipped-270) swap width and
// height. Its scale is left out: wl_output rounds it up (2 for 125%), so a size on the desktop made from it is wrong.
inline void wayland_oriented_size(uint32_t raw_width, uint32_t raw_height, int32_t transform, uint32_t& mode_width, uint32_t& mode_height) {
  const bool quarter_turn = (transform & 1) != 0;
  mode_width = quarter_turn ? raw_height : raw_width;
  mode_height = quarter_turn ? raw_width : raw_height;
}

}  // namespace bx
