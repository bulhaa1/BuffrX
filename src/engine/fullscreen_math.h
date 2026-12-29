// The fullscreen rules for game detection, decided from numbers: whether a window fills its monitor, whether that
// is an exclusive presentation, and whether the display mode was switched away from the desktop's. Pure: no Win32,
// no libobs. capture_enum.cpp reads the facts (fullscreen_verdict); tests/engine_tests.cpp checks the rules in a table.
#pragma once

#include <cstdlib>

namespace bx {

// Physical pixels as Windows returns them: the engine is per-monitor DPI aware. A size of 0 means "unknown".
struct FullscreenFacts {
  int client_w = 0, client_h = 0;                       // GetClientRect
  int win_x = 0, win_y = 0, win_w = 0, win_h = 0;       // GetWindowRect: where the frame sits
  int mon_left = 0, mon_top = 0, mon_w = 0, mon_h = 0;  // the monitor's rcMonitor (the whole screen, not the work area)
  int mode_w = 0, mode_h = 0;                           // the current display mode (EnumDisplaySettings, current)
  int native_w = 0, native_h = 0;                       // the desktop's own mode (EnumDisplaySettings, registry)
  bool foreground = false;       // the window is the foreground window
  bool capturable = false;       // visible, not a tool or child window, not minimised
  bool has_caption = false;      // WS_CAPTION
  bool has_thick_frame = false;  // WS_THICKFRAME: a resizable window
  bool zoomed = false;           // IsZoomed: maximised
  bool qun_exclusive = false;    // SHQueryUserNotificationState reports D3D full screen (system-wide, so foreground only)
};

struct FullscreenVerdict {
  bool fullscreen = false;
  bool exclusive = false;      // only ever true for the foreground window
  bool mode_switched = false;  // the current display mode is not the desktop's
};

// The plain-window part of rule 3: at least 640x480, no caption or resizable frame, anchored at its monitor's origin
// (within 2 px) and inside the monitor. The only shape rule 3 accepts.
inline bool plain_window_on_monitor(const FullscreenFacts& f) {
  const bool anchored = std::abs(f.win_x - f.mon_left) <= 2 && std::abs(f.win_y - f.mon_top) <= 2;
  return !f.has_caption && !f.has_thick_frame && f.client_w >= 640 && f.client_h >= 480 && anchored &&
         f.client_w <= f.mon_w && f.client_h <= f.mon_h;
}

// The rules, in order. A zoomed window with its caption is an ordinary maximised window (a browser, an editor): never
// a game, checked before anything else. Rules 2 to 4 are for the foreground window only: the display modes and the
// shell's D3D state are system-wide, and a background window must not be promoted by them.
inline FullscreenVerdict classify_fullscreen(const FullscreenFacts& f) {
  FullscreenVerdict v;
  if (f.mon_w <= 0 || f.mon_h <= 0 || f.client_w <= 0 || f.client_h <= 0) return v;
  if (f.zoomed && f.has_caption) return v;
  v.mode_switched = f.mode_w > 0 && f.mode_h > 0 && f.native_w > 0 && f.native_h > 0 &&
                    (f.mode_w != f.native_w || f.mode_h != f.native_h);
  const double ratio_x = static_cast<double>(f.client_w) / f.mon_w;
  const double ratio_y = static_cast<double>(f.client_h) / f.mon_h;
  // Rule 1 (the existing rule): the client fills the monitor on both axes. Exclusive only with the foreground D3D state.
  if (ratio_x >= 0.9 && ratio_y >= 0.9) {
    v.fullscreen = true;
    v.exclusive = f.foreground && f.qun_exclusive;
    return v;
  }
  // Rule 5: a borderless game in the middle of an ultrawide, from the top of the screen to its bottom. 4:3 or wider, so that a
  // side bar of the desktop is none.
  if (f.capturable && !f.has_caption && !f.has_thick_frame && f.mon_w > f.mon_h * 2 && std::abs(f.win_y - f.mon_top) <= 2 &&
      std::abs(f.win_h - f.mon_h) <= 2 && f.client_h >= 480 && f.client_w * 3 >= f.client_h * 4) {
    v.fullscreen = true;
    v.exclusive = f.foreground && f.qun_exclusive;
    return v;
  }
  if (!f.foreground || !f.capturable) return v;
  // Rule 2 (the existing mode rule): the display mode is smaller than the monitor and the client fills that mode.
  const bool smaller_mode = f.mode_w > 0 && f.mode_h > 0 && (f.mode_w < f.mon_w || f.mode_h < f.mon_h);
  if (smaller_mode && static_cast<double>(f.client_w) / f.mode_w >= 0.9 &&
      static_cast<double>(f.client_h) / f.mode_h >= 0.9) {
    v.fullscreen = true;
    v.exclusive = f.qun_exclusive || v.mode_switched;
    return v;
  }
  // Rule 3 (new): exclusive at another resolution, a plain window (plain_window_on_monitor) in a switched mode or under
  // the D3D state. Windows may leave the client smaller than the monitor.
  if (plain_window_on_monitor(f) && (f.qun_exclusive || v.mode_switched)) {
    v.fullscreen = true;
    v.exclusive = true;
    return v;
  }
  // Rule 4 (the existing D3D rule): half the monitor on both axes under the foreground D3D state.
  if (f.qun_exclusive && ratio_x >= 0.5 && ratio_y >= 0.5) {
    v.fullscreen = true;
    v.exclusive = true;
  }
  return v;
}

// classify_fullscreen with the display modes read only when they can change the answer. read_current fills the current
// mode and read_native the desktop's own mode; capture_enum.cpp makes the Win32 reads. Each is called at most once: a
// window that fills its monitor, or that the first pass accepts, reads nothing; a foreground window the first pass refuses
// reads the current mode; the desktop's own mode is read only when the window could still be exclusive at another
// resolution (plain_window_on_monitor). The fullscreen and exclusive flags are those of classify_fullscreen(f) with both
// modes filled; mode_switched is reported only when the modes were read.
template <typename ReadCurrent, typename ReadNative>
inline FullscreenVerdict classify_fullscreen_lazy(FullscreenFacts f, ReadCurrent read_current, ReadNative read_native) {
  const FullscreenVerdict first = classify_fullscreen(f);
  if (first.fullscreen || !f.foreground || !f.capturable) return first;
  read_current(f);
  const FullscreenVerdict second = classify_fullscreen(f);
  // An exclusive verdict stays exclusive once the desktop's mode is known. A refusal can change only through the plain-window rule.
  if (second.exclusive || (!second.fullscreen && !plain_window_on_monitor(f))) return second;
  read_native(f);
  return classify_fullscreen(f);
}

}  // namespace bx
