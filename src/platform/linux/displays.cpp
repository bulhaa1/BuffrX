#include "../../engine/displays.h"
#include "../../engine/capture_enum.h"  // before Xlib, whose macros take its names

#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <obs.h>
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#include "../../shared/fs.h"
#include "displays_math.h"
#include "gamescope.h"
#include "graphics_display.h"
#include "picked_screens.h"
#include "pulse.h"
#include "x11_window.h"

namespace bx {
namespace {

bool on_wayland() {
  return displays_use_wayland(graphics_display_kind(), std::getenv("WAYLAND_DISPLAY"),
                              std::getenv("GAMESCOPE_WAYLAND_DISPLAY"));
}

// ---------------------------------------------------------------- Wayland
struct Output {
  Screen screen;
  int scale = 1;
  int32_t transform = WL_OUTPUT_TRANSFORM_NORMAL;
};

void output_geometry(void* data, wl_output*, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char*, const char*,
                     int32_t transform) {
  auto& out = *static_cast<Output*>(data);
  out.screen.x = x;
  out.screen.y = y;
  out.transform = transform;
}
void output_mode(void* data, wl_output*, uint32_t flags, int32_t width, int32_t height, int32_t refresh) {
  if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
  auto& screen = static_cast<Output*>(data)->screen;
  screen.mode_width = static_cast<uint32_t>(std::max(0, width));
  screen.mode_height = static_cast<uint32_t>(std::max(0, height));
  screen.hz = static_cast<int>(std::lround(refresh / 1000.0));
}
void output_done(void*, wl_output*) {}
void output_scale(void* data, wl_output*, int32_t factor) { static_cast<Output*>(data)->scale = std::max(1, factor); }
void output_name(void* data, wl_output*, const char* name) { static_cast<Output*>(data)->screen.device = name; }
void output_description(void*, wl_output*, const char*) {}
constexpr wl_output_listener kOutput = {output_geometry, output_mode, output_done, output_scale, output_name, output_description};

struct Outputs {
  std::vector<std::unique_ptr<Output>> list;
  std::vector<wl_output*> bound;
};
void global_added(void* data, wl_registry* registry, uint32_t id, const char* interface, uint32_t version) {
  if (std::strcmp(interface, wl_output_interface.name) != 0 || version < WL_OUTPUT_SCALE_SINCE_VERSION) return;
  auto& outputs = *static_cast<Outputs*>(data);
  auto* output = static_cast<wl_output*>(wl_registry_bind(registry, id, &wl_output_interface, std::min(version, 4u)));
  outputs.list.push_back(std::make_unique<Output>());
  outputs.bound.push_back(output);
  // A compositor too old to name its screens (before wl_output 4) still gets one name per screen.
  outputs.list.back()->screen.device = "screen-" + std::to_string(outputs.list.size());
  wl_output_add_listener(output, &kOutput, outputs.list.back().get());
}
void global_removed(void*, wl_registry*, uint32_t) {}
constexpr wl_registry_listener kRegistry = {global_added, global_removed};

// A connection of its own: libobs reads the events of the one it draws through on another thread.
std::vector<Screen> wayland_screens() {
  wl_display* display = wl_display_connect(nullptr);
  if (!display) return {};
  Outputs outputs;
  wl_registry* registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &kRegistry, &outputs);
  wl_display_roundtrip(display);  // the screens
  wl_display_roundtrip(display);  // what each one says about itself
  std::vector<Screen> list;
  for (const auto& output : outputs.list) {
    Screen screen = output->screen;
    wayland_oriented_size(output->screen.mode_width, output->screen.mode_height, output->transform, output->scale,
                          screen.mode_width, screen.mode_height, screen.width, screen.height);
    list.push_back(screen);
  }
  for (wl_output* output : outputs.bound) wl_output_destroy(output);
  wl_registry_destroy(registry);
  wl_display_disconnect(display);
  // Wayland names no primary screen: the one at the desktop's corner is where a desktop puts it unless told otherwise.
  const auto first = std::min_element(list.begin(), list.end(), [](const Screen& a, const Screen& b) {
    return std::abs(a.x) + std::abs(a.y) < std::abs(b.x) + std::abs(b.y);
  });
  if (first != list.end()) first->primary = true;
  return list;
}

// ---------------------------------------------------------------- X11
// The order of XRRGetMonitors is the one libobs's screen capture counts in.
std::vector<Screen> x11_screens() {
  Display* display = XOpenDisplay(nullptr);
  if (!display) return {};
  std::vector<Screen> list;
  int count = 0;
  const Window root = DefaultRootWindow(display);
  XRRMonitorInfo* monitors = XRRGetMonitors(display, root, True, &count);
  XRRScreenResources* resources = XRRGetScreenResourcesCurrent(display, root);
  for (int i = 0; i < count; ++i) {
    const XRRMonitorInfo& monitor = monitors[i];
    Screen screen;
    if (char* name = XGetAtomName(display, monitor.name)) {
      screen.device = name;
      XFree(name);
    }
    screen.x = monitor.x;
    screen.y = monitor.y;
    screen.width = monitor.width;
    screen.height = monitor.height;
    screen.mode_width = static_cast<uint32_t>(monitor.width);
    screen.mode_height = static_cast<uint32_t>(monitor.height);
    screen.primary = monitor.primary;
    XRROutputInfo* output = resources && monitor.noutput > 0 ? XRRGetOutputInfo(display, resources, monitor.outputs[0]) : nullptr;
    XRRCrtcInfo* crtc = output && output->crtc ? XRRGetCrtcInfo(display, resources, output->crtc) : nullptr;
    for (int m = 0; crtc && m < resources->nmode; ++m) {
      const XRRModeInfo& mode = resources->modes[m];
      if (mode.id != crtc->mode || !mode.hTotal || !mode.vTotal) continue;
      screen.hz = static_cast<int>(std::lround(static_cast<double>(mode.dotClock) / mode.hTotal / mode.vTotal));
    }
    if (crtc) XRRFreeCrtcInfo(crtc);
    if (output) XRRFreeOutputInfo(output);
    list.push_back(screen);
  }
  if (resources) XRRFreeScreenResources(resources);
  if (monitors) XRRFreeMonitors(monitors);
  XCloseDisplay(display);
  if (!list.empty() && std::none_of(list.begin(), list.end(), [](const Screen& s) { return s.primary; })) list.front().primary = true;
  return list;
}

// ---------------------------------------------------------------- sound
struct Defaults {
  std::string sink, source;
};
void server_info(pa_context*, const pa_server_info* info, void* data) {
  auto& defaults = *static_cast<Defaults*>(data);
  if (info && info->default_sink_name) defaults.sink = info->default_sink_name;
  if (info && info->default_source_name) defaults.source = info->default_source_name;
}

}  // namespace

