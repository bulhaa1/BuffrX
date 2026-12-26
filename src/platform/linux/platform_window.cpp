// The part of the engine the desktop talks to on Linux: the end of the session, sleep and the lock screen. The tray icon and the
// global hotkeys join it with the interface, milestone M4.
#include "../../engine/platform_window.h"

#include <gio/gio.h>
#include <glib-unix.h>
#include <signal.h>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "desktop_bus.h"

namespace bx {
namespace {

constexpr char kLogin[] = "org.freedesktop.login1";

struct Listener {
  PlatformWindow::CommandHandler on_command;
  std::function<void(bool)> on_power;
};
Listener g_listener;  // one PlatformWindow in a process

// The session is ending, or somebody asked the engine to stop: accepted saves are written first (kMenuQuitNow).
gboolean on_end(gpointer) {
  if (g_listener.on_command) g_listener.on_command(PlatformWindow::kMenuQuitNow);
  return G_SOURCE_CONTINUE;
}

void on_sleep(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer) {
  gboolean going = FALSE;
  g_variant_get(parameters, "(b)", &going);
  if (g_listener.on_power) g_listener.on_power(!going);
}

void on_session_changed(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer) {
  GVariant* changed = g_variant_get_child_value(parameters, 1);
  gboolean locked = FALSE;
  if (g_variant_lookup(changed, "LockedHint", "b", &locked) && g_listener.on_command)
    g_listener.on_command(session_lock_command(locked ? kWtsSessionLock : kWtsSessionUnlock));
  g_variant_unref(changed);
}

// This session's object. A program started by the desktop's own service manager is in no session of its own, so the variable is asked first.
std::string session_path(GDBusConnection* bus) {
  char id[64] = {0};
  std::string path;
  GVariant* answer = nullptr;
  if (read_env("XDG_SESSION_ID", id, sizeof(id)) > 0 && id[0]) {
    answer = g_dbus_connection_call_sync(bus, kLogin, "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "GetSession",
                                         g_variant_new("(s)", id), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
  }
  if (!answer) {
    answer = g_dbus_connection_call_sync(bus, kLogin, "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "GetSessionByPID",
                                         g_variant_new("(u)", 0u), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
  }
  if (answer) {
    const gchar* found = nullptr;
    g_variant_get(answer, "(&o)", &found);
    path = found ? found : "";
    g_variant_unref(answer);
  }
  return path;
}

}  // namespace

PlatformWindow::~PlatformWindow() { g_listener = Listener(); }

bool PlatformWindow::create(const std::string&, ActionHandler on_action, CommandHandler on_command) {
  on_action_ = std::move(on_action);
  on_command_ = std::move(on_command);
  g_listener.on_command = on_command_;
  g_listener.on_power = [this](bool resumed) {
    if (power_handler_) power_handler_(resumed);
  };
  g_unix_signal_add(SIGTERM, on_end, nullptr);
  g_unix_signal_add(SIGINT, on_end, nullptr);
  g_unix_signal_add(SIGHUP, on_end, nullptr);
  if (GDBusConnection* bus = system_bus()) {
    g_dbus_connection_signal_subscribe(bus, kLogin, "org.freedesktop.login1.Manager", "PrepareForSleep", "/org/freedesktop/login1", nullptr,
                                       G_DBUS_SIGNAL_FLAGS_NONE, on_sleep, nullptr, nullptr);
    const std::string session = session_path(bus);
    if (session.empty()) {
      BX_LOG_WARN("this session is not known to logind: pause-on-lock will not fire");
    } else {
      g_dbus_connection_signal_subscribe(bus, kLogin, "org.freedesktop.DBus.Properties", "PropertiesChanged", session.c_str(),
                                         "org.freedesktop.login1.Session", G_DBUS_SIGNAL_FLAGS_NONE, on_session_changed, nullptr, nullptr);
    }
  } else {
    BX_LOG_WARN("there is no system bus: sleep and the lock screen will not reach BuffrX");
  }
  return true;
}

// shortcut: kept and shown as not registered until the GlobalShortcuts portal and X11 grabs are here (M4).
void PlatformWindow::apply_hotkeys(const std::vector<HotkeyBinding>& bindings) {
  std::lock_guard<std::mutex> lock(bindings_mutex_);
  bindings_ = bindings;
  for (HotkeyBinding& binding : bindings_) {
    binding.registered = false;
    if (binding.valid) binding.problem = "global hotkeys are not in this Linux build yet";
  }
}
void PlatformWindow::retry_pending() {}
void PlatformWindow::suspend_hotkeys(bool suspended) { suspended_ = suspended; }
std::vector<HotkeyBinding> PlatformWindow::hotkeys() const {
  std::lock_guard<std::mutex> lock(bindings_mutex_);
  return bindings_;
}

void PlatformWindow::add_tray_icon(const std::string& tooltip) { tooltip_ = tooltip; }
void PlatformWindow::update_tray_tooltip(const std::string& tooltip) { tooltip_ = tooltip; }
void PlatformWindow::remove_tray_icon() {}
void PlatformWindow::show_tray_menu() {}
void PlatformWindow::notify(const std::string&, const std::string&, bool) {}
void PlatformWindow::set_tray_activity(int level) { tray_level_ = level; }
void PlatformWindow::set_tray_state(const TrayMenuState& state) {
  std::lock_guard<std::mutex> lock(tray_state_mutex_);
  tray_state_ = state;
}

// Wayland tells an application nothing about input that is not its own, so nobody is ever taken for idle.
bool last_input_tick(uint32_t&) { return false; }

}  // namespace bx
