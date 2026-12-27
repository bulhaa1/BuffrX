#include "graphics_display.h"

#include <X11/Xlib.h>
#include <obs-nix-platform.h>
#include <wayland-client-core.h>

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>

#include "gamescope.h"

namespace bx {

namespace {
const char* g_kind = "";
}

void end_with_x11(void* display) {
  // Logging out of an X11 desktop often just ends the X server. Xlib then prints a line and ends the program where it stands,
  // which would leave a recording without its end. The usual way out is taken instead, and Xlib's calls fail until then.
  // SDL keeps a second connection it shows nobody, so its windows are left alone once the server is gone (UiHost::frame).
  XSetIOErrorExitHandler(
      static_cast<Display*>(display),
      [](Display*, void*) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) kill(getpid(), SIGTERM);
      },
      nullptr);
}

bool gamescope_session() {
  static const bool inside = in_gamescope_session(std::getenv("XDG_CURRENT_DESKTOP"),
                                                  std::getenv("GAMESCOPE_WAYLAND_DISPLAY"), std::getenv("WAYLAND_DISPLAY"));
  return inside;
}

bool open_graphics_display(std::string& error) {
  if (*g_kind) return true;
  // Game Mode names its Wayland socket in GAMESCOPE_WAYLAND_DISPLAY; SDL, libobs and the rest read WAYLAND_DISPLAY.
  if (gamescope_session()) {
    const char* named = std::getenv("GAMESCOPE_WAYLAND_DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    if (named && *named && !(wayland && *wayland)) ::setenv("WAYLAND_DISPLAY", named, 1);
  }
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
    end_with_x11(x11);
    g_kind = "x11";
    return true;
  }
  error = "no desktop to draw on: neither Wayland nor X11 answered";
  return false;
}

const char* graphics_display_kind() { return g_kind; }

}  // namespace bx
