// When the person last pressed a key or moved the mouse on Linux: the Wayland idle notification protocol, with
// GNOME's idle monitor when the compositor has no such protocol (Mutter before it had it), and X11's screen saver
// extension. A controller is not a keyboard or mouse here either, as GetLastInputInfo does not count one.
#include "idle_watch.h"

#include <gio/gio.h>
#include <poll.h>
#include <sys/uio.h>
#include <wayland-client.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "desktop_bus.h"
#include "graphics_display.h"

namespace bx {
namespace {

constexpr uint32_t kNotifyTimeoutMs = 15000;  // the compositor says "idle" this long after the last input
constexpr uint64_t kLingerMs = 30000;         // stop listening when no rule has asked for this long
constexpr uint64_t kGnomeRefreshMs = 5000;    // GNOME's idle time is asked at most this often
constexpr unsigned kGnomeCallTimeoutMs = 200;  // never hold the window thread on a stuck bus

bool on_wayland() {
  const char* kind = graphics_display_kind();
  if (kind && *kind) return std::strcmp(kind, "wayland") == 0;
  const char* wayland = std::getenv("WAYLAND_DISPLAY");
  return wayland && *wayland;
}

// ---------------------------------------------------------------- Wayland
// The interface tables wayland-scanner would write for ext-idle-notify-v1, filled in by hand as clipboard.cpp does
// for the data-control protocol, so no wayland-protocols package is needed at build time.
struct IdleProtocol {
  wl_interface notifier{}, notification{};
  std::string names[2];
  const wl_interface* notification_types[1] = {&notification};
  const wl_interface* request_types[3] = {&notification, nullptr, &wl_seat_interface};
  const wl_interface* no_types[2] = {nullptr, nullptr};
  wl_message notifier_requests[3] = {
      {"destroy", "", no_types},
      {"get_idle_notification", "nuo", request_types},
      {"get_input_idle_notification", "nuo", request_types},
  };
  wl_message notification_requests[1] = {{"destroy", "", no_types}};
  wl_message notification_events[2] = {{"idled", "", no_types}, {"resumed", "", no_types}};

  IdleProtocol() {
    names[0] = "ext_idle_notifier_v1";
    names[1] = "ext_idle_notification_v1";
    notifier = {names[0].c_str(), 2, 3, notifier_requests, 0, nullptr};
    notification = {names[1].c_str(), 2, 1, notification_requests, 2, notification_events};
  }
};

IdleProtocol& idle_protocol() {
  static IdleProtocol protocol;
  return protocol;
}

void seat_capabilities(void*, wl_seat*, uint32_t) {}
void seat_name(void*, wl_seat*, const char*) {}
constexpr wl_seat_listener kSeatListener = {seat_capabilities, seat_name};

class IdleWatch {
 public:
  ~IdleWatch() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
  }

  bool query(uint32_t& tick) {
    if (!on_wayland()) return x11_query(tick);
    if (!wayland_lost_.load()) {
      {
        std::lock_guard<std::mutex> lock(thread_mutex_);
        asked_ms_ = uptime_ms();
        if (!running_.load() && !wayland_lost_.load()) {
          if (thread_.joinable()) thread_.join();
          ready_ = false;
          idle_ = false;
          stop_ = false;
          running_ = true;
          thread_ = std::thread([this] { wayland_main(); });
        }
      }
      if (!wayland_lost_.load()) {
        if (running_.load() && ready_.load()) {
          tick = idle_notification_input(idle_.load(), idle_tick_.load(), kNotifyTimeoutMs, tick_ms());
          return true;
        }
        return false;  // still connecting or discovering the protocol
      }
    }
    return gnome_query(tick);
  }

  void notification_idled() {
    idle_tick_ = static_cast<uint32_t>(tick_ms() - kNotifyTimeoutMs);
    idle_ = true;
  }
  void notification_resumed() { idle_ = false; }

 private:
  struct Connection {
    IdleWatch* watch = nullptr;
    wl_proxy* seat = nullptr;
    wl_proxy* notifier = nullptr;
    wl_proxy* notification = nullptr;
    uint32_t notifier_version = 0;
  };

