#include "kwin_windows.h"

#include <cstdlib>
#include <cstring>
#include <mutex>

#include "../../shared/files.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "desktop_bus.h"

namespace bx {
namespace {

constexpr char kScriptName[] = "app.buffrx.windows";
constexpr char kObject[] = "/app/buffrx/Windows";
constexpr char kKwin[] = "org.kde.KWin";

// Runs inside KWin and tells BuffrX about the windows when one opens, closes, comes to the front or fills the screen. %1 is BuffrX's
// name on the bus. KWin 5 has other names for the list and the front window.
constexpr char kScript[] = R"js(
function list() { return workspace.windowList ? workspace.windowList() : workspace.clientList(); }
function front() { return workspace.windowList ? workspace.activeWindow : workspace.activeClient; }
function say() {
  const active = front();
  const windows = [];
  for (const w of list()) {
    if (!w.normalWindow) continue;
    const g = w.frameGeometry;
    if (!g) continue;
    windows.push({
      id: String(w.internalId), pid: w.pid, title: w.caption, app: String(w.resourceClass), x11: String(w).indexOf("X11") >= 0,
      fullscreen: w.fullScreen, minimized: w.minimized, front: w === active, output: w.output ? w.output.name : "",
      x: Math.round(g.x), y: Math.round(g.y), width: Math.round(g.width), height: Math.round(g.height)
    });
  }
  callDBus("%1", "/app/buffrx/Windows", "app.buffrx.Windows", "Say", JSON.stringify(windows));
}
function watch(w) {
  if (!w.normalWindow || !w.frameGeometry) return;
  let width = w.frameGeometry.width, height = w.frameGeometry.height;
  if (w.fullScreenChanged) w.fullScreenChanged.connect(say);
  if (w.minimizedChanged) w.minimizedChanged.connect(say);
  if (w.captionChanged) w.captionChanged.connect(function () { if (w === front()) say(); });
  if (w.frameGeometryChanged) {
    w.frameGeometryChanged.connect(function () {
      const g = w.frameGeometry;
      if (!g || w.move || w.resize || (g.width === width && g.height === height)) return;
      width = g.width;
      height = g.height;
      say();
    });
  }
}
list().forEach(watch);
if (workspace.windowList) {
  workspace.windowAdded.connect(function (w) { watch(w); say(); });
  workspace.windowRemoved.connect(say);
  workspace.windowActivated.connect(say);
} else {
  workspace.clientAdded.connect(function (w) { watch(w); say(); });
  workspace.clientRemoved.connect(say);
  workspace.clientActivated.connect(say);
}
say();
)js";

constexpr char kInterface[] =
    "<node><interface name='app.buffrx.Windows'><method name='Say'><arg type='s' name='windows' direction='in'/></method></interface></node>";

std::mutex g_mutex;
WaylandSnapshot g_said;  // under g_mutex

// From here on everything runs in the main loop, and no call to KWin is waited for.
guint g_watch = 0, g_object = 0;

void on_say(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* arguments, GDBusMethodInvocation* call, gpointer) {
  const gchar* text = nullptr;
  g_variant_get(arguments, "(&s)", &text);
  WaylandSnapshot said = parse_kwin_windows(text);
  g_dbus_method_invocation_return_value(call, nullptr);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_said = std::move(said);
}

GVariant* answer_of(GObject* bus, GAsyncResult* result) {
  GError* failed = nullptr;
  GVariant* answer = g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), result, &failed);
  if (failed) BX_LOG_WARN("KWin gave no window list: %s", failed->message);
  g_clear_error(&failed);
  return answer;
}

void on_run(GObject* bus, GAsyncResult* result, gpointer) {
  if (GVariant* done = answer_of(bus, result)) g_variant_unref(done);
}

void on_load(GObject* object, GAsyncResult* result, gpointer) {
  GVariant* answer = answer_of(object, result);
  if (!answer) return;
  gint32 number = -1;
  g_variant_get(answer, "(i)", &number);
  g_variant_unref(answer);
  if (number < 0) return;
  // KWin 6 keeps its scripts under /Scripting, KWin 5 at the root: the one that is not there answers with an error nobody needs.
  for (const std::string folder : {"/Scripting/Script", "/"})
    g_dbus_connection_call(G_DBUS_CONNECTION(object), kKwin, (folder + std::to_string(number)).c_str(), "org.kde.kwin.Script", "run", nullptr, nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, folder == "/" ? nullptr : on_run, nullptr);
}

void unload(GDBusConnection* bus) {
  g_dbus_connection_call(bus, kKwin, "/Scripting", "org.kde.kwin.Scripting", "unloadScript", g_variant_new("(s)", kScriptName), nullptr,
                         G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
}

std::string script_file() {
  const char* runtime = std::getenv("XDG_RUNTIME_DIR");
  return runtime && *runtime ? std::string(runtime) + "/buffrx-windows.js" : std::string();
}

void on_kwin(GDBusConnection* bus, const gchar*, const gchar*, gpointer) {
  const std::string file = script_file();
  const char* unique = bus ? g_dbus_connection_get_unique_name(bus) : nullptr;
  if (file.empty() || !unique || !*unique) return;
  std::string script = kScript;
  script.replace(script.find("%1"), 2, unique);
  if (!write_file_atomic(file, script)) return;
  unload(bus);  // one that a crash left behind tells a name that is gone
  g_dbus_connection_call(bus, kKwin, "/Scripting", "org.kde.kwin.Scripting", "loadScript", g_variant_new("(ss)", file.c_str(), kScriptName),
                         G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, on_load, nullptr);
}

void on_kwin_gone(GDBusConnection*, const gchar*, gpointer) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_said = WaylandSnapshot();
}

bool said_windows(WaylandSnapshot& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  out = g_said;
  return true;
}

}  // namespace

void start_kwin_windows() {
  const char *desktop = std::getenv("XDG_CURRENT_DESKTOP"), *display = std::getenv("WAYLAND_DISPLAY");
  if (!desktop || !std::strstr(desktop, "KDE") || !display || !*display) return;
  GDBusConnection* bus = session_bus();
  if (!bus) return;
  static GDBusNodeInfo* const described = g_dbus_node_info_new_for_xml(kInterface, nullptr);
  static const GDBusInterfaceVTable calls = {on_say, nullptr, nullptr, {}};
  g_object = g_dbus_connection_register_object(bus, kObject, described->interfaces[0], &calls, nullptr, nullptr, nullptr);
  // KWin may restart in the middle of a session: each one is given the script again.
  if (!g_object) return;
  g_watch = g_bus_watch_name_on_connection(bus, kKwin, G_BUS_NAME_WATCHER_FLAGS_NONE, on_kwin, on_kwin_gone, nullptr, nullptr);
  set_desktop_windows(said_windows);
}

void end_kwin_windows() {
  if (!g_watch) return;
  GDBusConnection* bus = session_bus();
  g_bus_unwatch_name(g_watch);
  g_dbus_connection_unregister_object(bus, g_object);
  g_watch = g_object = 0;
  unload(bus);
  fs::remove_file(script_file());
  g_dbus_connection_flush_sync(bus, nullptr, nullptr);
}

}  // namespace bx
