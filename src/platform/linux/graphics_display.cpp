#include "graphics_display.h"

#include <X11/Xlib.h>
#include <obs-nix-platform.h>
#include <wayland-client-core.h>

#include <cstdlib>

namespace bx {

namespace {
const char* g_kind = "";
}

bool open_graphics_display(std::string& error) {
  if (*g_kind) return true;
  // Wayland first: on a Wayland desktop X11 answers too (XWayland), but it sees only its own windows.
  if (wl_display* wayland = wl_display_connect(nullptr)) {
    obs_set_nix_platform(OBS_NIX_PLATFORM_WAYLAND);
    obs_set_nix_platform_display(wayland);
    g_kind = "wayland";
    return true;
  }
  XInitThreads();  // libobs draws on its own thread
  if (Display* x11 = XOpenDisplay(nullptr)) {
    obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
    obs_set_nix_platform_display(x11);
    g_kind = "x11";
    return true;
  }
  error = "no desktop to draw on: neither Wayland nor X11 answered";
  return false;
}

const char* graphics_display_kind() { return g_kind; }

}  // namespace bx
