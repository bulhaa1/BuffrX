// The desktop side of platform.h on Linux: folders and files in the person's own programs, the pickers, notices, helpers and
// starting with the session. Everything goes through what every desktop has: xdg-open, D-Bus and the portals.
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <gio/gdesktopappinfo.h>
#include <gio/gunixfdlist.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <thread>

#include "../../engine/child_process.h"
#include "../../engine/platform.h"
#include "../../shared/files.h"
#include "../../shared/fs.h"
#include "../../shared/l10n.h"
#include "../../shared/log.h"
#include "desktop_bus.h"
#include "desktop_entry.h"
#include "gamescope.h"

extern char** environ;

namespace bx {

void keep_awake(bool on) {
  // Held for as long as this descriptor is open. "idle" stops the desktop's own timer, never the person's own Suspend.
  static int held = -1;
  if (held >= 0) ::close(held);
  held = -1;
  // GNOME's own timer does not look at logind's list, only at what the session was asked. The answer is a number to give back.
  static guint32 asked = 0;
  if (GDBusConnection* session = on || asked ? session_bus() : nullptr) {
    GVariant* said = g_dbus_connection_call_sync(
        session, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", on ? "Inhibit" : "UnInhibit",
        on ? g_variant_new("(ss)", "BuffrX", "A shared clip is on its way") : g_variant_new("(u)", asked), on ? G_VARIANT_TYPE("(u)") : nullptr,
        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    asked = 0;
    if (said && on) g_variant_get(said, "(u)", &asked);
    if (said) g_variant_unref(said);
  }
  GDBusConnection* bus = on ? system_bus() : nullptr;
  if (!bus) return;
  GUnixFDList* files = nullptr;
  GVariant* answer = g_dbus_connection_call_with_unix_fd_list_sync(
      bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "Inhibit",
      g_variant_new("(ssss)", "idle", "BuffrX", "A shared clip is on its way", "block"), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE,
      2000, nullptr, &files, nullptr, nullptr);
  if (!answer) return;
  int index = 0;
  g_variant_get(answer, "(h)", &index);
  if (files) held = g_unix_fd_list_get(files, index, nullptr);
  if (files) g_object_unref(files);
  g_variant_unref(answer);
}
namespace {

bool open_with_desktop(const std::string& what) {
  // Strip AppImage and bundled-runtime variables so external browsers and file managers never inherit BuffrX's paths.
  if (start_detached({"/usr/bin/env", "-u", "APPDIR", "-u", "APPIMAGE", "-u", "ARGV0", "-u", "OWD", "-u", "GST_PLUGIN_PATH",
                      "-u", "GST_PLUGIN_SYSTEM_PATH", "-u", "LD_LIBRARY_PATH", "xdg-open", what})) {
    return true;
  }
  if (start_detached({"xdg-open", what})) return true;
  BX_LOG_WARN("xdg-open could not be started: nothing on this desktop opens files");
  return false;
}

// A notice of its own; one that `stays` is there until the person closes it. Its number, or 0.
guint32 say_on_desktop(GDBusConnection* bus, const std::string& body, bool stays) {
  GVariantBuilder actions, hints;
  g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
  g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(stays ? 2 : 1));
  guint32 number = 0;
  if (GVariant* shown = g_dbus_connection_call_sync(
          bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify",
          g_variant_new("(susssasa{sv}i)", "BuffrX", 0u, kDesktopId, "BuffrX", tr_message(body).c_str(), &actions, &hints, -1), G_VARIANT_TYPE("(u)"),
          G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr)) {
    g_variant_get(shown, "(u)", &number);
    g_variant_unref(shown);
  }
  return number;
}

// A portal whose picker is still open for a program that has ended answers nobody (Hyprland's, 1.5.0). libobs asks it once, when it
// starts, and without an answer has no screen to record: BuffrX waits here, and says what it waits for.
bool portal_retryable(const GError* failed) {
  if (!failed) return false;
  if (g_error_matches(failed, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) return true;
  if (failed->domain != G_DBUS_ERROR) return false;
  switch (failed->code) {
    case G_DBUS_ERROR_SERVICE_UNKNOWN:
    case G_DBUS_ERROR_NAME_HAS_NO_OWNER:
    case G_DBUS_ERROR_NO_REPLY:
    case G_DBUS_ERROR_TIMEOUT:
    case G_DBUS_ERROR_TIMED_OUT:
      return true;
    default:
      break;
  }
  return failed->code >= G_DBUS_ERROR_SPAWN_EXEC_FAILED && failed->code <= G_DBUS_ERROR_SPAWN_NO_MEMORY;
}

void wait_for_portal() {
  if (gamescope_session() || !std::getenv("WAYLAND_DISPLAY")) return;  // Game Mode and X11 record without a portal
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  if (!bus) return;
  guint32 notice = 0;
  bool warned = false;
  const gint64 started = g_get_monotonic_time();
  constexpr gint64 kPortalWaitUs = 20 * G_TIME_SPAN_SECOND;
  for (;;) {
    const gint64 elapsed_before = g_get_monotonic_time() - started;
    if (elapsed_before >= kPortalWaitUs) break;
    const gint timeout_ms = static_cast<gint>(std::min<gint64>(5000, std::max<gint64>(1, (kPortalWaitUs - elapsed_before) / 1000)));
    GError* failed = nullptr;
    GVariant* answer = g_dbus_connection_call_sync(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                                   "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", "org.freedesktop.portal.ScreenCast"),
                                                   nullptr, G_DBUS_CALL_FLAGS_NONE, timeout_ms, nullptr, &failed);
    const bool retry = portal_retryable(failed);
    const bool timed_out = failed && g_error_matches(failed, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    if (answer) g_variant_unref(answer);
    g_clear_error(&failed);
    if (!retry) break;
    const gint64 elapsed = g_get_monotonic_time() - started;
    if (elapsed >= kPortalWaitUs) break;
    if (!warned) {
      BX_LOG_WARN("the desktop's portal is not ready: waiting for it");
      warned = true;
    }
    if (timed_out && !notice) {
      notice = say_on_desktop(bus, "Your desktop still asks what to share. Choose or close it, then BuffrX starts.", false);
    }
    const gint64 pause_ms = std::min<gint64>(250, std::max<gint64>(1, (kPortalWaitUs - elapsed) / 1000));
    sleep_ms(static_cast<unsigned>(pause_ms));
  }
  if (notice)
    g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                           "CloseNotification", g_variant_new("(u)", notice), nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
  g_object_unref(bus);
}

std::string file_uri(const std::string& path) {
  gchar* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
  const std::string text = uri ? uri : "";
  g_free(uri);
  return text;
}

std::string find_on_path(const char* program) {
  const char* path_env = std::getenv("PATH");
  if (!path_env || !*path_env) return std::string();
  std::string paths(path_env);
  size_t pos = 0;
  while (pos <= paths.size()) {
    const size_t colon = paths.find(':', pos);
    const std::string dir = paths.substr(pos, colon == std::string::npos ? std::string::npos : colon - pos);
    if (!dir.empty()) {
      const std::string candidate = dir + "/" + program;
      if (::access(candidate.c_str(), X_OK) == 0) return candidate;
    }
    if (colon == std::string::npos) break;
    pos = colon + 1;
  }
  return std::string();
}

// Fallback file/folder chooser for minimal WMs (i3, Openbox, XFCE/Sway without a portal backend).
std::string pick_fallback(const std::string& title, const std::string& start, bool folder, const char* filter_name,
                          const std::vector<const char*>& patterns) {
  char quiet[2] = {0};
  if (read_env("BUFFRX_TEST_NO_DIALOGS", quiet, sizeof(quiet)) > 0) return std::string();
  std::vector<std::string> cmd = {"/usr/bin/env", "-u", "APPDIR", "-u", "APPIMAGE", "-u", "ARGV0", "-u", "OWD", "-u", "GST_PLUGIN_PATH",
                                  "-u", "GST_PLUGIN_SYSTEM_PATH", "-u", "LD_LIBRARY_PATH"};
  const std::string zenity = find_on_path("zenity");
  const std::string kdialog = zenity.empty() ? find_on_path("kdialog") : std::string();
  if (!zenity.empty()) {
    cmd.push_back(zenity);
    cmd.push_back("--file-selection");
    if (folder) cmd.push_back("--directory");
    cmd.push_back("--title=" + title);
    if (!start.empty()) cmd.push_back("--filename=" + start + (start.back() == '/' ? "" : "/"));
    if (!patterns.empty()) {
      std::string filter = std::string(filter_name && *filter_name ? filter_name : tr("Files")) + " |";
      for (const char* p : patterns) filter += std::string(" ") + p;
      cmd.push_back("--file-filter=" + filter);
    }
  } else if (!kdialog.empty()) {
    cmd.push_back(kdialog);
    cmd.push_back(folder ? "--getexistingdirectory" : "--getopenfilename");
    const char* home = std::getenv("HOME");
    cmd.push_back(!start.empty() ? start : (home && *home ? std::string(home) : std::string("/")));
    if (!folder && !patterns.empty()) {
      std::string filter;
      for (const char* p : patterns) filter += (filter.empty() ? "" : " ") + std::string(p);
      cmd.push_back(filter);
    }
    cmd.push_back("--title");
    cmd.push_back(title);
  } else {
    return std::string();
  }
  const auto child = PipedChild::start(cmd, false);
  if (!child) return std::string();
  std::string out;
  char part[1024];
  while (const size_t got = child->read(part, sizeof(part))) out.append(part, got);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  return out;
}

// One open dialog of the desktop's own. Empty when the person closed it.
std::string pick(const std::string& title, const std::string& start, bool folder, const char* filter_name,
                 const std::vector<const char*>& patterns) {
  std::string error;
  GVariant* results = portal_ask(
      "org.freedesktop.portal.FileChooser", "OpenFile",
      [&](const char* token) {
        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
        if (folder) g_variant_builder_add(&options, "{sv}", "directory", g_variant_new_boolean(TRUE));
        if (!start.empty()) g_variant_builder_add(&options, "{sv}", "current_folder", g_variant_new_bytestring(start.c_str()));
        if (!patterns.empty()) {
          GVariantBuilder rules;
          g_variant_builder_init(&rules, G_VARIANT_TYPE("a(us)"));
          for (const char* pattern : patterns) g_variant_builder_add(&rules, "(us)", 0u, pattern);
          GVariantBuilder filters;
          g_variant_builder_init(&filters, G_VARIANT_TYPE("a(sa(us))"));
          g_variant_builder_add(&filters, "(sa(us))", filter_name, &rules);
          g_variant_builder_add(&options, "{sv}", "filters", g_variant_builder_end(&filters));
        }
        return g_variant_new("(ssa{sv})", "", title.c_str(), &options);
      },
      10 * 60 * 1000, error);
  if (!results) {
    if (error != "cancelled") {
      BX_LOG_WARN("the desktop's file picker did not open (%s); trying fallback picker", error.c_str());
      return pick_fallback(title, start, folder, filter_name, patterns);
    }
    return std::string();
  }
  std::string chosen;
  if (GVariant* uris = g_variant_lookup_value(results, "uris", G_VARIANT_TYPE_STRING_ARRAY)) {
    const gchar* first = nullptr;
    if (g_variant_n_children(uris) > 0) g_variant_get_child(uris, 0, "&s", &first);
    gchar* path = first ? g_filename_from_uri(first, nullptr, nullptr) : nullptr;
    if (path) chosen = path;
    g_free(path);
    g_variant_unref(uris);
  }
  g_variant_unref(results);
  return chosen;
}

std::string interface_program() { return executable_directory() + "/buffrx-ui"; }

// A process that is watched and may have to be ended; what launch_timeline hands out.
struct Helper {
  pid_t pid = -1;
  bool left = false;
};

pid_t start(const std::vector<std::string>& command, bool own_session = false) {
  std::vector<char*> arguments;
  for (const std::string& argument : command) arguments.push_back(const_cast<char*>(argument.c_str()));
  arguments.push_back(nullptr);
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  if (own_session) posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
  pid_t pid = -1;
  const int failed = posix_spawn(&pid, arguments[0], nullptr, own_session ? &attributes : nullptr, arguments.data(), environ);
  posix_spawnattr_destroy(&attributes);
  if (failed != 0) return -1;
  // The editor and Timeline are WebKit pages: starting them must not take the CPU from capture and the encoder.
  setpriority(PRIO_PROCESS, static_cast<id_t>(pid), 5);
  return pid;
}

bool start_detached_below(const std::vector<std::string>& command) {
  const pid_t pid = start(command, true);
  if (pid < 0) return false;
  std::thread([pid] {
    while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
    }
  }).detach();
  return true;
}

GDesktopAppInfo* link_desktop_info() {
  const std::string name = std::string(kDesktopId) + ".link.desktop";
  if (GDesktopAppInfo* info = g_desktop_app_info_new(name.c_str())) return info;
  const std::string user_file = std::string(g_get_user_data_dir()) + "/applications/" + name;
  if (fs::exists(user_file)) return g_desktop_app_info_new_from_filename(user_file.c_str());
  for (const gchar* const* folder = g_get_system_data_dirs(); *folder; ++folder) {
    const std::string file = std::string(*folder) + "/applications/" + name;
    if (fs::exists(file)) return g_desktop_app_info_new_from_filename(file.c_str());
  }
  return nullptr;
}

bool set_link_scheme_default() {
  GDesktopAppInfo* const link = link_desktop_info();
  if (!link) return false;
  const gboolean ok = g_app_info_set_as_default_for_type(G_APP_INFO(link), "x-scheme-handler/buffrx", nullptr);
  g_object_unref(link);
  return ok == TRUE;
}

}  // namespace

void open_folder(const std::string& path) { open_with_desktop(path); }
void open_file(const std::string& path) { open_with_desktop(path); }
bool open_url(const std::string& url) { return open_with_desktop(url); }

// The file manager shows the folder with the file chosen in it; one that cannot opens the folder.
void reveal_file(const std::string& path) {
  if (GDBusConnection* bus = session_bus()) {
    const std::string uri = file_uri(path);
    if (!uri.empty()) {
      const gchar* uris[] = {uri.c_str(), nullptr};
      GVariant* done = g_dbus_connection_call_sync(bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
                                                   "org.freedesktop.FileManager1", "ShowItems", g_variant_new("(^ass)", uris, ""), nullptr,
                                                   G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
      if (done) {
        g_variant_unref(done);
        return;
      }
    }
  }
  const size_t slash = path.find_last_of('/');
  if (slash != std::string::npos && slash > 0) open_folder(path.substr(0, slash));
}

// Said on the desktop and on stderr: BuffrX started from a menu has no terminal, and one started from a terminal may have no desktop.
void fatal_notice(const std::string& text, const std::string& url) {
  std::fprintf(stderr, "BuffrX: %s\n%s%s", text.c_str(), url.c_str(), url.empty() ? "" : "\n");
  char quiet[2] = {0};
  if (read_env("BUFFRX_TEST_NO_DIALOGS", quiet, sizeof(quiet)) > 0) return;
  if (GDBusConnection* bus = session_bus()) say_on_desktop(bus, url.empty() ? text : tr_message(text) + "\n\n" + url, true);
}

void passing_notice(const std::string& text) {
  char quiet[2] = {0};
  if (read_env("BUFFRX_TEST_NO_DIALOGS", quiet, sizeof(quiet)) > 0) return;
  // Not session_bus(): that says BuffrX's name to the portal, which refuses it before join_desktop has put the menu entry there.
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  if (!bus) return;
  GVariantBuilder actions, hints;
  g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
  g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(1));
  // Fire and forget: this is said before startup and must never hold it for a notification server that is not there.
  g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify",
                         g_variant_new("(susssasa{sv}i)", "BuffrX", 0u, kDesktopId, "BuffrX", tr_message(text).c_str(), &actions, &hints, -1), nullptr,
                         G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
  g_object_unref(bus);
}

// The editor's page is drawn by WebKitGTK. The packages ask for it; beside the AppImage and the plain archive it can be missing
// (SteamOS). The system's loader itself says whether all the editor needs is there, without starting it.
bool webview2_available() {
  static std::atomic<bool> known{false};
  if (known) return true;
  if (!fs::exists(interface_program())) return false;
  std::string needs;
  if (const auto loader = PipedChild::start({"/usr/bin/env", "LD_TRACE_LOADED_OBJECTS=1", interface_program()}, true)) {
    char part[4096];
    while (const size_t got = loader->read(part, sizeof(part))) needs.append(part, got);
  }
  known = !needs.empty() && needs.find("not found") == std::string::npos;
  if (!known) BX_LOG_WARN("the editor misses libraries of this system: %s", needs.c_str());
  return known;
}

void notice_editor_needs_webview2() {
  fatal_notice("The editor needs WebKitGTK 4.1. Install it with your system's package manager and open the editor again.");
}

bool launch_editor(const std::vector<std::string>& files, const std::string&, unsigned long& pid, bool preview, void*) {
  if (!webview2_available()) {
    notice_editor_needs_webview2();
    return false;
  }
  std::vector<std::string> command = {interface_program(), "--editor"};
  if (preview) command.push_back("--preview");
  if (const std::string words = l10n::file(); !words.empty()) command.insert(command.end(), {"--language", words});
  command.insert(command.end(), files.begin(), files.end());
  pid = 0;
  if (start_detached_below(command)) return true;
  BX_LOG_ERROR("could not launch the editor");
  return false;
}

bool launch_timeline(const std::string& session, void*& process, unsigned long& pid) {
  process = nullptr;
  pid = 0;
  if (!webview2_available()) {
    notice_editor_needs_webview2();
    return false;
  }
  std::vector<std::string> command = {interface_program(), "--timeline"};
  if (!session.empty()) command.push_back(session);
  if (const std::string words = l10n::file(); !words.empty()) command.insert(command.end(), {"--language", words});
  const pid_t started = start(command);
  if (started < 0) {
    BX_LOG_ERROR("could not launch the timeline preview");
    return false;
  }
  process = new Helper{started, false};
  pid = static_cast<unsigned long>(started);
  return true;
}

bool helper_running(void* process) {
  auto* helper = static_cast<Helper*>(process);
  if (!helper->left && waitpid(helper->pid, nullptr, WNOHANG) != 0) helper->left = true;
  return !helper->left;
}

void end_helper(void* process) {
  if (helper_running(process)) kill(static_cast<Helper*>(process)->pid, SIGKILL);
}

void release_helper(void* process) {
  auto* helper = static_cast<Helper*>(process);
  // It was ended or it left; the wait is what takes it off the process list.
  for (int i = 0; i < 50 && helper_running(process); ++i) sleep_ms(10);
  delete helper;
}

// The desktop entries bring buffrx:// links: join_desktop below.
bool register_link_scheme(const std::string&) { return set_link_scheme_default(); }

// A desktop knows a program by its .desktop file: the menu shows it, the portals give hotkeys and remember what may be recorded under
// its name, and buffrx:// links find it. A system package brings the files; an archive or an AppImage puts them in the person's own
// folder here, again when it has moved. The name is said right after, before libobs asks the portal anything over the same connection:
// a name said later is refused.
void join_desktop(bool own_files) {
  const std::string id = kDesktopId;
  const auto installed = [&id] {
    for (const gchar* const* folder = g_get_system_data_dirs(); *folder; ++folder)
      if (fs::exists(std::string(*folder) + "/applications/" + id + ".desktop")) return true;
    return false;
  };
  // A system package's own start: a copy an AppImage or an archive left in the person's folder would hide the package's entry.
  if (own_files && installed() && fs::launch_path().rfind("/usr/", 0) == 0) {
    for (const std::string& name : {id + ".desktop", id + ".link.desktop"}) {
      const std::string file = std::string(g_get_user_data_dir()) + "/applications/" + name;
      gchar* text = nullptr;
      if (!g_file_get_contents(file.c_str(), &text, nullptr, nullptr)) continue;
      const std::string program = desktop_entry_program(text);
      g_free(text);
      if (stale_desktop_entry(program, fs::exists(program)) && fs::remove_file(file))
        BX_LOG_NOTE("an old menu entry that hid the package's own was removed: %s", name.c_str());
    }
  }
  if (own_files && !installed()) {
    const std::string from = std::filesystem::path(fs::executable_path()).parent_path().parent_path().string() + "/";
    const std::string data = g_get_user_data_dir();
    const std::string menu = data + "/applications/", icons = data + "/icons/hicolor/256x256/apps/";
    const auto read = [](const std::string& path) {
      gchar* text = nullptr;
      gsize size = 0;
      std::string out;
      if (g_file_get_contents(path.c_str(), &text, &size, nullptr)) out.assign(text, size);
      g_free(text);
      return out;
    };
    const auto put = [&read](const std::string& folder, const std::string& name, const std::string& text) {
      if (text.empty() || read(folder + name) == text) return false;
      fs::make_dirs(folder);
      if (write_file_atomic(folder + name, text)) return true;
      BX_LOG_WARN("%s could not be written: the desktop may not give BuffrX its hotkeys", (folder + name).c_str());
      return false;
    };
    put(icons, id + ".png", read(from + id + ".png"));
    bool added = false;
    for (const std::string& name : {id + ".desktop", id + ".link.desktop"})
      if (const std::string text = read(from + name); !text.empty()) added |= put(menu, name, desktop_entry_for(text, fs::launch_path()));
    if (added) BX_LOG_NOTE("BuffrX was added to the desktop's menu");
  }
  if (own_files) set_link_scheme_default();
  wait_for_portal();
  session_bus();
}

std::string pick_folder(const std::string& title, const std::string& start) { return pick(title, start, true, "", {}); }
std::string pick_executable(const std::string& title, const std::string& start) { return pick(title, start, false, "", {}); }
std::string pick_sound(const std::string& title, const std::string& start) {
  return pick(title, start, false, "WAV", {"*.wav", "*.WAV"});
}

namespace {

// Game Mode runs from its own user unit and never reads ~/.config/autostart.
std::string gamemode_unit() {
  const std::string lib = "/usr/lib/systemd/user/";
  if (fs::exists(lib + "gamescope-session.service")) return "gamescope-session.service";
  if (fs::exists(lib + "gamescope-session-plus@.service")) return "gamescope-session-plus@.service";
  if (fs::exists("/usr/share/wayland-sessions/gamescope-session.desktop")) return "gamescope-session.service";
  return std::string();
}

std::string systemd_quoted(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') out += '\\';
    if (c == '%' || c == '$') out += c;
    out += c;
  }
  return out + "\"";
}

bool set_gamemode_autostart(bool enabled, const std::string& command) {
  const std::string folder = std::string(g_get_user_config_dir()) + "/systemd/user";
  const std::string service = folder + "/buffrx-gamemode.service";
  const std::string units[] = {"gamescope-session.service", "gamescope-session-plus@.service"};
  const auto link_of = [&folder](const std::string& unit) {
    return folder + "/" + unit + ".wants/buffrx-gamemode.service";
  };
  if (!enabled) {
    bool ok = !fs::exists(service) || fs::remove_file(service);
    for (const std::string& unit : units) {
      const std::string link = link_of(unit);
      ok = (!fs::exists(link) || fs::remove_file(link)) && ok;
      fs::remove_dir(folder + "/" + unit + ".wants");
    }
    return ok;
  }
  const std::string unit = gamemode_unit();
  if (unit.empty()) return true;
  if (!fs::make_dirs(folder)) {
    BX_LOG_WARN("the Game Mode service folder could not be created");
    return false;
  }
  // systemd applies Wants from a template's .wants to every instance, but PartOf and After only match an exact
  // instance. List the gamescope-session-plus@ names used on ChimeraOS and Bazzite beside the template.
  const std::string scope = unit == "gamescope-session-plus@.service"
                                ? unit + " gamescope-session-plus@steam.service gamescope-session-plus@ogui-steam.service"
                                : unit;
  const std::string text = "[Unit]\nDescription=BuffrX in Game Mode\nAfter=" + scope + "\nPartOf=" + scope +
                           "\n\n[Service]\nType=simple\nExecStart=" + command +
                           "\nRestart=no\n\n[Install]\nWantedBy=" + unit + "\n";
  if (!write_file_atomic(service, text)) {
    BX_LOG_WARN("the Game Mode service could not be written: BuffrX will not start in Game Mode");
    return false;
  }
  for (const std::string& other : units) {
    const std::string old = link_of(other);
    if (other != unit && fs::exists(old)) fs::remove_file(old);
  }
  const std::string wants = folder + "/" + unit + ".wants";
  const std::string link = link_of(unit);
  if (!fs::make_dirs(wants) || (fs::exists(link) && !fs::remove_file(link))) return false;
  if (::symlink("../buffrx-gamemode.service", link.c_str()) != 0) {
    BX_LOG_WARN("the Game Mode service could not be linked");
    return false;
  }
  return true;
}

}  // namespace

