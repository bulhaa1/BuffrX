// Windows as X11 tells them. On an X11 desktop that is every window; on a Wayland one it is the windows of XWayland, which is where
// Proton's and most other games run. A window that is Wayland's own is never shown to another program: there the person picks one in
// the desktop's dialog, and it is in no list here.
#include "../../engine/capture_enum.h"

#include <unistd.h>
#include <xcb/randr.h>
#include <xcb/res.h>
#include <xcb/xcb.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>

#include "../../engine/app_paths.h"
#include "../../engine/fullscreen_math.h"
#include "../../engine/game_watch.h"
#include "../../engine/process_cache.h"
#include "../../shared/fs.h"
#include "processes.h"
#include "game_layer.h"
#include "wayland_windows.h"
#include "x11_window.h"

namespace bx {
namespace {

struct Free {
  void operator()(void* reply) const { std::free(reply); }
};
template <typename T>
using Reply = std::unique_ptr<T, Free>;

struct Monitor {
  std::string name;
  int x = 0, y = 0, width = 0, height = 0;
};

// One connection for everybody, made when it is first needed. xcb hands a request that failed back as an error; Xlib would end the
// process over a window that closed between two questions.
class Desktop {
 public:
  ~Desktop() { close(); }

  // False when there is no X server to ask.
  bool open() {
    const uint64_t now = uptime_ms();
    if (connection_ && !xcb_connection_has_error(connection_)) {
      if (!wayland_ || now - looked_ < 3000) return true;
      // XWayland is started for the programs that need it and ends with the last one: BuffrX must not be the one that keeps it.
      looked_ = now;
      if (!numbers(root_, "_NET_CLIENT_LIST").empty()) return true;
      close();
      return false;
    }
    close();
    if (tried_ && now - tried_ < 3000) return false;
    tried_ = looked_ = now;
    wayland_ = std::getenv("WAYLAND_DISPLAY") != nullptr;
    if (!std::getenv("DISPLAY") || (wayland_ && !xwayland_runs())) return false;
    int number = 0;
    connection_ = xcb_connect(nullptr, &number);
    if (xcb_connection_has_error(connection_)) {
      close();
      return false;
    }
    auto screen = xcb_setup_roots_iterator(xcb_get_setup(connection_));
    for (; number > 0 && screen.rem > 1; --number) xcb_screen_next(&screen);
    root_ = screen.data->root;
    return true;
  }

  xcb_connection_t* connection() const { return connection_; }
  xcb_window_t root() const { return root_; }

  xcb_atom_t atom(const char* name) {
    const auto known = atoms_.find(name);
    if (known != atoms_.end()) return known->second;
    const Reply<xcb_intern_atom_reply_t> reply(
        xcb_intern_atom_reply(connection_, xcb_intern_atom(connection_, 0, static_cast<uint16_t>(std::strlen(name)), name), nullptr));
    return atoms_[name] = reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
  }

  // A window's property as the 32-bit numbers or the text it holds; empty when it has none.
  std::vector<uint32_t> numbers(xcb_window_t window, const char* name) {
    const Reply<xcb_get_property_reply_t> reply = property(window, atom(name));
    if (!reply || reply->format != 32) return {};
    const auto* values = static_cast<const uint32_t*>(xcb_get_property_value(reply.get()));
    return std::vector<uint32_t>(values, values + static_cast<size_t>(xcb_get_property_value_length(reply.get())) / 4);
  }
  std::string text(xcb_window_t window, xcb_atom_t name) {
    const Reply<xcb_get_property_reply_t> reply = property(window, name);
    if (!reply || reply->format != 8) return {};
    return std::string(static_cast<const char*>(xcb_get_property_value(reply.get())), static_cast<size_t>(xcb_get_property_value_length(reply.get())));
  }

  bool exists(xcb_window_t window) {
    const Reply<xcb_get_window_attributes_reply_t> reply(
        xcb_get_window_attributes_reply(connection_, xcb_get_window_attributes(connection_, window), nullptr));
    return reply != nullptr;
  }

