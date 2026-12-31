// The part of the engine the desktop talks to on Linux: the end of the session, sleep, the lock screen, the global hotkeys
// (hotkeys.h) and the tray icon (tray.h).
#include "../../engine/platform_window.h"

#include <dirent.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "desktop_bus.h"
#include "gamescope.h"
#include "graphics_display.h"
#include "hotkeys.h"
#include "hyprland_keys.h"
#include "idle_watch.h"
#include "kwin_windows.h"
#include "platform_math.h"
#include "tray.h"

namespace bx {
namespace {

constexpr char kLogin[] = "org.freedesktop.login1";

struct Listener {
  PlatformWindow::CommandHandler on_command;
  std::function<void(bool)> on_power;
};
Listener g_listener;  // one PlatformWindow in a process
std::unique_ptr<GlobalKeys> g_keys;
std::unique_ptr<TrayIcon> g_tray;
SessionLock g_lock;  // window thread
guint g_signal_sources[3] = {0, 0, 0};

void stop_shutdown_signals() {
  for (guint& source : g_signal_sources) {
    if (!source) continue;
    g_source_remove(source);
    source = 0;
  }
  std::signal(SIGTERM, SIG_DFL);
  std::signal(SIGINT, SIG_DFL);
  std::signal(SIGHUP, SIG_DFL);
}

void tell_lock() {
  if (g_lock.changed() && g_listener.on_command) g_listener.on_command(session_lock_command(g_lock.locked ? kWtsSessionLock : kWtsSessionUnlock));
}

// The session is ending, or somebody asked the engine to stop: accepted saves are written first (kMenuQuitNow).
gboolean on_end(gpointer) {
  BX_LOG_NOTE("a signal asked BuffrX to end");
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
  if (g_variant_lookup(changed, "LockedHint", "b", &locked)) {
    g_lock.hint = locked;
    tell_lock();
  }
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
  if (path.empty()) {
    // Under systemd user services, greetd, or Game Mode the process has no session of its own: ask logind for the user's graphical Display.
    GVariant* display = g_dbus_connection_call_sync(bus, kLogin, "/org/freedesktop/login1/user/self", "org.freedesktop.DBus.Properties", "Get",
                                                    g_variant_new("(ss)", "org.freedesktop.login1.User", "Display"), G_VARIANT_TYPE("(v)"),
                                                    G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (display) {
      GVariant* inner = nullptr;
      g_variant_get(display, "(v)", &inner);
      if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE("(so)"))) {
        const gchar *sid = nullptr, *found = nullptr;
        g_variant_get(inner, "(&s&o)", &sid, &found);
        if (found && *found && std::strcmp(found, "/") != 0) path = found;
      }
      if (inner) g_variant_unref(inner);
      g_variant_unref(display);
    }
  }
  return path;
}

void on_window_thread(std::function<void()> work) {
  g_main_context_invoke_full(
      nullptr, G_PRIORITY_DEFAULT,
      [](gpointer data) -> gboolean {
        (*static_cast<std::function<void()>*>(data))();
        return G_SOURCE_REMOVE;
      },
      new std::function<void()>(std::move(work)), [](gpointer data) { delete static_cast<std::function<void()>*>(data); });
}

}  // namespace

void restore_shutdown_signals() { stop_shutdown_signals(); }

PlatformWindow::~PlatformWindow() {
  restore_shutdown_signals();
  remove_tray_icon();
  end_kwin_windows();
  g_keys.reset();
  g_listener = Listener();
}

bool PlatformWindow::create(const std::string&, ActionHandler on_action, CommandHandler on_command) {
  on_action_ = std::move(on_action);
  on_command_ = std::move(on_command);
  g_listener.on_command = on_command_;
  g_listener.on_power = [this](bool resumed) {
    if (power_handler_) power_handler_(resumed);
  };
  start_kwin_windows();
  g_signal_sources[0] = g_unix_signal_add(SIGTERM, on_end, nullptr);
  g_signal_sources[1] = g_unix_signal_add(SIGINT, on_end, nullptr);
  g_signal_sources[2] = g_unix_signal_add(SIGHUP, on_end, nullptr);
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
  const std::vector<HotkeyBinding> chosen = hotkeys();  // the settings are read before this window exists
  if (!chosen.empty()) apply_hotkeys(chosen);
  return true;
}

// Any thread may ask; the keys themselves belong to the window thread.
void PlatformWindow::apply_hotkeys(const std::vector<HotkeyBinding>& bindings) {
  {
    std::lock_guard<std::mutex> lock(bindings_mutex_);
    bindings_ = bindings;
    for (HotkeyBinding& binding : bindings_) binding.registered = false;
  }
  char off[8] = {0};
  if (!on_action_ || read_env("BUFFRX_NO_HOTKEYS", off, sizeof(off)) > 0) return;  // a test engine never takes the person's keys
  on_window_thread([this] {
    if (suspended_) return;
    if (!g_keys) {
      // Game Mode's hotkeys come through its XWayland display: there is no shortcuts portal to ask.
      g_keys = open_global_keys(std::string(graphics_display_kind()) == "wayland" && !gamescope_session(), on_action_, [this](std::vector<HotkeyBinding> settled) {
        std::lock_guard<std::mutex> lock(bindings_mutex_);
        bindings_ = std::move(settled);
        hotkey_update_ = true;
      });
      BX_LOG_NOTE("global hotkeys come from: %s", g_keys->name());
    }
    g_keys->take(hotkeys());
  });
}

