#include "wayland_windows.h"

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "hyprland_keys.h"
#include "processes.h"

namespace bx {
namespace {

constexpr uint64_t kCacheMs = 250;
constexpr int kHyprlandTimeoutMs = 200;
constexpr uint64_t kLingerMs = 30000;

std::atomic<bool (*)(WaylandSnapshot&)> g_desktop_windows{nullptr};

void resolve_program(WaylandWindow& window) {
  if (window.pid != 0) {
    AutoProcessNode node;
    window.exe = process_node(window.pid, node) && !node.exe.empty() ? node.exe : std::string("unknown");
  } else {
    window.exe = window.app_id.empty() ? std::string("unknown") : window.app_id;
  }
}

WaylandSnapshot hyprland_snapshot() {
  WaylandSnapshot snapshot;
  const std::string folder = hyprland_folder();
  if (folder.empty()) return snapshot;
  std::string clients_text, monitors_text, active_text;
  if (!hyprland_request(folder, "j/clients", kHyprlandTimeoutMs, clients_text)) return snapshot;
  std::vector<std::pair<int, std::string>> monitors;
  if (hyprland_request(folder, "j/monitors", kHyprlandTimeoutMs, monitors_text)) monitors = parse_hyprland_monitors(monitors_text);
  for (WaylandWindow& window : parse_hyprland_clients(clients_text, monitors)) {
    if (window.xwayland || (window.title.empty() && window.app_id.empty())) continue;
    resolve_program(window);
    snapshot.windows.push_back(std::move(window));
  }
  if (hyprland_request(folder, "j/activewindow", kHyprlandTimeoutMs, active_text)) {
    WaylandWindow front;
    if (parse_hyprland_active(active_text, monitors, front) && !front.xwayland &&
        (!front.title.empty() || !front.app_id.empty())) {
      bool matched = false;
      for (const WaylandWindow& window : snapshot.windows) {
        if (window.id == front.id) {
          snapshot.front = window;
          matched = true;
          break;
        }
      }
      if (!matched) {
        resolve_program(front);
        snapshot.front = std::move(front);
      }
      snapshot.has_front = true;
    }
  }
  return snapshot;
}

// ---------------------------------------------------------------- wlr foreign toplevel
struct ToplevelProtocol {
  wl_interface manager{}, handle{};
  std::string manager_name, handle_name;
  const wl_interface* handle_types[1] = {&handle};
  const wl_interface* nothing[2] = {nullptr, nullptr};
  const wl_interface* seat_types[1] = {&wl_seat_interface};
  const wl_interface* output_types[1] = {&wl_output_interface};
  const wl_interface* rectangle_types[5] = {&wl_surface_interface, nullptr, nullptr, nullptr, nullptr};
  wl_message manager_requests[1] = {{"stop", "", nothing}};
  wl_message manager_events[2] = {{"toplevel", "n", handle_types}, {"finished", "", nothing}};
  wl_message handle_requests[10] = {
      {"set_maximized", "", nothing},   {"unset_maximized", "", nothing}, {"set_minimized", "", nothing},
      {"unset_minimized", "", nothing}, {"activate", "o", seat_types},    {"close", "", nothing},
      {"set_rectangle", "oiiii", rectangle_types},                      {"destroy", "", nothing},
      {"set_fullscreen", "?o", output_types},                           {"unset_fullscreen", "", nothing}};
  wl_message handle_events[8] = {{"title", "s", nothing},
                                 {"app_id", "s", nothing},
                                 {"output_enter", "o", output_types},
                                 {"output_leave", "o", output_types},
                                 {"state", "a", nothing},
                                 {"done", "", nothing},
                                 {"closed", "", nothing},
                                 {"parent", "?o", handle_types}};

  ToplevelProtocol() {
    manager_name = "zwlr_foreign_toplevel_manager_v1";
    handle_name = "zwlr_foreign_toplevel_handle_v1";
    manager = {manager_name.c_str(), 3, 1, manager_requests, 2, manager_events};
    handle = {handle_name.c_str(), 3, 10, handle_requests, 8, handle_events};
  }
};

ToplevelProtocol& toplevel_protocol() {
  static ToplevelProtocol protocol;
  return protocol;
}

// One connection of its own, on its own thread, started by the first question and stopped after 30 s without one.
class ToplevelWatch {
 public:
  ~ToplevelWatch() {
    if (thread_.joinable()) {
      stop_.store(true);
      thread_.join();
    }
  }

  void query(WaylandSnapshot& out) {
    std::lock_guard<std::mutex> life(life_mutex_);
    bool start = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      out = published_;
      asked_ms_.store(uptime_ms());
      if (!running_.load() && !unavailable_.load()) {
        running_.store(true);
        stop_.store(false);
        start = true;
      }
    }
    if (start) {
      if (thread_.joinable()) thread_.join();
      thread_ = std::thread([this] { run(); });
    }
  }

