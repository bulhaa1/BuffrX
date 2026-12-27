#include "graphics_display.h"

#include <X11/Xlib.h>
#include <obs-nix-platform.h>
#include <wayland-client-core.h>

#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <mutex>

#include "../../shared/log.h"
#include "gamescope.h"

namespace bx {

namespace {
const char* g_kind = "";
wl_display* g_first = nullptr;    // libobs's
wl_display* g_watched = nullptr;  // the one that tells whether the desktop is there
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
    g_first = g_watched = wayland;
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

int desktop_returns() {
  static std::mutex mutex;
  static int returns = 0;
  std::lock_guard<std::mutex> lock(mutex);
  if (g_watched) {
    pollfd line{wl_display_get_fd(g_watched), 0, 0};
    if (poll(&line, 1, 0) <= 0 || !(line.revents & (POLLHUP | POLLERR))) return returns;
    BX_LOG_WARN("the desktop went away");
    // libobs keeps using the first connection; it draws without the desktop's help.
    if (g_watched != g_first) wl_display_disconnect(g_watched);
    g_watched = nullptr;
  }
  if (!g_first) return returns;
  g_watched = wl_display_connect(nullptr);
  return g_watched ? ++returns : -1;
}

}  // namespace bx
