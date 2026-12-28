// The tray icon: a StatusNotifierItem with a com.canonical.dbusmenu menu, spoken over D-Bus directly. KDE, Cinnamon, XFCE, waybar and
// the like show it by themselves, GNOME with its AppIndicator extension; a desktop with no tray shows nothing, and everything the
// menu does stays reachable from the hotkeys, the command line and the window. The window thread only.
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "../../engine/platform_window.h"

namespace bx {

class TrayIcon {
 public:
  virtual ~TrayIcon() = default;
  virtual void tooltip(const std::string& text) = 0;
  virtual void activity(int level) = 0;  // tray_menu.h: tray_dot_color
  virtual void state(const TrayMenuState& state) = 0;
  virtual bool missing() const = 0;  // this desktop has no place for tray icons now
};

// Null when this session has no bus. The icon appears whenever a tray does, also one that starts later.
std::unique_ptr<TrayIcon> open_tray_icon(const std::string& tooltip, std::function<void(int command)> on_command);

}  // namespace bx