  static void on_global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
    auto& connection = *static_cast<Connection*>(data);
    if (!connection.notifier && std::strcmp(interface, "ext_idle_notifier_v1") == 0) {
      connection.notifier_version = std::min(version, 2u);
      connection.notifier = static_cast<wl_proxy*>(
          wl_registry_bind(registry, name, &idle_protocol().notifier, connection.notifier_version));
    } else if (!connection.seat && std::strcmp(interface, "wl_seat") == 0) {
      connection.seat = static_cast<wl_proxy*>(wl_registry_bind(registry, name, &wl_seat_interface, 1));
      wl_seat_add_listener(reinterpret_cast<wl_seat*>(connection.seat), &kSeatListener, nullptr);
    }
  }
  static void on_global_remove(void*, wl_registry*, uint32_t) {}

  static int on_notification(const void*, void* target, uint32_t opcode, const wl_message*, wl_argument*) {
    auto* connection = static_cast<Connection*>(wl_proxy_get_user_data(static_cast<wl_proxy*>(target)));
    if (!connection || !connection->watch) return 0;
    if (opcode == 0) connection->watch->notification_idled();
    else if (opcode == 1) connection->watch->notification_resumed();
    return 0;
  }

  void wayland_main() {
    wl_display* display = wl_display_connect(nullptr);
    if (!display) {
      wayland_lost_ = true;
      running_ = false;
      return;
    }
    Connection connection;
    connection.watch = this;
    wl_registry* registry = wl_display_get_registry(display);
    static const wl_registry_listener kRegistryListener = {on_global, on_global_remove};
    wl_registry_add_listener(registry, &kRegistryListener, &connection);
    const bool discovered = wl_display_roundtrip(display) >= 0 && wl_display_roundtrip(display) >= 0;
    if (!discovered || !connection.notifier || !connection.seat) {
      if (discovered && !connection.notifier)
        BX_LOG_NOTE("the compositor has no ext-idle-notify-v1: trying the desktop's idle monitor");
      ready_ = false;
      wayland_lost_ = true;
      wl_display_disconnect(display);
      running_ = false;
      return;
    }
    connection.notification =
        wl_proxy_marshal_flags(connection.notifier, idle_notify_request_opcode(connection.notifier_version),
                               &idle_protocol().notification, connection.notifier_version, 0, nullptr, kNotifyTimeoutMs,
                               connection.seat);
    if (!connection.notification) {
      wayland_lost_ = true;
      wl_display_disconnect(display);
      running_ = false;
      return;
    }
    wl_proxy_add_dispatcher(connection.notification, on_notification, nullptr, &connection);
    wl_display_flush(display);
    if (wl_display_get_error(display) != 0) {
      wayland_lost_ = true;
      wl_display_disconnect(display);
      running_ = false;
      return;
    }
    ready_ = true;
    bool broken = false;
    while (!stop_.load()) {
      if (uptime_ms() - asked_ms_.load() > kLingerMs) break;
      if (wl_display_dispatch_pending(display) < 0) {
        broken = true;
        break;
      }
      if (wl_display_flush(display) < 0 && errno != EAGAIN) {
        broken = true;
        break;
      }
      if (wl_display_prepare_read(display) != 0) continue;
      pollfd fd{wl_display_get_fd(display), POLLIN, 0};
      const int ready = poll(&fd, 1, 250);
      if (ready > 0 && (fd.revents & POLLIN)) {
        if (wl_display_read_events(display) < 0) {
          broken = true;
          break;
        }
      } else {
        wl_display_cancel_read(display);
        if (ready < 0 && errno != EINTR) {
          broken = true;
          break;
        }
        if (ready > 0 && (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
          broken = true;
          break;
        }
      }
    }
    ready_ = false;
    if (broken) wayland_lost_ = true;
    wl_display_disconnect(display);
    running_ = false;
  }

  // ---------------------------------------------------------------- GNOME
  bool gnome_query(uint32_t& tick) {
    static std::mutex mutex;
    static bool have = false;
    static uint32_t last_tick = 0;
    static uint64_t checked_at = 0;
    std::lock_guard<std::mutex> lock(mutex);
    const uint64_t now = uptime_ms();
    if (checked_at != 0 && now >= checked_at && now - checked_at < kGnomeRefreshMs) {
      if (!have) return false;
      tick = last_tick;
      return true;
    }
    checked_at = now;
    GDBusConnection* bus = session_bus();
    GVariant* answer = nullptr;
    if (bus) {
      answer = g_dbus_connection_call_sync(bus, "org.gnome.Mutter.IdleMonitor", "/org/gnome/Mutter/IdleMonitor/Core",
                                           "org.gnome.Mutter.IdleMonitor", "GetIdletime", nullptr, G_VARIANT_TYPE("(t)"),
                                           G_DBUS_CALL_FLAGS_NONE, kGnomeCallTimeoutMs, nullptr, nullptr);
    }
    if (!answer) {
      have = false;
      return false;
    }
    guint64 idle_ms = 0;
    g_variant_get(answer, "(t)", &idle_ms);
    g_variant_unref(answer);
    last_tick = idle_input_from_age(now, idle_ms);
    have = true;
    tick = last_tick;
    return true;
  }

  // ---------------------------------------------------------------- X11
  bool x11_query(uint32_t& tick) {
    static std::mutex mutex;
    static xcb_connection_t* connection = nullptr;
    static bool tried = false;
    static bool available = false;
    static xcb_extension_t extension = {"MIT-SCREEN-SAVER", 0};
    std::lock_guard<std::mutex> lock(mutex);
    if (!tried) {
      tried = true;
      connection = xcb_connect(nullptr, nullptr);
      if (!connection || xcb_connection_has_error(connection)) {
        if (connection) xcb_disconnect(connection);
        connection = nullptr;
        return false;
      }
      const xcb_query_extension_reply_t* reply = xcb_get_extension_data(connection, &extension);
      available = reply && reply->present;
      if (!available) {
        xcb_disconnect(connection);
        connection = nullptr;
        return false;
      }
    }
    if (!available || !connection) return false;
    if (xcb_connection_has_error(connection)) {
      xcb_disconnect(connection);
      connection = nullptr;
      available = false;
      return false;
    }
    const xcb_setup_t* setup = xcb_get_setup(connection);
    const xcb_screen_t* screen = setup ? xcb_setup_roots_iterator(setup).data : nullptr;
    if (!screen) return false;
    // MIT-SCREEN-SAVER QueryInfo (minor 1): one drawable, a 32-byte reply whose idle count sits at offset 16.
    struct QueryInfo {
      uint8_t major_opcode, minor_opcode;
      uint16_t length;
      uint32_t drawable;
    } request{0, 0, 0, screen->root};
    iovec parts[4];
    parts[2] = {&request, sizeof(request)};
    parts[3] = {nullptr, 0};
    const xcb_protocol_request_t protocol{2, &extension, 1, 0};
    const unsigned int sequence = xcb_send_request(connection, XCB_REQUEST_CHECKED, parts + 2, &protocol);
    if (!sequence) return false;
    xcb_generic_error_t* error = nullptr;
    void* reply = xcb_wait_for_reply(connection, sequence, &error);
    if (error) std::free(error);
    if (!reply) return false;
    uint32_t idle_ms = 0;
    std::memcpy(&idle_ms, static_cast<const uint8_t*>(reply) + 16, sizeof(idle_ms));
    std::free(reply);
    tick = idle_input_from_age(uptime_ms(), idle_ms);
    return true;
  }

  std::mutex thread_mutex_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> running_{false};
  std::atomic<bool> ready_{false};
  std::atomic<bool> idle_{false};
  std::atomic<uint32_t> idle_tick_{0};
  std::atomic<bool> wayland_lost_{false};
  std::atomic<uint64_t> asked_ms_{0};
};

}  // namespace

bool idle_watch_last_input(uint32_t& tick) {
  static IdleWatch watch;
  return watch.query(tick);
}

}  // namespace bx
