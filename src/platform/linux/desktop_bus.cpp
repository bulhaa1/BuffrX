#include "desktop_bus.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "../../shared/fs.h"
#include "../../shared/log.h"

namespace bx {
namespace {

GDBusConnection* connect(GBusType type) {
  GError* failed = nullptr;
  GDBusConnection* bus = g_bus_get_sync(type, nullptr, &failed);
  if (failed) g_error_free(failed);
  if (bus) g_dbus_connection_set_exit_on_close(bus, FALSE);  // a bus that goes away must not take the recording with it
  return bus;
}

struct Answer {
  bool arrived = false;
  guint32 code = 2;
  GVariant* results = nullptr;
};

void on_response(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer data) {
  auto& answer = *static_cast<Answer*>(data);
  if (answer.arrived) return;
  g_variant_get(parameters, "(u@a{sv})", &answer.code, &answer.results);
  answer.arrived = true;
}

}  // namespace

GDBusConnection* session_bus() {
  static GDBusConnection* const bus = [] {
    GDBusConnection* made = connect(G_BUS_TYPE_SESSION);
    // Who is asking, said before the first portal question: the dialogs name BuffrX, and the desktop remembers the answers under it.
    // Refused by an older portal, inside a Flatpak (which is known already) and without the package's desktop file; all three work on.
    GError* refused = nullptr;
    GVariant* told = nullptr;
    // A desktop entry written a moment ago is not always seen at once.
    for (int look = 0; made && !told && look < 5; ++look) {
      if (look) sleep_ms(200);
      g_clear_error(&refused);
      told = g_dbus_connection_call_sync(made, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                         "org.freedesktop.host.portal.Registry", "Register", g_variant_new("(sa{sv})", kDesktopId, nullptr),
                                         nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &refused);
      if (refused && !strstr(refused->message, "App info not found")) break;
    }
    if (refused) BX_LOG_NOTE("the desktop was not told BuffrX's name: %s", refused->message);
    g_clear_error(&refused);
    if (told) g_variant_unref(told);
    return made;
  }();
  return bus;
}

GDBusConnection* system_bus() {
  static GDBusConnection* const bus = connect(G_BUS_TYPE_SYSTEM);
  return bus;
}

GVariant* portal_ask(const char* interface, const char* method, const std::function<GVariant*(const char* token)>& arguments,
                     unsigned timeout_ms, std::string& error) {
  GDBusConnection* bus = session_bus();
  if (!bus) {
    error = "this session has no D-Bus";
    return nullptr;
  }
  static std::atomic<unsigned> asked{0};
  const std::string token = "buffrx" + std::to_string(process_id()) + "_" + std::to_string(++asked);
  // The answer comes to an object whose name is known before the question is asked, so it cannot arrive unheard.
  std::string sender = g_dbus_connection_get_unique_name(bus) + 1;
  std::replace(sender.begin(), sender.end(), '.', '_');
  const std::string request = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;

  // A loop of this question's own: the engine's main thread goes on with its work.
  GMainContext* own = g_main_context_new();
  g_main_context_push_thread_default(own);
  Answer answer;
  const guint heard = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
                                                         request.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_response, &answer, nullptr);
  GError* failed = nullptr;
  GVariant* handle = g_dbus_connection_call_sync(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", interface, method,
                                                 arguments(token.c_str()), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &failed);
  if (!handle) {
    error = failed ? failed->message : "the desktop did not answer";
    if (failed) g_error_free(failed);
  } else {
    g_variant_unref(handle);
    const uint64_t until = uptime_ms() + timeout_ms;
    while (!answer.arrived && uptime_ms() < until) {
      if (!g_main_context_iteration(own, FALSE)) sleep_ms(10);
    }
    if (!answer.arrived) error = "nobody answered";
    else if (answer.code != 0) error = answer.code == 1 ? "cancelled" : "the desktop refused";
  }
  g_dbus_connection_signal_unsubscribe(bus, heard);
  while (g_main_context_iteration(own, FALSE)) {
  }
  g_main_context_pop_thread_default(own);
  g_main_context_unref(own);
  if (answer.results && answer.code != 0) {
    g_variant_unref(answer.results);
    return nullptr;
  }
  return answer.results;
}

}  // namespace bx
