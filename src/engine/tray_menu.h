// What the tray icon shows, the same on every system: the rows of its menu and the dot it wears while something runs. The system
// draws them (platform.cpp on Windows, platform/linux/tray.cpp).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../shared/l10n.h"
#include "platform_window.h"

namespace bx {

struct TrayRow {
  enum Kind { item, separator, header, toggle };
  int command = 0;
  Kind kind = item;
  std::string text, right;
  bool checked = false, live = false, hot = false;  // live: the red square; hot: the right-hand text is in the recording colour
};

inline std::string tray_clock(double seconds) {
  const int total = static_cast<int>(seconds < 0 ? 0 : seconds);
  char text[24];
  std::snprintf(text, sizeof(text), "%d:%02d", total / 60, total % 60);
  return text;
}

inline std::vector<TrayRow> tray_rows(const TrayMenuState& state) {
  std::vector<TrayRow> rows;
  const auto add = [&](int command, const std::string& text, TrayRow::Kind kind = TrayRow::item) -> TrayRow& {
    rows.push_back(TrayRow{command, kind, text, "", false, false, false});
    return rows.back();
  };
  TrayRow& header = add(0, "BuffrX", TrayRow::header);
  header.right = state.recording                    ? trf("Rec {time}", {{"time", tray_clock(state.running_seconds)}})
                 : state.buffer_state == "on"       ? tr("Buffer on")
                 : state.buffer_state == "off"      ? tr("Buffer off")
                 : state.buffer_state == "waiting"  ? tr("Waiting for a game")
                                                    : tr(state.buffer_state);
  header.hot = state.recording;
  add(PlatformWindow::kMenuOpenUi, tr("Expand BuffrX"));
  add(PlatformWindow::kMenuOpenEditor, tr("Open editor"));
  add(0, "", TrayRow::separator);
  add(PlatformWindow::kMenuSaveClip, tr("Save clip"));
  // No row at all when the buffer is too short for the shortest quick clip: a length it cannot keep would be a lie.
  if (state.quick_seconds > 0) add(PlatformWindow::kMenuQuickClip, trf("Quick clip \xC2\xB7 {n}s", {{"n", std::to_string(state.quick_seconds)}}));
  add(PlatformWindow::kMenuScreenshot, tr("Screenshot"));
  TrayRow& record = add(PlatformWindow::kMenuToggleRecording, state.recording ? tr("Stop recording") : tr("Record"));
  record.live = true;
  record.hot = state.recording;
  if (state.recording) record.right = tray_clock(state.running_seconds);
  add(PlatformWindow::kMenuTimeline, tr("Timeline"));
  add(0, "", TrayRow::separator);
  add(PlatformWindow::kMenuToggleBuffer, tr("Buffer"), TrayRow::toggle).checked =
      state.buffer_state == "on" || state.buffer_state == "starting" || state.buffer_state == "waiting";
  add(0, "", TrayRow::separator);
  add(PlatformWindow::kMenuOpenClipsFolder, tr("Open clips folder"));
  add(PlatformWindow::kMenuQuit, tr("Quit"));
  return rows;
}

// 0 nothing runs, 1 buffering (green), 2 recording (red). 0xRRGGBB.
inline uint32_t tray_dot_color(int level) { return level == 2 ? 0xff3b4a : 0x3dd66b; }

// The dot in the lower right corner of a square 0xAARRGGBB icon, with a dark rim so it shows on any taskbar.
inline void lay_tray_dot(uint32_t* pixels, int size, uint32_t rgb) {
  const float radius = size * 0.26f;
  const float center = size - radius - 0.5f;
  for (int y = 0; y < size; ++y) {
    for (int x = 0; x < size; ++x) {
      const float distance = std::sqrt((x + 0.5f - center) * (x + 0.5f - center) + (y + 0.5f - center) * (y + 0.5f - center));
      if (distance <= radius + 1.2f) pixels[static_cast<size_t>(y) * size + x] = distance <= radius ? 0xFF000000u | rgb : 0xFF0B0C0Du;
    }
  }
}

}  // namespace bx