  // The process as the X server itself sees it. What the window says of itself is a number from inside a sandbox for Steam as a
  // Flatpak and for Proton's container, so it is asked only when the server cannot say.
  uint32_t process(xcb_window_t window) {
    const xcb_res_client_id_spec_t spec{window, XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID};
    const Reply<xcb_res_query_client_ids_reply_t> reply(
        has_resources() ? xcb_res_query_client_ids_reply(connection_, xcb_res_query_client_ids(connection_, 1, &spec), nullptr) : nullptr);
    if (reply) {
      for (auto id = xcb_res_query_client_ids_ids_iterator(reply.get()); id.rem; xcb_res_client_id_value_next(&id)) {
        if ((id.data->spec.mask & XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID) && xcb_res_client_id_value_value_length(id.data) > 0)
          return xcb_res_client_id_value_value(id.data)[0];
      }
    }
    const std::vector<uint32_t> said = numbers(window, "_NET_WM_PID");
    return said.empty() ? 0 : said[0];
  }

  bool rectangle(xcb_window_t window, int& x, int& y, int& width, int& height) {
    const Reply<xcb_get_geometry_reply_t> size(xcb_get_geometry_reply(connection_, xcb_get_geometry(connection_, window), nullptr));
    if (!size) return false;
    const Reply<xcb_translate_coordinates_reply_t> place(
        xcb_translate_coordinates_reply(connection_, xcb_translate_coordinates(connection_, window, root_, 0, 0), nullptr));
    x = place ? place->dst_x : size->x;
    y = place ? place->dst_y : size->y;
    width = size->width;
    height = size->height;
    return true;
  }

  std::vector<Monitor> monitors() {
    std::vector<Monitor> list;
    const Reply<xcb_randr_get_monitors_reply_t> reply(
        xcb_randr_get_monitors_reply(connection_, xcb_randr_get_monitors(connection_, root_, 1), nullptr));
    if (!reply) return list;
    for (auto monitor = xcb_randr_get_monitors_monitors_iterator(reply.get()); monitor.rem; xcb_randr_monitor_info_next(&monitor)) {
      Monitor found;
      const Reply<xcb_get_atom_name_reply_t> name(
          xcb_get_atom_name_reply(connection_, xcb_get_atom_name(connection_, monitor.data->name), nullptr));
      if (name) found.name.assign(xcb_get_atom_name_name(name.get()), static_cast<size_t>(xcb_get_atom_name_name_length(name.get())));
      found.x = monitor.data->x;
      found.y = monitor.data->y;
      found.width = monitor.data->width;
      found.height = monitor.data->height;
      list.push_back(std::move(found));
    }
    return list;
  }

 private:
  Reply<xcb_get_property_reply_t> property(xcb_window_t window, xcb_atom_t name) {
    if (name == XCB_ATOM_NONE) return nullptr;
    return Reply<xcb_get_property_reply_t>(
        xcb_get_property_reply(connection_, xcb_get_property(connection_, 0, window, name, XCB_GET_PROPERTY_TYPE_ANY, 0, 16384), nullptr));
  }

  bool has_resources() {
    if (resources_ < 0) {
      const xcb_query_extension_reply_t* extension = xcb_get_extension_data(connection_, &xcb_res_id);
      resources_ = extension && extension->present ? 1 : 0;
      if (resources_) {
        const Reply<xcb_res_query_version_reply_t> version(
            xcb_res_query_version_reply(connection_, xcb_res_query_version(connection_, 1, 2), nullptr));
        resources_ = version && (version->server_major > 1 || version->server_minor >= 2) ? 1 : 0;
      }
    }
    return resources_ > 0;
  }

  static bool xwayland_runs() {
    std::vector<fs::Entry> entries;
    fs::list("/proc", entries);
    return std::any_of(entries.begin(), entries.end(), [](const fs::Entry& entry) {
      if (entry.name.find_first_not_of("0123456789") != std::string::npos) return false;
      std::string name;
      std::ifstream file("/proc/" + entry.name + "/comm");
      return std::getline(file, name) && name == "Xwayland";
    });
  }

  void close() {
    if (connection_) xcb_disconnect(connection_);
    connection_ = nullptr;
    atoms_.clear();
    resources_ = -1;
  }