// ~/.config/autostart, which every desktop reads; Game Mode also gets a unit of its own. The file carries the desktop file's name, because
// the desktop knows a program it starts by that name, and remembers the screen it may capture under it.
bool set_launch_on_startup(bool enabled, const std::string& exe_path) {
  const std::string folder = std::string(g_get_user_config_dir()) + "/autostart";
  const std::string file = folder + "/" + kDesktopId + ".desktop", earlier = folder + "/buffrx.desktop";
  bool autostart_ok = true;
  if (!enabled) {
    autostart_ok = (!fs::exists(file) || fs::remove_file(file)) && (!fs::exists(earlier) || fs::remove_file(earlier));
  } else {
    const std::string command = desktop_quoted(exe_path) + " --autostart";
    std::error_code failed;
    std::filesystem::create_directories(folder, failed);
    autostart_ok = write_file_atomic(file, "[Desktop Entry]\nType=Application\nName=BuffrX\nComment=Keeps the last moments of your game\nExec=" + command +
                                                "\nIcon=app.buffrx.BuffrX\nTerminal=false\nX-GNOME-Autostart-enabled=true\n");
    // The old name goes only once the new file is there: a failed write must leave the old startup entry working.
    if (autostart_ok) autostart_ok = !fs::exists(earlier) || fs::remove_file(earlier);
  }
  return set_gamemode_autostart(enabled, systemd_quoted(exe_path) + " --autostart") && autostart_ok;
}

unsigned long relaunch_as_administrator() { return kElevationDeclined; }  // kAdministratorStart is false: nothing asks

bool ProcessExitWatch::open(uint32_t pid) {
  close();
  const long watched = pid ? syscall(SYS_pidfd_open, static_cast<pid_t>(pid), 0) : -1;
  if (watched >= 0) handle_ = reinterpret_cast<void*>(watched + 1);  // 0 is a file number too
  return handle_ != nullptr;
}

// Another program's exit code is told to its parent alone: it left, and that is all that is known.
bool ProcessExitWatch::exited(uint32_t& code) {
  if (!handle_) return false;
  GPollFD poll{static_cast<gint>(reinterpret_cast<intptr_t>(handle_) - 1), G_IO_IN, 0};
  if (g_poll(&poll, 1, 0) <= 0) return false;
  code = 0;
  return true;
}

void ProcessExitWatch::close() {
  if (handle_) ::close(static_cast<int>(reinterpret_cast<intptr_t>(handle_) - 1));
  handle_ = nullptr;
}

}  // namespace bx