namespace {

// Hyprland's lock screens tell nobody but Hyprland, so it is asked, once with every tick (a second or so).
void ask_hyprland_for_lock() {
  static const std::string folder = hyprland_folder();
  std::string answer;
  if (folder.empty() || !hyprland_request(folder, "locked", 200, answer)) return;
  if (answer != "true" && answer != "false") return;
  g_lock.screen = answer == "true";
  tell_lock();
}

// Whether a lock screen of this user's runs. The name is read first: it is all that most processes are asked.
bool locker_runs() {
  DIR* all = opendir("/proc");
  if (!all) return false;
  bool found = false;
  while (const dirent* one = found ? nullptr : readdir(all)) {
    if (one->d_name[0] < '1' || one->d_name[0] > '9') continue;
    const std::string folder = std::string("/proc/") + one->d_name;
    std::string line;
    std::ifstream name(folder + "/comm");
    if (!std::getline(name, line) || !is_screen_locker(line)) continue;
    // The real user: a lock screen installed setuid has another effective one. One that ended but was not collected locks nothing.
    std::ifstream status(folder + "/status");
    bool ended = false;
    while (std::getline(status, line)) {
      if (line.rfind("State:", 0) == 0) ended = line.find('Z') != std::string::npos;
      if (line.rfind("Uid:", 0) != 0) continue;
      found = !ended && std::strtoul(line.c_str() + 4, nullptr, 10) == getuid();
      break;
    }
  }
  closedir(all);
  return found;
}

// Sway's and other standalone Wayland lock screens need not tell logind: they are looked for, once a second.
// Hyprland is asked directly, GNOME and KDE report through logind, and Game Mode has no lock screen.
bool desktop_reports_lock_to_logind() {
  char desktop[128] = {0};
  if (read_env("XDG_CURRENT_DESKTOP", desktop, sizeof(desktop)) <= 0) return false;
  std::string upper(desktop);
  for (char& c : upper) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return upper.find("GNOME") != std::string::npos || upper.find("KDE") != std::string::npos;
}

void look_for_locker() {
  static const bool watched = hyprland_folder().empty() && std::strcmp(graphics_display_kind(), "wayland") == 0 &&
                              !gamescope_session() && !desktop_reports_lock_to_logind();
  static uint32_t looked_at = 0;
  if (!watched || (looked_at && tick_ms() - looked_at < 1000)) return;
  looked_at = tick_ms() | 1;
  g_lock.screen = locker_runs();
  tell_lock();
}

}  // namespace

void PlatformWindow::retry_pending() {
  ask_hyprland_for_lock();
  look_for_locker();
  // The keys the desktop kept for BuffrX went with it.
  static int returns = 0;
  static uint32_t returned_at = 0;
  if (const int now = desktop_returns(); now > returns) {
    returns = now;
    returned_at = tick_ms() | 1;
  }
  if (returned_at && !suspended_ && tick_ms() - returned_at > 4000) {
    returned_at = 0;
    on_window_thread([this] { g_keys.reset(); });
    apply_hotkeys(hotkeys());
  }
  if (!suspended_ && std::strcmp(g_keys ? g_keys->name() : "", "X11") == 0) {
    const std::vector<HotkeyBinding> bindings = hotkeys();
    if (std::any_of(bindings.begin(), bindings.end(), [](const HotkeyBinding& b) { return b.valid && !b.registered; })) g_keys->take(bindings);
  }
  if (suspended_ && tick_ms() - suspended_at_ > 120000) suspend_hotkeys(false);
}

void PlatformWindow::suspend_hotkeys(bool suspended) {
  suspended_at_ = tick_ms();  // first: the window thread reads it once suspended_ says so
  suspended_ = suspended;
  on_window_thread([this, suspended] {
    if (!g_keys) return;
    if (suspended) g_keys->let_go();
    else g_keys->take(hotkeys());
  });
}

std::vector<HotkeyBinding> PlatformWindow::hotkeys(bool* inactive) const {
  std::lock_guard<std::mutex> lock(bindings_mutex_);
  if (inactive) *inactive = suspended_;
  return bindings_;
}

void PlatformWindow::add_tray_icon(const std::string& tooltip) { g_tray = open_tray_icon(tooltip, on_command_); }
void PlatformWindow::update_tray_tooltip(const std::string& tooltip) {
  if (g_tray) g_tray->tooltip(tooltip);
}
bool PlatformWindow::tray_missing() const { return g_tray && g_tray->missing(); }
void PlatformWindow::remove_tray_icon() { g_tray.reset(); }
void PlatformWindow::show_tray_menu() {}  // the desktop opens it
void PlatformWindow::notify(const std::string&, const std::string&, bool) {}
void PlatformWindow::set_tray_activity(int level) {
  if (g_tray) g_tray->activity(level);
}
void PlatformWindow::set_tray_state(const TrayMenuState& state) {
  on_window_thread([state] {
    if (g_tray) g_tray->state(state);
  });
}

// Wayland notifications, GNOME's idle monitor or X11's screen saver extension, whichever this desktop has.
bool last_input_tick(uint32_t& tick) { return idle_watch_last_input(tick); }

}  // namespace bx
