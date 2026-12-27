// Steam Deck's Game Mode is gamescope: it offers its picture as a PipeWire node and there is no screen-cast portal.
#pragma once

#include <cstring>

namespace bx {

// Whether the session variables name gamescope: XDG_CURRENT_DESKTOP contains "gamescope", or GAMESCOPE_WAYLAND_DISPLAY
// is set and there is no WAYLAND_DISPLAY.
inline bool in_gamescope_session(const char* xdg_current_desktop, const char* gamescope_wayland_display,
                                 const char* wayland_display) {
  if (xdg_current_desktop && std::strstr(xdg_current_desktop, "gamescope")) return true;
  return gamescope_wayland_display && *gamescope_wayland_display && !(wayland_display && *wayland_display);
}

// The same for this process's environment, answered once before the Wayland socket name may be adopted.
bool gamescope_session();

}  // namespace bx