 private:
  struct Connection;
  struct Output {
    std::string name;
    Connection* owner = nullptr;
  };
  struct Handle {
    uintptr_t id = 0;
    wl_proxy* proxy = nullptr;
    std::string title, app_id;
    std::vector<wl_proxy*> outputs;
    bool maximized = false, minimized = false, activated = false, fullscreen = false;
  };
  struct Connection {
    ToplevelWatch* watch = nullptr;
    wl_display* display = nullptr;
    wl_proxy* manager = nullptr;
    std::map<wl_proxy*, Handle> handles;
    std::map<wl_proxy*, Output> outputs;
    uintptr_t next_id = 0;
    bool finished = false;
  };

  static const wl_output_listener& output_listener() {
    static const wl_output_listener listener = {
        [](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {},
        [](void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {},
        [](void*, wl_output*) {},
        [](void*, wl_output*, int32_t) {},
        [](void* data, wl_output*, const char* name) {
          auto& output = *static_cast<Output*>(data);
          if (!name || !*name) return;
          output.name = name;
          if (output.owner) publish(*output.owner);
        },
        [](void*, wl_output*, const char*) {}};
    return listener;
  }

  static void on_global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
    auto& connection = *static_cast<Connection*>(data);
    if (std::strcmp(interface, toplevel_protocol().manager_name.c_str()) == 0 && !connection.manager) {
      connection.manager = static_cast<wl_proxy*>(
          wl_registry_bind(registry, name, &toplevel_protocol().manager, std::min(version, 3u)));
      if (connection.manager) wl_proxy_add_dispatcher(connection.manager, on_manager, nullptr, &connection);
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
      auto* output = static_cast<wl_output*>(
          wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 4u)));
      if (!output) return;
      Output state;
      state.name = "screen-" + std::to_string(connection.outputs.size() + 1);
      state.owner = &connection;
      auto inserted = connection.outputs.emplace(reinterpret_cast<wl_proxy*>(output), std::move(state));
      wl_output_add_listener(output, &output_listener(), &inserted.first->second);
    }
  }

  static int on_manager(const void*, void* target, uint32_t opcode, const wl_message*, wl_argument* arguments) {
    auto& connection = *static_cast<Connection*>(wl_proxy_get_user_data(static_cast<wl_proxy*>(target)));
    if (opcode == 0) {
      auto* proxy = reinterpret_cast<wl_proxy*>(arguments[0].o);
      if (!proxy) return 0;
      Handle handle;
      handle.proxy = proxy;
      handle.id = wayland_window_id(++connection.next_id);
      wl_proxy_add_dispatcher(proxy, on_handle, nullptr, &connection);
      connection.handles.emplace(proxy, std::move(handle));
    } else if (opcode == 1) {
      connection.finished = true;
    }
    return 0;
  }

  static int on_handle(const void*, void* target, uint32_t opcode, const wl_message*, wl_argument* arguments) {
    auto* proxy = static_cast<wl_proxy*>(target);
    auto& connection = *static_cast<Connection*>(wl_proxy_get_user_data(proxy));
    auto found = connection.handles.find(proxy);
    if (found == connection.handles.end()) return 0;
    Handle& handle = found->second;
    switch (opcode) {
      case 0:
        if (arguments[0].s) handle.title = arguments[0].s;
        break;
      case 1:
        if (arguments[0].s) handle.app_id = arguments[0].s;
        break;
      case 2: {
        auto* output = reinterpret_cast<wl_proxy*>(arguments[0].o);
        if (output && std::find(handle.outputs.begin(), handle.outputs.end(), output) == handle.outputs.end())
          handle.outputs.push_back(output);
        break;
      }
      case 3: {
        auto* output = reinterpret_cast<wl_proxy*>(arguments[0].o);
        handle.outputs.erase(std::remove(handle.outputs.begin(), handle.outputs.end(), output), handle.outputs.end());
        break;
      }
      case 4: {
        handle.maximized = handle.minimized = handle.activated = handle.fullscreen = false;
        if (const wl_array* states = arguments[0].a) {
          const auto* values = static_cast<const uint32_t*>(states->data);
          const size_t count = states->size / sizeof(uint32_t);
          for (size_t i = 0; i < count; ++i) {
            if (values[i] == 0) handle.maximized = true;
            else if (values[i] == 1) handle.minimized = true;
            else if (values[i] == 2) handle.activated = true;
            else if (values[i] == 3) handle.fullscreen = true;
          }
        }
        break;
      }
      case 5:
        publish(connection);
        break;
      case 6:
        connection.handles.erase(found);
        wl_proxy_marshal_flags(proxy, 7, nullptr, wl_proxy_get_version(proxy), WL_MARSHAL_FLAG_DESTROY);
        publish(connection);
        break;
      default:
        break;
    }
    return 0;
  }

