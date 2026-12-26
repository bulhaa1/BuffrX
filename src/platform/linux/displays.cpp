#include "../../engine/displays.h"

#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <obs.h>
#include <pulse/pulseaudio.h>
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>

#include "../../shared/fs.h"
#include "graphics_display.h"

namespace bx {
namespace {

bool on_wayland() { return std::strcmp(graphics_display_kind(), "wayland") == 0; }

// ---------------------------------------------------------------- Wayland
struct Output {
  Screen screen;
  int scale = 1;
};

void output_geometry(void* data, wl_output*, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {
  auto& screen = static_cast<Output*>(data)->screen;
  screen.x = x;
  screen.y = y;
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
    screen.width = static_cast<int>(screen.mode_width) / output->scale;
    screen.height = static_cast<int>(screen.mode_height) / output->scale;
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
  bool done = false;
  std::string sink, source;
};
void server_info(pa_context*, const pa_server_info* info, void* data) {
  auto& defaults = *static_cast<Defaults*>(data);
  if (info && info->default_sink_name) defaults.sink = info->default_sink_name;
  if (info && info->default_source_name) defaults.source = info->default_source_name;
  defaults.done = true;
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
    read_at = now;
  }
  return kept;
}

// shortcut: X11 could say (_NET_ACTIVE_WINDOW); it comes with the X11 window lists, milestone M3.
std::string foreground_screen() { return std::string(); }

bool device_screens(std::vector<std::string>& out) {
  out.clear();
  return false;  // the desktop hands every screen to every card
}

// PipeWire answers PulseAudio's protocol too, so this one question covers both.
std::string default_audio_endpoint_id(bool input) {
  pa_mainloop* loop = pa_mainloop_new();
  pa_context* context = loop ? pa_context_new(pa_mainloop_get_api(loop), "BuffrX") : nullptr;
  Defaults defaults;
  if (context && pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0) {
    pa_operation* question = nullptr;
    const uint64_t until = uptime_ms() + 1000;
    while (!defaults.done && uptime_ms() < until) {
      const pa_context_state_t state = pa_context_get_state(context);
      if (!PA_CONTEXT_IS_GOOD(state)) break;
      if (state == PA_CONTEXT_READY && !question) question = pa_context_get_server_info(context, server_info, &defaults);
      if (pa_mainloop_prepare(loop, 100000) < 0 || pa_mainloop_poll(loop) < 0 || pa_mainloop_dispatch(loop) < 0) break;
    }
    if (question) pa_operation_unref(question);
    pa_context_disconnect(context);
  }
  if (context) pa_context_unref(context);
  if (loop) pa_mainloop_free(loop);
  // Sound that plays is heard on the output's monitor, which is the name the capture lists.
  return input ? defaults.source : defaults.sink.empty() ? std::string() : defaults.sink + ".monitor";
}

const char* source_type(const char* name) {
  const auto is = [name](const char* other) { return std::strcmp(name, other) == 0; };
  if (is("monitor_capture")) return on_wayland() ? "pipewire-screen-capture-source" : "xshm_input_v2";
  if (is("window_capture")) return on_wayland() ? "pipewire-window-capture-source" : "xcomposite_input";
  if (is("wasapi_output_capture")) return "pulse_output_capture";
  if (is("wasapi_input_capture")) return "pulse_input_capture";
  return name;
}

obs_source* create_source(const char* type, const char* name, obs_data* settings) {
  const bool window = std::strcmp(type, "window_capture") == 0;
  if (window || std::strcmp(type, "monitor_capture") == 0) {
    const bool cursor = obs_data_get_bool(settings, window ? "cursor" : "capture_cursor");
    if (on_wayland()) {
      obs_data_set_bool(settings, "ShowCursor", cursor);
    } else {
      obs_data_set_bool(settings, "show_cursor", cursor);
      if (window) obs_data_set_string(settings, "capture_window", obs_data_get_string(settings, "window"));
      else obs_data_set_int(settings, "screen", obs_data_get_int(settings, "monitor"));
    }
  }
  return obs_source_create(source_type(type), name, settings, nullptr);
}

}  // namespace bx