  xcb_connection_t* connection_ = nullptr;
  xcb_window_t root_ = 0;
  std::map<std::string, xcb_atom_t> atoms_;
  int resources_ = -1;  // not asked yet
  bool wayland_ = false;
  uint64_t tried_ = 0, looked_ = 0;
};

std::mutex g_mutex;
Desktop& desktop() {
  static Desktop shared;
  return shared;
}

bool wayland_desktop() {
  const char* display = std::getenv("WAYLAND_DISPLAY");
  return display && *display;
}

// The ask can wait up to 200 ms on a stuck compositor, so it always runs with no lock held.
WaylandSnapshot wayland_now() {
  if (!wayland_desktop()) return WaylandSnapshot();
  return wayland_snapshot();
}

struct Look {
  uintptr_t window = 0;
  bool wayland = false;
  uint32_t pid = 0;
  WindowIdentity identity;
  bool minimized = false, fullscreen = false, maximized = false;
  bool pickable = false;  // an application's window, not a bar, a menu or the desktop itself
  int x = 0, y = 0, width = 0, height = 0;
  std::string monitor;
};

// Everything below is called with g_mutex held and the desktop open.
bool look_at(xcb_window_t window, Look& out) {
  Desktop& at = desktop();
  out = Look();
  out.window = window;
  std::string title = at.text(window, at.atom("_NET_WM_NAME"));
  if (title.empty()) title = at.text(window, XCB_ATOM_WM_NAME);
  const std::string classes = at.text(window, XCB_ATOM_WM_CLASS);
  if (title.empty() && classes.empty()) return false;
  out.identity.title = title.c_str();
  out.identity.window_class = classes.c_str();  // the first of its two names, the one libobs matches
  out.pid = at.process(window);
  static ProcessNameCache names;
  out.identity.exe = names.get(window, out.pid, [](uint32_t pid) {
    AutoProcessNode node;
    if (!process_node(pid, node)) return std::string();
    app_path_remember(node.exe, process_image_path(pid));
    return node.exe;
  });
  if (out.identity.exe.empty()) out.identity.exe = "unknown";
  bool upright = false, across = false, off_the_bar = false;
  for (const uint32_t state : at.numbers(window, "_NET_WM_STATE")) {
    if (state == at.atom("_NET_WM_STATE_HIDDEN")) out.minimized = true;
    if (state == at.atom("_NET_WM_STATE_FULLSCREEN")) out.fullscreen = true;
    if (state == at.atom("_NET_WM_STATE_MAXIMIZED_VERT")) upright = true;
    if (state == at.atom("_NET_WM_STATE_MAXIMIZED_HORZ")) across = true;
    if (state == at.atom("_NET_WM_STATE_SKIP_TASKBAR")) off_the_bar = true;
  }
  out.maximized = upright && across;
  const std::vector<uint32_t> kinds = at.numbers(window, "_NET_WM_WINDOW_TYPE");
  // The first kind it names that is known counts; one that names none is an ordinary window. Old games leave it out.
  const bool ordinary = kinds.empty() || std::find(kinds.begin(), kinds.end(), at.atom("_NET_WM_WINDOW_TYPE_NORMAL")) != kinds.end() ||
                        std::find(kinds.begin(), kinds.end(), at.atom("_NET_WM_WINDOW_TYPE_DIALOG")) != kinds.end();
  out.pickable = (ordinary && !off_the_bar) || out.fullscreen;
  return true;
}

const Monitor* monitor_under(const std::vector<Monitor>& monitors, int x, int y, int width, int height) {
  const Monitor* best = nullptr;
  long most = 0;
  for (const Monitor& monitor : monitors) {
    const long wide = std::min(x + width, monitor.x + monitor.width) - std::max(x, monitor.x);
    const long high = std::min(y + height, monitor.y + monitor.height) - std::max(y, monitor.y);
    if (wide <= 0 || high <= 0 || wide * high <= most) continue;
    most = wide * high;
    best = &monitor;
  }
  return best;
}

bool fills_its_screen(const Look& look) {
  if (look.fullscreen) return true;
  FullscreenFacts facts;
  if (!desktop().rectangle(look.window, facts.win_x, facts.win_y, facts.win_w, facts.win_h)) return false;
  const std::vector<Monitor> monitors = desktop().monitors();
  const Monitor* monitor = monitor_under(monitors, facts.win_x, facts.win_y, facts.win_w, facts.win_h);
  if (!monitor) return false;
  facts.client_w = facts.win_w;
  facts.client_h = facts.win_h;
  facts.mon_left = monitor->x;
  facts.mon_top = monitor->y;
  facts.mon_w = monitor->width;
  facts.mon_h = monitor->height;
  facts.zoomed = look.maximized;
  // Its frame is drawn by the desktop, or by itself and then a maximised window is still no game.
  facts.has_caption = look.maximized;
  facts.has_thick_frame = true;  // a tile as high as an ultrawide screen is no game
  facts.capturable = look.pickable;
  return classify_fullscreen(facts).fullscreen;
}

std::vector<Look> all_windows() {
  std::vector<Look> out;
  for (const uint32_t window : desktop().numbers(desktop().root(), "_NET_CLIENT_LIST")) {
    Look look;
    if (look_at(window, look) && look.pickable) out.push_back(std::move(look));
  }
  return out;
}

Look look_from_wayland(const WaylandWindow& window) {
  Look look;
  look.window = window.id;
  look.wayland = true;
  look.pid = window.pid;
  look.identity.title = window.title;
  look.identity.window_class = window.app_id;
  look.identity.exe = window.exe.empty() ? "unknown" : window.exe;
  look.minimized = window.minimized;
  look.fullscreen = window.fullscreen;
  look.maximized = window.maximized;
  look.pickable = true;
  look.x = window.x;
  look.y = window.y;
  look.width = window.width;
  look.height = window.height;
  look.monitor = window.monitor;
  return look;
}

std::string lower_text(std::string value) {
  for (char& character : value) {
    if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
  }
  return value;
}

bool same_window_identity(const WindowIdentity& a, const WindowIdentity& b) {
  const std::string left_title = lower_text(a.title), right_title = lower_text(b.title);
  if (!left_title.empty() || !right_title.empty()) return left_title == right_title;
  const std::string left_class = lower_text(a.window_class), right_class = lower_text(b.window_class);
  return !left_class.empty() && left_class == right_class;
}

// game layer: a connected game client counts as a fullscreen game window even when it has no X11 or Wayland window of its own.
// Its title comes from a window of the same process when one is known, else the program's name; the synthetic handle keeps
// window_still_exists/window_pid working while the client stays connected.
Look look_from_client(const GameClient& client, const Look* window) {
  Look look;
  look.window = game_layer_window_handle(client.connected);
  look.wayland = true;  // uses fullscreen directly and the size/monitor copied below, never an X11 window
  look.pid = client.pid;
  look.identity.title = window && !window->identity.title.empty() ? window->identity.title : client.exe;
  look.identity.window_class = window ? window->identity.window_class : std::string();
  look.identity.exe = !client.exe.empty() ? client.exe : window ? window->identity.exe : std::string("unknown");
  look.fullscreen = true;
  look.pickable = true;
  if (window) {
    look.x = window->x;
    look.y = window->y;
    look.width = client.width > 0 ? client.width : window->width;
    look.height = client.height > 0 ? client.height : window->height;
    look.monitor = window->monitor;
  } else {
    look.width = client.width;
    look.height = client.height;
  }
  return look;
}

bool same_client_window(const Look& look, const GameClient& client) {
  if (game_layer_is_window_handle(look.window)) return false;
  if (look.pid != 0 && client.pid != 0 && look.pid == client.pid) return true;
  if (client.window != 0 && look.window == client.window) return true;
  return !look.identity.exe.empty() && !client.exe.empty() && wayland_equal_ci(look.identity.exe, client.exe);
}

void append_game_clients(std::vector<Look>& looks) {
  const std::vector<GameClient> clients = game_layer_clients();
  for (const GameClient& client : clients) {
    if (client.exe.empty()) continue;
    Look window;
    bool have_window = false;
    std::vector<Look> kept;
    kept.reserve(looks.size());
    for (Look& look : looks) {
      if (same_client_window(look, client)) {
        if (!have_window) {
          window = look;
          have_window = true;
        }
        continue;
      }
      kept.push_back(std::move(look));
    }
    looks = std::move(kept);
    looks.push_back(look_from_client(client, have_window ? &window : nullptr));
  }
}

// Wayland windows join the X11 list; one the wlr protocol also lists as an XWayland window keeps its X11 entry instead of
// a second one under a Wayland id.
void append_wayland(std::vector<Look>& looks, const WaylandSnapshot& snapshot) {
  for (const WaylandWindow& window : snapshot.windows) {
    if (window.xwayland || (window.title.empty() && window.app_id.empty())) continue;
    const Look look = look_from_wayland(window);
    bool duplicate = false;
    for (const Look& existing : looks) {
      if (!existing.wayland && same_window_identity(existing.identity, look.identity)) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) looks.push_back(look);
  }
}

std::vector<WindowInfo> enumerate(bool games_only, const std::vector<std::string>* included = nullptr) {
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  std::vector<Look> looks;
  if (desktop().open()) looks = all_windows();
  append_wayland(looks, wayland);
  append_game_clients(looks);
  std::vector<WindowInfo> out;
  for (const Look& look : looks) {
    if (look.identity.title.empty()) continue;
    bool fullscreen = false;
    if (games_only) {
      if (look.minimized || look.pid == 0) continue;
      fullscreen = look.wayland ? look.fullscreen : fills_its_screen(look);
      if (!fullscreen && !included) continue;
      if (fullscreen ? game_process_excluded(look.identity.exe) : !game_windowed_eligible(look.identity.exe, *included, {})) continue;
    }
    WindowInfo info;
    info.title = make_window_id(look.identity.title, look.identity.window_class, look.identity.exe);
    info.label = look.identity.title;
    info.exe = look.identity.exe;
    info.hwnd = look.window;
    info.minimized = look.minimized;
    info.included_windowed = games_only && !fullscreen;
    out.push_back(std::move(info));
  }
  return out;
}

bool match_window(const std::vector<Look>& looks, const WindowIdentity& wanted, Look& out) {
  int best = -1;
  for (const Look& look : looks) {
    const int rating = window_match_rating(look.identity, wanted);
    if (rating < 0 || (best >= 0 && rating >= best)) continue;
    best = rating;
    out = look;
  }
  return best >= 0;
}

bool find_window(const WaylandSnapshot& wayland, const std::string& id, Look& out) {
  WindowIdentity wanted;
  if (!split_window_key(id, wanted)) return false;
  std::vector<Look> looks;
  if (desktop().open()) looks = all_windows();
  append_wayland(looks, wayland);
  append_game_clients(looks);
  return match_window(looks, wanted, out);
}

bool find_x11_window(const std::string& id, Look& out) {
  WindowIdentity wanted;
  if (!split_window_key(id, wanted) || !desktop().open()) return false;
  return match_window(all_windows(), wanted, out);
}

xcb_window_t active_window() {
  const std::vector<uint32_t> active = desktop().numbers(desktop().root(), "_NET_ACTIVE_WINDOW");
  return active.empty() ? 0 : active[0];
}

// The Windows path a Proton or Wine program was started by, as the file it is here. Drive Z: is the whole disk; for any other the
// file is looked for in the folder the program runs in.
std::string wine_program(uint32_t pid) {
  const std::string folder = "/proc/" + std::to_string(pid);
  std::ifstream file(folder + "/cmdline", std::ios::binary);
  std::string command(std::istreambuf_iterator<char>(file), {});
  command = command.c_str();  // up to the first NUL
  if (command.size() < 7 || command[1] != ':' || command[2] != '\\') return std::string();
  std::replace(command.begin(), command.end(), '\\', '/');
  if (command[0] == 'Z' || command[0] == 'z') return command.substr(2);
  std::error_code error;
  const std::filesystem::path here = std::filesystem::read_symlink(folder + "/cwd", error);
  if (error) return std::string();
  const std::filesystem::path there = here / command.substr(command.find_last_of('/') + 1);
  return std::filesystem::exists(there, error) ? there.string() : std::string();
}

}  // namespace

std::vector<WindowInfo> enumerate_windows() { return enumerate(false); }
std::vector<WindowInfo> enumerate_game_windows() { return enumerate(true); }
std::vector<WindowInfo> enumerate_game_windows(const std::vector<std::string>& included) { return enumerate(true, &included); }

bool foreground_window(ForegroundWindow& out) {
  out = ForegroundWindow{};
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  Look x11;
  bool have_x11 = false;
  if (desktop().open()) {
    const xcb_window_t window = active_window();
    if (window && look_at(window, x11)) have_x11 = true;
  }
  Look look;
  bool have = false;
  if (wayland.has_front) {
    Look candidate = look_from_wayland(wayland.front);
    // The wlr protocol also lists XWayland windows without saying so: the X11 window keeps its path and id.
    const bool duplicate = have_x11 && same_window_identity(x11.identity, candidate.identity);
    if (!duplicate && (!candidate.identity.title.empty() || !candidate.identity.window_class.empty())) {
      look = std::move(candidate);
      have = true;
    }
  }
  if (!have && have_x11) {
    look = std::move(x11);
    have = true;
  }
  // game layer: a connected client behind the foreground window (or the newest connected client when no window is known) is
  // a fullscreen game of its own, with the window's title when one is known.
  {
    const std::vector<GameClient> clients = game_layer_clients();
    const GameClient* client = nullptr;
    if (have) {
      for (const GameClient& candidate : clients) {
        if ((look.pid != 0 && candidate.pid == look.pid) ||
            (!look.identity.exe.empty() && !candidate.exe.empty() && wayland_equal_ci(look.identity.exe, candidate.exe))) {
          client = &candidate;
          break;
        }
      }
    } else {
      client = game_layer_pick_foreground(clients);
    }
    if (client && !client->exe.empty()) {
      if (!have) {
        Look known;
        bool found = false;
        for (const WaylandWindow& candidate : wayland.windows) {
          if ((candidate.pid != 0 && candidate.pid == client->pid) ||
              (!candidate.exe.empty() && wayland_equal_ci(candidate.exe, client->exe))) {
            known = look_from_wayland(candidate);
            found = true;
            break;
          }
        }
        if (!found && desktop().open()) {
          for (Look& candidate : all_windows()) {
            if (same_client_window(candidate, *client)) {
              known = std::move(candidate);
              found = true;
              break;
            }
          }
        }
        if (found) {
          look = std::move(known);
          have = true;
        }
      }
      const Look window = look;
      look = look_from_client(*client, have ? &window : nullptr);
      have = true;
    }
  }
  if (!have) return false;
  out.hwnd = look.window;
  out.id = make_window_id(look.identity.title, look.identity.window_class, look.identity.exe);
  out.title = look.identity.title;
  out.exe = look.identity.exe == "unknown" ? "" : look.identity.exe;
  out.capturable = look.pickable && !look.minimized && !out.title.empty();
  out.fullscreen = look.wayland ? look.fullscreen : fills_its_screen(look);
  return true;
}

uint32_t foreground_pid() {
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  Look x11;
  bool have_x11 = false;
  xcb_window_t x11_window = 0;
  if (desktop().open()) {
    x11_window = active_window();
    if (x11_window) have_x11 = look_at(x11_window, x11);
  }
  if (wayland.has_front) {
    const Look candidate = look_from_wayland(wayland.front);
    if (!(have_x11 && same_window_identity(x11.identity, candidate.identity))) return candidate.pid;
  }
  if (x11_window) return desktop().process(x11_window);
  // game layer: no desktop window list has the front game, so the newest connected client supplies its process.
  const GameClient* client = game_layer_pick_foreground(game_layer_clients());
  return client ? client->pid : 0;
}

// game layer: synthetic handles belong to one connected client.
bool game_window_client_exists(uintptr_t window) {
  if (!game_layer_is_window_handle(window)) return false;
  const uint32_t connected = game_layer_window_connected(window);
  const std::vector<GameClient> clients = game_layer_clients();
  return game_layer_client_by_connected(clients, connected) != nullptr;
}

uint32_t game_window_client_pid(uintptr_t window) {
  if (!game_layer_is_window_handle(window)) return 0;
  const uint32_t connected = game_layer_window_connected(window);
  const std::vector<GameClient> clients = game_layer_clients();
  const GameClient* client = game_layer_client_by_connected(clients, connected);
  return client ? client->pid : 0;
}

bool window_still_exists(uintptr_t window) {
  if (window == 0) return false;
  if (game_layer_is_window_handle(window)) return game_window_client_exists(window);
  if (is_wayland_window_id(window)) {
    const WaylandSnapshot wayland = wayland_now();
    for (const WaylandWindow& candidate : wayland.windows) {
      if (candidate.id == window) return true;
    }
    return wayland.has_front && wayland.front.id == window;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  return desktop().open() && desktop().exists(static_cast<xcb_window_t>(window));
}

uint32_t window_pid(uintptr_t window) {
  if (window == 0) return 0;
  if (game_layer_is_window_handle(window)) return game_window_client_pid(window);
  if (is_wayland_window_id(window)) {
    const WaylandSnapshot wayland = wayland_now();
    for (const WaylandWindow& candidate : wayland.windows) {
      if (candidate.id == window) return candidate.pid;
    }
    return wayland.has_front && wayland.front.id == window ? wayland.front.pid : 0;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  return desktop().open() ? desktop().process(static_cast<xcb_window_t>(window)) : 0;
}

bool window_left_screen(uintptr_t window) {
  if (window == 0 || game_layer_is_window_handle(window)) return false;
  if (is_wayland_window_id(window)) {
    const WaylandSnapshot wayland = wayland_now();
    for (const WaylandWindow& candidate : wayland.windows) {
      if (candidate.id == window) return candidate.minimized;
    }
    return wayland.has_front && wayland.front.id == window && wayland.front.minimized;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  Look look;
  return desktop().open() && look_at(static_cast<xcb_window_t>(window), look) && look.minimized;
}

bool uncover_window(uint32_t) { return false; }  // the Timeline is full screen here, shared or not

bool put_window_back(uintptr_t window) {
  if (game_layer_is_window_handle(window) || is_wayland_window_id(window) || !window_left_screen(window)) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!desktop().open()) return false;
  xcb_client_message_event_t event{};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = static_cast<xcb_window_t>(window);
  event.type = desktop().atom("_NET_ACTIVE_WINDOW");
  event.data.data32[0] = 2;  // asked by a tool the person uses, not by the program itself
  xcb_send_event(desktop().connection(), 0, desktop().root(), XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                 reinterpret_cast<const char*>(&event));
  xcb_flush(desktop().connection());
  return true;
}

std::string process_image_path(uint32_t pid) {
  const std::string windows_program = wine_program(pid);
  if (!windows_program.empty()) return windows_program;
  std::error_code error;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", error);
  return error ? std::string() : path.string();
}

bool window_id_exists(const std::string& id) {
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  Look look;
  return find_window(wayland, id, look);
}

bool window_id_available(const std::string& id) {
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  Look look;
  return find_window(wayland, id, look) && !look.minimized;
}

bool window_id_is_own_process(const std::string& id) {
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  Look look;
  return find_window(wayland, id, look) && look.pid == static_cast<uint32_t>(::getpid());
}

bool find_window_size(const std::string& id, int& width, int& height) {
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  Look look;
  if (!find_window(wayland, id, look)) return false;
  if (look.wayland) {
    width = look.width;
    height = look.height;
    return width > 0 && height > 0;
  }
  int x = 0, y = 0;
  return desktop().open() && desktop().rectangle(static_cast<xcb_window_t>(look.window), x, y, width, height) &&
         width > 0 && height > 0;
}

bool window_monitor_device(const std::string& id, std::string& device) {
  device.clear();
  const WaylandSnapshot wayland = wayland_now();
  std::lock_guard<std::mutex> lock(g_mutex);
  const bool x11_open = desktop().open();
  Look look;
  if (id.empty()) {
    Look x11;
    bool have_x11 = false;
    if (x11_open) {
      const xcb_window_t window = active_window();
      if (window) {
        x11.window = window;
        have_x11 = true;
        look_at(window, x11);
      }
    }
    bool have = false;
    if (wayland.has_front) {
      Look front = look_from_wayland(wayland.front);
      const bool same = have_x11 && !x11.identity.title.empty() && same_window_identity(x11.identity, front.identity);
      if (!same) {
        look = std::move(front);
        have = true;
      }
    }
    if (!have && have_x11) {
      look = std::move(x11);
      have = true;
    }
    if (!have) return false;
  } else if (!find_window(wayland, id, look)) {
    return false;
  }
  if (look.wayland) {
    device = look.monitor;
    return !device.empty();
  }
  int x = 0, y = 0, width = 0, height = 0;
  if (!x11_open || !desktop().rectangle(static_cast<xcb_window_t>(look.window), x, y, width, height)) return false;
  const std::vector<Monitor> monitors = desktop().monitors();
  if (const Monitor* monitor = monitor_under(monitors, x, y, width, height)) device = monitor->name;
  return !device.empty();
}

std::string x11_window_setting(const std::string& id) {
  std::lock_guard<std::mutex> lock(g_mutex);
  Look look;
  WindowIdentity wanted;
  split_window_key(id, wanted);
  // One that is not open yet is waited for by its name.
  if (!find_x11_window(id, look)) look.identity = wanted;
  return std::to_string(look.window) + "\r\n" + look.identity.title + "\r\n" + look.identity.window_class;
}

}  // namespace bx