  static void publish(Connection& connection) {
    WaylandSnapshot snapshot;
    for (const auto& entry : connection.handles) {
      const Handle& handle = entry.second;
      if (handle.title.empty() && handle.app_id.empty()) continue;
      WaylandWindow window;
      window.id = handle.id;
      window.title = handle.title;
      window.app_id = handle.app_id;
      window.minimized = handle.minimized;
      window.maximized = handle.maximized;
      window.fullscreen = handle.fullscreen;
      for (wl_proxy* output : handle.outputs) {
        auto named = connection.outputs.find(output);
        if (named != connection.outputs.end() && !named->second.name.empty()) {
          window.monitor = named->second.name;
          break;
        }
      }
      if (handle.activated && !snapshot.has_front) {
        snapshot.has_front = true;
        snapshot.front = window;
      }
      snapshot.windows.push_back(std::move(window));
    }
    std::lock_guard<std::mutex> lock(connection.watch->mutex_);
    connection.watch->published_ = std::move(snapshot);
  }

  void run() {
    wl_display* display = wl_display_connect(nullptr);
    if (!display) {
      unavailable_.store(true);
      running_.store(false);
      return;
    }
    Connection connection;
    connection.watch = this;
    connection.display = display;
    wl_registry* registry = wl_display_get_registry(display);
    static const wl_registry_listener registry_listener = {on_global, [](void*, wl_registry*, uint32_t) {}};
    wl_registry_add_listener(registry, &registry_listener, &connection);
    const bool discovered = wl_display_roundtrip(display) >= 0;
    if (!discovered || !connection.manager) {
      if (discovered && !connection.manager)
        BX_LOG_NOTE("this desktop does not share its window list; only XWayland windows are seen");
      unavailable_.store(true);
      wl_display_disconnect(display);
      running_.store(false);
      return;
    }
    wl_display_roundtrip(display);  // the initial toplevels and output names
    while (!stop_.load() && !connection.finished) {
      if (uptime_ms() - asked_ms_.load() > kLingerMs) break;
      if (wl_display_dispatch_pending(display) < 0) break;
      if (wl_display_flush(display) < 0 && errno != EAGAIN) break;
      if (wl_display_prepare_read(display) != 0) continue;
      pollfd ready_fd{wl_display_get_fd(display), POLLIN, 0};
      const int ready = poll(&ready_fd, 1, 250);
      if (ready > 0 && (ready_fd.revents & POLLIN)) {
        if (wl_display_read_events(display) < 0) break;
      } else {
        wl_display_cancel_read(display);
        if (ready < 0 && errno != EINTR) break;
        if (ready > 0 && (ready_fd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      published_ = WaylandSnapshot();
    }
    wl_display_disconnect(display);
    running_.store(false);
  }

  std::mutex life_mutex_;
  std::mutex mutex_;
  WaylandSnapshot published_;
  std::atomic<uint64_t> asked_ms_{0};
  std::atomic<bool> stop_{false}, running_{false}, unavailable_{false};
  std::thread thread_;
};

WaylandSnapshot protocol_snapshot() {
  static ToplevelWatch watch;
  WaylandSnapshot raw;
  watch.query(raw);
  WaylandSnapshot out;
  if (raw.windows.empty() && !raw.has_front) return out;
  const std::vector<AutoProcessNode> processes = auto_process_snapshot();
  auto resolve = [&](const WaylandWindow& window) {
    WaylandWindow resolved = window;
    resolved.exe = wayland_app_program(window.app_id, processes, &resolved.pid);
    return resolved;
  };
  for (const WaylandWindow& window : raw.windows) out.windows.push_back(resolve(window));
  if (raw.has_front) {
    out.has_front = true;
    out.front = resolve(raw.front);
  }
  return out;
}

}  // namespace

void set_desktop_windows(bool (*answer)(WaylandSnapshot& out)) { g_desktop_windows = answer; }

WaylandSnapshot wayland_snapshot() {
  static std::mutex mutex;
  static WaylandSnapshot cached;
  static uint64_t cached_at = 0;
  const uint64_t now = uptime_ms();
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (cached_at != 0 && now >= cached_at && now - cached_at < kCacheMs) return cached;
  }
  WaylandSnapshot fresh;
  if (!hyprland_folder().empty()) {
    fresh = hyprland_snapshot();
  } else if (const auto answer = g_desktop_windows.load(); answer && answer(fresh)) {
    for (WaylandWindow& window : fresh.windows) resolve_program(window);
    if (fresh.has_front) resolve_program(fresh.front);
  } else {
    const char* display = std::getenv("WAYLAND_DISPLAY");
    if (display && *display) fresh = protocol_snapshot();
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    cached = fresh;
    cached_at = uptime_ms();  // the asking itself may have taken longer than the answer is kept
  }
  return fresh;
}

}  // namespace bx