// Asked several times a second by the engine's tick, and each answer is a connection: kept for a second.
std::vector<Screen> screens() {
  static std::mutex mutex;
  static std::vector<Screen> kept;
  static uint64_t read_at = 0;
  std::lock_guard<std::mutex> lock(mutex);
  const uint64_t now = uptime_ms();
  if (read_at == 0 || now - read_at >= 1000) {
    kept = on_wayland() ? wayland_screens() : x11_screens();
    // Never cache an empty list: a transient query before the compositor or graphics display is ready must retry immediately.
    if (!kept.empty()) read_at = now;
  }
  return kept;
}

// XWayland names its screens as the desktop does, so this holds for a game there too.
std::string foreground_screen() {
  std::string device;
  window_monitor_device(std::string(), device);
  return device;
}

bool device_screens(std::vector<std::string>& out) {
  out.clear();
  return false;  // the desktop hands every screen to every card
}

std::string default_audio_endpoint_id(bool input) {
  Defaults defaults;
  pulse_ask({[&](pa_context* context) { return pa_context_get_server_info(context, server_info, &defaults); }});
  // Sound that plays is heard on the output's monitor, which is the name the capture lists.
  return input ? defaults.source : defaults.sink.empty() ? std::string() : defaults.sink + ".monitor";
}

bool captures_window_by_id() { return !on_wayland() && !gamescope_session(); }

const char* source_type(const char* name) {
  const auto is = [name](const char* other) { return std::strcmp(name, other) == 0; };
  if (is("monitor_capture") || is("window_capture")) {
    if (gamescope_session()) return "pipewire-screen-capture-source";
    if (is("monitor_capture")) return on_wayland() ? "pipewire-screen-capture-source" : "xshm_input_v2";
    return on_wayland() ? "pipewire-window-capture-source" : "xcomposite_input";
  }
  if (is("game_capture")) return "buffrx-game-capture";
  if (is("wasapi_output_capture")) return "pulse_output_capture";
  if (is("wasapi_input_capture")) return "pulse_input_capture";
  return name;
}

obs_source* create_source(const char* type, const char* name, obs_data* settings) {
  const bool window = std::strcmp(type, "window_capture") == 0;
  if (std::strcmp(type, "game_capture") == 0) {
    // The game layer source matches its game by executable name; cursor follows the capture cursor and its colour space is
    // left to the source, so HDR stays HDR.
    const char* wanted = obs_data_get_string(settings, "window");
    const std::string window_id = wanted ? wanted : "";
    const size_t colon = window_id.find_last_of(':');
    const std::string exe = decode_window_part(colon == std::string::npos ? window_id : window_id.substr(colon + 1));
    obs_data_set_string(settings, "window", exe.c_str());
    obs_data_set_bool(settings, "show_cursor", obs_data_get_bool(settings, "capture_cursor"));
    return obs_source_create(source_type(type), name, settings, nullptr);
  }
  if (window || std::strcmp(type, "monitor_capture") == 0) {
    const bool cursor = obs_data_get_bool(settings, window ? "cursor" : "capture_cursor");
    if (gamescope_session()) {
      // Game Mode has no portal: gamescope publishes the whole screen as its own PipeWire node.
      // Track it through picked_source so a PipeWire restart tears down the dead connection and reconnects.
      obs_data_set_string(settings, "NodeName", "gamescope");
      obs_data_set_bool(settings, "ShowCursor", cursor);
      return picked_source("pipewire-screen-capture-source", name, settings);
    }
    if (on_wayland()) {
      obs_data_set_bool(settings, "ShowCursor", cursor);
      return picked_source(source_type(type), name, settings);
    } else {
      obs_data_set_bool(settings, "show_cursor", cursor);
      if (window) obs_data_set_string(settings, "capture_window", x11_window_setting(obs_data_get_string(settings, "window")).c_str());
      else obs_data_set_int(settings, "screen", obs_data_get_int(settings, "monitor"));
    }
  }
  return obs_source_create(source_type(type), name, settings, nullptr);
}

obs_source* create_all_screens_source(bool cursor_visible, const std::string& desk_signature) {
  if (!on_wayland() || gamescope_session()) return nullptr;
  obs_data_t* settings = obs_data_create();
  obs_data_set_bool(settings, "AllScreens", true);
  obs_data_set_bool(settings, "ShowCursor", cursor_visible);
  obs_source* source = picked_source("pipewire-screen-capture-source", "BuffrX all displays", settings, desk_signature);
  obs_data_release(settings);
  return source;
}

}  // namespace bx
