#include "desktop_bus.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "platform_math.h"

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

// For a portal without the registry, which reads the name from the systemd unit.
void move_to_own_scope(GDBusConnection* bus) {
  const auto unit = [] {
    std::ifstream file("/proc/self/cgroup");
    return std::string(std::istreambuf_iterator<char>(file), {});
  };
  if (!needs_own_scope(unit(), kDesktopId)) return;
  const std::string name = std::string("app-") + kDesktopId + "-" + std::to_string(getpid()) + ".scope";
  const guint32 pid = static_cast<guint32>(getpid());
  GVariantBuilder properties;
  g_variant_builder_init(&properties, G_VARIANT_TYPE("a(sv)"));
  g_variant_builder_add(&properties, "(sv)", "PIDs", g_variant_new_fixed_array(G_VARIANT_TYPE_UINT32, &pid, 1, sizeof pid));
  GVariant* job = g_dbus_connection_call_sync(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                                              "StartTransientUnit", g_variant_new("(ssa(sv)a(sa(sv)))", name.c_str(), "fail", &properties, nullptr),
                                              nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
  if (!job) return;  // no systemd: the portal has no name to read either
  g_variant_unref(job);
  for (int look = 0; look < 50 && needs_own_scope(unit(), kDesktopId); ++look) sleep_ms(20);
}

// Who is asking, said before the first portal question: the dialogs name BuffrX, and the desktop remembers the answers under it.
// Refused by an older portal, inside a Flatpak (which is known already) and without the package's desktop file; all three work on.
// Each portal is told once: one that ended forgot the name with everything else.
void tell_our_name(GDBusConnection* bus) {
  static std::mutex one_at_a_time;
  static std::string& knows = *new std::string;  // the portal that was told, by its name on the bus; never freed: a thread may still ask at exit
  std::lock_guard<std::mutex> lock(one_at_a_time);
  const gchar* unique = g_dbus_connection_get_unique_name(bus);
  const std::string peer = unique ? unique : "";
  const auto portal = [bus] {
    std::string owner;
    GVariant* found = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner",
                                                  g_variant_new("(s)", "org.freedesktop.portal.Desktop"), G_VARIANT_TYPE("(s)"),
                                                  G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
    if (!found) return owner;
    const gchar* name = "";
    g_variant_get(found, "(&s)", &name);
    owner = name;
    g_variant_unref(found);
    return owner;
  };
  const std::string asked = portal();  // empty: the question below starts it
  const std::string key = asked + "|" + peer;
  if (!knows.empty() && key == knows) return;
  GError* refused = nullptr;
  GVariant* told = nullptr;
  // A desktop entry written a moment ago is not always seen at once.
  for (int look = 0; !told && look < 5; ++look) {
    if (look) sleep_ms(200);
    g_clear_error(&refused);
    told = g_dbus_connection_call_sync(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                       "org.freedesktop.host.portal.Registry", "Register", g_variant_new("(sa{sv})", kDesktopId, nullptr),
                                       nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &refused);
    if (refused && !strstr(refused->message, "App info not found")) break;
  }
  if (refused) {
    BX_LOG_NOTE("the desktop was not told BuffrX's name: %s", refused->message);
    move_to_own_scope(bus);
  }
  g_clear_error(&refused);
  if (!told) return;
  g_variant_unref(told);
  knows = (asked.empty() ? portal() : asked) + "|" + peer;
}

void tell_again(GDBusConnection* bus) {
  if (!bus) return;
  g_object_ref(bus);
  std::thread([bus] {
    tell_our_name(bus);
    g_object_unref(bus);
  }).detach();
}
std::atomic<bool> g_portal_there{false};
std::atomic<unsigned> g_portals_gone{0};  // each took the questions it was asked along
void on_portal(GDBusConnection* bus, const gchar*, const gchar*, gpointer) {
  g_portal_there = true;
  tell_again(bus);
}
void on_portal_gone(GDBusConnection* bus, const gchar*, gpointer) {
  if (g_portal_there.exchange(false)) ++g_portals_gone;
  if (bus) tell_again(bus);  // the question starts it again
}

struct BusCache {
  std::mutex mutex;
  GDBusConnection* bus = nullptr;
  guint portal_watch = 0;
  bool logged_failure = false;
  // Callers borrow the returned pointer without refcounting; keep closed handles alive for process lifetime so a
  // reconnect can never free a bus another thread is still calling.
  std::vector<GDBusConnection*> retired;
};

GDBusConnection* cached_bus(BusCache& cache, GBusType type, bool session) {
  std::lock_guard<std::mutex> lock(cache.mutex);
  if (cache.bus && g_dbus_connection_is_closed(cache.bus)) {
    if (cache.portal_watch) {
      g_bus_unwatch_name(cache.portal_watch);
      cache.portal_watch = 0;
    }
    cache.retired.push_back(cache.bus);
    cache.bus = nullptr;
  }
  if (!cache.bus) {
    cache.bus = connect(type);
    if (!cache.bus) {
      if (!cache.logged_failure) {
        cache.logged_failure = true;
        BX_LOG_NOTE("could not connect to the %s bus", session ? "session" : "system");
      }
      return nullptr;
    }
    cache.logged_failure = false;
    if (session) {
      tell_our_name(cache.bus);
      cache.portal_watch = g_bus_watch_name_on_connection(cache.bus, "org.freedesktop.portal.Desktop",
                                                          G_BUS_NAME_WATCHER_FLAGS_NONE, on_portal, on_portal_gone,
                                                          nullptr, nullptr);
    }
  }
  return cache.bus;
}

}  // namespace

GDBusConnection* session_bus() {
  static BusCache cache;
  return cached_bus(cache, G_BUS_TYPE_SESSION, true);
}

GDBusConnection* system_bus() {
  static BusCache cache;
  return cached_bus(cache, G_BUS_TYPE_SYSTEM, false);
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
  const char* unique = g_dbus_connection_get_unique_name(bus);
  if (!unique || !*unique) {
    error = "this session's D-Bus connection closed";
    return nullptr;
  }
  std::string sender = unique[0] == ':' ? unique + 1 : unique;
  std::replace(sender.begin(), sender.end(), '.', '_');
  const std::string request = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;

  // A loop of this question's own: the engine's main thread goes on with its work.
  GMainContext* own = g_main_context_new();
  g_main_context_push_thread_default(own);
  Answer answer;
  const guint heard = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
                                                         request.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_response, &answer, nullptr);
  const unsigned gone = g_portals_gone;
  GError* failed = nullptr;
  GVariant* handle = g_dbus_connection_call_sync(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", interface, method,
                                                 arguments(token.c_str()), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &failed);
  if (!handle) {
    error = failed ? failed->message : "the desktop did not answer";
    if (failed) g_error_free(failed);
  } else {
    g_variant_unref(handle);
    const uint64_t until = uptime_ms() + timeout_ms;
    while (!answer.arrived && g_portals_gone == gone && uptime_ms() < until) {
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
