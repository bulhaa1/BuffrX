#include "obs_host.h"
#include "../version.h"
#include "app_paths.h"
#include "sleep_patch.h"
#include "libobs_guard.h"
#include "machine_facts.h"
#include "gpu.h"
#include "ring_output.h"
#include "speed_probe.h"
#include "test_encoder.h"

#include "buffer_watch.h"
#include "capture_follow.h"
#include "capture_recovery.h"
#include "recording_watch.h"
#include "capacity_memory.h"
#include "audio_layout.h"
#include "audio_silence.h"
#include "audio_auto.h"
#include "audio_meter.h"
#include "audio_router.h"
#include "process_audio_source.h"
#include "play_sound.h"
#include "ui/ui_format.h"

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>  // BUFFRX_TEST_FREEZE_VIDEO
#else
#include "../platform/linux/game_layer.h"
#include "../platform/linux/graphics_display.h"
#include "../platform/linux/pulse.h"
#endif

#include <obs.h>
#include <util/base.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

#include "../shared/files.h"
#include "../shared/fs.h"
#include "../shared/log.h"
#include "displays.h"
#include "process_tuning.h"
#include "clip_check.h"
#include "encoder_choice.h"
#include "hdr_encoder.h"
#include "hdr_display_support.h"
#include "hdr_source.h"
#include "save_filing.h"
#include "save_check.h"
#include "capture_follow.h"
#include "command_policy.h"
#include "elevation_policy.h"
#include "encoder_settings.h"
#include "file_final.h"
#include "game_hook.h"
#include "hook_crash.h"
#include "game_watch.h"
#include "gpu.h"
#include "work_queue.h"
#include "library.h"
#include "media.h"
#include "media_card.h"
#include "media_math.h"
#include "memory_policy.h"
#include "platform.h"
#include "recovery_policy.h"
#include "recording_space.h"
#include "ring_disk.h"
#include "ring_spill.h"
#include "runtime_layout.h"
#include "saved_replay.h"
#include "screenshot.h"
#include "multi_monitor_layout.h"
#include "timeline_pins.h"

// Live level meters: volmeters report peak and RMS dB from the audio thread.
#include <obs-audio-controls.h>

namespace bx {
namespace {

// The canvas channel each audio source sits on. libobs mixes the audio output from the canvas channels
// (obs-audio.c sums `root_nodes`, filled only from a canvas's channels), not from the list of audio
// sources: a source on neither is captured and metered but never reaches the encoder, which is how every
// clip came out with a silent AAC track. Channel 0 is the capture scene.
constexpr uint32_t kDesktopViewChannel = 1;
constexpr uint32_t kMicViewChannel = 2;
// Extra mixer device captures use canvas channels 3..14 (at most twelve independent devices), kept
// clear of the two legacy channels and of the application/automatic ranges below.
// Application captures sit above the two fixed channels, one per application slot (kAudioAppMax); libobs has 64
// channels and only these are cleared and set here.
constexpr uint32_t kAppAudioViewChannelBase = 16;
// Automatic mode's buses (tracks 3..6, on Linux up to 16). Kept clear of the manual slots so the two plans can never
// share a channel, and small enough that no other view channel is touched: 24 on Windows.
constexpr uint32_t kAutoLaneMax = kMaxAudioTracks - 2;
constexpr uint32_t kAutoAudioViewChannelBase =
    std::max<uint32_t>(24, kAppAudioViewChannelBase + static_cast<uint32_t>(kAudioAppMax));
constexpr uint32_t kSpareViewChannel = kAutoAudioViewChannelBase + kAutoLaneMax;  // group layout: the hidden spare copy
#ifndef _WIN32
constexpr uint32_t kPulseFallbackMs = 10000;
#endif
static_assert(kSpareViewChannel < MAX_CHANNELS, "the audio view channels do not fit libobs");
static_assert(kMaxAudioTracks <= MAX_AUDIO_MIXES && kMaxAudioTracks <= MAX_OUTPUT_AUDIO_ENCODERS,
              "libobs was built with fewer audio tracks than BuffrX offers");
static_assert(kScaleDisable == OBS_SCALE_DISABLE && kScaleBilinear == OBS_SCALE_BILINEAR, "libobs scale types moved");

// Automatic audio or the redesigned Desktop group layout, the two modes that carry automatic lanes.
bool auto_pipeline(const Config& c) { return mixer_group_audio(c) || c.audio_capture_mode == "auto"; }

#ifndef _WIN32
// obs-nvenc's own probe logs a missing libnvidia-encode.so.1 on every AMD or Intel machine. Look for the
// driver's kernel facts instead of probing a library path, so packages with custom library paths still load it.
bool linux_nvidia_present() {
  std::error_code ec;
  if (std::filesystem::exists("/sys/module/nvidia", ec)) return true;
  ec.clear();
  if (std::filesystem::exists("/proc/driver/nvidia/version", ec)) return true;
  std::error_code iter_ec;
  for (std::filesystem::directory_iterator it("/sys/class/drm", iter_ec), end; !iter_ec && it != end; it.increment(iter_ec)) {
    const std::string name = it->path().filename().string();
    if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
    std::ifstream vendor(it->path() / "device" / "vendor");
    std::string value;
    if (vendor >> value && (value == "0x10de" || value == "0x10DE")) return true;
  }
  return false;
}
#endif

// Defined further down; a recording that wrote no byte at all leaves nothing to keep.
int64_t file_size_now(const std::string& file);

// Retain the loudest peak until the window thread consumes it, including peaks between two frames.
void on_volume_sample(void* into, const float magnitude[], const float peak[], const float input_peak[]) {
  (void)magnitude;
  (void)input_peak;
  audio_meter_accumulate(*static_cast<std::atomic<float>*>(into), peak, MAX_AUDIO_CHANNELS);
}

// RMS reduces the microphone display's response to brief clicks without filtering the recorded sound.
void on_microphone_sample(void* into, const float magnitude[], const float[], const float[]) {
  audio_meter_accumulate(*static_cast<std::atomic<float>*>(into), magnitude, MAX_AUDIO_CHANNELS);
}

// Sets a value on an encoder's settings only when that encoder actually exposes the key. Vendors
// disagree about their parameter names, and writing an unsupported key is how a working encoder
// silently starts failing.
void set_if_supported(obs_data_t* settings, obs_properties_t* properties, const char* key, obs_data_type type,
                      int int_value, const char* string_value) {
  if (!obs_properties_get(properties, key)) return;
  switch (type) {
    case OBS_DATA_NUMBER:
      obs_data_set_int(settings, key, int_value);
      break;
    case OBS_DATA_BOOLEAN:
      obs_data_set_bool(settings, key, int_value != 0);
      break;
    case OBS_DATA_STRING:
      obs_data_set_string(settings, key, string_value ? string_value : "");
      break;
    default:
      break;
  }
}

// Writes one resolved setting onto the encoder, but only when the encoder's own property list accepts
// the value. A wrong value must not be written: NVENC's "multipass" and x264's "preset" do not share a
// vocabulary, and an unlisted value makes the encoder log and silently keep its default.
bool apply_encoder_setting(obs_data_t* settings, obs_properties_t* properties, const EncoderSetting& setting) {
  obs_property_t* property = obs_properties_get(properties, setting.name.c_str());
  if (!property) return false;
  switch (obs_property_get_type(property)) {
    case OBS_PROPERTY_LIST: {
      const obs_combo_format format = obs_property_list_format(property);
      const size_t count = obs_property_list_item_count(property);
      if (format == OBS_COMBO_FORMAT_INT) {
        if (!setting.value.is_number()) return false;
        const int64_t wanted = setting.value.as_int();
        bool found = false;
        for (size_t index = 0; index < count; ++index) {
          if (obs_property_list_item_int(property, index) == wanted) {
            found = true;
            break;
          }
        }
        if (!found) return false;
        obs_data_set_int(settings, setting.name.c_str(), wanted);
        return true;
      }
      Json allowed = Json::array();
      for (size_t index = 0; index < count; ++index) {
        const char* value = obs_property_list_item_string(property, index);
        if (value) allowed.push(Json(value));
      }
      if (!encoder_option_valid(setting.value, allowed, false, 0, 0)) return false;
      obs_data_set_string(settings, setting.name.c_str(), setting.value.as_string().c_str());
      return true;
    }
    case OBS_PROPERTY_INT:
      if (!encoder_option_valid(setting.value, Json(), true, obs_property_int_min(property),
                                obs_property_int_max(property))) {
        return false;
      }
      obs_data_set_int(settings, setting.name.c_str(), setting.value.as_int());
      return true;
    case OBS_PROPERTY_FLOAT:
      if (!encoder_option_valid(setting.value, Json(), true, obs_property_float_min(property),
                                obs_property_float_max(property))) {
        return false;
      }
      obs_data_set_double(settings, setting.name.c_str(), setting.value.as_double());
      return true;
    case OBS_PROPERTY_BOOL:
      obs_data_set_bool(settings, setting.name.c_str(), setting.value.as_bool());
      return true;
    case OBS_PROPERTY_TEXT:
      obs_data_set_string(settings, setting.name.c_str(), setting.value.as_string().c_str());
      return true;
    default:
      return false;
  }
}

void apply_encoder_settings(obs_data_t* settings, obs_properties_t* properties,
                            const std::vector<EncoderSetting>& list) {
  for (const EncoderSetting& setting : list) apply_encoder_setting(settings, properties, setting);
}

// One property read back out of an encoder's settings, typed the way the property is. The running values and the
// requested ones are both read here, so they can differ only by the settings applied to them.
Json encoder_value_of(obs_data_t* data, const char* name, obs_property_type type, obs_property_t* property = nullptr) {
  switch (type) {
    case OBS_PROPERTY_BOOL: return Json(obs_data_get_bool(data, name));
    case OBS_PROPERTY_INT: return Json(static_cast<int64_t>(obs_data_get_int(data, name)));
    case OBS_PROPERTY_FLOAT: return Json(obs_data_get_double(data, name));
    case OBS_PROPERTY_LIST:
      if (property && obs_property_list_format(property) == OBS_COMBO_FORMAT_INT) {
        return Json(static_cast<int64_t>(obs_data_get_int(data, name)));
      }
      return Json(obs_data_get_string(data, name));
    default: return Json(obs_data_get_string(data, name));
  }
}

// libobs resolves an effect file's "#include" by looking for the last forward slash in the including
// file's path. Windows-style backslashes make that lookup fail, so every path this engine hands to
// libobs is converted first — the same convention OBS itself uses on Windows.
std::string slashify(const std::string& path) {
  std::string out = path;
  std::replace(out.begin(), out.end(), '\\', '/');
  return out;
}



// A probe, not a setting: BUFFRX_TEST_DESK=3440x1440 is a desktop this PC does not have, and 3440x1440,20000,1920x1080 one that
// changes after 20 s.
bool test_desk(int& width, int& height) {
  static const uint32_t started = tick_ms();
  char text[64] = {};
  if (!read_env("BUFFRX_DATA_ROOT", nullptr, 0) || !read_env("BUFFRX_TEST_DESK", text, sizeof(text))) return false;
  unsigned after = 0;
  int next_width = 0, next_height = 0;
  const int read = std::sscanf(text, "%dx%d,%u,%dx%d", &width, &height, &after, &next_width, &next_height);
  if (read == 5 && tick_ms() - started >= after) {
    width = next_width;
    height = next_height;
  }
  return read == 2 || read == 5;
}

bool primary_monitor_size(int& width, int& height) {
  if (test_desk(width, height)) return true;
  for (const Screen& screen : screens()) {
    if (!screen.primary) continue;
    width = screen.width;
    height = screen.height;
    return true;
  }
  width = height = 0;
  return false;
}

// Every monitor the desktop has right now, in the order libobs's monitor list uses.
std::vector<DisplayInfo> enumerate_displays() {
  std::vector<DisplayInfo> list;
  for (const Screen& screen : screens()) {
    DisplayInfo entry;
    entry.id = static_cast<int>(list.size());
    entry.device = screen.device;
    entry.width = screen.width;
    entry.height = screen.height;
    entry.primary = screen.primary;
    entry.name = entry.primary ? "Primary display" : ("Display " + std::to_string(entry.id + 1));
    entry.name += " (" + std::to_string(entry.width) + "x" + std::to_string(entry.height) + ")";
    list.push_back(entry);
  }
  return list;
}

GpuLuid actual_device_luid() {
  obs_enter_graphics();
  const GpuLuid result = gpu_device_luid(gs_get_device_obj());
  obs_leave_graphics();
  return result;
}

void snapshot_device_outputs(std::vector<std::string>& outputs, bool& known) {
  obs_enter_graphics();
  known = device_screens(outputs);
  obs_leave_graphics();
  char probe[8] = {};
  if (read_env("BUFFRX_TEST_DEVICE_OUTPUTS", probe, sizeof(probe)) && std::string(probe) == "none") {
    outputs.clear(); known = true;
  }
}

bool actual_device_can_duplicate(const std::vector<std::string>& outputs, bool known, const std::string& name) {
  return device_can_duplicate(outputs, known, name);
}

// The display a config means right now: device name followed wherever the enumeration moved it, index only for a
// config that never saved one, the primary when the saved screen is gone (marked as such), and nothing when the desk
// has no display at all. `warned` is the host's: it says the fallback once per episode, and is cleared when the
// chosen screen is back so the next unplug is reported again.
DisplayPick resolve_display(const Config& config, std::string* warned = nullptr) {
  const DisplayPick pick = pick_display(enumerate_displays(), config.display_id, config.display_name);
  if (warned) {
    if (pick.found && !pick.primary_fallback) {
      warned->clear();
    } else if (pick.found && pick.primary_fallback && !config.display_name.empty() && *warned != config.display_name) {
      *warned = config.display_name;
      BX_LOG_WARN("the display \"%s\" is not there; capturing the primary display (%s)", config.display_name.c_str(), pick.device.c_str());
    }
  }
  return pick;
}

// The GDI device name (\\.\DISPLAY1) of the configured display. Empty when no such monitor exists, which a
// capture must refuse rather than send to a stale index.
std::string monitor_device_name(const Config& config, std::string* warned = nullptr) {
  return resolve_display(config, warned).device;
}

// The refresh rate the capture's display is running at right now, 0 when it cannot be read.
int display_refresh_hz(const Config& config) {
  const std::string device = monitor_device_name(config);
  for (const Screen& screen : screens()) {
    if (!device.empty() && screen.device == device) return screen.hz;
  }
  return 0;
}

// Test hook, honoured only on an isolated data root like the other BUFFRX_TEST_ switches: BUFFRX_TEST_FAKE_DISPLAYS names a
// file with one "x y width height" line per screen. The stitched capture then lays those out and fills each tile with a
// solid colour instead of capturing a screen, so the nested scene runs on a one-screen PC without recording anyone's desktop.
// The file is read on every call, so a probe edits it to plug and unplug screens.
bool test_fake_displays(std::vector<buffrx::mm::MonitorRect>& out) {
  char path[1024] = {};
  const size_t length = read_env("BUFFRX_TEST_FAKE_DISPLAYS", path, sizeof(path));
  if (length == 0 || length >= sizeof(path) || !read_env("BUFFRX_DATA_ROOT", nullptr, 0)) return false;
  out.clear();
  std::ifstream file(path);
  int x = 0, y = 0;
  unsigned width = 0, height = 0;
  std::string line;
  while (std::getline(file, line)) {
    std::istringstream fields(line);
    if (!(fields >> x >> y >> width >> height)) continue;
    buffrx::mm::MonitorRect rect;
    rect.id = "FAKE" + std::to_string(out.size() + 1);
    rect.enum_index = static_cast<int>(out.size());
    rect.x = x;
    rect.y = y;
    rect.width = width;
    rect.height = height;
    rect.primary = out.empty();
    out.push_back(std::move(rect));
  }
  return true;
}

// Test hook: the screen named in the file BUFFRX_TEST_STITCH_FAIL_FILE names cannot be captured while that file is not empty.
bool test_stitch_tile_fails(const std::string& id) {
  char path[1024] = {};
  const size_t length = read_env("BUFFRX_TEST_STITCH_FAIL_FILE", path, sizeof(path));
  if (length == 0 || length >= sizeof(path) || !read_env("BUFFRX_DATA_ROOT", nullptr, 0)) return false;
  std::ifstream file(path);
  std::string named;
  return (file >> named) && named == id;
}

// Physical monitor geometry for the stitched capture path. The layout is deliberately independent
// of OBS so its sizing rules can be tested without a graphics device.
std::vector<buffrx::mm::MonitorRect> multi_monitor_rects() {
  std::vector<buffrx::mm::MonitorRect> result;
  if (test_fake_displays(result)) return result;
  const std::vector<Screen> list = screens();
  for (size_t i = 0; i < list.size(); ++i) {
    const Screen& screen = list[i];
    if (!screen.mode_width || !screen.mode_height) continue;
    buffrx::mm::MonitorRect rect;
    rect.id = screen.device;
    rect.enum_index = static_cast<int>(i);
    rect.x = screen.x;
    rect.y = screen.y;
    rect.width = screen.mode_width;
    rect.height = screen.mode_height;
    rect.primary = screen.primary;
    result.push_back(std::move(rect));
  }
  return result;
}

// Whether the all-displays setting means a stitched picture right now: it is on and there is more than one screen to
// stitch. One screen takes the plain display source (no nested scene, no extra render pass), and a second screen
// coming back turns the stitch on again by itself.
bool stitched_capture(const Config& config) {
  if (!config.capture_all_displays) return false;
  return buffrx::mm::compute_layout(multi_monitor_rects()).tiles.size() > 1;
}

bool multi_monitor_canvas_size(const Config& config, int& width, int& height) {
  const auto layout = buffrx::mm::compute_layout(multi_monitor_rects(), buffrx::mm::options_for_codec(config.codec, config.encoder));
  if (layout.empty()) return false;
  width = static_cast<int>(layout.canvas_width);
  height = static_cast<int>(layout.canvas_height);
  return true;
}

// One nested scene is used as a single capture source in BuffrX's existing scene graph. That keeps
// capture_item_ ownership, source retirement and idle release unchanged while each monitor remains
// independently captured and positioned inside the child scene. A scene source is as large as the canvas, so the
// layout is fitted to the canvas that exists (canvas_width x canvas_height, 0 = the layout's own size): the picture
// is whole whatever size the video was planned at. `method` is the capture method the recovery ladder chose.
obs_source_t* create_multi_monitor_source(const Config& config, int method, int canvas_width, int canvas_height,
                                          std::string& error, size_t& monitor_count, std::string& signature,
                                          size_t& left_out) {
  const auto desk = multi_monitor_rects();
  std::vector<buffrx::mm::MonitorRect> fakes;
  const bool fake = test_fake_displays(fakes);
  signature = buffrx::mm::layout_signature(desk);
  if (!fake) {
    if (obs_source_t* whole = create_all_screens_source(config.capture_cursor, signature)) {
      const auto layout = buffrx::mm::compute_layout(desk, buffrx::mm::options_for_codec(config.codec, config.encoder));
      if (layout.empty()) {
        obs_source_release(whole);
        error = "No displays are available to capture.";
        return nullptr;
      }
      monitor_count = layout.tiles.size();
      left_out = 0;
      BX_LOG_NOTE("combined display scene: %zu displays, canvas %ux%u%s", monitor_count, layout.canvas_width,
                  layout.canvas_height, layout.shrunk_to_fit ? " (scaled to encoder limits)" : "");
      return whole;
    }
  }
  // A screen that cannot be captured (unplugged a moment ago, still waking) is left out and the rest laid out again.
  // The capture fails only when no screen is left.
  auto usable = desk;
  while (!usable.empty()) {
    auto layout = buffrx::mm::compute_layout(usable, buffrx::mm::options_for_codec(config.codec, config.encoder));
    if (layout.empty()) break;
    if (canvas_width > 0 && canvas_height > 0)
      layout = buffrx::mm::fit_to_canvas(layout, static_cast<uint32_t>(canvas_width), static_cast<uint32_t>(canvas_height));

    // Private: a public scene stays registered with libobs's canvas and is never freed, so every rebuild, hotplug and idle
    // release leaked the scene, its screen sources and their duplication handles.
    obs_scene_t* scene = obs_scene_create_private("BuffrX all displays");
    if (!scene) {
      error = "The combined display scene could not be created.";
      return nullptr;
    }
    size_t failed = usable.size();  // the index of the screen that could not be added, if any
    for (const auto& tile : layout.tiles) {
      const auto& monitor = usable[tile.monitor];
      obs_data_t* settings = obs_data_create();
      obs_data_set_int(settings, "monitor", monitor.enum_index);
      obs_data_set_string(settings, "monitor_id", monitor.id.c_str());
      obs_data_set_int(settings, "method", method);
      obs_data_set_bool(settings, "capture_cursor", config.capture_cursor);
      obs_data_set_bool(settings, "force_sdr", false);  // keep the source's color signal, as the single display does
#ifndef _WIN32
      // A Wayland portal answer is kept under the source's name: name each tile for its display, so a display that
      // moves in the list or comes back after a replug keeps the screen the person picked for it.
      const std::string name = "BuffrX display " + (monitor.id.empty() ? std::to_string(monitor.enum_index + 1) : monitor.id);
#else
      const std::string name = "BuffrX display " + std::to_string(monitor.enum_index + 1);
#endif
      obs_source_t* source = nullptr;
      if (fake) {
        // A solid colour per screen (red, green, blue, yellow, then grey), the screen's own size.
        static const long long kColours[] = {0xFF0000FFll, 0xFF00FF00ll, 0xFFFF0000ll, 0xFF00FFFFll, 0xFF808080ll};
        obs_data_set_int(settings, "color", kColours[static_cast<size_t>(monitor.enum_index) % 5]);
        obs_data_set_int(settings, "width", monitor.width);
        obs_data_set_int(settings, "height", monitor.height);
        if (!test_stitch_tile_fails(monitor.id)) source = obs_source_create("color_source_v3", name.c_str(), settings, nullptr);
      } else {
        source = create_source("monitor_capture", name.c_str(), settings);
      }
      obs_data_release(settings);
      if (!source) {
        failed = tile.monitor;
        break;
      }
      obs_sceneitem_t* item = obs_scene_add(scene, source);
      obs_source_release(source);
      if (!item) {
        failed = tile.monitor;
        break;
      }
      vec2 position{}, bounds{};
      vec2_set(&position, static_cast<float>(tile.x), static_cast<float>(tile.y));
      vec2_set(&bounds, static_cast<float>(tile.width), static_cast<float>(tile.height));
      obs_sceneitem_set_alignment(item, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
      obs_sceneitem_set_pos(item, &position);
      obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_STRETCH);
      obs_sceneitem_set_bounds(item, &bounds);
      obs_sceneitem_set_scale_filter(item, static_cast<obs_scale_type>(scale_type_for_filter(config.scale_filter)));
    }
    if (failed < usable.size()) {
      BX_LOG_WARN("display %s could not be captured; the other displays are used", usable[failed].id.c_str());
      obs_scene_release(scene);
      usable.erase(usable.begin() + static_cast<std::ptrdiff_t>(failed));
      ++left_out;
      continue;
    }
    obs_source_t* result = obs_source_get_ref(obs_scene_get_source(scene));
    obs_scene_release(scene);
    if (!result) {
      error = "The combined display scene could not be kept.";
      return nullptr;
    }
    monitor_count = layout.tiles.size();
    BX_LOG_NOTE("combined display scene: %zu displays, canvas %ux%u%s", monitor_count, layout.canvas_width,
                layout.canvas_height, layout.shrunk_to_fit ? " (scaled to encoder limits)" : "");
    return result;
  }
  error = "No displays are available to capture.";
  return nullptr;
}

// The window_capture and game_capture sources identify a window as "title:class:exe" (see
// capture_enum.h for the escaping). Learning the target's size from the desktop before the capture source
// exists is what keeps the first (and only) obs_reset_video honest.
bool desktop_target_size(const Config& config, int& width, int& height) {
  width = 0;
  height = 0;
  if (config.capture_mode == "game" && config.game_title.empty()) {
    // "any fullscreen game": the primary monitor is where a fullscreen game lives.
    return primary_monitor_size(width, height);
  }
  const std::string wanted = capture_window_target(config);
  if (!wanted.empty() && find_window_size(wanted, width, height)) return true;

  if (config.capture_mode == "display" && stitched_capture(config)) {
    return multi_monitor_canvas_size(config, width, height);
  }
  if (config.capture_mode == "display") {
    const std::string device = monitor_device_name(config);
    for (const Screen& screen : screens()) {
      if (device.empty() || screen.device != device || !screen.mode_width) continue;
      width = static_cast<int>(screen.mode_width);
      height = static_cast<int>(screen.mode_height);
      return true;
    }
    return false;
  }
  // A window or game target that is not running yet: the primary monitor is the honest guess.
  return primary_monitor_size(width, height);
}


// Read once: the ring's ceiling is the user's cap, at most an eighth of this.
uint64_t machine_memory_bytes() {
  static const uint64_t total = system_memory_bytes();
  return total;
}

// The peak rate the encoder may reach. A manual rate control (Advanced) brings its own numbers; otherwise the quality level's peak
// decides, for the size actually encoded. The ring never lowers it: the length and the quality are both promises.
int peak_kbps_for(const Config& config, int canvas_width, int canvas_height) {
  int width = 0, height = 0;
  encoder_size(config, canvas_width, canvas_height, width, height);
  int wanted = quality_kbps(config, width, height);
  if (config.encoder_mode == "custom" && config.encoder_options.is_object() && config.encoder_options.has("rate_control")) {
    const int64_t peak = std::max({config.encoder_options["bitrate"].as_int(0),
                                   config.encoder_options["max_bitrate"].as_int(0),
                                   config.encoder_options["maxrate"].as_int(0)});
    const int manual = static_cast<int>(peak);
    if (manual > 0) wanted = manual;
  }
  return std::max(1000, wanted);
}

// The first of `wanted` the encoder's own rate-control list offers, or "" when it has none of them.
std::string listed_rate_control(obs_properties_t* properties, std::initializer_list<const char*> wanted) {
  obs_property_t* property = obs_properties_get(properties, "rate_control");
  if (!property) return std::string();
  const size_t count = obs_property_list_item_count(property);
  for (const char* candidate : wanted) {
    for (size_t index = 0; index < count; ++index) {
      const char* value = obs_property_list_item_string(property, index);
      if (value && std::string(value) == candidate) return candidate;
    }
  }
  return std::string();
}

std::string dynamic_range_name(const Config& config) {
  return config.dynamic_range.empty() ? std::string("sdr") : config.dynamic_range;
}

bool explicit_hdr_requested(const Config& config) { return config.dynamic_range == "hdr"; }

bx::HdrCodec hdr_codec_of(const std::string& codec) {
  if (codec == "hevc") return bx::HdrCodec::hevc;
  if (codec == "av1") return bx::HdrCodec::av1;
  return bx::HdrCodec::h264;
}

bx::HdrPolicyDecision hdr_policy_for(const Config& config, bool qualified_10bit,
                                    bx::HdrSource source = bx::HdrSource::unknown) {
  bx::HdrPolicyInput input;
  input.mode = dynamic_range_name(config);
  input.source = source;
  input.codec = hdr_codec_of(config.codec);
  input.qualified_10bit = qualified_10bit;
  input.active_output = bx::HdrRange::none;
  return bx::hdr_policy_decide(input);
}

bool auto_mode_requested(const Config& config) { return dynamic_range_name(config) == "auto"; }

bool hdr_codec_can_record(const Config& config) { return config.codec == "hevc" || config.codec == "av1"; }

bx::HdrSource hdr_source_for_auto_screen(bx::HdrAutoScreen screen) {
  if (screen == bx::HdrAutoScreen::hdr) return bx::HdrSource::pq;
  if (screen == bx::HdrAutoScreen::sdr) return bx::HdrSource::sdr;
  return bx::HdrSource::unknown;
}

const char* hdr_auto_screen_name(bx::HdrAutoScreen screen) {
  if (screen == bx::HdrAutoScreen::hdr) return "HDR";
  if (screen == bx::HdrAutoScreen::sdr) return "SDR";
  return "unknown";
}

bx::HdrAutoDecision hdr_auto_policy_decision(const Config& config, bx::HdrAutoScreen screen, bool codec_can_hdr) {
  bx::HdrAutoInput input;
  input.mode = dynamic_range_name(config);
  input.screen = screen;
  input.codec_can_hdr = codec_can_hdr;
  return bx::hdr_auto_decide(input);
}

const char* hdr_policy_state_name(bx::HdrDecisionState state) {
  switch (state) {
    case bx::HdrDecisionState::allowed: return "allowed";
    case bx::HdrDecisionState::deferred: return "deferred";
    case bx::HdrDecisionState::refused: return "refused";
  }
  return "refused";
}

bool performance_for_request(const Config& config, bool performance_game) {
  return config.performance_when == bx::PerformanceWhen::always || performance_game;
}

std::string video_format_state_name(enum video_format format) {
  switch (format) {
    case VIDEO_FORMAT_P010: return "p010";
    case VIDEO_FORMAT_NV12: return "nv12";
    case VIDEO_FORMAT_I010: return "i010";
    case VIDEO_FORMAT_I420: return "i420";
    case VIDEO_FORMAT_BGRA: return "bgra";
    case VIDEO_FORMAT_BGRX: return "bgrx";
    default: return "unknown";
  }
}

std::string colorspace_state_name(enum video_colorspace colorspace) {
  switch (colorspace) {
    case VIDEO_CS_709: return "rec709";
    case VIDEO_CS_601: return "rec601";
    case VIDEO_CS_SRGB: return "srgb";
    case VIDEO_CS_2100_PQ: return "rec2100_pq";
    case VIDEO_CS_2100_HLG: return "rec2100_hlg";
    default: return "unknown";
  }
}

std::string range_state_name(enum video_range_type range) {
  switch (range) {
    case VIDEO_RANGE_PARTIAL: return "partial";
    case VIDEO_RANGE_FULL: return "full";
    default: return "unknown";
  }
}

bx::HdrEncoderContract hdr_contract_for_id(const std::string& encoder_id) {
  bx::HdrEncoderFacts facts;
  facts.encoder_id = encoder_id;
  facts.codec = encoder_codec(encoder_id);
  obs_properties_t* properties = obs_get_encoder_properties(encoder_id.c_str());
  facts.registered = properties != nullptr;
  if (properties) {
    obs_property_t* profile = obs_properties_get(properties, "profile");
    if (profile) {
      facts.has_profile_property = true;
      if (obs_property_get_type(profile) == OBS_PROPERTY_LIST) {
        const obs_combo_format format = obs_property_list_format(profile);
        const size_t count = obs_property_list_item_count(profile);
        for (size_t index = 0; index < count; ++index) {
          if (format == OBS_COMBO_FORMAT_INT) {
            const char* name = obs_property_list_item_name(profile, index);
            if (!name) continue;
            std::string lower;
            for (const char* p = name; *p; ++p) {
              if (*p != ' ' && *p != '_' && *p != '-') lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
            }
            if (!lower.empty()) facts.profile_options.push_back(std::move(lower));
          } else {
            const char* value = obs_property_list_item_string(profile, index);
            if (value) facts.profile_options.emplace_back(value);
          }
        }
      }
    }
    obs_properties_destroy(properties);
  }
  return bx::hdr_encoder_contract(facts);
}

bool video_info_matches(const obs_video_info& actual, const obs_video_info& expected, enum video_format format,
                        enum video_colorspace colorspace, enum video_range_type range) {
  return actual.output_format == format && actual.colorspace == colorspace && actual.range == range &&
         actual.base_width == expected.base_width && actual.base_height == expected.base_height &&
         actual.output_width == expected.output_width && actual.output_height == expected.output_height &&
         actual.fps_num == expected.fps_num && actual.fps_den == expected.fps_den;
}

}  // namespace

std::string ObsHost::capture_monitor_device_for(const Config& config) const {
  // What the capture source is really showing: the resolved display for display capture (including
  // the follow layer's display), otherwise the monitor the captured window sits on.
  const bool display_capture = config.capture_mode == "display" || (follow_display_ && config.capture_mode == "game");
  if (display_capture) return monitor_device_name(config);
  std::string target = capture_window_target(config);
  if (target.empty() && capture_item_ && capture_source_id_ == "game_capture") {
    // "Any fullscreen game": the plugin says which window it holds.
    if (proc_handler_t* proc = obs_source_get_proc_handler(obs_sceneitem_get_source(capture_item_))) {
      calldata_t* call = calldata_create();
      if (proc_handler_call(proc, "get_hooked", call) && calldata_bool(call, "hooked")) {
        const char* title = calldata_string(call, "title");
        const char* window_class = calldata_string(call, "class");
        const char* exe = calldata_string(call, "executable");
        if (title && window_class && exe) target = make_window_id(title, window_class, exe);
      }
      calldata_free(call);
    }
  }
  std::string device;
  if (!target.empty()) window_monitor_device(target, device);
  return bx::hdr_captured_display(device, hdr_auto_device_, foreground_screen);
}

static constexpr uint32_t kHdrScreenReadMs = 2000;

void ObsHost::refresh_hdr_auto_screen(const Config& config, uint32_t now_ms, bool game_hook) {
  const std::string mode = dynamic_range_name(config);
  if (mode != "auto" && mode != "hdr" && !game_hook) {
    hdr_auto_screen_ = bx::HdrAutoScreen::unknown;
    hdr_auto_screen_since_ms_ = 0;
    hdr_auto_screen_read_ms_ = 0;
    hdr_auto_screen_read_ = false;
    hdr_auto_device_.clear();
    hdr_auto_failed_ = false;
    hdr_auto_failure_reason_.clear();
    return;
  }
  const uint64_t now = now_ms == 0 ? 1 : now_ms;
  // The screens the capture shows: the one display, or every display of the stitched picture. Windows HDR on any of
  // them decides (bx::hdr_screen_for_displays); the key names all of them, so a screen added or removed is a change.
  const bool display_capture = config.capture_mode == "display" || (follow_display_ && config.capture_mode == "game");
  std::vector<std::string> devices;
  if (display_capture && stitched_capture(config)) {
    for (const auto& monitor : multi_monitor_rects()) devices.push_back(monitor.id);
  } else {
    devices.push_back(capture_monitor_device_for(config));
  }
  std::string device;
  for (const std::string& name : devices) device += name + ";";
  if (hdr_auto_screen_read_ && device == hdr_auto_device_ && now >= hdr_auto_screen_read_ms_ &&
      now - hdr_auto_screen_read_ms_ < kHdrScreenReadMs) {
    return;
  }
  const bool device_changed = hdr_auto_screen_read_ && device != hdr_auto_device_;
  hdr_auto_screen_read_ms_ = now;
  hdr_auto_device_ = device;
  std::vector<bx::HdrAutoScreen> screens;
  for (const std::string& name : devices) {
    bx::HdrAutoScreen one = bx::HdrAutoScreen::unknown;
    if (!name.empty()) {
      const bx::HdrDisplayResult result = bx::query_selected_display_hdr(name);
      if (result.source == bx::HdrSource::pq) one = bx::HdrAutoScreen::hdr;
      else if (result.source == bx::HdrSource::sdr) one = bx::HdrAutoScreen::sdr;
    }
    screens.push_back(one);
  }
  const bx::HdrAutoScreen screen = bx::hdr_screen_for_displays(screens);
  if (!hdr_auto_screen_read_) {
    hdr_auto_screen_ = screen;
    if (screen != bx::HdrAutoScreen::unknown) hdr_auto_screen_since_ms_ = now;
  } else if (screen != hdr_auto_screen_ || device_changed) {
    hdr_auto_screen_ = screen;
    hdr_auto_screen_since_ms_ = now;
    hdr_auto_failed_ = false;
    hdr_auto_failure_reason_.clear();
  }
  hdr_auto_screen_read_ = true;
}

bool ObsHost::hdr_lane_active(const Config& config) const {
  if (explicit_hdr_requested(config)) return true;
  return auto_mode_requested(config) && hdr_auto_screen_ == bx::HdrAutoScreen::hdr && hdr_video_verified_ &&
         !hdr_auto_failed_;
}

ObsHost::~ObsHost() { shutdown(); }

// The fallback rung this card and driver needed last time, for the settings in config_.
void ObsHost::read_ladder(const std::string& gpu) {
  gpu_identity_ = gpu;
  ladder_key_ = ladder_key_now();
  ladder_rung_ = speed_check_mode_ ? 0 : capacity_read_step(ladder_path_, ladder_key_);
  if (ladder_rung_ < 0 || ladder_rung_ > buffrx::kMaxLadderRung) ladder_rung_ = 0;
  if constexpr (buffrx::kLaunchQuietBuild) {
    if (!speed_check_mode_) ladder_rung_ = buffrx::tester_ladder_rung(gpu, ladder_rung_);
    BX_LOG_NOTE("AMD tester build: launch pause on, games recorded from the display, encoder rung %d (1 system memory, 3 processor)", ladder_rung_);
  }
  // An encoder that ended the engine twice in a row while it started is not started a third time (driver_fault.h).
  encoder_crash_reason_.clear();
  processor_checked_ = false;
  if (buffrx::CrashMarker marker; !speed_check_mode_ && buffrx::crash_marker_read(data_root_ + fs::kSep + "driver_crash.json", marker) &&
                                  buffrx::crash_marker_encoder_refused(marker) && marker.encoder_key == ladder_key_) {
    encoder_crash_reason_ = "The " + marker.encoder_id + " encoder closed BuffrX twice as it started";
    ladder_rung_ = buffrx::kMaxLadderRung;
    BX_LOG_WARN("%s: recording on the processor", encoder_crash_reason_.c_str());
  }
  if (ladder_rung_ > 0) BX_LOG_WARN("this GPU and driver needed encoder fallback rung %d last time; starting there", ladder_rung_);
}

// The crashes of the card the marker names, before the video says which card draws. HDR has no processor rung, so it waits as SDR; choosing
// HDR again tries the encoder again. "Start from full speed again" forgets the crashes.
void ObsHost::read_encoder_crashes() {
  buffrx::CrashMarker marker;
  if (speed_check_mode_ || !buffrx::crash_marker_read(data_root_ + fs::kSep + "driver_crash.json", marker) ||
      !buffrx::crash_marker_encoder_refused(marker)) {
    return;
  }
  std::string gpu;
  for (const GpuAdapterInfo& adapter : gpu_adapters()) {
    const std::string name = adapter.name + " " + adapter.driver;
    if (buffrx::ladder_key(name, "", config_.codec, config_.encoder) == marker.encoder_key) gpu = name;
  }
  if (gpu.empty()) return;  // another card, a new driver or another choice: a fresh ask
  if (gpu != gpu_identity_) read_ladder(gpu);
  if (explicit_hdr_requested(config_)) {
    hdr_startup_sdr_layer_ = true;
    hdr_startup_sdr_reason_ = encoder_crash_reason_ + ", so BuffrX records SDR for now. Choose HDR again to retry.";
  } else if (auto_mode_requested(config_)) {
    hdr_auto_failed_ = true;
    hdr_auto_failure_reason_ = encoder_crash_reason_ + ", so BuffrX records SDR for now.";
  }
}

// OBS retains plugin DLLs across obs_shutdown, but frees their module records.
// win-capture can still have a helper using that record after a later load.
// This applies to every ObsHost, not just the instance that loaded modules.
static std::atomic<bool> process_modules_attempted{false};

bool ObsHost::initialize(const std::string& runtime_root, const std::string& data_root, Config& config,
                         std::string& error) {
  if (initialized_) return true;
  if (process_modules_attempted.load()) {
    error = "OBS modules have already been loaded in this process; restart BuffrX to try again";
    return false;
  }
  runtime_root_ = runtime_root;
  data_root_ = data_root;
  capacity_path_ = data_root + fs::kSep + "capacity.json";
  // The tester build keeps its own rung: going back to a release must not stay on the processor.
  ladder_path_ = data_root + fs::kSep + (buffrx::kLaunchQuietBuild ? "encoder_ladder_amd_test.json" : "encoder_ladder.json");
  hook_memory_path_ = data_root + fs::kSep + "hook_memory.json";
  app_paths_use_file(data_root + fs::kSep + "app_paths.json");
  hook_memory_ = buffrx::hook_memory_load(hook_memory_path_, static_cast<int64_t>(std::time(nullptr)), BUFFRX_VERSION);
  {
    uint32_t vendor_id = 0;
    std::string gpu_name;
    gpu_adapter(vendor_id, gpu_name);
    config_ = config;  // before the ladder: what was asked for is part of its key
#ifndef _WIN32
    game_layer_sync(config.game_layer);
#endif
    read_ladder(gpu_name + " " + gpu_driver_version());  // the first card, until the video says which one draws
    read_encoder_crashes();
  }
  // H10: a throwaway engine can drive the hook state machine without a game. Read once, and only on an isolated
  // data root, so a stray variable can never change the owner's engine.
  {
    char value[64] = {0};
    read_env("BUFFRX_TEST_HOOK", value, sizeof(value));
    hook_test_mode_ = buffrx::hook_test_mode_allowed(read_env("BUFFRX_DATA_ROOT", nullptr, 0) > 0)
                          ? buffrx::hook_test_mode_parse(value)
                          : buffrx::HookTestMode::none;
    hook_test_drop_seconds_ = hook_test_mode_ == buffrx::HookTestMode::drop_after ? buffrx::hook_test_drop_seconds(value) : 0;
    if (hook_test_mode_ != buffrx::HookTestMode::none)
      BX_LOG_WARN("hook test mode active: %s", buffrx::hook_test_mode_name(hook_test_mode_));
  }
  // A probe, not a setting: BUFFRX_NO_GOVERNOR=1 keeps the encoder governor from stepping, which a benchmark of
  // encoder settings needs - it would otherwise lower the very settings it is measuring.
  governor_disabled_ = read_env("BUFFRX_NO_GOVERNOR", nullptr, 0) > 0;
  governor_step_ = 0;
  frame_divisor_ = 1;
  // A probe, not a setting: BUFFRX_TUNE=gpu:-7,eco,below,io switches the candidate optimizations on, one at a time,
  // for a measurement (process_tuning.h, docs/measurement.md).
  {
    char spec[256] = {0};
    read_env("BUFFRX_TUNE", spec, sizeof(spec));
    buffrx::set_active_tuning(buffrx::parse_tuning(spec));
    BX_LOG_INFO("tuning: %s", buffrx::tuning_describe(buffrx::active_tuning()).c_str());
    buffrx::apply_process_tuning(buffrx::active_tuning());
  }

  auto injected = [&](const char* phase) {
    char value[32] = {};
    if (!init_test_injection_ || !read_env("BUFFRX_TEST_OBS_INIT", value, sizeof(value)) ||
        !read_env("BUFFRX_DATA_ROOT", nullptr, 0) || std::strcmp(value, phase) != 0) return false;
    error = std::string("injected initialization failure: ") + phase;
    return true;
  };
  auto fail = [&]() { shutdown(); return false; };
  if (!start_obs(error) || injected("startup")) return fail();
#ifndef _WIN32
  pulse_watch_start();
#endif
  // Video before modules, as OBS's own frontend does it: win-capture asks for the graphics device type
  // while it loads, and with no device yet it registers the GDI BitBlt monitor capture instead of DXGI
  // duplication and turns WGC off — which is what cost ~18 ms per frame on display capture.
  {
    // The canvas is built at the rate the person chose: the controller's frame-rate levels are the encoder's divisor, never a video reset.
    Config running = config;
    if (!configure_video(running, error)) {
      if (!explicit_hdr_requested(config)) return fail();
      // Startup only: explicit HDR video failed. Keep the saved mode and run this session in SDR.
      const std::string hdr_error = error;
      bx::HdrStartupInput startup;
      startup.mode = dynamic_range_name(config);
      startup.hdr_video_ok = false;
      startup.failure_reason = hdr_error;
      const bx::HdrStartupDecision decision = bx::hdr_startup_decide(startup);
      std::string layer_error;
      if (!decision.sdr_layer || !enter_hdr_sdr_layer(config, decision.reason, layer_error)) {
        error = layer_error.empty() ? hdr_error : "HDR video failed (" + hdr_error + "); SDR fallback failed: " + layer_error;
        return fail();
      }
      error.clear();
    }
  }
  if (injected("video")) return fail();
  process_modules_attempted.store(true);
  if (!load_modules(error) || injected("modules")) return fail();
  // Now the real encoder property lists exist: qualify explicit HDR before any capture source, scene or
  // encoder is created. If qualification fails, SDR is reconfigured here too: no capture source exists yet,
  // so this reset does not violate the AGENTS.md rule against resetting video beneath a source.
  if (explicit_hdr_requested(config) && !hdr_startup_sdr_layer_) {
    std::string preflight_error;
    if (!hdr_output_preflight(config, preflight_error)) {
      bx::HdrStartupInput startup;
      startup.mode = dynamic_range_name(config);
      startup.hdr_video_ok = true;
      startup.hdr_preflight_ok = false;
      startup.failure_reason = preflight_error;
      const bx::HdrStartupDecision decision = bx::hdr_startup_decide(startup);
      std::string layer_error;
      if (!decision.sdr_layer || !enter_hdr_sdr_layer(config, decision.reason, layer_error)) {
        error = layer_error.empty() ? preflight_error
                                    : "HDR preflight failed (" + preflight_error + "); SDR fallback failed: " + layer_error;
        return fail();
      }
      error.clear();
    }
  }
  // Auto HDR: qualify a registered HEVC Main10 / AV1 10-bit encoder after modules load and before any
  // capture source exists. If none is available, stay SDR with the reason and build the SDR video now.
  if (dynamic_range_name(config) == "auto" && hdr_auto_screen_ == bx::HdrAutoScreen::hdr &&
      hdr_codec_can_record(config) && !hdr_auto_failed_) {
    std::string preflight_error;
    if (!hdr_output_preflight(config, preflight_error)) {
      hdr_auto_failed_ = true;
      hdr_auto_failure_reason_ = hdr_startup_layer_reason(preflight_error);
      BX_LOG_WARN("%s", hdr_auto_failure_reason_.c_str());
      std::string fallback_error;
      if (!configure_video(config, fallback_error)) {
        error = fallback_error.empty() ? preflight_error : "HDR preflight failed (" + preflight_error + "); SDR fallback failed: " + fallback_error;
        return fail();
      }
      error.clear();
    }
  }
  // Which encoders this PC has is known only now. A card with H.264 alone takes a wide picture at 4096 (wide_plan): the video is built again
  // at that size, before a source exists.
  obs_video_info built{};
  if (obs_get_video_info(&built) && static_cast<int>(built.output_width) > buffrx::kHardwareH264MaxWidth &&
      effective_config().output_width == buffrx::kHardwareH264MaxWidth && !configure_video(config, error)) {
    return fail();
  }
  initialize_capture_recovery();
  // win-capture's own module load copies its signed hook into ProgramData (OBS's update_hook_file). Only now can we
  // check the file that would really be injected. Read-only: a bad file stops hooking this run, never repaired in place.
  hook_files_ = buffrx::hook_files_check(runtime_root_);
  begin_picked_screens(data_root_);
  if (hook_test_mode_ == buffrx::HookTestMode::file_missing) hook_files_.overall = buffrx::HookFileProblem::missing;
  else if (hook_test_mode_ == buffrx::HookTestMode::unsigned_file) hook_files_.overall = buffrx::HookFileProblem::unsigned_file;
  if (hook_files_.overall != buffrx::HookFileProblem::none && hook_files_.overall != buffrx::HookFileProblem::not_used) {
    BX_LOG_WARN("game hook files not verified: %s; no hook will be injected this run",
                buffrx::hook_problem_reason(hook_files_.overall));
  }

  scene_ = obs_scene_create_private("BuffrX capture graph");
  if (!scene_) {
    error = "could not create the internal scene";
    return fail();
  }
  obs_set_output_source(0, obs_scene_get_source(scene_));
  if (injected("scene")) return fail();

  if (config.capture_mode == "window" && obs_get_source_output_flags(source_type("window_capture")) == 0) {
    BX_LOG_NOTE("this desktop shares whole screens only: recording the display in place of the chosen window");
    config.capture_mode = config_.capture_mode = "display";
  }

  initialized_ = true;
  // Where the desktop itself asks the person what to record, it asks when the buffer starts, not when BuffrX does.
  if (!captures_window_by_id() && !config.start_buffering) sources_released_ = true;
  else if (!speed_check_mode_ && !configure_capture(config, error)) return fail();
  // Audio opens on demand, with the capture sources (ensure_capture_sources): a WASAPI client holds the
  // sound card open and Windows lists it in the user's mixer, which an engine nobody is buffering should
  // not do. An audio setting changed while the engine sleeps is remembered and applied when it wakes.
  // Canvas-follows-source is NOT done by re-resetting the video after the source exists: a second
  // obs_reset_video at startup hangs inside libobs. The correct approach is to learn the source size
  // from Win32 (GetMonitorInfo) *before* the first reset, and to re-reset only on an explicit
  // resolution change while the outputs are stopped. Recorded in ISSUES.md.
  if (!configure_encoders(config, error)) {
    const bool auto_hdr_fallback = dynamic_range_name(config) == "auto" && hdr_auto_failed_ && hdr_video_verified_;
    const bool explicit_hdr_fallback =
        explicit_hdr_requested(config) && !hdr_startup_sdr_layer_ && hdr_video_verified_;
    if (!auto_hdr_fallback && !explicit_hdr_fallback) return fail();
    // The HDR encoder could not start after its video was built: drop the source, build SDR video
    // again and configure the SDR encoders, keeping the reason. A source must not exist across the reset.
    const std::string encoder_error = error;
    if (explicit_hdr_fallback) {
      hdr_startup_sdr_layer_ = true;
      hdr_startup_sdr_reason_ = hdr_startup_layer_reason(encoder_error);
      sync_hdr_layer_state();
      BX_LOG_WARN("%s", hdr_startup_sdr_reason_.c_str());
    } else if (hdr_auto_failure_reason_.empty()) {
      hdr_auto_failure_reason_ = hdr_startup_layer_reason(encoder_error);
    }
    drop_retiring_capture();
    destroy_backdrop();
    if (capture_item_) {
      obs_sceneitem_remove(capture_item_);
      capture_item_ = nullptr;
    }
    std::string fallback_error;
    if (!configure_video(config, fallback_error) || !configure_capture(config, fallback_error) ||
        !configure_encoders(config, fallback_error)) {
      error = fallback_error.empty() ? encoder_error : fallback_error;
      return fail();
    }
    error.clear();
  }
  if (!speed_check_mode_) {
    if (!create_outputs(error)) return fail();
    if (injected("outputs")) return fail();
  }
  built_config_ = effective_config();
  built_config_valid_ = true;

  // A probe, not a setting: the recording gets encoders of its own and pauses the buffer, as it did before
  // it could share the ring's. Keeps that path testable.
  if (read_env("BUFFRX_NO_SHARED_ENCODER", nullptr, 0) > 0) shared_encoders_ok_ = false;

  reaper_.start([this](ReapJob job) {
    obs_output_release(job.output);
    if (job.stuck) --stuck_outputs_;
    // Released after the output: until it lets go, its own references are what keeps them alive for its own use.
    if (job.video_encoder) obs_encoder_release(job.video_encoder);
    for (obs_encoder* encoder : job.audio_encoders) obs_encoder_release(encoder);
    if (!job.delete_path.empty()) {
      fs::remove_file(job.delete_path);
      library_release(job.delete_path);
    }
  });

  // The trim worker starts once, with the engine: a bounded queue and one thread, so a clip save
  // never blocks the tick. See work_queue.h for what it is for.
  save_worker_.start([this](PendingSave pending) {
    // A trim re-reads and rewrites a whole clip, at the moment the person is playing: it runs behind the
    // game's own threads, not beside them.
    buffrx::lower_thread_priority();
    if (buffrx::active_tuning().background_io) buffrx::begin_background_io();
    // The trim worker is a thread of its own: a C++ exception here would end the process, so it is
    // caught and named, where the runtime is safe to use.
    try {
      finish_save(pending.path, pending.request, pending.peak_kbps, pending.audio_plan);
    } catch (const std::exception& failure) {
      BX_LOG_ERROR("the trim of %s failed: %s", pending.path.c_str(), failure.what());
    } catch (...) {
      BX_LOG_ERROR("the trim of %s failed with an unknown error", pending.path.c_str());
    }
    library_release(pending.held);
  });

  // A finished manual recording is remuxed for its spare decision off the tick: the copy takes seconds,
  // so it runs behind the game's own threads, like the trim worker.
  remux_worker_.start([this](RecordingRemux job) {
    buffrx::lower_thread_priority();
    if (buffrx::active_tuning().background_io) buffrx::begin_background_io();
    try {
      finish_recording_remux(job);
      if (on_recording_saved) on_recording_saved(job.path);
    } catch (const std::exception& failure) {
      BX_LOG_ERROR("the remux of %s failed: %s", job.path.c_str(), failure.what());
      library_release(job.path);
    } catch (...) {
      BX_LOG_ERROR("the remux of %s failed with an unknown error", job.path.c_str());
      library_release(job.path);
    }
  });

  // Retention: the sessions directory walk and its deletions happen here, never on the tick or a command
  // (prune_sessions queues one of these).
  prune_worker_.start([this](PruneJob job) {
    buffrx::lower_thread_priority();
    if (buffrx::active_tuning().background_io) buffrx::begin_background_io();
    // A worker thread: an exception here would end the process, so it is caught and named.
    try {
      run_prune(job);
    } catch (const std::exception& failure) {
      BX_LOG_ERROR("the retention sweep failed: %s", failure.what());
    } catch (...) {
      BX_LOG_ERROR("the retention sweep failed with an unknown error");
    }
  });

  // The log line reports what libobs actually built, not what the config asked for: "auto" is a
  // preference, and the canvas size comes from the capture source once the canvas-follows-source
  // sizing has run.
  obs_video_info video{};
  obs_get_video_info(&video);
  BX_LOG_INFO("engine ready: libobs %s, canvas %ux%u, output %ux%u @ %u fps, encoder %s", obs_version().c_str(),
              video.base_width, video.base_height, video.output_width, video.output_height, video.fps_num,
              encoder_id_.empty() ? "none" : encoder_id_.c_str());
  return true;}

bool ObsHost::start_obs(std::string& error) {
#ifdef _WIN32
  // The package keeps the OBS binaries in bin/64bit, which the Windows loader does not search by
  // default: tell it once, before anything loads a DLL from there.
  const std::string binaries = runtime_root_ + fs::kSep + "bin" + fs::kSep + "64bit";
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_USER_DIRS);
  const std::wstring wide = wide_path(binaries);
  AddDllDirectory(wide.c_str());
  // OBS always runs from bin/64bit, and win-capture relies on it: it finds graphics-hook64.dll and the
  // Vulkan layer as "..\..\data\obs-plugins\win-capture\" relative to the working directory. Launched
  // from anywhere else, game capture had no hook to inject and could never capture a game.
  SetCurrentDirectoryW(wide.c_str());
#else
  if (!open_graphics_display(error)) return false;
#endif

  // libobs's warnings reach engine.log, and its bcrash() writes its reason and a marker instead of exit(0).
  install_libobs_handlers(speed_check_mode_ ? data_root_ + fs::kSep + "speed_check_internal" : data_root_);
  const std::string module_config = slashify(data_root_);
  if (!obs_startup("en-US", module_config.c_str(), nullptr)) {
    error = "libobs failed to start";
    return false;
  }
  owns_obs_ = true;
  note_dropped_ui_tasks();
  register_ring_output();
  register_speed_probe_output();
  // The engine's own process-loopback source. Registered after every obs_startup, because the source
  // tables belong to that startup and are freed by obs_shutdown.
  register_process_audio_source();
  const std::string version = obs_get_version_string();
  if (version.rfind(std::to_string(LIBOBS_API_MAJOR_VER) + ".", 0) != 0) {
    // The package pins its engine; a DLL of another major version than the headers it was built with (runtime\pin.json)
    // means a broken install, and failing loudly here is cheaper than debugging a mismatched ABI later.
    error = "unexpected libobs version: " + version;
    return false;
  }
  {
    // libobs spins for the end of every frame; its wait is replaced before the video thread exists (the first obs_reset_video).
    std::string sleep_note;
    if (install_sleep_patch(sleep_note)) BX_LOG_NOTE("%s", sleep_note.c_str());
    else BX_LOG_NOTE("the frame wait of libobs is unchanged (%s)", sleep_note.c_str());
  }
  obs_hotkey_enable_background_press(false);  // hotkeys belong to the engine, not OBS
  // libobs concatenates a data path with a file name without inserting a separator, so the trailing
  // backslash is required for effects and locale files to be found. The call is deprecated in libobs
  // 32 but still the only way to point it at its own effect files (see video_probe.cpp).
  const std::string core_data = slashify(runtime_core_data(runtime_root_));
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  obs_add_data_path(core_data.c_str());
  obs_data_path_added_ = true;
#pragma clang diagnostic pop
  return true;
}

bool ObsHost::load_modules(std::string& error) {
  register_test_encoders();
  for (const RuntimeModule& module : runtime_modules()) {
    // The test encoders stand for a PC with an AMD card alone.
    if (test_encoders_active() && std::strcmp(module.name, "obs-nvenc") == 0) continue;
#ifndef _WIN32
    // No NVIDIA driver: skip the module instead of logging its failed libnvidia-encode probe on every start.
    if (std::strcmp(module.name, "obs-nvenc") == 0 && !linux_nvidia_present()) continue;
#endif
    // Its start asks the desktop's portal, and an X11 desktop without one keeps it waiting 25 s for a capture nothing there uses.
    if (captures_window_by_id() && std::strcmp(module.name, "linux-pipewire") == 0) continue;
    const std::string binary = slashify(runtime_module_file(runtime_root_, module.name));
    const std::string data = slashify(runtime_module_data(runtime_root_, module.name));
    if (!fs::exists(binary)) {
      if (module.required) {
        error = std::string("required module missing from the package: ") + module.name;
        return false;
      }
      continue;
    }
    obs_module_t* handle = nullptr;
    const bool opened = obs_open_module(&handle, binary.c_str(), data.c_str()) == MODULE_SUCCESS;
    const bool started = opened && obs_init_module(handle);
    if (!started) {
      if (module.required) {
        error = std::string("required module failed to load: ") + module.name;
        return false;
      }
      BX_LOG_WARN("optional module unavailable: %s", module.name);
    } else {
      BX_LOG_INFO("module loaded: %s", module.name);
    }
  }
  obs_post_load_modules();
  return true;
}

CanvasPlan ObsHost::plan_canvas_for(const Config& asked) {
  // The output the person chose, not the one worked out for the screen before: a caller may hand over the effective settings.
  Config user = asked;
  user.output_width = config_.output_width;
  user.output_height = config_.output_height;
  int target_width = 0;
  int target_height = 0;
  const bool target_known = desktop_target_size(sized_for_target(user), target_width, target_height);
  if (!target_known) {
    BX_LOG_WARN("capture target size not known before video initialisation; using the configured size");
  }
  target_width_ = target_width;
  target_height_ = target_height;
  // The output follows the screen, not the window or game on it: those come and go under a canvas that stays.
  // Except a 16:9 one on a desktop of another shape (picture_shape_of).
  const PictureSize desk = desk_size(user);
  const PictureSize shape = picture_shape_of(desk, {target_width, target_height});
  screen_width_ = shape.width;
  screen_height_ = shape.height;
  const Config config = layered(user);
  const bool native = config.output_width <= 0 || config.output_height <= 0;
  native_game_canvas_ = false;
  // Only a window or a game: a display serves the size its mode has, and the canvas is that. A 16:9 desktop keeps what it had.
  if (user.capture_mode != "display" && target_known && !same_picture_shape(desk.width, desk.height, 16, 9) &&
      same_picture_shape(target_width, target_height, shape.width, shape.height)) {
    target_width = std::max(target_width, shape.width);
    target_height = std::max(target_height, shape.height);
    native_game_canvas_ = native && !same_picture_shape(shape.width, shape.height, desk.width, desk.height);
  }
  // Performance mode draws the capture straight into a canvas the size of the output. With the canvas at the capture's own size
  // it is drawn there and then scaled to the output, a second pass over every pixel; measured, the single pass is the better
  // 1% low (+0.9 points, docs/measurement.md) at no cost to the picture, since the mode scales bilinear either way. Only when
  // the user chose an output size: at Native the canvas is the capture's own, and there is nothing to scale to.
  const bool canvas_is_output =
      !explicit_hdr_requested(config) && performance_active() && config.output_width > 0 && config.output_height > 0;
  CanvasPlan plan = plan_canvas(config, canvas_is_output ? 0 : target_width, canvas_is_output ? 0 : target_height);
  canvas_width_ = plan.canvas_width;
  canvas_height_ = plan.canvas_height;
  // Only the canvas says how wide a native picture is, so a scale to what the encoder takes is worked out here.
  if (const Config effective = effective_for(user); effective.output_width > 0 && effective.output_height > 0 &&
                                                    plan.output_width > effective.output_width) {
    plan.output_width = effective.output_width;
    plan.output_height = effective.output_height;
  }
  BX_LOG_INFO("canvas plan: target %dx%d, canvas %dx%d, output %dx%d", target_width, target_height, plan.canvas_width,
              plan.canvas_height, plan.output_width, plan.output_height);
  if (target_known && plan.output_width > 0 &&
      !same_picture_shape(target_width, target_height, plan.output_width, plan.output_height)) {
    // A note, not an info line: this is why a clip has bars, and the first answer to "my recording is not full frame".
    if (config.stretch_mode == "stretch") {
      BX_LOG_NOTE("the output is %dx%d and the capture is %dx%d; the canvas takes the output's shape and Stretch fills it",
                  plan.output_width, plan.output_height, target_width, target_height);
    } else {
      BX_LOG_NOTE("the output is %dx%d and the capture is %dx%d; the canvas takes the output's shape and the picture is fitted inside it, never stretched",
                  plan.output_width, plan.output_height, target_width, target_height);
    }
  }
  return plan;
}

Config ObsHost::layered(const Config& user, bool ignore_hdr_layer) const {
  return layered_on(user, screen_width_, screen_height_, ignore_hdr_layer);
}

Config ObsHost::layered_on(const Config& user, int screen_width, int screen_height, bool ignore_hdr_layer) const {
  Config resolved = user;
  const bool hdr_requested = explicit_hdr_requested(user);
  const bool force_sdr = hdr_fallback_to_sdr(ignore_hdr_layer);
  if (hdr_requested && force_sdr) resolved.dynamic_range = "sdr";
  // Explicit HDR never takes the H.264 performance layer. A live switch that would enable both is
  // refused in apply preflight instead of silently downgrading HDR to SDR.
  if (bx::performance_layer_applies(user.performance_when, performance_game_, hdr_requested, force_sdr))
    return bx::apply_performance_plan(resolved, bx::performance_plan_for(user, screen_width, screen_height));
  // Stretch fills the chosen 16:9 picture; fit/auto follows the screen's shape.
  const PictureSize picture = user.stretch_mode == "stretch"
                                  ? PictureSize{user.output_width, user.output_height}
                                  : output_on_screen(user.output_width, user.output_height, screen_width, screen_height);
  resolved.output_width = picture.width;
  resolved.output_height = picture.height;
  return resolved;
}

void ObsHost::sync_hdr_layer_state() {
  if (!hdr_startup_sdr_layer_) return;
  hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
  hdr_policy_reason_ = hdr_startup_sdr_reason_;
  hdr_pending_ = false;
}

bool ObsHost::enter_hdr_sdr_layer(const Config& source, const std::string& reason, std::string& error) {
  if (reason.empty()) return false;
  hdr_startup_sdr_layer_ = true;
  hdr_startup_sdr_reason_ = reason;
  sync_hdr_layer_state();
  BX_LOG_WARN("%s", reason.c_str());
  Config sdr = source;
  sdr.dynamic_range = "sdr";
  if (!configure_video(sdr, error)) return false;
  sync_hdr_layer_state();
  return true;
}

bool ObsHost::configure_video(const Config& requested, std::string& error) {
  // Audio is set up once. The settings never change (48 kHz stereo, which RNNoise needs), and a second
  // obs_reset_audio frees libobs's audio output and builds it again: for that moment obs->audio.audio is
  // null, and a WASAPI capture thread delivering audio into it faults inside obs.dll (offset 0x5f6ff, a
  // null read of that pointer: the two crashes Windows logged on 2026-10-24, after turning Performance
  // mode on). Every video change used to come through here, so every one of them risked it.
  if (!audio_ready_) {
    obs_audio_info audio{};
    audio.samples_per_sec = 48000;
    audio.speakers = SPEAKERS_STEREO;
    if (!obs_reset_audio(&audio)) {
      error = "audio initialisation failed";
      return false;
    }
    audio_ready_ = true;
  }

  hdr_video_verified_ = false;
  hdr_encoder_verified_ = false;
  hdr_native_active_ = false;
  actual_video_info_valid_ = false;

  // Auto and explicit HDR read the captured monitor's Windows HDR state before any video reset.
  refresh_hdr_auto_screen(config_, tick_ms());
  const Config config = layered(requested);
  const std::string mode = dynamic_range_name(config);
  const bool explicit_hdr = mode == "hdr";
  const bool auto_hdr_attempt = mode == "auto" && hdr_auto_screen_ == bx::HdrAutoScreen::hdr &&
                                hdr_codec_can_record(config) && !hdr_auto_failed_;
  if (mode != "sdr" && mode != "auto" && !explicit_hdr) {
    const bx::HdrPolicyDecision decision = hdr_policy_for(config, false);
    error = decision.reason.empty() ? "Unknown dynamic range mode. Choose SDR, Auto or HDR." : decision.reason;
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
    hdr_policy_reason_ = error;
    hdr_pending_ = false;
    return false;
  }
  if (explicit_hdr) {
    if (performance_for_request(config, performance_game_)) {
      error = "Performance mode uses H.264 and cannot start explicit HDR. Turn off Performance mode or choose SDR.";
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
      hdr_policy_reason_ = error;
      hdr_pending_ = false;
      return false;
    }
    if (hdr_codec_of(config.codec) == bx::HdrCodec::h264) {
      error = hdr_policy_for(config, false).reason;
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
      hdr_policy_reason_ = error;
      hdr_pending_ = false;
      return false;
    }
    // Before modules load this is only a tentative codec/format choice. Hardware qualification is
    // checked against the encoder's real property list in configure_encoders, after modules load.
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::deferred);
    hdr_policy_reason_ = "HDR video is waiting for encoder qualification.";
    hdr_pending_ = false;
  } else if (mode == "auto") {
    if (hdr_auto_failed_) {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_ = hdr_auto_failure_reason_;
      hdr_pending_ = false;
    } else {
      const bx::HdrPolicyDecision decision =
          hdr_policy_for(config, auto_hdr_attempt, hdr_source_for_auto_screen(hdr_auto_screen_));
      hdr_policy_state_ = hdr_policy_state_name(decision.state);
      hdr_policy_reason_ = decision.reason;
      const bx::HdrAutoDecision auto_decision =
          hdr_auto_policy_decision(config, hdr_auto_screen_, hdr_codec_can_record(config) && !hdr_auto_failed_);
      if (!auto_decision.reason.empty()) hdr_policy_reason_ = auto_decision.reason;
      // A reading exists once the monitor answered; unknown still waits for classification.
      hdr_pending_ = hdr_auto_screen_ == bx::HdrAutoScreen::unknown;
    }
  } else {
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
    hdr_policy_reason_.clear();
    hdr_pending_ = false;
  }
  sync_hdr_layer_state();

  // Machines differ: a GPU-less or headless box, a driver that refuses GPU conversion, or a
  // resolution the capture backend rejects. Try the requested configuration first, then honest
  // fallbacks, and record which one was used so the UI can report it.
  struct Variant {
    uint32_t base_width;
    uint32_t base_height;
    uint32_t output_width;
    uint32_t output_height;
    uint32_t fps;
    enum video_format format;
    bool gpu_conversion;
    enum video_colorspace colorspace;
    enum video_range_type range;
    const char* label;
  };
  // The plan first: it learns the capture target's size, which the Performance layer is planned from.
  const CanvasPlan plan = plan_canvas_for(requested);
  const uint32_t fps = static_cast<uint32_t>(config.capture_fps > 0 ? config.capture_fps : 60);
  std::vector<Variant> variants;
  const auto sdr_variants = [&]() {
    return std::vector<Variant>{
        {static_cast<uint32_t>(plan.canvas_width), static_cast<uint32_t>(plan.canvas_height),
         static_cast<uint32_t>(plan.output_width), static_cast<uint32_t>(plan.output_height), fps, VIDEO_FORMAT_NV12, true,
         VIDEO_CS_709, VIDEO_RANGE_PARTIAL, "requested"},
        {static_cast<uint32_t>(plan.canvas_width), static_cast<uint32_t>(plan.canvas_height),
         static_cast<uint32_t>(plan.output_width), static_cast<uint32_t>(plan.output_height), fps, VIDEO_FORMAT_NV12, false,
         VIDEO_CS_709, VIDEO_RANGE_PARTIAL, "no GPU conversion"},
        {static_cast<uint32_t>(plan.output_width), static_cast<uint32_t>(plan.output_height),
         static_cast<uint32_t>(plan.output_width), static_cast<uint32_t>(plan.output_height), fps, VIDEO_FORMAT_NV12, true,
         VIDEO_CS_709, VIDEO_RANGE_PARTIAL, "no canvas scale"},
        {1920, 1080, 1920, 1080, 60, VIDEO_FORMAT_NV12, true, VIDEO_CS_709, VIDEO_RANGE_PARTIAL, "1080p60 default"},
        {1280, 720, 1280, 720, 30, VIDEO_FORMAT_NV12, false, VIDEO_CS_709, VIDEO_RANGE_PARTIAL, "720p30 compatibility"},
    };
  };
  if (explicit_hdr || auto_hdr_attempt) {
    // Every HDR variant keeps the planned resolution and frame rate and uses the same P010 PQ
    // contract. Explicit HDR has no lower resolution/fps fallback and no SDR variant; Auto tries the
    // same HDR lane and falls back to the SDR variants below when it cannot start.
    const uint32_t base_width = static_cast<uint32_t>(plan.canvas_width);
    const uint32_t base_height = static_cast<uint32_t>(plan.canvas_height);
    const uint32_t output_width = static_cast<uint32_t>(plan.output_width);
    const uint32_t output_height = static_cast<uint32_t>(plan.output_height);
    variants.push_back({base_width, base_height, output_width, output_height, fps, VIDEO_FORMAT_P010, true,
                        VIDEO_CS_2100_PQ, VIDEO_RANGE_PARTIAL, "requested HDR"});
    variants.push_back({base_width, base_height, output_width, output_height, fps, VIDEO_FORMAT_P010, false,
                        VIDEO_CS_2100_PQ, VIDEO_RANGE_PARTIAL, "HDR no GPU conversion"});
    if (auto_hdr_attempt) {
      const std::vector<Variant> sdr = sdr_variants();
      variants.insert(variants.end(), sdr.begin(), sdr.end());
    }
  } else {
    variants = sdr_variants();
  }

  const std::string graphics = slashify(runtime_graphics_module(runtime_root_));

  // How much memory the machine has left. libobs allocates the graphics device and the frame pool
  // inside obs_reset_video, and when the machine cannot give it, it does not return an error - it
  // faults. So the check happens here, where an answer can still be given: a game holding twelve
  // gigabytes leaves the capture with nothing to work with, and the engine says so instead of
  // vanishing mid-startup.
  char probe[32] = {0};
  read_env("BUFFRX_TEST_FREE_MB", probe, sizeof(probe));  // a probe, not a setting (memory_policy.h)
  const int64_t free_mb = free_memory_reading(system_free_memory_mb(), probe);
  if (!capture_memory_ok(free_mb)) {
    BX_LOG_WARN("only %lld MB of memory is free; the graphics device will not fit", static_cast<long long>(free_mb));
    memory_full_ = true;
    error = memory_full_message(!initialized_);
    return false;
  }
  memory_full_ = false;

  // libobs fails video initialisation silently when one of its core effects cannot be loaded, so ask
  // the same question it asks before trying: can every required effect be found on disk?
  for (const char* required : {"default.effect", "opaque.effect", "solid.effect", "repeat.effect",
                               "format_conversion.effect", "bicubic_scale.effect", "lanczos_scale.effect",
                               "area.effect", "bilinear_lowres_scale.effect", "premultiplied_alpha.effect"}) {
    char* found = obs_find_data_file(required);
    BX_LOG_INFO("data file %s: %s", required, found ? found : "MISSING");
    if (found) bfree(found);
  }

  // The adapter: the one a display capture's display hangs off, else the card with the most memory (gpu.h).
  // The follow layer makes the display the live capture while a game is chosen, so the display is what the device
  // has to reach there too. Adapter 0 is tried after it if libobs refuses the choice, so this can only help a
  // machine that works.
  const std::vector<GpuAdapterInfo> adapters = gpu_adapters();
  const bool display_target =
      requested.capture_mode == "display" || (follow_display_ && requested.capture_mode == "game");
  const std::string wanted_display = display_target ? monitor_device_name(requested, &display_warned_name_) : std::string();
  const int chosen_adapter = pick_gpu_adapter(adapters, wanted_display);
  if (adapters.size() > 1) BX_LOG_INFO("%zu graphics adapters; requesting adapter %d", adapters.size(), chosen_adapter);
  std::vector<int> adapter_order = {chosen_adapter};
  if (chosen_adapter != 0) adapter_order.push_back(0);
  // Discard the old snapshot before asking libobs to configure video; libobs may retain the device.
  device_outputs_.clear();
  device_outputs_known_ = false;
  video_adapter_index_ = -1;
  video_adapter_luid_known_ = false;

  int last_code = 0;
  int last_hdr_code = 0;
  std::string refused_variants;  // one log line per try, not one per variant and adapter
  // Released sources are destroyed on libobs's own thread: one still alive across a reset keeps its capture
  // session's handles for good. The display source then hands its duplicator to the graphics thread, and a reset
  // drops what that thread has not run: the display stayed taken and every later capture of it was black until
  // BuffrX restarted (issue #38, found by its reporter).
  obs_wait_for_destroy_queue();
  if (obs_video_info running{}; obs_get_video_info(&running)) obs_queue_task(OBS_TASK_GRAPHICS, [](void*) {}, nullptr, true);
  for (const int adapter_index : adapter_order)
  for (const Variant& variant : variants) {
    obs_video_info video{};
    video.graphics_module = graphics.c_str();
    video.fps_num = variant.fps;
    video.fps_den = 1;
    video.base_width = variant.base_width;
    video.base_height = variant.base_height;
    video.output_width = variant.output_width;
    video.output_height = variant.output_height;
    video.output_format = variant.format;
    video.colorspace = variant.colorspace;
    video.range = variant.range;
    video.gpu_conversion = variant.gpu_conversion;
    video.scale_type = static_cast<obs_scale_type>(scale_type_for_filter(config.scale_filter));
    video.adapter = static_cast<uint32_t>(adapter_index);
    last_code = obs_reset_video(&video);
    if (last_code == OBS_VIDEO_SUCCESS) {
      // OBS initializes video levels after a successful reset for HDR tone mapping.
      obs_set_video_levels(300.0f, 1000.0f);
      obs_video_info actual_info{};
      const bool info_ok = obs_get_video_info(&actual_info);
      const bool info_matches =
          info_ok && video_info_matches(actual_info, video, variant.format, variant.colorspace, variant.range);
      if (!info_matches) {
        error = info_ok ? ("video initialised as " + video_format_state_name(actual_info.output_format) + "/" +
                           colorspace_state_name(actual_info.colorspace) + "/" + range_state_name(actual_info.range) +
                           ", not the requested " + video_format_state_name(variant.format) + "/" +
                           colorspace_state_name(variant.colorspace) + "/" + range_state_name(variant.range))
                        : std::string("video information could not be read after initialisation");
        hdr_video_verified_ = false;
        hdr_encoder_verified_ = false;
        hdr_native_active_ = false;
        if (explicit_hdr) {
          hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
          hdr_policy_reason_ = error;
          BX_LOG_ERROR("%s", error.c_str());
          return false;
        }
        if (variant.format == VIDEO_FORMAT_P010) {
          last_hdr_code = 1;
          BX_LOG_WARN("HDR video variant did not verify: %s", error.c_str());
          continue;
        }
        BX_LOG_ERROR("%s", error.c_str());
        return false;
      }
      actual_video_format_ = static_cast<int>(actual_info.output_format);
      actual_colorspace_ = static_cast<int>(actual_info.colorspace);
      actual_range_ = static_cast<int>(actual_info.range);
      actual_canvas_width_ = static_cast<int>(actual_info.base_width);
      actual_canvas_height_ = static_cast<int>(actual_info.base_height);
      actual_output_width_ = static_cast<int>(actual_info.output_width);
      actual_output_height_ = static_cast<int>(actual_info.output_height);
      actual_fps_num_ = static_cast<int>(actual_info.fps_num);
      actual_fps_den_ = static_cast<int>(actual_info.fps_den);
      actual_video_info_valid_ = true;
      if (explicit_hdr) {
        hdr_video_verified_ = true;
        hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::deferred);
        hdr_policy_reason_ = "HDR video initialised; waiting for encoder qualification.";
        BX_LOG_INFO("HDR video verified: canvas %ux%u, output %ux%u @ %u fps, P010 Rec. 2100 PQ partial (waiting for encoder qualification)",
                    actual_info.base_width, actual_info.base_height, actual_info.output_width, actual_info.output_height,
                    actual_info.fps_num);
      } else if (auto_hdr_attempt) {
        if (variant.format == VIDEO_FORMAT_P010) {
          hdr_video_verified_ = true;
          hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::deferred);
          hdr_policy_reason_ = "HDR video initialised; waiting for encoder qualification.";
          BX_LOG_INFO("HDR video verified (auto): canvas %ux%u, output %ux%u @ %u fps, P010 Rec. 2100 PQ partial",
                      actual_info.base_width, actual_info.base_height, actual_info.output_width, actual_info.output_height,
                      actual_info.fps_num);
        } else {
          // The same HDR lane explicit HDR uses could not start here: stay SDR with the reason.
          hdr_auto_failed_ = true;
          hdr_auto_failure_reason_ =
              hdr_startup_layer_reason("video initialisation failed (code " + std::to_string(last_hdr_code) + ")");
          hdr_video_verified_ = false;
          hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
          hdr_policy_reason_ = hdr_auto_failure_reason_;
          hdr_pending_ = false;
          BX_LOG_WARN("%s", hdr_auto_failure_reason_.c_str());
        }
      }
      sync_hdr_layer_state();
      BX_LOG_INFO("video initialised: canvas %ux%u, output %ux%u @ %u fps (%s, requested adapter %d)", variant.base_width,
                  variant.base_height, variant.output_width, variant.output_height, variant.fps, variant.label, adapter_index);
      // A fallback variant can build another canvas than the plan asked for ("no canvas scale", the 1080p default).
      // The scene item is fitted to the canvas that exists, not the one that was planned.
      canvas_width_ = static_cast<int>(variant.base_width);
      canvas_height_ = static_cast<int>(variant.base_height);
      const GpuLuid actual = actual_device_luid();
      video_adapter_luid_low_ = actual.low;
      video_adapter_luid_high_ = actual.high;
      video_adapter_luid_known_ = actual.known;
      video_adapter_index_ = find_gpu_adapter(adapters, actual);
      for (const GpuAdapterInfo& adapter : gpu_adapters()) {  // again: Mesa says its version only once there is a context
        if (!same_gpu_luid(adapter.luid, actual)) continue;
        if (const std::string gpu = adapter.name + " " + adapter.driver; gpu != gpu_identity_) read_ladder(gpu);
        break;
      }
      {
        bool owns_display = false;
        for (const GpuAdapterInfo& adapter : adapters) {
          if (!same_gpu_luid(adapter.luid, actual)) continue;
          for (const std::string& output : adapter.outputs) owns_display = owns_display || (!wanted_display.empty() && output == wanted_display);
        }
        video_adapter_reason_ = video_adapter_index_ < 0 ? "actual graphics adapter unknown"
                                : video_adapter_index_ != adapter_index ? "libobs retained a different graphics adapter"
                                : adapter_index != chosen_adapter ? "adapter 0, after libobs refused the first choice"
                                : owns_display                ? "it drives the captured display"
                                : adapters.size() > 1         ? "the adapter with the most video memory"
                                                              : "the only adapter";
      }
      snapshot_device_outputs(device_outputs_, device_outputs_known_);
      BX_LOG_NOTE("video adapter requested=%d actual=%d luid=%s snapshot_known=%d snapshot_count=%zu", adapter_index,
                  video_adapter_index_, gpu_luid_text(actual).c_str(), device_outputs_known_ ? 1 : 0, device_outputs_.size());
      if (!wanted_display.empty() && display_capture_needs_card(requested.display_method) &&
          !actual_device_can_duplicate(device_outputs_, device_outputs_known_, wanted_display)) {
        // The reset landed on the fallback adapter, or the card that owns the screen refuses it. The source will
        // reach that screen only through Windows Graphics Capture, which has delivered no frame at all here.
        BX_LOG_WARN("the display %s is not on adapter %d, the device libobs could build; duplication cannot reach it",
                    wanted_display.c_str(), video_adapter_index_);
      }
      if (!device_outputs_known_ && !wanted_display.empty()) {
        BX_LOG_NOTE("the display list of adapter %d could not be read, so the follow check will not treat %s as missing",
                    video_adapter_index_, wanted_display.c_str());
      }
      if (!device_outputs_.empty()) {
        std::string listed;
        for (const std::string& output : device_outputs_) listed += (listed.empty() ? "" : ", ") + output;
        // A note, not an info line: this is the record a black picture is diagnosed from, and info lines never
        // reach the file (log.h).
        BX_LOG_NOTE("live device duplication snapshot (adapter %d): %s", video_adapter_index_, listed.c_str());
      }
      // The GPU queue priority belongs to the live device, which a reset may retain.
      if (buffrx::active_tuning().gpu_priority != 0) {
        obs_enter_graphics();
        void* device = gs_get_device_obj();
        obs_leave_graphics();
        buffrx::apply_gpu_priority(device, buffrx::active_tuning().gpu_priority);
      }
      if (video_trouble_told_) {
        video_trouble_told_ = false;
        BX_LOG_NOTE("the graphics device is back after %d failed tries", video_backoff_.failures);
        if (on_notice) on_notice("Graphics driver is back", "BuffrX is capturing again.");
      }
      buffrx::video_init_ok(video_backoff_);
      sync_hdr_layer_state();
      return true;
    }
    refused_variants += (refused_variants.empty() ? "" : ", ") + std::string(variant.label) + " " + std::to_string(last_code);
    if (variant.format == VIDEO_FORMAT_P010) last_hdr_code = last_code;
  }
  error = "video initialisation failed (D3D11), code " + std::to_string(last_code);
  BX_LOG_WARN("%s; variants refused: %s", error.c_str(), refused_variants.c_str());
  // A failure while the engine runs is the driver (a reset that has not finished), not a setup problem: automatic callers
  // wait out the backoff, and the person is told once that BuffrX keeps trying.
  buffrx::video_init_failed(video_backoff_, tick_ms());
  if (initialized_ && !video_trouble_told_) {
    video_trouble_told_ = true;
    if (on_notice) on_notice("Graphics driver not responding", "BuffrX keeps trying to start the capture again.");
  }
  return false;
}

bool ObsHost::configure_capture(const Config& requested, std::string& error, bool window_fallback, bool layered) {
  // The follow layer: the display stands in for the game while the game is not in front. The user's config is not touched.
  Config followed;
  const bool follow = follow_display_ && requested.capture_mode == "game";
  if (follow) {
    followed = requested;
    followed.capture_mode = "display";
  }
  const Config& config = follow ? followed : requested;
  const bool stitch = stitched_capture(config);
  // What the display choice means right now. Resolved once, before the old source is touched: a desk with no
  // display refuses the capture and leaves what is running alone, and the resolved index/device (never the
  // saved index) are the ones the source is given.
  const DisplayPick display =
      config.capture_mode == "display" && !stitch ? resolve_display(config, &display_warned_name_) : DisplayPick{};
  if (config.capture_mode == "display" && !stitch && !display.found) {
    error = "No display to capture. Connect a display, then choose it on the Video page.";
    BX_LOG_WARN("%s", error.c_str());
    return false;
  }
  capture_source_created_ = false;
  obs_data_t* settings = obs_data_create();
  const char* source_id = "monitor_capture";
  obs_source_t* stitched = nullptr;  // the all-displays scene, built whole before it is added
  std::string stitched_sig;
  size_t stitched_left_out = 0;
  std::string target = "display";
  std::string target_key, window_target;
  int requested_method = -1, attempted_method = -1;
  const std::string previous_method = capture_method_;

  // One pure decision for every game_capture creation, including the empty "any fullscreen game" target. Exclusive
  // fullscreen is a runtime fact from Windows, not a UI flag: it only removes the window fallback.
  const bool game_mode = config.capture_mode == "game";
  bx::HdrAutoScreen hook_screen = bx::HdrAutoScreen::unknown;
  bool in_place = false;
  const bool broad = game_mode && config.game_title.empty();
  if (game_mode && !broad && !runtime_exclusive_ && config.game_title == window_fallback_game_) {
    window_fallback = true;
  }
  buffrx::HookDecision decision;
  if (game_mode) {
    buffrx::HookDecisionInput input;
    input.exclusive = runtime_exclusive_;
    input.broad_target = broad;
    input.has_optout_list = !config.hook_off_games.empty();
    input.files = hook_files_.overall;
    input.hook_miss = window_fallback;
    input.elevation_mismatch = bx::elevation_mismatch(bx::process_is_elevated(), target_elevation());
    if (!broad) {
      const std::string exe = buffrx::hook_exe_of(config.game_title);
      input.opted_out = bx::game_hook_off(exe, config.hook_off_games, config.hook_allowed_games);
      input.crash_policy = hook_crash_policy(exe);
      // The window fallback and its restore inside one capture are not new captures: counting them would burn the
      // every-5th retry on a single session.
      if (buffrx::kHookMemorySkips && !hook_rearming_ && !window_fallback) {
        // Only a known build of a game with two recorded misses is skipped. A game whose pid is not known has an
        // empty stamp and is never skipped; an exclusive-fullscreen game never is either, and an anti-cheat-hinted
        // game is not skipped because its stamp is never read (target_stamp).
        const std::string stamp = target_stamp();
        const buffrx::HookSkipResult skip = buffrx::hook_memory_note_capture(
            hook_memory_, exe, stamp, static_cast<int64_t>(std::time(nullptr)), runtime_exclusive_);
        if (skip.changed) buffrx::hook_memory_save(hook_memory_path_, hook_memory_, BUFFRX_VERSION);
        if (skip.skip) {
          input.hook_miss = true;
          BX_LOG_NOTE("game hook skipped for %s (missed twice for this version); retrying every 5th capture", exe.c_str());
        } else if (skip.retried) {
          BX_LOG_NOTE("game hook skipped for %s (missed twice for this version); retrying the hook now", exe.c_str());
        }
      }
    }
    decision = buffrx::decide_game_capture(input);
  } else {
    decision.inject = true;
    decision.fallback = true;
  }
  std::string hook_block_reason;
  if (!decision.inject && decision.block != buffrx::HookBlock::not_used) {
    hook_block_reason = buffrx::hook_block_reason(decision.block);
    if (decision.borderless_notice) {
      hook_block_reason += " " + buffrx::hook_block_reason(buffrx::HookBlock::exclusive_fullscreen);
    }
    BX_LOG_NOTE("game hook blocked (%s): %s", decision.status, hook_block_reason.c_str());
  }
  // A blocked game can only fall back when there is a named window to capture. An exclusive game has none that would
  // really show it, and a broad source cannot honour a per-game opt-out list: both are refused with a named status.
  const bool refuse_game = config.capture_mode == "game" && !decision.inject &&
                           !(decision.fallback && !config.game_title.empty());
  if (refuse_game) {
    obs_data_release(settings);
    error = hook_block_reason.empty() ? std::string("the game hook is not allowed") : hook_block_reason;
    set_hook_block_reason(error);
    BX_LOG_WARN("capture refused: %s", error.c_str());
    return false;
  }
  // The Linux game layer captures a game that was started with buffrx-game as the real game_capture source; without a
  // connected client of the target executable the existing window or screen fallback stands.
#ifndef _WIN32
  const bool game_layer_available = config.game_layer && bx::game_layer_exe_connected(bx::game_layer_clients(), buffrx::hook_exe_of(config.game_title));
  const bool game_layer_source = game_mode && !window_fallback && game_layer_available;
#else
  const bool game_layer_source = false;
#endif
  const bool refused_hook_falls_back =
      !game_layer_source && config.capture_mode == "game" && decision.fallback && !decision.inject && !config.game_title.empty();
  std::string fallback_reason;
  if (window_fallback && config.capture_mode == "game") {
    fallback_reason = hook_block_reason.empty() ? std::string("the hook delivered no frame in earlier captures")
                                                 : hook_block_reason;
  }
  // Where no window can be asked for by its id, a game is captured with its screen; its name still files the clips.
  const bool through_screen = refused_hook_falls_back && !captures_window_by_id();
  if (refused_hook_falls_back && !through_screen) {
    // The game hook delivered nothing (anti-cheat, a renderer the hook does not know, a protected
    // process): capture the same window through Windows Graphics Capture, which needs no injection.
    source_id = "window_capture";
    window_target = config.game_title;
    requested_method = attempted_method = 2;
    obs_data_set_string(settings, "window", config.game_title.c_str());
    obs_data_set_int(settings, "method", 2);
    obs_data_set_int(settings, "priority", 2);
    obs_data_set_bool(settings, "cursor", config.capture_cursor);
    obs_data_set_bool(settings, "client_area", true);
    obs_data_set_bool(settings, "force_sdr", false);  // keep the source's color signal; libobs maps it to the canvas
    target = decode_window_part(config.game_title.substr(0, config.game_title.find(':')));
  } else if (config.capture_mode == "game" && !through_screen) {
    source_id = "game_capture";
    window_target = config.game_title;
    // Every setting OBS's game capture has is stated here (game_hook.h), anti_cheat_hook included, so what is loaded into a game
    // is what OBS Studio loads and never something a later default changed. Priority 2 is the executable: it survives a game
    // that changes its window title between menus and matches.
    refresh_hdr_auto_screen(config, tick_ms(), true);
    hook_screen = hdr_auto_screen_;
    in_place = buffrx::can_update_capture_in_place(capture_item_ != nullptr, capture_source_id_, source_id,
                                                 hook_retry_target_, config.game_title);
    if (in_place && hook_screen == bx::HdrAutoScreen::unknown) hook_screen = hook_screen_;
    for (const auto& setting : buffrx::game_capture_settings(config.game_title, config.capture_cursor, hook_screen)) {
      switch (setting.kind) {
        case buffrx::CaptureSetting::Kind::text: obs_data_set_string(settings, setting.key, setting.text.c_str()); break;
        case buffrx::CaptureSetting::Kind::number: obs_data_set_int(settings, setting.key, setting.number); break;
        case buffrx::CaptureSetting::Kind::flag: obs_data_set_bool(settings, setting.key, setting.flag); break;
      }
    }
    if (config.game_title.empty()) {
      target = "any fullscreen game";
    } else {
      // The id is "title:class:exe"; the label the user sees is the title alone.
      const std::string title = decode_window_part(config.game_title.substr(0, config.game_title.find(':')));
      target = title.empty() ? config.game_title : title;
    }
  } else if (config.capture_mode == "window") {
    source_id = "window_capture";
    window_target = config.window_id;
    requested_method = attempted_method = 2;
    obs_data_set_string(settings, "window", config.window_id.c_str());
    obs_data_set_int(settings, "method", 2);  // WGC: no injection, lowest trust cost
    obs_data_set_int(settings, "priority", 2);  // Require the selected executable, including after a reopen.
    obs_data_set_bool(settings, "cursor", config.capture_cursor);
    obs_data_set_bool(settings, "client_area", true);
    obs_data_set_bool(settings, "force_sdr", false);  // keep the source's color signal; libobs maps it to the canvas
    target = config.window_name.empty() ? "window" : config.window_name;
  } else if (stitch) {
    // Every display in one wide picture: a nested scene stands in as the one capture source. It is a display source
    // for the recovery ladder (source_id stays monitor_capture), and the method it chose goes to every tile.
    requested_method = capture_method_for(config.display_method);
    target_key = std::string(source_id) + ":all";
    const bool same_episode = target_key == capture_target_key_ &&
                              requested_method == capture_recovery_status_.requested_method;
    attempted_method = bx::capture_recovery_method(requested_method, same_episode ? capture_display_method_override_ : 0);
    obs_data_release(settings);
    settings = nullptr;
    size_t monitor_count = 0;
    stitched = create_multi_monitor_source(sized_for_target(config), attempted_method, canvas_width_, canvas_height_, error, monitor_count,
                                         stitched_sig, stitched_left_out);
    if (!stitched) {
      BX_LOG_WARN("%s", error.c_str());
      return false;
    }
    target = "all displays (" + std::to_string(monitor_count) + ")";
  } else {
    // The bundled duplicator (monitor_capture on this platform) resolves the display from "monitor_id": it first
    // matches the monitor's device interface id, then the GDI device name. Both are the resolved monitor's, never
    // the saved index, which after a rearrange belongs to another screen. "monitor" is set to the resolved position
    // as well: the older GDI capture reads it, and a future reader must not find the saved index here either.
    obs_data_set_int(settings, "monitor", display.id);
    obs_data_set_string(settings, "monitor_id", display.device.c_str());
    requested_method = capture_method_for(config.display_method);
    target_key = std::string(source_id) + ":" + display.device;
    const bool same_episode = target_key == capture_target_key_ &&
                              requested_method == capture_recovery_status_.requested_method;
    attempted_method = bx::capture_recovery_method(requested_method, same_episode ? capture_display_method_override_ : 0);
    obs_data_set_int(settings, "method", attempted_method);
    obs_data_set_bool(settings, "capture_cursor", config.capture_cursor);
    obs_data_set_bool(settings, "force_sdr", false);  // keep the source's color signal; libobs maps it to the canvas
    // The monitor actually captured, so a fallback to the primary is visible in the log and the status line.
    target = display.name.empty() ? "display" : display.name;
  }

  if (target_key.empty()) target_key = std::string(source_id) + ":" + window_target;

  // OBS parity (CHANGE 1): a settings change to the same game updates the live game source in place, as OBS's
  // game_capture_update does. It is not rebuilt: a rebuild retires the old source while that still holds the hook pipe, so the
  // new one waited for it (docs/hook-matrix.md, CS2). Nothing is created, added, retired or removed on this path, and the hook's
  // retry clock and crash watch are left alone. The decision above reads no process while the target's reads are kept.
  obs_source_t* live = in_place ? obs_sceneitem_get_source(capture_item_) : nullptr;
  if (live) {
    obs_source_update(live, settings);
    hook_screen_ = hook_screen;
    obs_data_release(settings);
    obs_data_t* actual_settings = obs_source_get_settings(live);
    capture_recovery_status_.cursor_enabled = obs_data_get_bool(actual_settings, "capture_cursor");
    obs_data_release(actual_settings);
    const uint32_t updated_ms = tick_ms();
    game_fallback_ = window_fallback;
    hook_block_reason_ = hook_block_reason;
    hook_block_ = decision.block;
    fallback_reason_ = fallback_reason;
    capture_method_ = buffrx::capture_method_name(source_id);
    // libobs restarts its attach on an update, so the fallback clock restarts with it.
    hook_attempt_started_ms_ = updated_ms;
    hook_attempt_away_ = false;
    capture_created_ms_ = updated_ms;
    capture_source_created_ = true;
    BX_LOG_INFO("capture source %s updated in place -> %s", source_id, target.c_str());
    return true;
  }

  // The method is named from the source actually built, never from the setting asked for. The first hook also writes
  // the one note-level evidence line a tester needs: version, hash, certificate thumbprint and provenance.
  const bool simulate_failure = capture_item_ && !capture_create_fail_injected_ &&
      read_env("BUFFRX_DATA_ROOT", nullptr, 0) &&
      read_env("BUFFRX_TEST_CAPTURE_CREATE_FAIL_ONCE", nullptr, 0);
  if (simulate_failure) {
    capture_create_fail_injected_ = true;
    BX_LOG_NOTE("SIMULATED capture source creation failure");
  }
  // H10: fail at the one real creation path, never add another game_capture creation. The failure takes the
  // same cleanup as a source libobs could not create, with a name that says it was injected.
  const bool inject_fail = hook_test_mode_ == buffrx::HookTestMode::inject_fail &&
                           std::strcmp(source_id, "game_capture") == 0;
  // libobs hands out an empty stand-in for a type nobody registered, which would be waited for without end. The Linux
  // desktops whose portal shares only whole screens register no window capture.
  const bool offered = stitched || obs_get_source_output_flags(source_type(source_id)) != 0;
  obs_source_t* candidate = simulate_failure || inject_fail || !offered
                                ? nullptr
                                : stitched ? stitched : create_source(source_id, "BuffrX capture", settings);
  if (settings) obs_data_release(settings);
  if (!candidate) {
    if (stitched) obs_source_release(stitched);
    error = !offered && std::strcmp(source_id, "window_capture") == 0
                ? std::string("this desktop shares whole screens only, not one window: choose a display")
            : !offered && !captures_window_by_id()
                ? std::string("This desktop gives programs no way to record the screen: install xdg-desktop-portal and your desktop's own part of it, then start BuffrX again")
            : inject_fail ? std::string("test: injection failed for ") + source_id
                        : std::string("capture source could not be created: ") + source_id;
    return false;
  }
  obs_sceneitem_t* item = obs_scene_add(scene_, candidate);
  if (!item) {
    // Nothing would deliver and nothing would say why: the caller (and the user's panel) get the reason instead.
    obs_source_release(candidate);
    error = std::string("the capture source could not be added to the scene: ") + source_id;
    return false;
  }
  {
    obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
    obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
    // Fit the source to the canvas, not to the encoder's output size: the video thread scales once,
    // and the scene stays at 1:1 whenever canvas and source agree.
    struct vec2 bounds{};
    bounds.x = static_cast<float>(canvas_width_ > 0 ? canvas_width_ : (config.output_width > 0 ? config.output_width : 1920));
    bounds.y = static_cast<float>(canvas_height_ > 0 ? canvas_height_ : (config.output_height > 0 ? config.output_height : 1080));
    obs_sceneitem_set_bounds(item, &bounds);
  }
  if (!layered) drop_retiring_capture();
  // F2: a standing window that delivers while the game source has no frame keeps the picture under the new source while it
  // attaches, by the same retiring rule (settle_retiring_capture), so a swap out of standby leaves no gap.
  const bool standing_takes_over = layered && !retiring_item_ && backdrop_delivering() && !capture_item_ready();
  if (capture_item_) {
    if (layered && capture_item_ready()) {
      drop_retiring_capture();
      retiring_item_ = capture_item_;
      retiring_method_ = previous_method;  // the old source may still deliver during the swap
      retiring_since_ms_ = tick_ms();
    } else {
      obs_sceneitem_remove(capture_item_);
    }
  }
  if (standing_takes_over) {
    obs_sceneitem_set_visible(backdrop_item_, true);
    retiring_item_ = backdrop_item_;
    retiring_method_ = "window";
    retiring_since_ms_ = tick_ms();
    backdrop_item_ = nullptr;
  }
  destroy_backdrop();  // F2: the standing window belonged to the game source just replaced; a new one is made after the commit
  const bool returning_from_fallback = game_fallback_;  // before the new source commits
  game_fallback_ = window_fallback;
  if (game_mode && window_fallback && !decision.inject) {
    window_fallback_game_ = config.game_title;
  } else if (!follow) {
    window_fallback_game_.clear();
  }
  hook_block_reason_ = hook_block_reason;
  hook_block_ = decision.block;  // committed with the source it describes, never ahead of it
  fallback_reason_ = fallback_reason;
  capture_method_ = buffrx::capture_method_name(source_id);
  capture_source_id_ = source_id;
  hook_screen_ = hook_screen;
  capture_created_ms_ = tick_ms();
  const bool game_source = std::strcmp(source_id, "game_capture") == 0;
  if (game_source) {
    // A new game target or a return from a window fallback starts a fresh crash watch, with the new target's pid and stamp.
    if (!window_fallback && (returning_from_fallback || config.game_title != hook_retry_target_)) {
      reset_hook_crash_watch();
    }
    hook_retry_target_ = config.game_title;
    hook_attempt_started_ms_ = capture_created_ms_;
    hook_attempt_away_ = false;
    drop_fired_ = false;                    // H10: and its drop test, if any, starts again
    drop_ready_since_ms_ = 0;
  }
  // A game that dies takes its window with it, and the poll then swaps the capture to the display. That swap must NOT
  // drop the watch: the exit is seen a moment later, and the watch ends by itself at its verdict or after 60 s.
  if (game_source && !hook_evidence_logged_) {
    hook_evidence_logged_ = true;
    BX_LOG_NOTE("%s", buffrx::hook_files_evidence_line(hook_files_).c_str());
  }
  // The scene owns the source from here; hold only the item. Releasing our own reference keeps the
  // refcount honest, and every later read goes through the item.
  capture_item_ = item;
  if (target_key != capture_target_key_ || requested_method != capture_recovery_status_.requested_method) {
    ++capture_recovery_status_.target_revision;
    capture_recovery_noticed_ = false;
    capture_display_method_override_ = 0;
  }
  capture_target_key_ = target_key;
  ++capture_recovery_status_.generation;
  capture_recovery_status_.requested_method = requested_method;
  capture_recovery_status_.attempted_method = attempted_method;
  capture_recovery_status_.source_id = source_id;
  capture_recovery_status_.window_target = window_target;
  obs_data_t* actual_settings = obs_source_get_settings(candidate);
  capture_recovery_status_.cursor_enabled = obs_data_get_bool(actual_settings,
      std::strcmp(source_id, "window_capture") == 0 ? "cursor" : "capture_cursor");
  obs_data_release(actual_settings);
  // Which display this source actually resolved to, so the tick can tell when the choice moved. Set only
  // once the source is in the scene: a failed configure leaves the old value, and the tick retries.
  capture_display_device_ = config.capture_mode == "display" ? display.device : std::string();
  stitched_signature_ = stitched_sig;
  stitched_skipped_ = stitched_left_out > 0;
  stitched_built_ms_ = tick_ms();
  obs_source_release(candidate);
  // A new source starts unlimited.
  capture_fit_applied_ = false;
  update_capture_fit();
  // F2: the standing window is made once the game source has its fit, so it takes the same one.
  if (std::strcmp(source_id, "game_capture") == 0) create_backdrop(config);
  // Evidence, not a conclusion: which card a window's picture comes from is the first question a black window
  // capture raises, and nothing else in the log answers it. Across two cards the picture can only come through
  // Windows Graphics Capture.
  if (config.capture_mode == "window" && device_outputs_known_) {
    std::string monitor;
    if (window_monitor_device(config.window_id, monitor) && !actual_device_can_duplicate(device_outputs_, device_outputs_known_, monitor)) {
      BX_LOG_NOTE("window capture: %s is on %s, which is not on the capture's graphics card; Windows Graphics Capture is the only route there",
                  target.c_str(), monitor.c_str());
    }
  }
  capture_source_created_ = true;
  BX_LOG_INFO("capture source %s -> %s", source_id, target.c_str());
  return true;
}

void ObsHost::drop_retiring_capture() {
  if (!retiring_item_) return;
  obs_sceneitem_remove(retiring_item_);
  retiring_item_ = nullptr;
  retiring_method_.clear();
}

void ObsHost::settle_retiring_capture() {
  if (!retiring_item_) return;
  // A screen or window the desktop asks the person about has no picture until they have answered. Linux's game layer has none until the
  // game draws; check_game_fallback ends that wait, and the screen stays in the picture until then.
  const char* kind = capture_item_ ? obs_source_get_unversioned_id(obs_sceneitem_get_source(capture_item_)) : nullptr;
  const uint32_t patience = kind && (std::strncmp(kind, "pipewire-", 9) == 0 || std::strcmp(kind, "buffrx-game-capture") == 0) ? kRetireAskedMs : kRetireMaxMs;
  const bool timed_out = tick_ms() - retiring_since_ms_ >= patience;
  // No current source at all (it could not be created): nothing is left to take over, and the old frames
  // would be the wrong thing's.
  if (capture_item_ready() || !capture_item_ || timed_out) {
    if (timed_out && capture_item_ && !capture_item_ready()) {
      BX_LOG_WARN("the new capture source had no frame in %u ms; the one it replaced is let go", patience);
    }
    drop_retiring_capture();
  }
}

void ObsHost::release_idle_sources() {
  drop_retiring_capture();
  destroy_backdrop();  // F2: the standing window goes with the game source it sits under
  // The capture source goes first: it is the one that pulls frames. The scene item holds it.
  if (capture_item_) {
    obs_sceneitem_remove(capture_item_);
    capture_item_ = nullptr;
  }
  if (capture_) {
    obs_source_release(capture_);
    capture_ = nullptr;
  }
  // Nothing is delivering, so the tick's display check has nothing to compare with until something does.
  capture_display_device_.clear();
  stitched_signature_.clear();
  stitched_skipped_ = false;
  // The audio sources go with it (release_device_audio says why the order matters).
  release_app_audio();
  release_auto_audio();
  release_device_audio();
  sources_released_ = true;
  BX_LOG_INFO("the capture and audio sources were released: the engine has nothing to do");
}

bool ObsHost::ensure_capture_sources(std::string& error) {
  if (!wake_from_deep_idle(error)) return false;
  // The scene item holds the source: that is what tells us whether it is there.
  if (std::exchange(make_capture_again_, false) || !capture_item_) {
    std::string capture_error;
    // A fallback already taken for this game is taken again: the hook that delivered nothing does not
    // start delivering because the buffer was switched off and on. A new game target does not inherit it.
    const bool fallback = buffrx::resume_window_fallback(game_fallback_, hook_retry_target_, config_.game_title);
    if (!configure_capture(config_, capture_error, fallback)) {
      error = capture_error;
      return false;
    }
  }
  configure_audio(effective_config());
  sources_released_ = false;
  return true;
}

bool ObsHost::enter_deep_idle() {
  if (!initialized_ || deep_idle_) return true;
  RebuildGuard rebuilding(rebuild_gate_);
  // Re-checked here, under the lock: the tick asked a moment ago, and a start may have come in since.
  if (buffer_intent_ || recording_active_ || manual_active_ || recording_pending_ || save_busy() ||
      !sources_released_ || capture_item_ || desktop_ || mic_ || !app_channels_.empty() || !auto_channels_.empty() ||
      !mixer_devices_.empty()) return false;
  const uint32_t started = tick_ms();
  // The outputs and encoders hold the video handler that the reset frees, so they go first, as in a video change.
  // The encoder's settings stay as a snapshot of what last ran; the Video page derives the next settings from the config.
  if (video_encoder_) {
    if (encoder_snapshot_) obs_data_release(encoder_snapshot_);
    encoder_snapshot_ = obs_encoder_get_settings(video_encoder_);
  }
  stop_buffer();
  destroy_outputs();
  if (video_encoder_) {
    obs_encoder_release(video_encoder_);
    video_encoder_ = nullptr;
  }
  for (auto* encoder : audio_encoders_) obs_encoder_release(encoder);
  audio_encoders_.clear();
  Config sleeping = config_;
  sleeping.capture_fps = buffrx::deep_idle_fps(effective_config().capture_fps);
  std::string error;
  deep_idle_ = true;  // the pipeline is down from here: set before the reset so a failure below wakes it
  if (!configure_video(sleeping, error)) {
    BX_LOG_WARN("could not drop to the idle rate: %s; building the pipeline again", error.c_str());
    deep_idle_failed_ms_ = tick_ms() == 0 ? 1 : tick_ms();
    std::string wake_error;
    if (!wake_from_deep_idle(wake_error)) {
      last_error_ = "the capture pipeline could not be rebuilt after the idle rate failed: " + wake_error;
      BX_LOG_ERROR("%s", last_error_.c_str());
      if (on_error) on_error("buffer", last_error_);
    }
    return false;
  }
  deep_idle_failed_ms_ = 0;
  BX_LOG_INFO("idle: the canvas now ticks at %d fps (was %d), the encoder and outputs are released (%u ms)",
              sleeping.capture_fps, effective_config().capture_fps, tick_ms() - started);
  return true;
}

bool ObsHost::wake_from_deep_idle(std::string& error) {
  if (!deep_idle_) return true;
  // After a failed video start nothing automatic tries again until the backoff ends (driver_fault.h); a press the person
  // made clears the deadline first (allow_video_init_now), so it may try once at once.
  if (!buffrx::video_init_allowed(video_backoff_, tick_ms())) {
    error = "the graphics driver is not answering; BuffrX tries again in " +
            std::to_string((buffrx::video_init_wait_ms(video_backoff_, tick_ms()) + 999) / 1000) + " s";
    return false;
  }
  RebuildGuard rebuilding(rebuild_gate_);
  const uint32_t started = tick_ms();
  // No capture source exists (sleep requires them released), so the video may be reset: the same order as a
  // video change in apply().
  if (!configure_video(effective_config(), error)) {
    if (!explicit_hdr_requested(config_) || hdr_startup_sdr_layer_ ||
        hdr_auto_screen_ == bx::HdrAutoScreen::sdr) return false;
    // HDR active and its wake video reset failed: same startup SDR layer, never leave the engine without video.
    const std::string hdr_error = error;
    bx::HdrStartupInput startup;
    startup.mode = dynamic_range_name(config_);
    startup.hdr_video_ok = false;
    startup.failure_reason = hdr_error;
    const bx::HdrStartupDecision decision = bx::hdr_startup_decide(startup);
    std::string layer_error;
    if (!decision.sdr_layer || !enter_hdr_sdr_layer(config_, decision.reason, layer_error)) {
      error = layer_error.empty() ? hdr_error : "HDR video failed (" + hdr_error + "); SDR fallback failed: " + layer_error;
      return false;
    }
    error.clear();
  }
  if (!configure_encoders(config_, error)) {
    if (!explicit_hdr_requested(config_) || hdr_startup_sdr_layer_ ||
        hdr_auto_screen_ == bx::HdrAutoScreen::sdr) {
      if (dynamic_range_name(config_) == "auto" && hdr_auto_failed_ && hdr_video_verified_) {
        // Auto HDR's encoder could not start: rebuild the SDR video and encoders before any source exists.
        const std::string encoder_error = error;
        if (hdr_auto_failure_reason_.empty()) hdr_auto_failure_reason_ = hdr_startup_layer_reason(encoder_error);
        std::string fallback_error;
        if (!configure_video(config_, fallback_error)) {
          error = fallback_error.empty() ? encoder_error : fallback_error;
          return false;
        }
        if (!configure_encoders(config_, error)) return false;
        error.clear();
      } else {
        return false;
      }
    } else {
    // HDR video came up but the encoder could not: fall to SDR before any capture source exists.
    const std::string encoder_error = error;
    bx::HdrStartupInput startup;
    startup.mode = dynamic_range_name(config_);
    startup.hdr_video_ok = true;
    startup.hdr_preflight_ok = false;
    startup.failure_reason = encoder_error;
    const bx::HdrStartupDecision decision = bx::hdr_startup_decide(startup);
    std::string layer_error;
    if (!decision.sdr_layer || !enter_hdr_sdr_layer(config_, decision.reason, layer_error)) {
      error = layer_error.empty() ? encoder_error
                                  : "HDR encoder failed (" + encoder_error + "); SDR fallback failed: " + layer_error;
      return false;
    }
    error.clear();
    if (!configure_encoders(config_, error)) return false;
    }
  }
  if (!create_outputs(error)) return false;
  // What a wake builds is what runs. Without this the next apply compared against the pipeline from
  // before the sleep: a setting changed while asleep looked like a change again and emptied a ring the
  // person had just started.
  built_config_ = effective_config();
  built_config_valid_ = true;
  if (encoder_snapshot_) {
    obs_data_release(encoder_snapshot_);
    encoder_snapshot_ = nullptr;
  }
  deep_idle_ = false;
  idle_since_ms_ = 0;
  BX_LOG_INFO("woke from idle: the canvas is back at %d fps (%u ms)", effective_config().capture_fps, tick_ms() - started);
  return true;
}

bool ObsHost::can_try_game_window_capture() const {
  if (!buffer_wanted() || capture_mode_now() != "game" || config_.game_title.empty() ||
      runtime_exclusive_ || game_hook_fallback() || capture_method_ != "hook") return false;
  // The reported delivery method is pending without frames, or window while the standby supplies them.
  return buffer_starting() || hook_state() == buffrx::HookState::no_frame;
}

bool ObsHost::try_game_window_capture(std::string& error) {
  if (!can_try_game_window_capture() || !window_id_available(config_.game_title)) {
    error = "Window capture is unavailable for this game.";
    return false;
  }
  if (rebuild_gate_.busy() || manual_recording_active() || save_busy() || capture_device_recovering()) {
    error = "Capture is busy. Try again in a moment.";
    return false;
  }
  return configure_capture(config_, error, true, true);
}

void ObsHost::check_game_fallback() {
  if (game_fallback_ || hook_standby_ || capture_mode_now() != "game" || config_.game_title.empty() ||
      capture_device_recovering()) return;
  // The clock belongs to an attached source. An idle engine has released its sources and keeps the last attach's clock, so
  // without this check a released game would fall back (and record a miss) on the first tick after the release.
  if (!capture_item_) return;
  // A blocked game is a window capture from the start: there is no hook to wait for.
  if (!buffrx::hook_wait_runs(capture_source_id_)) return;
  const uint32_t now = tick_ms();
  if (capture_item_ready()) {
    // The hook works for this game after all: forget its earlier misses (a list of a few games, checked per tick).
    if (!hook_memory_.empty() && buffrx::hook_memory_forget(hook_memory_, buffrx::hook_exe_of(config_.game_title))) {
      buffrx::hook_memory_save(hook_memory_path_, hook_memory_, BUFFRX_VERSION);
    }
    // F2: the wait for a frame restarts while the hook delivers, so a later loss gets the full wait, not the time since the attach.
    hook_attempt_started_ms_ = now;
    hook_attempt_away_ = false;
    return;
  }
  const uint32_t front_pid = foreground_pid();
  if (!buffrx::hook_game_in_front(target_pid_, front_pid, hook_test_mode_ != buffrx::HookTestMode::none))
    hook_attempt_away_ = true;
  // A rebuild, a person's recording or an accepted save holds the capture gate. A swap refused here never gives up,
  // so a slow or busy machine cannot give up on a game it never really tried.
  const bool swap_allowed = !rebuild_gate_.busy() && !manual_recording_active() && !save_busy();
  // OBS parity: one clock and one decision (game_hook.h). libobs keeps its own retry inside the source; this only ends a
  // wait that delivered no frame. The source is not destroyed and recreated to retry any more.
  if (buffrx::hook_fallback_step(false, swap_allowed, now - hook_attempt_started_ms_) !=
      buffrx::HookFallbackAction::fallback) {
    return;
  }
  // Give up. The same pure decision the poll and the source builder use. A miss is a real block, but an exclusive game has no
  // working window fallback: it is told to use Borderless Windowed instead of recording black.
  buffrx::HookDecisionInput input;
  input.exclusive = runtime_exclusive_;
  input.hook_miss = true;
  input.files = hook_files_.overall;
  input.crash_policy = hook_crash_policy(buffrx::hook_exe_of(config_.game_title));
  input.elevation_mismatch = bx::elevation_mismatch(bx::process_is_elevated(), target_elevation());
  const buffrx::HookDecision decision = buffrx::decide_game_capture(input);
  if (!decision.fallback) {
    set_hook_block_reason(std::string(buffrx::hook_block_reason(decision.block)) + " " +
                          buffrx::hook_block_reason(buffrx::HookBlock::exclusive_fullscreen));
    BX_LOG_WARN("game capture produced no frame in %u ms; an exclusive-fullscreen game has no window fallback", now - hook_attempt_started_ms_);
    destroy_backdrop();  // F2: an exclusive game has no window that could stand in
    game_fallback_ = true;
    return;
  }
  // A working standing window takes over without interrupting the ring.
  const bool standing = backdrop_delivering();
  if (standing) {
    BX_LOG_WARN("game capture produced no frame in %u ms; the standby window capture is delivering", now - hook_attempt_started_ms_);
  } else {
    BX_LOG_WARN("game capture produced no frame in %u ms; capturing the game's window instead", now - hook_attempt_started_ms_);
  }
  if (!hook_attempt_away_) {
    buffrx::hook_memory_record(hook_memory_, buffrx::hook_exe_of(config_.game_title), target_stamp(),
                               static_cast<int64_t>(std::time(nullptr)));
    buffrx::hook_memory_save(hook_memory_path_, hook_memory_, BUFFRX_VERSION);
  }
  if (standing) {
    // The reason is the existing decision's, kept in fallback_reason_; hook_block_ stays none so hook_state reads the standby.
    fallback_reason_ = buffrx::hook_block_reason(decision.block);
    window_fallback_game_ = config_.game_title;
    hook_standby_ = true;
    obs_sceneitem_set_visible(capture_item_, false);
    BX_LOG_NOTE("game hook paused: the standing window carries the picture for this game session");
    return;
  }
  std::string error;
  if (!configure_capture(config_, error, true, true)) {
    BX_LOG_WARN("window fallback for the game failed: %s", error.c_str());
    // configure_capture returns before it touches the game source when the window source cannot be built, so the game source
    // is still in the scene: this restore is an in-place update of it. Put it back, and stop trying (the next target change
    // resets it).
    std::string restore_error;
    hook_rearming_ = true;
    const bool restored = configure_capture(config_, restore_error, false, true);
    hook_rearming_ = false;
    if (!restored) {
      BX_LOG_WARN("the game source could not be restored either: %s", restore_error.c_str());
    }
    game_fallback_ = true;  // tried once; the next target change resets it
  }
}

// R2: arm a read-only watch at the hook's first frame. An NTSTATUS-class exit inside the window is a hook crash:
// remember it without expiry, tell the person once, and let every later capture start on the game's window.
void ObsHost::check_hook_crash() {
  // A different process id is a new game launch: the same title relaunched gets its own watch.
  const bool new_process = hook_watch_.pid != target_pid_;
  if ((!hook_watch_.armed || new_process) && (!hook_watch_.judged || new_process) &&
      capture_source_id_ == "game_capture" && capture_item_ready()) {
    hook_process_.close();
    if (target_anticheat_) {
      // OBS parity: a game with an anti-cheat hint gets no process handle from this watch. It is judged for this pid at once,
      // so this branch is not entered again. A crash under the hook is then not remembered for such a game.
      hook_watch_ = buffrx::HookWatch{};
      hook_watch_.judged = true;
      hook_watch_.pid = target_pid_;
      hook_watch_stamp_.clear();
      return;
    }
    const uint32_t now = tick_ms();
    // The build stamp is read now (or was read when the target started): a crashed process can no longer tell us which exe it was.
    const std::string stamp = target_stamp();
    buffrx::hook_watch_arm(hook_watch_, target_pid_, now, runtime_exclusive_);
    if (hook_watch_.armed && hook_process_.open(target_pid_)) {
      hook_watch_stamp_ = stamp;
    } else {
      // A pid that cannot be opened is not retried every tick. Only a new target clears `judged` (below).
      hook_watch_.armed = false;
      hook_watch_.judged = true;
      hook_watch_.pid = target_pid_;  // remembered so a pid that cannot be watched is not retried every tick
      hook_watch_stamp_.clear();
      hook_process_.close();
    }
  }
  if (!hook_watch_.armed || hook_watch_.judged) return;
  uint32_t code = 0;
  const bool exited = hook_process_.exited(code);  // the only per-tick query, and only while the watch is live
  const uint32_t now = tick_ms();
  const buffrx::HookWatchAction action = buffrx::hook_watch_step(hook_watch_, now, exited, code);
  if (action == buffrx::HookWatchAction::none) return;
  const uint32_t elapsed = now - hook_watch_.attached_ms;
  const std::string stamp = hook_watch_stamp_;
  // Close the handle on either verdict. `judged` stays true so this source cannot arm a second watch; only a new
  // game target (or the undo) clears it.
  hook_watch_.armed = false;
  hook_watch_stamp_.clear();
  hook_process_.close();
  if (action != buffrx::HookWatchAction::crashed) return;
  const std::string exe = buffrx::hook_exe_of(config_.game_title);
  if (exe.empty()) return;
  buffrx::hook_memory_record_crash(hook_memory_, exe, stamp, static_cast<int64_t>(std::time(nullptr)));
  buffrx::hook_memory_save(hook_memory_path_, hook_memory_, BUFFRX_VERSION);
  BX_LOG_WARN("game %s crashed (exit code 0x%08X) %u ms after the hook attached; hook memory will not inject it again",
              exe.c_str(), static_cast<unsigned int>(code), elapsed);
  if (on_notice && std::find(hook_crash_told_.begin(), hook_crash_told_.end(), exe) == hook_crash_told_.end()) {
    hook_crash_told_.push_back(exe);
    on_notice("A game closed right after the hook attached",
              "BuffrX will capture this game's window from now on. You can undo this in Settings.");
  }
}

void ObsHost::reset_hook_crash_watch() {
  hook_watch_ = {};
  hook_watch_stamp_.clear();
  hook_process_.close();
}

void ObsHost::check_display_present() {
  const uint32_t now = tick_ms();
  if (!capture_wanted() || deep_idle_ || recovery_paused() ||
      !buffrx::video_init_allowed(video_backoff_, now) ||
      buffrx::stall_restart_held(now, static_cast<uint32_t>(libobs_device_lost_at_ms()))) return;
  if (now - display_check_at_ < kDisplayCheckMs) return;
  display_check_at_ = now;
  if (capture_mode_now() != "display" || rebuild_gate_.busy()) return;
  const std::string wanted = monitor_device_name(config_, &display_warned_name_);
  // The stitched picture has no one device to follow: only its size (a screen added or removed) can go stale.
  const bool all_displays = stitched_capture(config_);
  const bool desk_changed =
      all_displays && stitch_rebuild_due(all_displays, stitched_signature_, buffrx::mm::layout_signature(multi_monitor_rects()),
                                         stitched_skipped_, now, stitched_built_ms_, kStitchRetryMs);
  if (wanted.empty()) {
    reset_display_replan();
    return;
  }
  // Idle sources are released, not lost: nothing is delivering and there is nothing to follow until the
  // buffer or a recording asks for a source again.
  if (!capture_item_ && capture_display_device_.empty()) return;
  // Both reasons below end the same way: the source alone cannot make the picture right, so the action worker builds
  // the video again (main.cpp's display_replan). Each try is a video reset and an emptied ring, so a refused rebuild
  // is retried for half a minute and stops after kDisplayReplanMaxAttempts; it is not refused for the rest of the run,
  // because a replug or a rearranged desk is a new episode (display_target.h: display_topology_signature), read here at
  // most every kDisplayTopologyCheckMs and only while a refusal stands.
  const auto queue_replan = [&](const std::string& reason) {
    const bool topology_due = display_replan_attempts_ > 0 && now - display_replan_topology_at_ >= kDisplayTopologyCheckMs;
    if (!display_replan_due(display_replan_failed_for_, wanted, display_replan_attempts_, now, display_replan_retry_at_,
                            kDisplayReplanRetryMs, kDisplayReplanMaxAttempts, recording_busy()) && !topology_due &&
        !(all_displays ? desk_changed : display_follow_needed(capture_display_device_, wanted))) {
      return;
    }
    if (!display_replan_due_.exchange(true)) BX_LOG_INFO("%s", reason.c_str());
  };
  if (display_replan_attempts_ > 0 && now - display_replan_topology_at_ >= kDisplayTopologyCheckMs)
    queue_replan("checking whether the display topology changed");
  // The running device's own DXGI output list decides, not the source's idea of the display. A reconnect can hand
  // the same GDI name back to a device built before that screen was there, and the source then claims the very
  // display the device cannot duplicate: comparing the two names alone would never look again. A display the
  // running device cannot duplicate (another card, or a screen attached since the device was made) needs more
  // than a new source: the worker must replan. An explicit Windows Graphics Capture choice needs no card at all
  // (display_target.h).
  const bool needs_card = !all_displays && display_capture_needs_card(config_.display_method);
  char simulated_ms[32] = {};
  const size_t simulated_len = read_env("BUFFRX_TEST_DISPLAY_DEVICE_RESTART_MS", simulated_ms, sizeof(simulated_ms));
  const bool simulated = simulated_len > 0 && simulated_len < sizeof(simulated_ms) &&
      read_env("BUFFRX_DATA_ROOT", nullptr, 0) && needs_card &&
      now - capture_created_ms_ >= std::strtoul(simulated_ms, nullptr, 10) &&
      (config_.display_method == "dxgi" ||
       (config_.display_method == "auto" && !(capture_item_ready() && capture_display_device_ == wanted)));
  if (simulated) {
    queue_replan("SIMULATED display device restart due");
    return;
  }
  if (needs_card && !actual_device_can_duplicate(device_outputs_, device_outputs_known_, wanted) &&
      !(config_.display_method == "auto" && capture_item_ready() && capture_display_device_ == wanted)) {
    queue_replan("the display " + wanted + " is not on the running graphics adapter; checking capture recovery");
    return;
  }
  // The device reaches the screen (or the person chose Windows Graphics Capture). A Native output is the display's own
  // pixel size, so a screen that comes back - or a primary standing in for one that left - at another size would keep
  // the old canvas, and the old output resolution, for as long as the capture runs. That is the second reason to plan
  // the video again; the source swap below is not enough for it.
  int target_width = 0;
  int target_height = 0;
  // The mode the device serves: a followed game is the display, and the canvas was planned at the display's size.
  Config served = config_;
  if (follow_display_ && served.capture_mode == "game") served.capture_mode = "display";
  desktop_target_size(sized_for_target(served), target_width, target_height);
  const Config running = effective_config();
  const bool native_size_stale = display_native_size_needs_replan(
      target_width, target_height, canvas_width_, canvas_height_,
      native_game_canvas_ || (running.output_width > 0 && running.output_height > 0),
      config_.capture_mode == "game" && follow_display_);
  if (native_size_stale) {
    queue_replan("the display " + wanted + " delivers " + std::to_string(target_width) + "x" + std::to_string(target_height) +
                 " and the canvas is " + std::to_string(canvas_width_) + "x" + std::to_string(canvas_height_) +
                 "; the video is planned again");
  } else if (display_replan_attempts_ == 0) {
    // Whatever was refused before is not being refused now, so the next display change starts a fresh count.
    reset_display_replan();
  }
  // The monitor the capture resolved to is not the one the settings mean now. The source moves; the
  // config keeps the choice, so the screen coming back is followed back without the user fixing anything.
  if (!(all_displays ? desk_changed : display_follow_needed(capture_display_device_, wanted))) return;
  queue_replan(all_displays ? "the connected displays changed; capturing them again" : "the selected display changed; following it");
}

void ObsHost::update_capture_fit() {
  if (!capture_item_) return;
  obs_source_t* source = capture_source();
  const int width = source ? static_cast<int>(obs_source_get_width(source)) : 0;
  const int height = source ? static_cast<int>(obs_source_get_height(source)) : 0;
  const bool fill = capture_fills_canvas(config_.stretch_mode, width, height, canvas_width_, canvas_height_);
  // Performance mode overrides the filter, while the fit still follows the selected stretch mode.
  const bool performance = bx::performance_layer_applies(config_.performance_when, performance_game_,
                                                         explicit_hdr_requested(config_), hdr_fallback_to_sdr());
  static const int performance_filter = scale_type_for_filter(bx::performance_plan().scale_filter);
  const int filter = performance ? performance_filter : scale_type_for_filter(config_.scale_filter);
  // The game source's own item skips the extra filter pass when it can (config.h); it is asked again as the source
  // reports its size or changes it.
  const int item_filter = effective_capture_scale_filter(filter, width, height, canvas_width_, canvas_height_);
  if (capture_fit_applied_ && fill == capture_stretched_ && filter == capture_scale_filter_ &&
      item_filter == capture_item_filter_) {
    return;
  }
  obs_sceneitem_set_bounds_type(capture_item_, fill ? OBS_BOUNDS_STRETCH : OBS_BOUNDS_SCALE_INNER);
  // When the canvas already has the output's shape (config.h: plan_canvas) the video output scale is 1:1, so the
  // item's own bounds scaling is the only scale the picture gets. The Advanced filter has to reach it too, or
  // choosing Lanczos changes nothing. One enum (obs_scale_type) drives both scales.
  obs_sceneitem_set_scale_filter(capture_item_, static_cast<obs_scale_type>(item_filter));
  if (backdrop_item_) {  // F2: the standing window follows the game source's fit, so the picture does not jump when it stands in
    obs_sceneitem_set_bounds_type(backdrop_item_, fill ? OBS_BOUNDS_STRETCH : OBS_BOUNDS_SCALE_INNER);
    obs_sceneitem_set_scale_filter(backdrop_item_, static_cast<obs_scale_type>(filter));
  }
  capture_stretched_ = fill;
  capture_scale_filter_ = filter;
  capture_item_filter_ = item_filter;
  capture_fit_applied_ = true;
  if (width > 0) {
    BX_LOG_INFO("capture %dx%d %s the %dx%d canvas", width, height, fill ? "stretched to fill" : "fitted inside",
                canvas_width_, canvas_height_);
  }
}

obs_source_t* ObsHost::capture_source() const {
  return capture_item_ ? obs_sceneitem_get_source(capture_item_) : nullptr;
}

bool ObsHost::any_meter_attached() const {
  if (desktop_volmeter_ || mic_volmeter_) return true;
  for (const auto& channel : app_channels_) {
    if (channel && channel->meter) return true;
  }
  for (const auto& channel : auto_channels_) {
    if (channel && channel->meter) return true;
  }
  for (const auto& channel : mixer_devices_) {
    if (channel && channel->meter) return true;
  }
  return false;
}

void ObsHost::attach_meter(obs_source* source, obs_volmeter** meter, std::atomic<float>* into) {
  detach_meter(meter);
  *meter = obs_volmeter_create(OBS_FADER_LOG);
  if (!*meter) return;
  if (!obs_volmeter_attach_source(*meter, source)) {
    obs_volmeter_destroy(*meter);
    *meter = nullptr;
    return;
  }
  obs_volmeter_add_callback(*meter, into == &mic_level_db_ ? on_microphone_sample : on_volume_sample, into);
  audio_meters_active_.store(true, std::memory_order_relaxed);
}

void ObsHost::detach_meter(obs_volmeter** meter) {
  if (*meter) {
    obs_volmeter_destroy(*meter);
    *meter = nullptr;
  }
  if (meter == &desktop_volmeter_) {
    desktop_level_db_.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    desktop_last_db_.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    level_desktop_.store(0.0f, std::memory_order_relaxed);
  } else if (meter == &mic_volmeter_) {
    mic_level_db_.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    mic_last_db_.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    level_mic_.store(0.0f, std::memory_order_relaxed);
  }
  audio_meters_active_.store(any_meter_attached(), std::memory_order_relaxed);
}

void ObsHost::set_audio_metering(bool enabled) {
  if (audio_metering_ == enabled) return;
  audio_metering_ = enabled;
  if (enabled) {
    if (desktop_) attach_meter(desktop_, &desktop_volmeter_, &desktop_level_db_);
    if (mic_) attach_meter(mic_, &mic_volmeter_, &mic_level_db_);
    for (const auto& channel : app_channels_) {
      if (channel && channel->source) attach_meter(channel->source, &channel->meter, &channel->pending_db);
    }
    for (const auto& channel : auto_channels_) {
      if (channel && channel->source) attach_meter(channel->source, &channel->meter, &channel->pending_db);
    }
    for (const auto& channel : mixer_devices_) {
      if (channel && channel->source) attach_meter(channel->source, &channel->meter, &channel->pending_db);
    }
    audio_meters_active_.store(any_meter_attached(), std::memory_order_relaxed);
  } else {
    detach_meter(&desktop_volmeter_);
    detach_meter(&mic_volmeter_);
    for (const auto& channel : app_channels_) {
      if (!channel) continue;
      detach_meter(&channel->meter);
      channel->pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
      channel->level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    }
    for (const auto& channel : auto_channels_) {
      if (!channel) continue;
      detach_meter(&channel->meter);
      channel->pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
      channel->level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    }
    for (const auto& channel : mixer_devices_) {
      if (!channel) continue;
      detach_meter(&channel->meter);
      channel->pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
      channel->level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    }
    audio_meters_active_.store(false, std::memory_order_relaxed);
  }
}

void ObsHost::sample_audio_levels(bool sample_mic) {
  const float desktop_db = audio_meter_take_peak(desktop_level_db_);
  desktop_last_db_.store(desktop_db, std::memory_order_relaxed);
  level_desktop_.store(audio_meter_level(desktop_db), std::memory_order_relaxed);
  if (sample_mic) {
    const float mic_db = audio_meter_take_peak(mic_level_db_);
    mic_last_db_.store(mic_db, std::memory_order_relaxed);
    level_mic_.store(microphone_meter_level(mic_db), std::memory_order_relaxed);
  }
  for (const auto& channel : app_channels_) {
    if (channel) channel->level_db.store(audio_meter_take_peak(channel->pending_db), std::memory_order_relaxed);
  }
  for (const auto& channel : auto_channels_) {
    if (channel) channel->level_db.store(audio_meter_take_peak(channel->pending_db), std::memory_order_relaxed);
  }
  for (const auto& channel : mixer_devices_) {
    if (channel) channel->level_db.store(audio_meter_take_peak(channel->pending_db), std::memory_order_relaxed);
  }
}

// Live updates for one audio channel. Releasing an audio source under the audio-io thread is the
// race the crash hunt pinned (three 0xc0000005 in the fader path), so a channel is destroyed only
// when it is no longer wanted or its device actually changed — every other setting updates in
// place, which is also what keeps a dragged fader from tearing the pipeline down.
// Only device microphones deliver continuous packets during silence. Process loopback does not.
static void count_mic_packet(void* data, obs_source*, const audio_data*, bool) {
  static_cast<std::atomic<uint32_t>*>(data)->fetch_add(1, std::memory_order_relaxed);
}

void ObsHost::detach_mic_watch() {
  if (mic_ && mic_clock_.ready)
    obs_source_remove_audio_capture_callback(mic_, count_mic_packet, &mic_packets_);
  mic_clock_.ready = false;
  mic_retry_ = false;
}

bool ObsHost::mic_recovery_due() {
  if (!initialized_ || sources_released_ || deep_idle_ || (!capture_wanted() && !timeline_writer_.load()))
    return false;
  const uint32_t now = tick_ms();
#ifndef _WIN32
  // The question itself is asked on the action worker (recover_mic): this runs on the window thread.
  if (holds_device_audio() &&
      (pulse_watch_generation() != pulse_watch_gen_ || pulse_watch_restarts() != pulse_watch_restarts_))
    return true;
  if (holds_device_audio() && (!pulse_watch_running() || !pulse_watch_has_defaults()) &&
      (pulse_fallback_at_ms_ == 0 || now - pulse_fallback_at_ms_ >= kPulseFallbackMs))
    return true;
#endif
  if (config_.mic_enabled) {
    if (!mic_) {
      if (mic_retry_ && now - mic_retry_started_ >= mic_clock_.backoff()) return true;
    } else if (mic_clock_.ready) {
      const uint32_t packets = mic_packets_.load(std::memory_order_relaxed);
      if (packets != seen_mic_packets_) {
        seen_mic_packets_ = packets;
        mic_clock_.note_packet(now);
      }
      // Observe delivery throughout backoff. Only the next reopen is delayed.
      if (mic_retry_ ? mic_clock_.retry_due(now, mic_retry_started_) : mic_clock_.due(now)) return true;
    }
  }
  // Every extra mixer input has its own packet clock and backoff, independent of the microphone.
  for (const auto& ptr : mixer_devices_) {
    if (!ptr || !ptr->input || !ptr->source || !ptr->clock.ready) continue;
    const uint32_t packets = ptr->packets.load(std::memory_order_relaxed);
    if (packets != ptr->seen_packets) {
      ptr->seen_packets = packets;
      ptr->clock.note_packet(now);
    }
    if (ptr->retry ? ptr->clock.retry_due(now, ptr->retry_started_ms) : ptr->clock.due(now)) return true;
  }
  // Coarse binding refresh only while capturing: missing/failed bindings retry with backoff, and
  // healthy defaults/pinned devices still recheck for convergence or disappearance.
  if (config_.mixer_enabled && !config_.audio_sources.empty()) {
    bool has_device_binding = false;
    for (const MixerDeviceBinding& binding : mixer_device_bindings_) {
      if (binding.device) {
        has_device_binding = true;
        break;
      }
    }
    if (has_device_binding) {
      const uint32_t delay = mixer_refresh_delay_ms(mixer_binding_failure());
      if (mixer_check_at_ms_ != 0 && now - mixer_check_at_ms_ < delay) return false;
      mixer_refresh_pending_ = true;
      mixer_check_at_ms_ = now;
      return true;
    }
  }
  return false;
}

void ObsHost::recover_mic() {
  // The action worker rechecks under the engine lock in case a packet or device change won the race.
  if (!initialized_ || sources_released_ || deep_idle_ || (!capture_wanted() && !timeline_writer_.load()))
    return;
  const uint32_t now = tick_ms();
#ifndef _WIN32
  // Before any reopen of one stalled input: a dead server connection is only cured by letting go of every capture.
  bool force_pulse_refresh = false;
  if (holds_device_audio() && (!pulse_watch_running() || !pulse_watch_has_defaults()) &&
      (pulse_fallback_at_ms_ == 0 || now - pulse_fallback_at_ms_ >= kPulseFallbackMs)) {
    pulse_fallback_at_ms_ = now;
    force_pulse_refresh = true;
  }
  if (refresh_pulse_sources(force_pulse_refresh)) {
    configure_audio(effective_config());
    return;
  }
#endif
  bool legacy_due = false;
  if (config_.mic_enabled) {
    if (!mic_) {
      legacy_due = mic_retry_ && now - mic_retry_started_ >= mic_clock_.backoff();
    } else if (mic_clock_.ready) {
      const uint32_t packets = mic_packets_.load(std::memory_order_relaxed);
      if (packets != seen_mic_packets_) {
        seen_mic_packets_ = packets;
        mic_clock_.note_packet(now);
      }
      legacy_due = mic_retry_ ? mic_clock_.retry_due(now, mic_retry_started_) : mic_clock_.due(now);
    }
  }
  bool mixer_due = false;
  for (const auto& ptr : mixer_devices_) {
    if (!ptr || !ptr->input || !ptr->source || !ptr->clock.ready) continue;
    const uint32_t packets = ptr->packets.load(std::memory_order_relaxed);
    if (packets != ptr->seen_packets) {
      ptr->seen_packets = packets;
      ptr->clock.note_packet(now);
    }
    const bool due = ptr->retry ? ptr->clock.retry_due(now, ptr->retry_started_ms) : ptr->clock.due(now);
    if (!due) continue;
    ptr->clock.note_stall(now);
    ptr->reopen = true;
    mixer_due = true;
    BX_LOG_WARN("mixer input %s packet delivery stopped; reopen attempt %u", ptr->id.c_str(), ptr->clock.stalls);
  }
  const bool refresh_pending = mixer_refresh_pending_;
  if (legacy_due) {
    mic_clock_.note_stall(now);
    mic_device_.clear();
  }
  if (legacy_due || mixer_due) {
    configure_audio(effective_config());
    if (legacy_due) {
      mic_retry_started_ = tick_ms();
      mic_retry_ = true;
      BX_LOG_WARN("microphone packet delivery stopped; reopen attempt %u", mic_clock_.stalls);
    }
    if (config_.mixer_enabled)
      mixer_refresh_failures_ = mixer_binding_failure() ? mixer_refresh_failures_ + 1 : 0;
    return;
  }
  if (!refresh_pending) return;
  mixer_refresh_pending_ = false;
  if (!config_.mixer_enabled || config_.audio_sources.empty()) return;
  const Config config = effective_config();
  const bool auto_mode = auto_pipeline(config);
  const std::vector<AutoAudioLane> no_lanes;
  const AudioRoutingPlan plan =
      plan_mixer_audio(config, game_target_, auto_mode ? auto_plan_.lanes : no_lanes);
  const std::vector<MixerDeviceBinding> fresh = mixer_device_bindings_for(config, plan);
  bool source_failed = mixer_desktop_failed_ || mixer_mic_failed_;
  for (const auto& ptr : mixer_devices_) {
    if (ptr && ptr->failed) {
      source_failed = true;
      break;
    }
  }
  const bool refresh =
      source_failed || bx::mixer_bindings_need_refresh(mixer_device_bindings_, fresh);
  if (refresh) configure_audio(config);
  else mixer_check_at_ms_ = now;
  mixer_refresh_failures_ = mixer_binding_failure() ? mixer_refresh_failures_ + 1 : 0;
}

bool ObsHost::update_audio_channel(obs_source*& source, obs_volmeter** meter, std::atomic<float>* level_db,
                                   std::string& bound_device, const char* source_id, const char* source_name,
                                   const char* device_id, float volume, bool muted, uint32_t mixers, bool wanted,
                                   uint32_t view_channel) {
  // A source with no mixer bit is never created or left capturing: a zero mask is silent but still
  // runs the device and the audio thread.
  if (mixers == 0) wanted = false;
  if (&source == &mic_ && (!wanted || bound_device != device_id)) detach_mic_watch();
  if (!wanted) {
    if (source) {
      detach_meter(meter);
      // The canvas holds its own reference and keeps the device open: clear the channel, then let the
      // source go.
      obs_set_output_source(view_channel, nullptr);
      obs_source_release(source);
      source = nullptr;
      bound_device.clear();
    }
    return false;
  }
  if (source && bound_device == device_id) {
    obs_source_set_volume(source, volume);
    obs_source_set_muted(source, muted);
    obs_source_set_audio_mixers(source, mixers);
    return true;
  }
  if (source) {
    detach_meter(meter);
    obs_set_output_source(view_channel, nullptr);
    obs_source_release(source);
    source = nullptr;
    bound_device.clear();
  }
  obs_data_t* settings = obs_data_create();
  obs_data_set_string(settings, "device_id", device_id);
  obs_data_set_bool(settings, "use_device_timing", true);
  // Test only: BUFFRX_TEST_MIC_FILE=<audio file> makes the microphone a looping media source, so the mic filters can be
  // measured on a known signal instead of a room (tools: the noise-suppression check). Its filters attach as they would to a mic.
  const char* test_mic = std::strcmp(source_id, "wasapi_input_capture") == 0 ? std::getenv("BUFFRX_TEST_MIC_FILE") : nullptr;
  if (test_mic && *test_mic) {
    obs_data_set_string(settings, "local_file", slashify(test_mic).c_str());
    obs_data_set_bool(settings, "is_local_file", true);
    obs_data_set_bool(settings, "looping", true);
    source = obs_source_create("ffmpeg_source", source_name, settings, nullptr);
  } else {
    source = create_source(source_id, source_name, settings);
  }
  obs_data_release(settings);
  if (source) {
    bound_device = device_id;
    if (&source == &mic_ && !(test_mic && *test_mic)) {
      seen_mic_packets_ = mic_packets_.load(std::memory_order_relaxed);
      mic_clock_.mark_ready(tick_ms());
      obs_source_add_audio_capture_callback(source, count_mic_packet, &mic_packets_);
    }
    obs_source_set_volume(source, volume);
    obs_source_set_muted(source, muted);
    if (audio_metering_) attach_meter(source, meter, level_db);
    obs_source_set_audio_mixers(source, mixers);
    // Last, once volume, mute and mixers are set: this is what puts the source on the canvas, and with it
    // in the mix the encoder reads.
    obs_set_output_source(view_channel, source);
  } else {
    BX_LOG_WARN("%s capture could not be created", source_name);
  }
  return source != nullptr;
}

void ObsHost::release_device_audio() {
  // A WASAPI client holds the sound card open, and Windows lists that client as a source in the user's mixer. The
  // canvas channel holds its own reference, so the meter is detached and the channel cleared first (as shutdown and
  // update_audio_channel do); releasing the source alone left every audio source alive, with its device and its audio
  // thread, while idle.
  detach_meter(&desktop_volmeter_);
  detach_meter(&mic_volmeter_);
  obs_set_output_source(kDesktopViewChannel, nullptr);
  obs_set_output_source(kMicViewChannel, nullptr);
  release_mixer_audio();
  if (desktop_) {
    obs_source_release(desktop_);
    desktop_ = nullptr;
  }
  detach_mic_watch();
  release_mixer_mic_gate();
  if (mic_) {
    if (mic_noise_suppress_) { obs_source_filter_remove(mic_, mic_noise_suppress_); obs_source_release(mic_noise_suppress_); mic_noise_suppress_ = nullptr; }
    if (mic_noise_gate_) { obs_source_filter_remove(mic_, mic_noise_gate_); obs_source_release(mic_noise_gate_); mic_noise_gate_ = nullptr; }
    if (mic_limiter_) { obs_source_filter_remove(mic_, mic_limiter_); obs_source_release(mic_limiter_); mic_limiter_ = nullptr; }
    obs_source_release(mic_);
    mic_ = nullptr;
  }
}

#ifndef _WIN32
bool ObsHost::holds_device_audio() const {
  if (desktop_ || mic_) return true;
  for (const auto& channel : mixer_devices_) {
    if (channel && channel->source) return true;
  }
  return false;
}

// OBS's Pulse captures need two things done for them. "default" is resolved to a device once, when the source is
// made, so a capture bound to it stays on the old device after the person switches; and all of them share one server
// connection that is only made again once the last of them is gone, so after a PipeWire or PulseAudio restart every
// one of them is silent for good. True when a source was let go or marked for it: the caller configures the audio again.
bool ObsHost::refresh_pulse_sources(bool force) {
  const uint64_t generation = pulse_watch_generation();
  const uint64_t restarts = pulse_watch_restarts();
  const bool changed = generation != pulse_watch_gen_ || restarts != pulse_watch_restarts_;
  if (!force && !changed) return false;
  const bool watcher_restarted = restarts > pulse_watch_restarts_;
  // The watcher keeps the current defaults; only a fallback when it has not heard the server yet opens a connection.
  std::string sink, source;
  std::string output, input;
  if (pulse_watch_defaults(sink, source)) {
    if (!sink.empty()) output = sink + ".monitor";
    input = source;
  } else {
    output = default_audio_endpoint_id(false);
    if (output.empty() && !watcher_restarted) return false;
    input = default_audio_endpoint_id(true);
  }
  if (output.empty() && !watcher_restarted) return false;
  const bool output_moved = !output.empty() && !default_output_endpoint_.empty() && output != default_output_endpoint_;
  const bool input_moved = !input.empty() && !default_input_endpoint_.empty() && input != default_input_endpoint_;
  if (!output.empty()) default_output_endpoint_ = output;
  if (!input.empty()) default_input_endpoint_ = input;
  if (!holds_device_audio()) {
    // No capture holds the dead connection; leave a restart pending until defaults resolve.
    if (watcher_restarted && output.empty()) return false;
    pulse_watch_gen_ = generation;
    pulse_watch_restarts_ = restarts;
    return false;
  }
  invalidate_audio_device_cache();
  if (watcher_restarted) {
    BX_LOG_WARN("the sound server was restarted; every device capture is made again");
    release_device_audio();
    desktop_device_.clear();
    mic_device_.clear();
    obs_wait_for_destroy_queue();  // libobs destroys sources on its own thread, and the connection goes with the last
    invalidate_audio_device_cache();
    pulse_watch_gen_ = generation;
    pulse_watch_restarts_ = restarts;
    return true;
  }
  pulse_watch_gen_ = generation;
  pulse_watch_restarts_ = restarts;
  // The watcher saw the server go away and come back, or its captures list nothing after all of them shared one
  // dead connection. A device plugged in or out never empties the list, so nothing else gets here. Every capture
  // goes before one is made.
  if (audio_devices(false).empty()) {
    BX_LOG_WARN("the sound server was restarted; every device capture is made again");
    release_device_audio();
    desktop_device_.clear();
    mic_device_.clear();
    obs_wait_for_destroy_queue();  // libobs destroys sources on its own thread, and the connection goes with the last
    invalidate_audio_device_cache();
    return true;
  }
  if (!output_moved && !input_moved) return false;
  // Only what follows the default: clearing the bound name is what makes it be made again (update_audio_channel,
  // configure_mixer_audio).
  if (output_moved && desktop_device_ == "default") desktop_device_.clear();
  if (input_moved && mic_device_ == "default") mic_device_.clear();
  for (const auto& channel : mixer_devices_) {
    if (channel && channel->bound_device == "default" && (channel->input ? input_moved : output_moved))
      channel->bound_device.clear();
  }
  BX_LOG_INFO("the default %s device changed; its capture follows", output_moved ? "output" : "input");
  return true;
}
#endif

bool ObsHost::configure_audio(const Config& config) {
#ifndef _WIN32
  refresh_pulse_sources();  // whatever asked for this, a dead or moved capture is not kept
#endif
  // One plan owns the mixer bits for every source, including the legacy desktop/microphone helpers,
  // manual application/game captures, the automatic group and extra input/output devices. Automatic
  // mode's four buses are part of the same plan, so manual and automatic sources can record together.
  const bool auto_mode = auto_pipeline(config);
  const std::vector<AutoAudioLane> no_lanes;
  const AudioRoutingPlan plan =
      plan_mixer_audio(config, game_target_, auto_mode ? auto_plan_.lanes : no_lanes);
  audio_plan_ = plan;

  // Extra mixer devices and the shared device bindings first: the primary output/input below uses the
  // same binding plan as the extra devices, so duplicate suppression, disabled entries and pinned ids
  // agree everywhere and the primary is never substituted with another endpoint.
  configure_mixer_audio(config, plan);

  std::string desktop_id = config.desktop_device.empty() ? "default" : config.desktop_device;
  std::string mic_id = config.mic_device.empty() ? "default" : config.mic_device;
  bool desktop_wanted = config.desktop_enabled && plan.desktop_captured;
  bool mic_wanted = config.mic_enabled;
  float desktop_volume = static_cast<float>(config.desktop_volume);
  bool desktop_muted = config.desktop_muted;
  const double mic_gain = std::pow(10.0, config.mic_gain_db / 20.0);
  float mic_volume = static_cast<float>(config.mic_volume * mic_gain);
  bool mic_muted = config.mic_muted;
  uint32_t desktop_mixers = plan.desktop_mixers;
  uint32_t mic_mixers = plan.mic_mixers;
  bool mixer_gate_wanted = false;
  double mixer_gate_open = 0.0;
  double mixer_gate_close = 0.0;
  std::string mixer_gate_name;

  if (config.mixer_enabled) {
    const MixerDeviceBinding* out_binding = nullptr;
    const MixerDeviceBinding* in_binding = nullptr;
    for (const MixerDeviceBinding& binding : mixer_device_bindings_) {
      if (!binding.device || !binding.legacy) continue;
      if (binding.input) in_binding = &binding;
      else out_binding = &binding;
    }
    const auto primary_active = [&config, &plan](const MixerDeviceBinding* binding) -> bool {
      if (!binding || binding->duplicate || binding->missing || binding->over_limit) return false;
      if (binding->source_index >= config.audio_sources.size()) return false;
      if (!config.audio_sources[binding->source_index].enabled) return false;
      return binding->source_index < plan.source_mixers.size() &&
             plan.source_mixers[binding->source_index] != 0;
    };
    const bool group_fallback = mixer_group_audio(config) && !process_loopback_supported();
    if (group_fallback) {
      // The automatic app pipeline needs Windows 10 2004; before it the Desktop group records the default output.
      desktop_wanted = false;
      desktop_mixers = 0;
      for (size_t i = 0; i < config.audio_sources.size(); ++i) {
        const MixerSource& source = config.audio_sources[i];
        if (mixer_kind_of(source) != "desktop") continue;
        desktop_id = "default";
        desktop_mixers = i < plan.source_mixers.size() ? plan.source_mixers[i] : 0u;
        desktop_wanted = source.enabled;
        desktop_volume = static_cast<float>(mixer_volume(source.volume));
        desktop_muted = source.muted;
        break;
      }
      // shortcut: an extra output is not recorded on Windows before 2004, add an independent channel if anyone needs it
    } else {
      desktop_wanted = primary_active(out_binding);
      if (out_binding && out_binding->source_index < config.audio_sources.size()) {
        const MixerSource& source = config.audio_sources[out_binding->source_index];
        desktop_id = out_binding->device_id;
        desktop_mixers = out_binding->source_index < plan.source_mixers.size()
                             ? plan.source_mixers[out_binding->source_index]
                             : 0u;
        desktop_volume = static_cast<float>(mixer_volume(source.volume));
        desktop_muted = source.muted;
      } else {
        desktop_mixers = 0;
        desktop_wanted = false;
      }
    }
    mic_wanted = primary_active(in_binding);
    if (in_binding && in_binding->source_index < config.audio_sources.size()) {
      const MixerSource& source = config.audio_sources[in_binding->source_index];
      mic_id = in_binding->device_id;
      mic_mixers = in_binding->source_index < plan.source_mixers.size()
                       ? plan.source_mixers[in_binding->source_index]
                       : 0u;
      mic_volume = static_cast<float>(mixer_volume(source.volume) * mic_gain);
      mic_muted = source.muted;
      mixer_gate_name = "BuffrX mixer gate " +
                        (source.id.empty() ? "input#" + std::to_string(in_binding->source_index) : source.id);
      mixer_gate_wanted =
          mixer_gate_thresholds(source.threshold_db, mixer_gate_open, mixer_gate_close);
    } else {
      mic_mixers = 0;
      mic_wanted = false;
    }
  }
  if (desktop_mixers == 0) desktop_wanted = false;
  if (mic_mixers == 0) mic_wanted = false;
  mixer_gate_wanted = mixer_gate_wanted && mic_wanted;

  // Detach the mic filters only when the mic source is about to be replaced or removed, so they never
  // outlive the source they were attached to; otherwise apply_mic_filters keeps them (and their state).
  if (mic_ && (!mic_wanted || mic_device_ != mic_id)) {
    if (mic_noise_suppress_) { obs_source_filter_remove(mic_, mic_noise_suppress_); obs_source_release(mic_noise_suppress_); mic_noise_suppress_ = nullptr; }
    if (mic_noise_gate_) { obs_source_filter_remove(mic_, mic_noise_gate_); obs_source_release(mic_noise_gate_); mic_noise_gate_ = nullptr; mic_gate_applied_valid_ = false; }
    if (mic_limiter_) { obs_source_filter_remove(mic_, mic_limiter_); obs_source_release(mic_limiter_); mic_limiter_ = nullptr; }
    release_mixer_mic_gate();
  }

  const bool desktop_ok = update_audio_channel(
      desktop_, &desktop_volmeter_, &desktop_level_db_, desktop_device_, "wasapi_output_capture",
      "Desktop audio", desktop_id.c_str(), desktop_volume, desktop_muted, desktop_mixers, desktop_wanted,
      kDesktopViewChannel);
  const bool mic_ok = update_audio_channel(
      mic_, &mic_volmeter_, &mic_level_db_, mic_device_, "wasapi_input_capture", "Microphone",
      mic_id.c_str(), mic_volume, mic_muted, mic_mixers, mic_wanted, kMicViewChannel);
  mixer_desktop_failed_ = config.mixer_enabled && desktop_wanted && !desktop_ok;
  mixer_mic_failed_ = config.mixer_enabled && mic_wanted && !mic_ok;

  if (mic_ && mic_wanted && config.mixer_enabled) {
    apply_gate_filter(mic_, mixer_mic_gate_, mixer_gate_name.c_str(), mixer_gate_wanted, mixer_gate_open,
                      mixer_gate_close, mixer_mic_gate_open_applied_, mixer_mic_gate_close_applied_,
                      mixer_mic_gate_applied_valid_);
  } else {
    release_mixer_mic_gate();
  }

  configure_app_audio(plan);
  if (auto_mode) configure_auto_audio(auto_sessions_, uptime_ms());
  else release_auto_audio();
  apply_mic_filters(config);
  return desktop_ != nullptr || mic_ != nullptr || !app_channels_.empty() || !mixer_devices_.empty() ||
         !auto_channels_.empty();
}

void ObsHost::configure_app_audio(const AudioRoutingPlan& plan) {
  // The plan and the channels are index-aligned. A slot whose key and window are unchanged keeps its
  // source: a device switch, a microphone filter or another app's edit must never tear down a healthy
  // capture (and its hook). A slot that is gone has its channel released; a game slot with no game keeps
  // its place with no source, so the selected track stays silently empty instead of recording the desktop.
  while (app_channels_.size() < plan.apps.size()) app_channels_.push_back(std::make_unique<AppAudioChannel>());
  for (size_t i = plan.apps.size(); i < app_channels_.size(); ++i) {
    obs_set_output_source(kAppAudioViewChannelBase + static_cast<uint32_t>(i), nullptr);
    release_app_channel(*app_channels_[i]);
  }
  if (app_channels_.size() > plan.apps.size()) app_channels_.resize(plan.apps.size());
  for (size_t i = 0; i < plan.apps.size(); ++i) {
    AppAudioChannel& channel = *app_channels_[i];
    const AudioApp& app = plan.apps[i];
    const uint32_t view_channel = kAppAudioViewChannelBase + static_cast<uint32_t>(i);
    const std::string key = audio_app_key(app);
    const uint32_t mixers = plan.app_mixers[i];
    if (app.exe.empty() || app.window.empty() || mixers == 0) {
      if (channel.source) {
        obs_set_output_source(view_channel, nullptr);
        release_app_channel(channel);
      }
      channel.key = key;
      channel.game = audio_app_is_game(app);
      channel.covered = false;
      channel.window.clear();
      channel.exe.clear();
      channel.failed = false;
      if (channel.game && mixers != 0) {
        // A game the person selected by name already records this program: the lane stays (and is
        // labelled Game) but it makes no second capture. Otherwise the lane waits silently for a game.
        channel.covered = plan.game_covered_slot >= 0;
        if (channel.covered) channel.exe = game_target_.exe;
        if (!channel.said_missing) {
          BX_LOG_INFO(channel.covered ? "current game audio is covered by a selected app"
                                      : "current game audio waits: no game is being captured yet");
          channel.said_missing = true;
        }
      }
      continue;
    }
    if (channel.source && channel.key == key) {
      // The same program: a retitled window is bound in place; any other window id is followed by
      // win-wasapi's own reconnect thread, so nothing is destroyed here.
      if (channel.window != app.window) {
        obs_data_t* settings = obs_data_create();
        obs_data_set_string(settings, "window", app.window.c_str());
        obs_data_set_int(settings, "priority", 2);  // WINDOW_PRIORITY_EXE
        obs_source_update(channel.source, settings);
        obs_data_release(settings);
        channel.window = app.window;
      }
      channel.exe = app.exe;
      channel.game = audio_app_is_game(app);
      channel.covered = false;
      channel.failed = false;
      // A gain or mute change applies to the source that is already capturing: the same channel keeps the
      // same program (and its hook), so the ring and a running recording continue untouched.
      obs_source_set_volume(channel.source, static_cast<float>(audio_app_volume(app.volume)));
      obs_source_set_muted(channel.source, app.muted);
      obs_source_set_audio_mixers(channel.source, mixers);
      if (audio_metering_ && !channel.meter) attach_meter(channel.source, &channel.meter, &channel.pending_db);
      continue;
    }
    if (channel.source) {
      obs_set_output_source(view_channel, nullptr);
      release_app_channel(channel);
    }
    channel.game = audio_app_is_game(app);
    if (create_app_channel(channel, app, mixers, view_channel)) {
      BX_LOG_INFO("application audio %s on track %d", app.exe.c_str(), app.track);
    }
  }
  audio_app_check_at_ = tick_ms();
  audio_health_poll_at_ = audio_app_check_at_;
}

bool ObsHost::create_app_channel(AppAudioChannel& channel, const AudioApp& app, uint32_t mixers,
                                 uint32_t view_channel) {
  if (mixers == 0) return false;
  channel.key = audio_app_key(app);
  channel.game = audio_app_is_game(app);
  channel.window = app.window;
  channel.exe = app.exe;
  channel.failed = false;
  channel.connected.store(false);
  {
    std::lock_guard<std::mutex> lock(channel.health_mutex);
    channel.hooked_exe.clear();
    channel.hooked_title.clear();
  }
  obs_data_t* settings = obs_data_create();
  obs_data_set_string(settings, "window", app.window.c_str());
  // Match by executable after the title: a Discord window retitles itself, an executable does not.
  // 2 is WINDOW_PRIORITY_EXE in win-wasapi.
  obs_data_set_int(settings, "priority", 2);
  const std::string name = channel.game ? std::string("BuffrX game audio") : "BuffrX app " + app.exe;
  obs_source_t* source =
      obs_source_create("wasapi_process_output_capture", name.c_str(), settings, nullptr);
  obs_data_release(settings);
  if (!source) {
    // The capture source itself could not be made (Windows older than 1703, or no process-loopback
    // support). This is the one state that is a failure, and the page says so.
    channel.failed = true;
    if (!channel.said_missing) {
      BX_LOG_WARN("application audio %s could not be created; its track stays empty", app.exe.c_str());
      channel.said_missing = true;
    }
    return false;
  }
  channel.source = source;
  channel.said_missing = false;
  // The hook state, before a transition could be missed between the source starting and this connection.
  signal_handler_t* handler = obs_source_get_signal_handler(source);
  signal_handler_connect(handler, "hooked", &ObsHost::on_app_hooked, &channel);
  signal_handler_connect(handler, "unhooked", &ObsHost::on_app_unhooked, &channel);
  obs_source_set_volume(source, static_cast<float>(audio_app_volume(app.volume)));
  obs_source_set_muted(source, app.muted);
  obs_source_set_audio_mixers(source, mixers);
  if (audio_metering_) {
    channel.pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    channel.level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
    attach_meter(source, &channel.meter, &channel.pending_db);
  }
  // Last, as with every audio source: the canvas channel is what makes the mixer read it.
  obs_set_output_source(view_channel, source);
  return true;
}

void ObsHost::release_app_channel(AppAudioChannel& channel) {
  detach_meter(&channel.meter);
  channel.pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
  channel.level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
  if (channel.source) {
    // The callbacks point at this channel: they must be gone before the source that could call them.
    signal_handler_t* handler = obs_source_get_signal_handler(channel.source);
    signal_handler_disconnect(handler, "hooked", &ObsHost::on_app_hooked, &channel);
    signal_handler_disconnect(handler, "unhooked", &ObsHost::on_app_unhooked, &channel);
    obs_source_release(channel.source);
    channel.source = nullptr;
  }
  channel.failed = false;
  channel.connected.store(false);
  channel.window.clear();
  channel.exe.clear();
  std::lock_guard<std::mutex> lock(channel.health_mutex);
  channel.hooked_exe.clear();
  channel.hooked_title.clear();
}

void ObsHost::on_app_hooked(void* data, calldata_t* call) {
  auto* channel = static_cast<AppAudioChannel*>(data);
  if (!channel) return;
  const char* exe = calldata_string(call, "executable");
  const char* title = calldata_string(call, "title");
  {
    std::lock_guard<std::mutex> lock(channel->health_mutex);
    channel->hooked_exe = exe ? exe : "";
    channel->hooked_title = title ? title : "";
  }
  channel->connected.store(true);  // after the strings, so a reader never sees connected with no name
}

void ObsHost::on_app_unhooked(void* data, calldata_t* call) {
  (void)call;
  auto* channel = static_cast<AppAudioChannel*>(data);
  if (!channel) return;
  channel->connected.store(false);
}

void ObsHost::poll_audio_health() {
  // win-wasapi owns reconnection: its own thread retries every two seconds and follows a retitled window,
  // a restarted program, a new process id and a minimized window, all by the executable it was given. The
  // engine's job is only what the plugin cannot say for itself: the hook state for the page (get_hooked,
  // twice a second at most) and a source that could not be created at all (retried slowly). No window or
  // session list is enumerated here, and nothing is sampled.
  if (app_channels_.empty()) return;
  const uint32_t now = tick_ms();
  const bool poll = audio_health_poll_at_ == 0 || now - audio_health_poll_at_ >= kAudioHealthPollMs;
  if (poll) audio_health_poll_at_ = now;
  bool missing = false;
  for (const std::unique_ptr<AppAudioChannel>& ptr : app_channels_) {
    AppAudioChannel& channel = *ptr;
    if (!channel.source) {
      // A waiting game slot has no window to make a source for; it is not missing.
      missing = missing || !channel.window.empty();
      continue;
    }
    if (!poll) continue;
    proc_handler_t* proc = obs_source_get_proc_handler(channel.source);
    if (!proc) continue;
    calldata_t* call = calldata_create();
    proc_handler_call(proc, "get_hooked", call);
    const bool hooked = calldata_bool(call, "hooked");
    if (hooked) {
      const char* exe = calldata_string(call, "executable");
      const char* title = calldata_string(call, "title");
      std::lock_guard<std::mutex> lock(channel.health_mutex);
      channel.hooked_exe = exe ? exe : "";
      channel.hooked_title = title ? title : "";
    }
    channel.connected.store(hooked);
    calldata_free(call);
  }
  if (!missing) return;
  if (audio_app_check_at_ != 0 && now - audio_app_check_at_ < kAudioAppCheckMs) return;
  audio_app_check_at_ = now;
  const AudioRoutingPlan plan = plan_mixer_audio(config_, game_target_, auto_plan_.lanes);
  audio_plan_ = plan;
  configure_app_audio(plan);
}

void ObsHost::set_game_audio_target(const GameAudioTarget& target) {
  if (target.active == game_target_.active && target.exe == game_target_.exe &&
      target.window == game_target_.window) {
    return;
  }
  game_target_ = target;
  update_game_audio_channel();
  // A mixer game source excludes the captured program from automatic audio: a new game needs the
  // automatic plan again even when no new audio session event arrives.
  if (auto_pipeline(config_) && config_.mixer_enabled) {
    bool game_source = false;
    for (const MixerSource& source : config_.audio_sources) {
      if (source.enabled && mixer_source_is_game(source)) {
        game_source = true;
        break;
      }
    }
    if (game_source) configure_auto_audio(auto_sessions_, uptime_ms());
  }
}

void ObsHost::update_game_audio_channel() {
  // The game slot's own channel follows the captured game in place: no encoder, no output and no ring is
  // touched, so a clip or a Timeline chunk that spans two games is still one file, and the track's labels
  // stay generic ("Game") because they are decided at recording time.
  const AudioRoutingPlan plan = plan_mixer_audio(config_, game_target_, auto_plan_.lanes);
  audio_plan_ = plan;
  if (plan.game_slot < 0 || static_cast<size_t>(plan.game_slot) >= app_channels_.size()) return;
  const size_t slot = static_cast<size_t>(plan.game_slot);
  AppAudioChannel& channel = *app_channels_[slot];
  const AudioApp& app = plan.apps[slot];
  const uint32_t view_channel = kAppAudioViewChannelBase + static_cast<uint32_t>(slot);
  const uint32_t mixers = plan.app_mixers[slot];
  if (mixers == 0) {
    if (channel.source) {
      obs_set_output_source(view_channel, nullptr);
      release_app_channel(channel);
    }
    channel.key = audio_app_key(app);
    channel.game = true;
    channel.covered = false;
    channel.window.clear();
    channel.exe.clear();
    return;
  }
  if (plan.game_covered_slot >= 0) {
    // A named slot already records this program: the game lane keeps its reserved track and its generic
    // label but makes no second capture, so the same sound cannot be heard twice.
    if (channel.source) {
      obs_set_output_source(view_channel, nullptr);
      release_app_channel(channel);
    }
    channel.key = audio_app_key(app);
    channel.game = true;
    channel.covered = true;
    channel.exe = game_target_.exe;
    BX_LOG_INFO("current game audio is covered by a selected app; no second capture");
    return;
  }
  channel.covered = false;
  if (app.exe.empty() || app.window.empty()) {
    if (channel.source) {
      obs_set_output_source(view_channel, nullptr);
      release_app_channel(channel);
      BX_LOG_INFO("current game audio waits: no game is being captured");
    }
    channel.key = audio_app_key(app);
    channel.game = true;
    channel.covered = false;
    channel.window.clear();
    channel.exe.clear();
    return;
  }
  if (!channel.source) {
    channel.game = true;
    if (create_app_channel(channel, app, mixers, view_channel)) {
      BX_LOG_INFO("current game audio follows %s on track %d", app.exe.c_str(), app.track);
    }
    return;
  }
  if (channel.window != app.window) {
    obs_data_t* settings = obs_data_create();
    obs_data_set_string(settings, "window", app.window.c_str());
    obs_data_set_int(settings, "priority", 2);
    obs_source_update(channel.source, settings);
    obs_data_release(settings);
    channel.window = app.window;
    channel.exe = app.exe;
    BX_LOG_INFO("current game audio follows %s", app.exe.c_str());
  }
  obs_source_set_volume(channel.source, static_cast<float>(audio_app_volume(app.volume)));
  obs_source_set_muted(channel.source, app.muted);
  obs_source_set_audio_mixers(channel.source, mixers);
  if (audio_metering_ && !channel.meter) attach_meter(channel.source, &channel.meter, &channel.pending_db);
}

void ObsHost::apply_gate_filter(obs_source* target, obs_source*& gate, const char* name, bool wanted, double open_db,
                                double close_db, double& applied_open, double& applied_close, bool& applied_valid) {
  if (!wanted || !target) {
    if (gate) {
      if (target) obs_source_filter_remove(target, gate);
      obs_source_release(gate);
      gate = nullptr;
    }
    applied_valid = false;
    return;
  }
  obs_data_t* settings = obs_data_create();
  obs_data_set_double(settings, "open_threshold", open_db);
  obs_data_set_double(settings, "close_threshold", close_db);
  obs_data_set_int(settings, "attack_time", 25);
  obs_data_set_int(settings, "hold_time", 200);
  obs_data_set_int(settings, "release_time", 150);
  if (!gate) {
    gate = obs_source_create("noise_gate_filter", name, settings, nullptr);
    if (gate) {
      obs_source_filter_add(target, gate);
      applied_valid = true;
      applied_open = open_db;
      applied_close = close_db;
    } else {
      BX_LOG_WARN("%s could not be created", name);
    }
  } else if (!applied_valid || applied_open != open_db || applied_close != close_db) {
    obs_source_update(gate, settings);
    applied_valid = true;
    applied_open = open_db;
    applied_close = close_db;
  }
  obs_data_release(settings);
}

// Clear a mixer device's canvas view only while it still points at this source: after a slot reorder
// another channel may already own the same view number, and its replacement must stay bound.
static void clear_mixer_view_channel(uint32_t view_channel, obs_source* source) {
  if (view_channel == 0 || !source) return;
  obs_source_t* current = obs_get_output_source(view_channel);
  if (!current) return;
  const bool owned = current == source;
  obs_source_release(current);
  if (owned) obs_set_output_source(view_channel, nullptr);
}

void ObsHost::release_mixer_device_channel(MixerDeviceChannel& channel) {
  detach_meter(&channel.meter);
  channel.pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
  channel.level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
  if (channel.gate) {
    if (channel.source) obs_source_filter_remove(channel.source, channel.gate);
    obs_source_release(channel.gate);
    channel.gate = nullptr;
  }
  channel.gate_applied_valid = false;
  if (channel.source) {
    if (channel.input) obs_source_remove_audio_capture_callback(channel.source, count_mic_packet, &channel.packets);
    if (channel.view_channel > 0)
      clear_mixer_view_channel(static_cast<uint32_t>(channel.view_channel), channel.source);
    obs_source_release(channel.source);
    channel.source = nullptr;
  }
  channel.bound_device.clear();
  channel.failed = false;
  channel.said_failed = false;
  channel.error.clear();
  channel.missing = false;
  channel.warning.clear();
  channel.retry = false;
  channel.reopen = false;
  channel.retry_started_ms = 0;
  channel.clock = StallClock{};
  channel.packets.store(0, std::memory_order_relaxed);
  channel.seen_packets = 0;
  channel.view_channel = 0;
}

void ObsHost::release_mixer_mic_gate() {
  if (mixer_mic_gate_) {
    if (mic_) obs_source_filter_remove(mic_, mixer_mic_gate_);
    obs_source_release(mixer_mic_gate_);
    mixer_mic_gate_ = nullptr;
  }
  mixer_mic_gate_open_applied_ = 0.0;
  mixer_mic_gate_close_applied_ = 0.0;
  mixer_mic_gate_applied_valid_ = false;
}

void ObsHost::release_mixer_audio() {
  for (auto& channel : mixer_devices_) {
    if (channel) release_mixer_device_channel(*channel);
  }
  mixer_devices_.clear();
  mixer_device_bindings_.clear();
  mixer_check_at_ms_ = 0;
  mixer_refresh_pending_ = false;
  mixer_refresh_failures_ = 0;
  mixer_desktop_failed_ = false;
  mixer_mic_failed_ = false;
}

std::vector<MixerDeviceBinding> ObsHost::mixer_device_bindings_for(const Config& config,
                                                                    const AudioRoutingPlan& plan) {
  const std::vector<MixerSource>& sources = config.audio_sources;
  if (!config.mixer_enabled || sources.empty()) return {};
  const std::string default_output = default_audio_endpoint_id(false);
  const std::string default_input = default_audio_endpoint_id(true);
  const std::vector<AudioDeviceInfo> outputs = audio_devices(false);
  const std::vector<AudioDeviceInfo> inputs = audio_devices(true);
  std::vector<std::string> output_ids;
  std::vector<std::string> input_ids;
  output_ids.reserve(outputs.size());
  input_ids.reserve(inputs.size());
  for (const AudioDeviceInfo& device : outputs) output_ids.push_back(device.id);
  for (const AudioDeviceInfo& device : inputs) input_ids.push_back(device.id);
  const std::vector<std::string>* known_outputs = outputs.empty() ? nullptr : &output_ids;
  const std::vector<std::string>* known_inputs = inputs.empty() ? nullptr : &input_ids;
  const std::vector<uint32_t>* masks =
      plan.source_mixers.size() == sources.size() ? &plan.source_mixers : nullptr;
  return plan_mixer_devices(config, default_output, default_input, known_outputs, known_inputs, masks);
}

bool ObsHost::mixer_binding_failure() const {
  if (mixer_desktop_failed_ || mixer_mic_failed_) return true;
  for (const MixerDeviceBinding& binding : mixer_device_bindings_) {
    if (binding.missing) return true;
  }
  for (const auto& ptr : mixer_devices_) {
    if (ptr && ptr->failed) return true;
  }
  return false;
}

uint32_t ObsHost::mixer_refresh_delay_ms(bool failing) const {
  if (!failing) return kMixerDeviceRetryMs;
  const uint32_t shift = std::min<uint32_t>(mixer_refresh_failures_, 3);
  return std::min(kMixerDeviceRetryMs << shift, kMixerDeviceRetryMaxMs);
}

void ObsHost::configure_mixer_audio(const Config& config, const AudioRoutingPlan& plan) {
  const std::vector<MixerSource>& sources = config.audio_sources;
  if (!config.mixer_enabled || sources.empty()) {
    release_mixer_audio();
    return;
  }
  mixer_device_bindings_ = mixer_device_bindings_for(config, plan);

  std::vector<std::unique_ptr<MixerDeviceChannel>> previous = std::move(mixer_devices_);
  mixer_devices_.clear();
  const auto take_previous = [&previous](const std::string& key) -> std::unique_ptr<MixerDeviceChannel> {
    for (size_t i = 0; i < previous.size(); ++i) {
      if (previous[i] && previous[i]->key == key) return std::move(previous[i]);
    }
    return nullptr;
  };
  const uint32_t now = tick_ms();
  for (size_t i = 0; i < sources.size() && i < mixer_device_bindings_.size(); ++i) {
    const MixerDeviceBinding& binding = mixer_device_bindings_[i];
    if (!binding.device || binding.legacy || binding.view_channel <= 0) continue;
    const MixerSource& source_config = sources[i];
    const std::string key =
        (source_config.id.empty() ? "#" + std::to_string(i) : source_config.id) +
        (binding.input ? "\x1finput" : "\x1foutput");
    std::unique_ptr<MixerDeviceChannel> channel_ptr = take_previous(key);
    if (!channel_ptr) {
      channel_ptr = std::make_unique<MixerDeviceChannel>();
      channel_ptr->key = key;
      channel_ptr->id = source_config.id;
      channel_ptr->input = binding.input;
      channel_ptr->view_channel = 0;
    }
    MixerDeviceChannel& channel = *channel_ptr;
    const bool reopening = channel.reopen;
    channel.reopen = false;
    channel.source_index = i;
    channel.id = source_config.id;
    channel.input = binding.input;
    channel.requested_device = binding.device_id;
    channel.missing = binding.missing;
    channel.warning = binding.warning;

    // Reuse a healthy source; replace only when its device changed, a recovery asked to reopen, or it
    // previously failed to be created. Unrelated faders and gates stay on the same capture.
    const bool needs_new_source =
        !channel.source || channel.bound_device != binding.device_id || reopening || channel.failed;
    if (channel.source && needs_new_source) {
      detach_meter(&channel.meter);
      channel.pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
      channel.level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
      if (channel.gate) {
        obs_source_filter_remove(channel.source, channel.gate);
        obs_source_release(channel.gate);
        channel.gate = nullptr;
      }
      channel.gate_applied_valid = false;
      if (channel.input)
        obs_source_remove_audio_capture_callback(channel.source, count_mic_packet, &channel.packets);
      if (channel.view_channel > 0)
        clear_mixer_view_channel(static_cast<uint32_t>(channel.view_channel), channel.source);
      obs_source_release(channel.source);
      channel.source = nullptr;
      channel.bound_device.clear();
      channel.failed = false;
      channel.error.clear();
      channel.packets.store(0, std::memory_order_relaxed);
      channel.seen_packets = 0;
    }
    const int old_view = channel.view_channel;
    const bool moved_view = channel.source && old_view > 0 && old_view != binding.view_channel;
    if (moved_view) clear_mixer_view_channel(static_cast<uint32_t>(old_view), channel.source);
    channel.view_channel = binding.view_channel;
    bool created_source = false;

    const uint32_t mixers =
        i < plan.source_mixers.size() ? plan.source_mixers[i] : 0u;
    if (!channel.source && mixers != 0) {
      const char* source_type = channel.input ? "wasapi_input_capture" : "wasapi_output_capture";
      std::string label = "BuffrX mixer ";
      if (!source_config.name.empty()) label += source_config.name;
      else if (!source_config.id.empty()) label += source_config.id;
      else label += channel.input ? "input" : "output";
      obs_data_t* settings = obs_data_create();
      obs_data_set_string(settings, "device_id", binding.device_id.c_str());
      obs_data_set_bool(settings, "use_device_timing", true);
      obs_source* created = create_source(source_type, label.c_str(), settings);
      obs_data_release(settings);
      if (created) {
        channel.source = created;
        channel.bound_device = binding.device_id;
        channel.failed = false;
        channel.said_failed = false;
        channel.error.clear();
        channel.pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
        channel.level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
        if (channel.input) {
          channel.seen_packets = channel.packets.load(std::memory_order_relaxed);
          channel.clock.mark_ready(now);
          obs_source_add_audio_capture_callback(created, count_mic_packet, &channel.packets);
        }
        created_source = true;
      } else {
        channel.failed = true;
        channel.error = channel.input ? "The input device could not be captured." :
                                        "The output device could not be captured.";
        if (!channel.said_failed) {
          BX_LOG_WARN("mixer source %s could not be created", key.c_str());
          channel.said_failed = true;
        }
      }
    }
    if (channel.source) {
      // An input's boost is a plain gain on the source volume, as the first microphone's is; mono is a source flag.
      const double boost = channel.input ? std::pow(10.0, source_config.gain_db / 20.0) : 1.0;
      obs_source_set_volume(channel.source, static_cast<float>(mixer_volume(source_config.volume) * boost));
      obs_source_set_muted(channel.source, source_config.muted);
      obs_source_set_audio_mixers(channel.source, mixers);
      if (channel.input) {
        const uint32_t flags = obs_source_get_flags(channel.source);
        const uint32_t wanted = source_config.mono ? (flags | OBS_SOURCE_FLAG_FORCE_MONO)
                                                   : (flags & ~static_cast<uint32_t>(OBS_SOURCE_FLAG_FORCE_MONO));
        if (wanted != flags) obs_source_set_flags(channel.source, wanted);
        double open_db = 0.0, close_db = 0.0;
        const bool gate_wanted = mixer_gate_thresholds(source_config.threshold_db, open_db, close_db);
        const std::string gate_name = "BuffrX mixer gate " + (source_config.id.empty() ? key : source_config.id);
        apply_gate_filter(channel.source, channel.gate, gate_name.c_str(), gate_wanted, open_db, close_db,
                          channel.gate_open_applied, channel.gate_close_applied, channel.gate_applied_valid);
      }
      if (audio_metering_ && !channel.meter)
        attach_meter(channel.source, &channel.meter, &channel.pending_db);
      if (created_source || moved_view)
        obs_set_output_source(static_cast<uint32_t>(channel.view_channel), channel.source);
      if (reopening && channel.input) {
        channel.retry = true;
        channel.retry_started_ms = now;
      }
    }
    mixer_devices_.push_back(std::move(channel_ptr));
  }
  for (auto& leftover : previous) {
    if (leftover) release_mixer_device_channel(*leftover);
  }
  previous.clear();
  mixer_check_at_ms_ = now;
  mixer_refresh_pending_ = false;
  mixer_refresh_failures_ = 0;
}

std::vector<ObsHost::AudioSlotHealth> ObsHost::audio_slot_health() const {
  std::vector<AudioSlotHealth> out;
  out.reserve(app_channels_.size());
  for (size_t i = 0; i < app_channels_.size(); ++i) {
    const AppAudioChannel& channel = *app_channels_[i];
    AudioSlotHealth health;
    health.game = channel.game;
    health.covered = channel.covered;
    health.exe = channel.exe;
    health.track = kAudioAppFirstTrack + static_cast<int>(i);
    health.allocated = channel.source != nullptr;
    health.connected = channel.source != nullptr && channel.connected.load();
    health.failed = channel.failed;
    {
      std::lock_guard<std::mutex> lock(channel.health_mutex);
      health.title = channel.connected.load() ? channel.hooked_title : std::string();
      if (health.title.empty()) health.title.clear();
    }
    out.push_back(std::move(health));
  }
  return out;
}

Json ObsHost::mixer_source_states() const {
  const bool universal = config_.mixer_enabled;
  const bool capturing = universal && (buffer_wanted() || recording_busy() || timeline_writer_active());
  AutoAudioView auto_view;
  bool auto_view_loaded = false;
  int manual_seen = 0;
  Json states = Json::array();
  for (size_t i = 0; i < config_.audio_sources.size(); ++i) {
    const MixerSource& source = config_.audio_sources[i];
    const std::string kind = mixer_kind_of(source);
    const MixerDeviceBinding* binding =
        universal && i < mixer_device_bindings_.size() ? &mixer_device_bindings_[i] : nullptr;
    const uint32_t mask = universal && i < audio_plan_.source_mixers.size()
                              ? audio_plan_.source_mixers[i]
                              : 0u;
    const uint32_t visible_mask = source.device_track != 0 ? mask & ~audio_plan_.spare_mixers : mask;
    const int track = universal ? mixer_isolated_track(visible_mask) : 0;
    std::string warning;
    const auto append_warning = [&warning](const std::string& text) {
      if (text.empty()) return;
      if (warning.find(text) != std::string::npos) return;
      if (!warning.empty()) warning += " ";
      warning += text;
    };
    // A fault (missing or duplicate device, failed capture) is also kept apart as `problem`: the interface
    // shows only that on the source, and the plan's routing notes only where routing is chosen.
    std::string problem;
    const auto append_problem = [&](const std::string& text) {
      if (text.empty() || problem.find(text) != std::string::npos) return;
      if (!problem.empty()) problem += " ";
      problem += text;
      append_warning(text);
    };
    if (binding) append_problem(binding->warning);
    if (universal && i < audio_plan_.source_warnings.size())
      append_warning(audio_plan_.source_warnings[i]);

    MixerStateFacts facts;
    facts.enabled = universal && source.enabled;
    facts.muted = source.muted;
    facts.capturing = capturing;
    double level_db = static_cast<double>(kAudioMeterSilenceDb);
    bool available = false;
    bool failed = false;

    if (universal && (kind == "output" || kind == "input")) {
      const bool input = kind == "input";
      if (mixer_source_is_legacy_device(config_, i)) {
        available = input ? mic_ != nullptr : desktop_ != nullptr;
        failed = input ? mixer_mic_failed_ : mixer_desktop_failed_;
        level_db = input ? static_cast<double>(mic_last_db_.load(std::memory_order_relaxed))
                         : static_cast<double>(desktop_last_db_.load(std::memory_order_relaxed));
      } else {
        const MixerDeviceChannel* device = nullptr;
        for (const auto& ptr : mixer_devices_) {
          if (ptr && ptr->source_index == i && ptr->input == input) {
            device = ptr.get();
            break;
          }
        }
        if (device) {
          available = device->source != nullptr;
          failed = device->failed;
          level_db = static_cast<double>(device->level_db.load(std::memory_order_relaxed));
          append_problem(device->warning);
          if (failed) append_problem(device->error);
        }
      }
    } else if (universal && (kind == "app" || kind == "game")) {
      int slot = -1;
      if (source.enabled && manual_seen < kMixerActiveManualMax) slot = manual_seen++;
      if (slot >= 0 && static_cast<size_t>(slot) < app_channels_.size() && app_channels_[slot]) {
        const AppAudioChannel& channel = *app_channels_[slot];
        available = channel.source != nullptr && channel.connected.load();
        failed = channel.failed;
        level_db = static_cast<double>(channel.level_db.load(std::memory_order_relaxed));
      }
    } else if (universal && kind == "auto") {
      if (!auto_view_loaded) {
        auto_view = auto_audio_view();
        auto_view_loaded = true;
      }
      bool any_connected = false;
      bool any_failed = false;
      for (const AutoAudioLane& lane : auto_view.lanes) {
        if (lane.state == "connected") any_connected = true;
        if (lane.state == "failed") any_failed = true;
      }
      for (const auto& channel : auto_channels_) {
        if (!channel) continue;
        const float channel_db = channel->level_db.load(std::memory_order_relaxed);
        if (std::isfinite(channel_db)) level_db = std::max(level_db, static_cast<double>(channel_db));
        if (channel->failed) any_failed = true;
      }
      available = any_connected;
      failed = !any_connected && (auto_view.unsupported || any_failed || !auto_view.uncaptured.empty());
      if (failed || !auto_view.error.empty()) append_problem(auto_view.error);
    } else if (universal && kind == "desktop") {
      if (!process_loopback_supported()) {
        // Before Windows 10 2004 the Desktop group is the default output's capture.
        available = desktop_ != nullptr;
        failed = mixer_desktop_failed_;
        level_db = static_cast<double>(desktop_last_db_.load(std::memory_order_relaxed));
      } else {
        if (!auto_view_loaded) {
          auto_view = auto_audio_view();
          auto_view_loaded = true;
        }
        // The Desktop group is track 3, armed while the app pipeline runs. Its bus is a scene, which libobs does
        // not meter: the interface reads the apps' session peaks instead.
        bool any_connected = false, any_failed = false;
        for (const AutoAudioLane& lane : auto_view.lanes) {
          if (lane.track != 3) continue;
          if (lane.state == "connected") any_connected = true;
          if (lane.state == "failed") any_failed = true;
        }
        desktop_group_facts(auto_view.on, any_connected, any_failed, available, failed);
      }
    }
    facts.available = available;
    facts.failed = failed;
    if (!std::isfinite(level_db)) level_db = static_cast<double>(kAudioMeterSilenceDb);
    Json entry = Json::object();
    entry.set("id", Json(source.id));
    entry.set("level_db", Json(level_db));
    entry.set("state", Json(mixer_state_name(facts)));
    entry.set("warning", Json(warning));
    entry.set("problem", Json(problem));
    entry.set("track", Json(track));
    states.push(entry);
  }
  return states;
}

void ObsHost::release_app_audio() {
  for (size_t i = 0; i < app_channels_.size(); ++i) {
    obs_set_output_source(kAppAudioViewChannelBase + static_cast<uint32_t>(i), nullptr);
    release_app_channel(*app_channels_[i]);
  }
  app_channels_.clear();
}

namespace {
// One process-tree capture for automatic mode. The settings are the pid and a label; the source takes the
// whole tree below it, which is why the policy roots it at the topmost same-executable ancestor.
obs_source* create_auto_process_source(uint32_t pid, const std::string& name) {
  obs_data_t* settings = obs_data_create();
  obs_data_set_int(settings, kProcessAudioPidSetting, static_cast<long long>(pid));
  obs_data_set_string(settings, kProcessAudioLabelSetting, name.c_str());
  obs_source_t* source = obs_source_create(kProcessAudioSourceId, name.c_str(), settings, nullptr);
  obs_data_release(settings);
  return source;
}

std::string join_lane_names(const std::vector<std::string>& names) {
  std::string out;
  for (const std::string& name : names) {
    if (!out.empty()) out += " + ";
    out += name;
  }
  return out;
}

// A lane's process trees, with a one-tree plan (a lane built by hand in a test or by an older caller)
// read through its single pid.
std::vector<AutoAudioRoot> lane_roots(const AutoAudioLane& lane) {
  if (!lane.roots.empty()) return lane.roots;
  std::vector<AutoAudioRoot> roots;
  if (lane.pid != 0) roots.push_back(AutoAudioRoot{lane.pid, 0});
  return roots;
}

std::vector<AutoAudioRoot> app_roots(const AutoAudioApp& app) {
  if (!app.roots.empty()) return app.roots;
  std::vector<AutoAudioRoot> roots;
  if (app.pid != 0) roots.push_back(AutoAudioRoot{app.pid, 0});
  return roots;
}
}  // namespace

void ObsHost::set_auto_audio_sessions(const std::vector<AutoAudioSession>& sessions, uint64_t now_ms,
                                      const std::string& captured_game_exe) {
  auto_game_exe_ = captured_game_exe;
  configure_auto_audio(sessions, now_ms);
}

void ObsHost::configure_auto_audio(const std::vector<AutoAudioSession>& sessions, uint64_t now_ms) {
  if (!initialized_ || deep_idle_) {
    auto_sessions_ = sessions;
    return;
  }
  if (!auto_pipeline(config_)) {
    auto_sessions_ = sessions;
    release_auto_audio();
    return;
  }
  if (mixer_group_audio(config_) && !process_loopback_supported()) {
    auto_sessions_ = sessions;
    release_auto_audio();
    return;
  }
  // The process table is the expensive part of this pass (a Toolhelp walk and an OpenProcess for every
  // process). A stable session can acquire a new child without an event, so refresh at a coarse interval
  // while a session exists as well as when session identities change.
  if (auto_snapshot_due(sessions, auto_snapshot_for_, auto_snapshot_valid_, auto_processes_) ||
      (!sessions.empty() && auto_tree_refresh_due(now_ms, auto_snapshot_at_))) {
    auto_processes_ = auto_process_snapshot();
    auto_snapshot_for_ = auto_session_identities(sessions);
    auto_snapshot_valid_ = true;
    auto_snapshot_at_ = now_ms;
  }
  auto_sessions_ = sessions;
  AutoAudioInputs inputs;
  inputs.sessions = sessions;
  // Test only: BUFFRX_TEST_AUTO_ONLY=<text> plans capture for programs whose name holds <text>, so a private engine
  // records its fixtures and never the person's apps. Every session is still metered for the leak check.
  if (const char* only = std::getenv("BUFFRX_TEST_AUTO_ONLY"); only && *only) {
    std::string needle = only;
    std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::vector<AutoAudioSession> kept;
    for (const AutoAudioSession& session : sessions) {
      std::string exe = session.exe;
      std::transform(exe.begin(), exe.end(), exe.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (!session.system_sounds && exe.find(needle) != std::string::npos) kept.push_back(session);
    }
    inputs.sessions = std::move(kept);
  }
  inputs.processes = auto_processes_;
  inputs.now_ms = now_ms;
  inputs.grace_ms = 1500;
  inputs.game_exe = !auto_game_exe_.empty() ? auto_game_exe_
                                            : (game_target_.active ? game_target_.exe : std::string());
  // Group layout: the Desktop group source and Desktop members use their own controls; enabled extra output
  // devices record every program on their endpoints, so those programs are not process-captured twice.
  const bool group_mode = mixer_group_audio(config_);
  if (group_mode) {
    auto_device_endpoints_.clear();
    for (const MixerDeviceBinding& binding : mixer_device_bindings_) {
      if (!binding.device || binding.input) continue;
      if (binding.duplicate || binding.missing || binding.over_limit) continue;
      if (binding.source_index >= config_.audio_sources.size()) continue;
      if (!config_.audio_sources[binding.source_index].enabled) continue;
      const uint32_t mask = binding.source_index < audio_plan_.source_mixers.size()
                                ? audio_plan_.source_mixers[binding.source_index]
                                : 0u;
      if (mask != 0 && !binding.device_id.empty()) auto_device_endpoints_.push_back(binding.device_id);
    }
    inputs.prefs = config_.audio_app_prefs;
    inputs.group_layout = true;
    inputs.device_endpoints = auto_device_endpoints_;
    const auto device_tracks = group_device_track_owners(config_.audio_sources);
    inputs.group_game_track = !device_tracks[4];
    inputs.group_app_track = !device_tracks[5];
    inputs.extra_own_tracks = group_extra_own_tracks(config_);
    for (const MixerSource& source : config_.audio_sources) {
      if (mixer_kind_of(source) != "desktop") continue;
      inputs.desktop_on = source.enabled;
      if (source.enabled) {
        inputs.other_volume = source.volume;
        inputs.other_muted = source.muted;
      } else {
        inputs.other_volume = 1.0;
        inputs.other_muted = false;
      }
      break;
    }
  } else {
    // Enabled manual mixer apps and game are excluded from automatic capture, so the same program is
    // never recorded twice. The saved preference map is copied and never rewritten.
    inputs.prefs = mixer_auto_prefs(config_, inputs.game_exe, config_.audio_app_prefs);
    inputs.other_volume = config_.audio_other_volume;
    inputs.other_muted = config_.audio_other_muted;
  }
  auto_plan_ = plan_auto_audio(inputs, auto_lane_memory_);
  auto_plan_.on = true;
  audio_plan_ = plan_mixer_audio(config_, game_target_, auto_plan_.lanes);
  reconcile_auto_channels(auto_plan_);
  sync_spare_audio();
  auto_journal_.observe(auto_plan_, now_ms);
  auto_journal_at_ = now_ms;
  // The rolling window must cover the longest ring a clip can ask for; a manual recording's own summary
  // is never pruned (AutoJournal::output_names), so a long one keeps every name it carried.
  const uint64_t keep = std::max<uint64_t>(600000, static_cast<uint64_t>(std::max(1, config_.buffer_seconds)) * 1000 + 60000);
  auto_journal_.prune(now_ms, keep);
}

void ObsHost::release_auto_channel(AutoAudioChannel& channel) {
  const uint32_t view = kAutoAudioViewChannelBase + static_cast<uint32_t>(channel.track - 3);
  detach_meter(&channel.meter);
  channel.pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
  channel.level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
  if (channel.source) {
    obs_set_output_source(view, nullptr);
    obs_source_release(channel.source);
    channel.source = nullptr;
  }
  if (channel.scene) {
    obs_scene_release(channel.scene);
    channel.scene = nullptr;
  }
  for (auto& [pid, source] : channel.roots) {
    (void)pid;
    obs_source_release(source);
  }
  channel.roots.clear();
  channel.root_created.clear();
  channel.root_items.clear();
  channel.root_retry.clear();
  channel.key.clear();
  channel.exe.clear();
  channel.pid = 0;
  channel.failed = false;
  channel.error.clear();
}

void ObsHost::sync_spare_audio() {
  const bool wanted = mixer_group_audio(config_) && process_loopback_supported() && audio_plan_.spare_mixers != 0;
  if (!wanted) {
    release_spare_audio();
    return;
  }
  const uint64_t now = uptime_ms();
  // Windows leaves exactly one process tree out of a capture: the one excluded program when it can be that,
  // else BuffrX. A change of target makes the copy again, and the gap is journaled like any other.
  std::set<std::string> excluded;
  for (const auto& [key, pref] : config_.audio_app_prefs) {
    if (pref.excluded) excluded.insert(key);
  }
  // Test only: BUFFRX_TEST_SPARE_PID=<pid> makes the copy record that one process tree, so a private engine's
  // backup track holds a fixture and never the person's sound.
  const char* test_pid = std::getenv("BUFFRX_TEST_SPARE_PID");
  const long long spare_pid = test_pid && *test_pid ? std::atoll(test_pid) : 0;
  const uint32_t left_out = spare_pid > 0 ? 0 : auto_spare_leave_out(auto_processes_, excluded, process_id());
  if (spare_ && left_out != spare_left_out_) {
    obs_set_output_source(kSpareViewChannel, nullptr);
    obs_source_release(spare_);
    spare_ = nullptr;
    spare_tries_ = 0;
  }
  const auto stamp = [&](uint64_t now_ms) {
    if (spare_ && process_audio_state(spare_).ready) spare_last_ready_ms_ = now_ms;
    else leak_journal_.add(LeakKind::unavailable, "", spare_last_ready_ms_, now_ms);
  };
  bool recreating = false;
  if (spare_) {
    const ProcessAudioState state = process_audio_state(spare_);
    if (state.ready) {
      spare_tries_ = 0;
      spare_last_try_ms_ = 0;
    } else if (auto_capture_retry_due(state.failed, state.permanent, spare_tries_, now, spare_last_try_ms_)) {
      if (spare_tries_ == 0)
        BX_LOG_NOTE("the spare audio copy failed (%s); it is made again until it works", state.error.c_str());
      ++spare_tries_;
      spare_last_try_ms_ = now;
      obs_set_output_source(kSpareViewChannel, nullptr);
      obs_source_release(spare_);
      spare_ = nullptr;
      recreating = true;
    }
  }
  if (spare_) {
    obs_source_set_audio_mixers(spare_, audio_plan_.spare_mixers);
    stamp(now);
    return;
  }
  if (!recreating && spare_tries_ > 0 &&
      !auto_capture_retry_due(true, false, spare_tries_, now, spare_last_try_ms_)) {
    stamp(now);
    return;
  }
  obs_data_t* settings = obs_data_create();
  obs_data_set_int(settings, kProcessAudioPidSetting,
                   spare_pid > 0 ? spare_pid
                                 : static_cast<long long>(left_out ? left_out : process_id()));
  spare_left_out_ = left_out;
  obs_data_set_string(settings, kProcessAudioLabelSetting, "BuffrX Spare");
  obs_data_set_bool(settings, kProcessAudioExcludeSetting, spare_pid <= 0);
  obs_source* source = obs_source_create(kProcessAudioSourceId, "BuffrX Spare", settings, nullptr);
  obs_data_release(settings);
  if (!source) {
    if (spare_tries_ == 0)
      BX_LOG_NOTE("the spare audio copy could not be created; it is made again until it works");
    ++spare_tries_;
    spare_last_try_ms_ = now;
    stamp(now);
    return;
  }
  obs_source_set_volume(source, 1.0f);
  obs_source_set_muted(source, spare_mute_.muted(now));
  obs_source_set_audio_mixers(source, audio_plan_.spare_mixers);
  obs_set_output_source(kSpareViewChannel, source);
  spare_ = source;
  stamp(now);
}

void ObsHost::release_spare_audio() {
  if (spare_) {
    obs_set_output_source(kSpareViewChannel, nullptr);
    obs_source_release(spare_);
    spare_ = nullptr;
  }
  spare_tries_ = 0;
  spare_last_try_ms_ = 0;
}

void ObsHost::release_auto_audio() {
  for (auto& channel : auto_channels_) {
    if (channel) release_auto_channel(*channel);
  }
  auto_channels_.clear();
  release_spare_audio();
  auto_device_endpoints_.clear();
  auto_plan_ = AutoAudioPlan{};
  audio_plan_ = plan_mixer_audio(config_, game_target_, {});
}

void ObsHost::stop_auto_audio() {
  auto_sessions_.clear();
  auto_snapshot_valid_ = false;
  release_auto_audio();
}

void ObsHost::sync_auto_bus(AutoAudioChannel& channel, const std::string& key, const std::string& exe,
                            const std::string& name, const std::vector<AutoBusRoot>& roots, double bus_volume,
                            bool bus_muted, uint32_t mixers) {
  if (!channel.key.empty() && channel.key != key) release_auto_channel(channel);
  channel.key = key;
  channel.exe = exe;
  channel.failed = false;
  channel.error.clear();

  // A scene exists even for a single tree, so growing or shrinking the bus never requires replacing
  // its output or its unaffected process clients. The view owns a reference while it is connected.
  if (!channel.scene) {
    channel.scene = obs_scene_create_private(("BuffrX " + name).c_str());
    if (!channel.scene) {
      channel.failed = true;
      channel.error = "the lane's mixer could not be created";
      return;
    }
    channel.source = obs_source_get_ref(obs_scene_get_source(channel.scene));
    obs_source_set_volume(channel.source, static_cast<float>(auto_volume(bus_volume)));
    obs_source_set_muted(channel.source, bus_muted);
    obs_source_set_audio_mixers(channel.source, mixers);
    if (audio_metering_) {
      channel.pending_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
      channel.level_db.store(kAudioMeterSilenceDb, std::memory_order_relaxed);
      attach_meter(channel.source, &channel.meter, &channel.pending_db);
    }
    obs_set_output_source(kAutoAudioViewChannelBase + static_cast<uint32_t>(channel.track - 3), channel.source);
  }

  for (auto it = channel.roots.begin(); it != channel.roots.end();) {
    const uint32_t pid = it->first;
    const auto created = channel.root_created.find(pid);
    const AutoAudioRoot existing{pid, created == channel.root_created.end() ? 0 : created->second};
    const auto wanted = std::find_if(roots.begin(), roots.end(), [&](const AutoBusRoot& item) {
      return auto_root_retain(existing, item.root);
    });
    bool drop = wanted == roots.end();
    if (!drop) {
      // Remember a later known identity, so a subsequent PID reuse is detectable.
      if (existing.created_ms == 0 && wanted->root.created_ms != 0)
        channel.root_created[pid] = wanted->root.created_ms;
      // A capture that gave up on a passing fault (a device switch, a wake) is made again, with a growing wait. It used to
      // stay failed, and silent, until the program or the lane changed.
      const ProcessAudioState state = process_audio_state(it->second);
      AutoAudioChannel::RootRetry& retry = channel.root_retry[pid];
      const uint64_t now = uptime_ms();
      if (state.ready) {
        if (retry.tries > 0) BX_LOG_NOTE("automatic audio for %s is back after %d tries", exe.c_str(), retry.tries);
        retry = {};
      } else if (auto_capture_retry_due(state.failed, state.permanent, retry.tries, now, retry.last_ms)) {
        // Said at the first try only: a lane that stays down for minutes retries every 24 s and must not fill the log.
        if (retry.tries == 0) BX_LOG_NOTE("automatic audio for %s failed (%s); it is made again until it works", exe.c_str(), state.error.c_str());
        ++retry.tries;
        retry.last_ms = now;
        drop = true;  // the loop below makes it again: the root is still wanted
      }
    }
    if (!drop) {
      ++it;
      continue;
    }
    const auto item = channel.root_items.find(pid);
    if (item != channel.root_items.end()) {
      obs_sceneitem_remove(item->second);
      channel.root_items.erase(item);
    }
    obs_source_release(it->second);
    channel.root_created.erase(pid);
    if (wanted == roots.end()) channel.root_retry.erase(pid);  // a root the plan dropped keeps no history
    it = channel.roots.erase(it);
  }

  for (const AutoBusRoot& wanted : roots) {
    auto found = channel.roots.find(wanted.root.pid);
    if (found == channel.roots.end()) {
      obs_source* source = create_auto_process_source(wanted.root.pid, "BuffrX " + name);
      if (!source) {
        channel.failed = true;
        channel.error = "process audio could not be created";
        BX_LOG_WARN("automatic audio for %s could not be created (pid %u)", exe.c_str(), wanted.root.pid);
        continue;
      }
      // Set controls before joining the live scene: an excluded level must never briefly sound at unity.
      obs_source_set_volume(source, static_cast<float>(auto_volume(wanted.volume)));
      obs_source_set_muted(source, wanted.muted);
      obs_source_set_audio_mixers(source, mixers);
      obs_scene_item* item = obs_scene_add(channel.scene, source);
      if (!item) {
        obs_source_release(source);
        channel.failed = true;
        channel.error = "process audio could not be added to the lane";
        continue;
      }
      channel.roots[wanted.root.pid] = source;
      channel.root_created[wanted.root.pid] = wanted.root.created_ms;
      channel.root_items[wanted.root.pid] = item;
      found = channel.roots.find(wanted.root.pid);
    }
    obs_source_set_volume(found->second, static_cast<float>(auto_volume(wanted.volume)));
    obs_source_set_muted(found->second, wanted.muted);
    obs_source_set_audio_mixers(found->second, mixers);
  }
  obs_source_set_volume(channel.source, static_cast<float>(auto_volume(bus_volume)));
  obs_source_set_muted(channel.source, bus_muted);
  obs_source_set_audio_mixers(channel.source, mixers);
}

void ObsHost::reconcile_auto_channels(const AutoAudioPlan& plan) {
  while (auto_channels_.size() < kAutoLaneMax) {
    auto channel = std::make_unique<AutoAudioChannel>();
    channel->track = 3 + static_cast<int>(auto_channels_.size());
    auto_channels_.push_back(std::move(channel));
  }
  std::map<int, const AutoAudioLane*> lanes;
  for (const AutoAudioLane& lane : plan.lanes) lanes[lane.track] = &lane;
  const bool group_mode = mixer_group_audio(config_);

  // The automatic group's own volume/mute is applied once on each lane's bus, never multiplied into
  // every member capture (Other audio's own group controls already sit in each member's plan value).
  double group_volume = 1.0;
  bool group_muted = false;
  const bool has_group = mixer_auto_group_controls(config_, group_volume, group_muted);
  const double group_gain = group_mode ? 1.0 : (has_group ? auto_volume(group_volume) : 1.0);
  const bool group_mute = group_mode ? false : (has_group && group_muted);
  const auto lane_mixers = [this](int track) -> uint32_t {
    const int index = track - 3;
    if (index < 0 || index >= static_cast<int>(kAutoLaneMax)) return 0;
    const uint32_t mask = audio_plan_.auto_mixers[index];
    if (mask != 0) return mask;
    // Legacy automatic mode's plan predates mixer auto masks; keep its old bit for a non-mixer config.
    if (!config_.mixer_enabled) return (1u << 0) | (1u << (track - 1));
    return 0;
  };

  for (int track = 3; track <= kMaxAudioTracks; ++track) {
    if (track == 6) continue;
    const size_t channel_index = static_cast<size_t>(track - 3);
    if (channel_index >= auto_channels_.size()) continue;
    AutoAudioChannel& channel = *auto_channels_[channel_index];
    const auto found = lanes.find(track);
    const AutoAudioLane* lane = found == lanes.end() ? nullptr : found->second;
    const uint32_t mixers = lane_mixers(track);
    if (lane && lane->other) {
      std::vector<AutoBusRoot> wanted;
      for (const AutoAudioApp& app : lane->apps) {
        for (const AutoAudioRoot& root : app_roots(app)) {
          wanted.push_back(AutoBusRoot{root, auto_volume(app.volume), app.muted});
        }
      }
      if (wanted.empty() || mixers == 0) {
        if (channel.source || !channel.key.empty()) release_auto_channel(channel);
        continue;
      }
      if (group_mode) {
        sync_auto_bus(channel, "desktop", std::string(), lane->name, wanted, lane->volume, lane->muted, mixers);
      } else {
        sync_auto_bus(channel, "other", std::string(), lane->name, wanted, group_gain, group_mute, mixers);
      }
      channel.pid = wanted.front().root.pid;
      continue;
    }
    const std::vector<AutoAudioRoot> roots = lane ? lane_roots(*lane) : std::vector<AutoAudioRoot>();
    if (!lane || lane->exe.empty() || roots.empty() || mixers == 0) {
      if (channel.source || !channel.key.empty()) release_auto_channel(channel);
      continue;
    }
    std::vector<AutoBusRoot> wanted;
    wanted.reserve(roots.size());
    for (const AutoAudioRoot& root : roots) wanted.push_back(AutoBusRoot{root, 1.0, false});
    sync_auto_bus(channel, auto_pref_key(lane->exe), lane->exe, lane->name, wanted,
                  auto_volume(lane->volume) * group_gain, lane->muted || group_mute, mixers);
    channel.pid = lane->pid;
  }

  AutoAudioChannel& other = *auto_channels_[3];
  if (group_mode) {
    release_auto_channel(other);
    return;
  }

  // Track 6: one private scene mixes every remaining program through a single output channel. A process
  // capture of its own for each member would exhaust libobs's finite view channels at about sixty
  // programs; this way any number of them share the one bus and the one encoder.
  const auto found = lanes.find(6);
  const AutoAudioLane* lane = found == lanes.end() ? nullptr : found->second;
  const uint32_t other_mixers = lane_mixers(6);
  if (!lane || lane->apps.empty() || other_mixers == 0) {
    if (other.source || !other.key.empty()) release_auto_channel(other);
    return;
  }
  std::vector<AutoBusRoot> wanted;
  for (const AutoAudioApp& app : lane->apps) {
    for (const AutoAudioRoot& root : app_roots(app)) {
      wanted.push_back(AutoBusRoot{root, auto_volume(app.volume), app.muted});
    }
  }
  if (wanted.empty()) {
    if (other.source || !other.key.empty()) release_auto_channel(other);
    return;
  }
  // The Other group's own gain and mute are already in each member's effective level (audio_auto.h), so
  // the bus carries only the automatic group's once-per-group controls.
  sync_auto_bus(other, "other", std::string(), "Other audio", wanted, group_gain, group_mute, other_mixers);
  other.pid = wanted.front().root.pid;
}

ObsHost::AutoAudioView ObsHost::auto_audio_view() const {
  AutoAudioView view;
  view.on = auto_pipeline(config_);
  view.lanes = auto_plan_.lanes;
  view.group = mixer_group_audio(config_);
  view.removed = auto_plan_.removed;
  if (view.group && !process_loopback_supported()) {
    view.unsupported = true;
    view.error = "App tracks need Windows 10 version 2004 or later. The whole desktop is recorded.";
  }
  // A tree that was refused (audio_auto.h) is reported before any capture failure: it is a decision, not
  // a fault, and the panel's error line must not turn it into one.
  view.uncaptured = auto_plan_.uncaptured;
  auto& channels = const_cast<std::vector<std::unique_ptr<AutoAudioChannel>>&>(auto_channels_);
  // One bus mixes several process trees: the row's state is the aggregate of the trees under it.
  const auto aggregate = [&](AutoAudioChannel& channel, const std::vector<AutoAudioRoot>& roots, int& ready,
                             int& failed, std::string& error) {
    for (const AutoAudioRoot& root : roots) {
      const auto found = channel.roots.find(root.pid);
      if (found == channel.roots.end()) {
        ++failed;
        if (error.empty()) error = channel.error.empty() ? "process audio could not be created" : channel.error;
        continue;
      }
      const ProcessAudioState state = process_audio_state(found->second);
      if (state.failed) {
        ++failed;
        if (error.empty()) error = state.error;
      } else if (state.ready) {
        ++ready;
      }
    }
  };
  for (AutoAudioLane& lane : view.lanes) {
    if (lane.track < 3 || lane.track > kMaxAudioTracks) continue;
    const int index = lane.track - 3;
    if (index >= static_cast<int>(channels.size()) || !channels[static_cast<size_t>(index)]) continue;
    AutoAudioChannel& channel = *channels[static_cast<size_t>(index)];
    if (lane.other) {
      int ready = 0, failed = 0;
      bool any_capturable = false;
      for (AutoAudioApp& app : lane.apps) {
        const std::vector<AutoAudioRoot> roots = app_roots(app);
        if (!app.capturable || roots.empty()) {
          if (app.state == "connected") ++ready;
          continue;
        }
        any_capturable = true;
        int app_ready = 0, app_failed = 0;
        std::string error;
        aggregate(channel, roots, app_ready, app_failed, error);
        app.state = app_failed == static_cast<int>(roots.size())
                        ? "failed"
                        : app_ready > 0 ? "connected" : "waiting";
        if (app_failed > 0) {
          if (app.state == "failed") ++failed;
          view.uncaptured.push_back(AutoAudioUncaptured{app.exe, app.name, "failed", error});
          view.unsupported = view.unsupported || auto_error_is_unsupported(error);
          view.error = view.error.empty() ? error : view.error;
        }
        if (app.state == "connected") ++ready;
      }
      if (any_capturable) {
        lane.state = failed == static_cast<int>(lane.apps.size()) && failed > 0 ? "failed"
                     : ready > 0 ? "connected"
                                 : "waiting";
      }
      if (!view.error.empty() && view.uncaptured.empty()) view.error = channel.error;
      continue;
    }
    if (lane.track > 5) continue;
    if (channel.source) {
      int ready = 0, failed = 0;
      std::string error;
      aggregate(channel, lane_roots(lane), ready, failed, error);
      const int total = static_cast<int>(lane_roots(lane).size());
      lane.state = total > 0 && failed == total ? "failed" : ready > 0 ? "connected" : "waiting";
      if (!lane.apps.empty()) lane.apps[0].state = lane.state;
      if (failed > 0) {
        view.uncaptured.push_back(AutoAudioUncaptured{lane.exe, lane.name, "failed", error});
        view.unsupported = view.unsupported || auto_error_is_unsupported(error);
        view.error = view.error.empty() ? error : view.error;
      }
    } else if (channel.failed) {
      lane.state = "failed";
      if (!lane.apps.empty()) lane.apps[0].state = lane.state;
      view.uncaptured.push_back(AutoAudioUncaptured{lane.exe, lane.name, "failed", channel.error});
    }
  }
  for (const auto& channel : channels) {
    if (!channel) continue;
    view.sources += static_cast<int>(channel->roots.size());
  }
  if (spare_) {
    const ProcessAudioState state = process_audio_state(spare_);
    view.spare_state = state.ready ? "ready" : state.failed ? "failed" : "waiting";
    view.spare_error = state.error;
  }
  if (view.unsupported && view.error.empty()) view.error = "process audio is not supported here";
  return view;
}

bool ObsHost::spare_ready() const {
  return spare_ != nullptr && process_audio_state(spare_).ready;
}

AudibleFacts ObsHost::audible_facts(const AutoAudioSession& session,
                                    const std::map<uint32_t, AutoProcessNode>& nodes) const {
  AudibleFacts facts;
  const std::string& exe = session.exe;
  const std::string key = session.system_sounds ? std::string(kWindowsSoundsKey) : auto_pref_key(exe);

  // Only the engine itself: its loopback captures are listed as sessions metering what they read. Its players
  // (editor, clip page) stay own and block, as decided.
  facts.self = session.pid != 0 && session.pid == process_id();
  facts.own = auto_own_executable(exe);
  if (!facts.own && session.pid != 0) {
    const auto node = nodes.find(session.pid);
    if (node != nodes.end()) facts.own = auto_own_process(node->second, nodes);
  }
  facts.router = audio_target_kind(exe) == AudioTargetKind::virtual_mixer;
  const auto pref = config_.audio_app_prefs.find(key);
  facts.removed = pref != config_.audio_app_prefs.end() && pref->second.excluded;

  const AutoAudioApp* planned_app = nullptr;
  const AutoAudioLane* planned_lane = nullptr;
  for (const AutoAudioLane& lane : auto_plan_.lanes) {
    for (const AutoAudioApp& app : lane.apps) {
      if (app.key != key) continue;
      planned_app = &app;
      planned_lane = &lane;
      break;
    }
    if (planned_app) break;
  }
  const bool device_recorded =
      !session.endpoint_id.empty() &&
      std::find(auto_device_endpoints_.begin(), auto_device_endpoints_.end(), session.endpoint_id) !=
          auto_device_endpoints_.end();
  // The copy that leaves this program out never carried it: nothing was missed and nothing has to be muted.
  facts.left_out = spare_left_out_ != 0 && facts.removed && spare_ready() &&
                   auto_pid_in_tree(nodes, spare_left_out_, session.pid);
  facts.captured = device_recorded;
  facts.muted = device_recorded && mixer_output_muted(config_.audio_sources, mixer_device_bindings_, session.endpoint_id);
  if (planned_app && planned_lane) {
    facts.muted = facts.muted || planned_app->muted || planned_lane->muted;
    if (!facts.muted && planned_lane->track == 3) {
      const MixerSource* desktop = nullptr;
      for (const MixerSource& source : config_.audio_sources) {
        if (mixer_kind_of(source) != "desktop") continue;
        desktop = &source;
        break;
      }
      if (!desktop || !desktop->enabled || desktop->muted) facts.muted = true;
    }
    if (!facts.captured && planned_app->capturable && !planned_app->roots.empty()) {
      const int index = planned_lane->track - 3;
      if (index >= 0 && index < static_cast<int>(kAutoLaneMax) && index < static_cast<int>(auto_channels_.size()) &&
          auto_channels_[static_cast<size_t>(index)] &&
          auto_channels_[static_cast<size_t>(index)]->source && audio_plan_.auto_mixers[index] != 0) {
        const AutoAudioChannel& channel = *auto_channels_[static_cast<size_t>(index)];
        bool ready = true;
        uint64_t last_sound = 0;
        for (const AutoAudioRoot& root : planned_app->roots) {
          const auto found = channel.roots.find(root.pid);
          const ProcessAudioState state =
              found == channel.roots.end() ? ProcessAudioState{} : process_audio_state(found->second);
          if (!state.ready) {
            ready = false;
            break;
          }
          last_sound = std::max(last_sound, state.last_sound_ms);
        }
        facts.captured = ready;
        facts.stale = ready && uptime_ms() > last_sound + StaleHeard::kSustainMs;
      }
    }
  }
  return facts;
}

std::vector<std::string> ObsHost::metered_session_keys() const {
  std::vector<std::string> keys;
  if (!mixer_group_audio(config_) || !auto_plan_.on) return keys;
  bool desktop_enabled = false;
  for (const MixerSource& source : config_.audio_sources) {
    if (mixer_kind_of(source) == "desktop" && source.enabled) {
      desktop_enabled = true;
      break;
    }
  }
  if (!desktop_enabled) return keys;
  std::map<uint32_t, AutoProcessNode> nodes;
  for (const AutoProcessNode& node : auto_processes_) nodes[node.pid] = node;
  for (const AutoAudioSession& session : auto_sessions_) {
    if (!session.active) continue;
    const AudibleFacts facts = audible_facts(session, nodes);
    // A capture with no sound is metered too: only the meter can say whether the program is making any.
    if (classify_audible(facts).has_value() || facts.stale) keys.push_back(session.key);
  }
  return keys;
}

void ObsHost::note_audible_spans(const std::vector<AudibleSpan>& spans) {
  if (!mixer_group_audio(config_)) return;
  std::map<uint32_t, AutoProcessNode> nodes;
  for (const AutoProcessNode& node : auto_processes_) nodes[node.pid] = node;
  for (const AudibleSpan& span : spans) {
    const AutoAudioSession* found_session = nullptr;
    for (const AutoAudioSession& session : auto_sessions_) {
      if (session.key != span.key) continue;
      found_session = &session;
      break;
    }
    AutoAudioSession fallback;
    const AutoAudioSession* session = found_session;
    if (!session) {
      fallback.key = span.key;
      fallback.pid = span.pid;
      fallback.exe = span.exe;
      fallback.system_sounds = span.system_sounds;
      fallback.active = true;
      session = &fallback;
    }
    const AudibleFacts facts = audible_facts(*session, nodes);
    auto kind = classify_audible(facts);
    uint64_t heard_from = span.start_ms;
    // Ready but silent while the program is heard: the recording of it is broken, so it was missed.
    if (!kind && facts.captured && facts.stale && !span.turned_down) {
      if (const auto from = stale_heard_.note(span.key, span.start_ms, span.end_ms)) {
        kind = LeakKind::leak;
        heard_from = *from;
      }
    } else {
      stale_heard_.cleared(span.key);
    }
    if (!kind) continue;
    std::string name;
    if (session->system_sounds)
      name = kWindowsSoundsLabel;
    else if (facts.own)
      name = "BuffrX";
    else
      name = auto_display_name(session->exe);
    leak_journal_.add(*kind, name, heard_from, span.end_ms);
    // A test keeps the copy open (BUFFRX_TEST_NO_SPARE_MUTE) to prove the chunk overwrite on its own.
    static const bool mute_off = std::getenv("BUFFRX_TEST_NO_SPARE_MUTE") != nullptr;
    if (*kind == LeakKind::blocked && !mute_off) {
      spare_mute_.heard(span.end_ms);
      // Muted until the hold ends: the copy has nothing to restore over this stretch.
      leak_journal_.add(LeakKind::unavailable, "", span.start_ms, span.end_ms + SpareMute::kHoldMs);
    }
  }
  // A copy that no longer leaves BuffrX out would record BuffrX's own notice sounds: muted while one plays.
  const auto [chime_start, chime_end] = own_sound_window();
  if (spare_left_out_ != 0 && chime_end > chime_journaled_ms_) {
    chime_journaled_ms_ = chime_end;
    spare_mute_.heard(chime_end);
    leak_journal_.add(LeakKind::unavailable, "", chime_start, chime_end + SpareMute::kHoldMs);
  }
  if (spare_) {
    const uint64_t now = uptime_ms();
    const bool muted = spare_mute_.muted(now);
    obs_source_set_muted(spare_, muted);
    // A late pass unmutes late: everything since the last muted pass is noted, so no save splices silence in.
    if (spare_muted_at_ms_ != 0) leak_journal_.add(LeakKind::unavailable, "", spare_muted_at_ms_, now);
    spare_muted_at_ms_ = muted ? now : 0;
  }
  // The rolling window must cover the longest ring a clip can ask for, as the automatic journal does.
  // A manual recording decides over its whole span when it stops, so keep back to its start while it runs.
  const uint64_t now64 = uptime_ms();
  uint64_t keep = std::max<uint64_t>(600000, static_cast<uint64_t>(std::max(1, config_.buffer_seconds)) * 1000 + 60000);
  if (manual_recording_ && (manual_started_ms_ != 0 || manual_opened_ms_ != 0)) {
    const uint64_t start64 = auto_tick64(manual_started_ms_ != 0 ? manual_started_ms_ : manual_opened_ms_, now64);
    if (now64 > start64) keep = std::max(keep, now64 - start64);
  }
  leak_journal_.prune(now64, keep);
}

AudioRoutingPlan ObsHost::audio_plan_for_span(uint64_t start_ms, uint64_t end_ms, bool whole_output) const {
  AudioRoutingPlan plan = audio_plan_;
  if (!auto_pipeline(config_)) return plan;
  if (config_.mixer_enabled) {
    // The universal planner already owns track identities, source ids and roles (including an
    // isolated-only track kept out of the main mix). The journal may only rename a dedicated
    // automatic bus whose lane mask is live; every other track and track 1 stay exactly as planned.
    const auto lane_names_for = [&](int track) {
      return whole_output ? auto_journal_.output_names(track) : auto_journal_.names_in_span(track, start_ms, end_ms);
    };
    std::vector<std::vector<std::string>> lane_names(kAutoLaneMax);
    for (int lane = 0; lane < static_cast<int>(kAutoLaneMax); ++lane) {
      if (plan.auto_mixers[lane] == 0) continue;
      lane_names[static_cast<size_t>(lane)] = lane_names_for(lane + 3);
    }
    mixer_apply_auto_span_names(plan, lane_names);
    if (mixer_has_desktop_group(config_)) {
      std::vector<std::vector<std::string>> more;  // apps kept apart past track 6 (Linux)
      for (int track = 7; track <= plan.track_count; ++track) more.push_back(lane_names_for(track));
      mixer_apply_group_span_names(plan, lane_names_for(4), lane_names_for(5), more);
    }
    return plan;
  }
  for (AudioTrackInfo& track : plan.tracks) {
    if (track.track < 3) continue;
    std::vector<std::string> names =
        whole_output ? auto_journal_.output_names(track.track)
                     : auto_journal_.names_in_span(track.track, start_ms, end_ms);
    if (names.empty()) continue;
    // A lane that was occupied during the span carries its bus even when the program has since left. The
    // mix must name every bus that holds sound in the file, or the editor would call a recording complete
    // while some of its mix has no stem of its own.
    track.sources = {auto_bus_source(track.track)};
    track.role = track.track == 6 ? "combined" : "application";
    track.title = track.track == 6 ? "BuffrX Other audio" : "BuffrX " + join_lane_names(names);
  }
  // Track 1 is the exact union of the buses that are present in the span, plus the microphone. This is
  // what makes read_audio_layout's complete test hold for a file whose lane changed occupants.
  if (!plan.tracks.empty()) {
    std::vector<std::string> mix;
    if (config_.mic_enabled) mix.push_back("microphone");
    for (size_t index = 1; index < plan.tracks.size(); ++index) {
      for (const std::string& source : plan.tracks[index].sources) mix.push_back(source);
    }
    plan.tracks[0].sources = std::move(mix);
  }
  return plan;
}

void ObsHost::apply_mic_filters(const Config& config) {
  if (!mic_) {
    if (mic_noise_suppress_) { obs_source_release(mic_noise_suppress_); mic_noise_suppress_ = nullptr; }
    if (mic_noise_gate_) { obs_source_release(mic_noise_gate_); mic_noise_gate_ = nullptr; }
    if (mic_limiter_) { obs_source_release(mic_limiter_); mic_limiter_ = nullptr; }
    return;
  }
  if (config.mic_noise_suppress) {
    if (!mic_noise_suppress_) {
      obs_data_t* s = obs_data_create();
      // Set, not defaulted: the filter's own defaults run at create and would replace a default of ours. RNNoise is the voice
      // model (48 kHz only, which is the engine's rate); Speex, the other method, is a plain spectral subtractor.
      // Measured 2026-11-14 on a test file through BUFFRX_TEST_MIC_FILE: fan-like noise 0.052 -> 0.000 peak (Speex: 0.013);
      // flat white hiss is RNNoise's weak case (about 1 dB), where Speex took 24 dB. Fans and hum are what mics pick up.
      obs_data_set_string(s, "method", "rnnoise");
      mic_noise_suppress_ = obs_source_create("noise_suppress_filter", "BuffrX mic noise suppress", s, nullptr);
      obs_data_release(s);
      if (mic_noise_suppress_) obs_source_filter_add(mic_, mic_noise_suppress_);
      else BX_LOG_WARN("noise suppress filter could not be created");
    }
  } else if (mic_noise_suppress_) {
    obs_source_filter_remove(mic_, mic_noise_suppress_);
    obs_source_release(mic_noise_suppress_);
    mic_noise_suppress_ = nullptr;
  }
  if (bx::mixer_legacy_noise_gate(config)) {
    if (!mic_noise_gate_) {
      obs_data_t* s = obs_data_create();
      obs_data_set_default_double(s, "open_threshold", -26.0);
      obs_data_set_default_double(s, "close_threshold", -32.0);
      obs_data_set_default_int(s, "attack_time", 25);
      obs_data_set_default_int(s, "hold_time", 200);
      obs_data_set_default_int(s, "release_time", 150);
      mic_noise_gate_ = obs_source_create("noise_gate_filter", "BuffrX mic noise gate", s, nullptr);
      obs_data_release(s);
      if (mic_noise_gate_) obs_source_filter_add(mic_, mic_noise_gate_);
      else BX_LOG_WARN("noise gate filter could not be created");
    }
  } else if (mic_noise_gate_) {
    obs_source_filter_remove(mic_, mic_noise_gate_);
    obs_source_release(mic_noise_gate_);
    mic_noise_gate_ = nullptr;
  }
  // After the noise filters: a limiter only catches what they leave, including a sudden shout.
  if (config.mic_limiter) {
    if (!mic_limiter_) {
      obs_data_t* s = obs_data_create();
      obs_data_set_double(s, "threshold", -1.0);
      obs_data_set_int(s, "release_time", 60);
      mic_limiter_ = obs_source_create("limiter_filter", "BuffrX mic limiter", s, nullptr);
      obs_data_release(s);
      if (mic_limiter_) obs_source_filter_add(mic_, mic_limiter_);
      else BX_LOG_WARN("mic limiter could not be created");
    }
  } else if (mic_limiter_) {
    obs_source_filter_remove(mic_, mic_limiter_);
    obs_source_release(mic_limiter_);
    mic_limiter_ = nullptr;
  }
  if (mic_limiter_) obs_source_filter_set_order(mic_, mic_limiter_, OBS_ORDER_MOVE_BOTTOM);
  // Mono is a source flag, not a filter: keep every other flag the device already has.
  const uint32_t flags = obs_source_get_flags(mic_);
  const uint32_t wanted = config.mic_mono ? (flags | OBS_SOURCE_FLAG_FORCE_MONO)
                                          : (flags & ~static_cast<uint32_t>(OBS_SOURCE_FLAG_FORCE_MONO));
  if (wanted != flags) obs_source_set_flags(mic_, wanted);
}

EncoderTraits ObsHost::encoder_traits() const {
  // obs-nvenc registers its AV1 encoders only when the driver's own probe says the GPU can encode AV1 (nvenc.c register_encoders,
  // is_codec_supported(CODEC_AV1)), and only Ada and newer can. So a registered NVENC H.264 without NVENC AV1 is Pascal, Turing or Ampere.
  bool nvenc = false;
  bool nvenc_av1 = false;
  for (size_t index = 0;; ++index) {
    const char* id = nullptr;
    if (!obs_enum_encoder_types(index, &id) || !id) break;
    const std::string name = id;
    if (name.find("nvenc") == std::string::npos) continue;
    nvenc = true;
    if (name.find("av1") != std::string::npos) nvenc_av1 = true;
  }
  EncoderTraits traits;
  traits.nvenc_pre_ada = nvenc && !nvenc_av1;
#ifndef _WIN32
  traits.x264_stands_in = config_.encoder != "software";
#endif
  return traits;
}

std::vector<std::string> ObsHost::registered_encoders() const {
  std::vector<std::string> available;
  for (size_t index = 0;; ++index) {
    const char* id = nullptr;
    if (!obs_enum_encoder_types(index, &id) || !id) break;
    if (obs_get_encoder_type(id) != OBS_ENCODER_VIDEO) continue;
    // Skip OBS deprecated compatibility wrappers (jim_nvenc, obs_nvenc_*_cuda, obs_qsv11) which use legacy
    // properties; keep OBS_ENCODER_CAP_INTERNAL so modern *_soft and non-texture VA-API encoders stay available.
    if ((obs_get_encoder_caps(id) & OBS_ENCODER_CAP_DEPRECATED) != 0) continue;
    available.emplace_back(id);
  }
#ifndef _WIN32
  available = without_dead_quick_sync(available);
#endif
  return available;
}

std::vector<std::string> ObsHost::choose_encoder_ids(const Config& config) const {
  // Which encoder to prefer is a decision about settings and names, so it lives in encoder_choice.cpp where
  // it is checked without libobs. All this owns is the list libobs reports.
  return encoder_candidates(registered_encoders(), config.codec, config.encoder, render_vendor());
}

// The vendor of the card libobs draws on, empty when it is not known or not one of the three. Read once per card: it is asked on
// every tick while a wide picture is recorded, and listing the adapters is not free.
std::string ObsHost::render_vendor() const {
  if (test_encoders_active()) return "amd";
  const GpuLuid actual{video_adapter_luid_low_, video_adapter_luid_high_, video_adapter_luid_known_};
  if (!actual.known) return std::string();
  if (same_gpu_luid(render_vendor_for_, actual)) return render_vendor_;
  render_vendor_.clear();
  for (const GpuAdapterInfo& adapter : gpu_adapters()) {
    if (!same_gpu_luid(adapter.luid, actual)) continue;
    const std::string vendor = gpu_vendor_from_id(adapter.vendor_id);
    if (vendor == "nvidia" || vendor == "amd" || vendor == "intel") render_vendor_ = vendor;
    break;
  }
  render_vendor_for_ = actual;
  return render_vendor_;
}

// The hardware encoders that would be tried for `codec`: the chosen vendor's, else any, and only the best vendor's of those.
std::vector<std::string> ObsHost::hardware_ids(const Config& config, const std::string& codec) const {
  Config ask = config;
  ask.codec = codec;
  std::vector<std::string> ids = choose_encoder_ids(ask);
  if (ids.empty() && ask.encoder != "auto") {
    ask.encoder = "auto";
    ids = choose_encoder_ids(ask);
  }
  const std::string vendor = ids.empty() ? std::string() : buffrx::encoder_vendor_of(ids.front());
  ids.erase(std::remove_if(ids.begin(), ids.end(),
                           [&](const std::string& id) {
                             return buffrx::encoder_vendor_of(id) != vendor || vendor == "software";
                           }),
            ids.end());
  return ids;
}

buffrx::WidePlan ObsHost::wide_plan(const Config& config) const {
  int width = 0, height = 0;
  encoder_size(config, canvas_width_, canvas_height_, width, height);
  if (width <= buffrx::kHardwareH264MaxWidth || config.encoder == "software") {
    return buffrx::plan_wide(config.codec, width, height, false, false, false);
  }
  const std::vector<std::string> av1 = hardware_ids(config, "av1");
  const std::vector<std::string> hevc = hardware_ids(config, "hevc");
  const bool hardware = !av1.empty() || !hevc.empty() || !hardware_ids(config, "h264").empty();
  const bool hdr = hdr_lane_active(config);
  const auto usable = [&](const std::vector<std::string>& ids, const char* codec) {
    return !ids.empty() && !buffrx::codec_refused(refused_encoders_, ids, codec, width, height, config.capture_fps, hdr);
  };
  return buffrx::plan_wide(config.codec, width, height, hardware, usable(av1, "av1"), usable(hevc, "hevc"));
}

bool ObsHost::h264_too_wide() const {
  const Config asked = layered(config_);
  int width = 0, height = 0;
  encoder_size(asked, canvas_width_, canvas_height_, width, height);
  return width > buffrx::kHardwareH264MaxWidth && asked.encoder != "software" &&
         (!hardware_ids(asked, "h264").empty() || !hardware_ids(asked, "hevc").empty() || !hardware_ids(asked, "av1").empty());
}

Config ObsHost::with_wide_plan(Config config) const {
  const buffrx::WidePlan plan = wide_plan(config);
  if (plan.codec_changed) {
    // A codec the person did not choose must not switch automatic HDR on.
    if (config.codec == "h264" && auto_mode_requested(config)) config.dynamic_range = "sdr";
    config.codec = plan.codec;
  }
  if (plan.scaled) {
    config.output_width = plan.width;
    config.output_height = plan.height;
  }
  return config;
}

bool ObsHost::hdr_output_preflight(const Config& requested, std::string& error) const {
  const bool explicit_hdr = explicit_hdr_requested(requested);
  const bool auto_hdr = !explicit_hdr && auto_mode_requested(requested) &&
                        hdr_auto_screen_ == bx::HdrAutoScreen::hdr && hdr_codec_can_record(requested) &&
                        !hdr_auto_failed_;
  if (!explicit_hdr && !auto_hdr) return true;
  if (explicit_hdr && hdr_auto_screen_ == bx::HdrAutoScreen::sdr) return true;
  if (performance_for_request(requested, performance_game_)) {
    error = "Performance mode uses H.264 and cannot run explicit HDR. Turn off Performance mode or choose SDR.";
    return false;
  }
  if (requested.codec != "hevc" && requested.codec != "av1") {
    error = requested.codec == "h264"
                ? hdr_policy_for(requested, false).reason
                : std::string("BuffrX cannot output HDR with the selected codec and output.");
    return false;
  }
  std::string first_refusal;
  std::vector<std::string> eligible;
  const auto collect = [&](const Config& candidate_config) {
    for (const std::string& id : choose_encoder_ids(candidate_config)) {
      if (encoder_codec(id) != requested.codec) continue;
      const bx::HdrEncoderContract contract = hdr_contract_for_id(id);
      if (contract.eligible && contract.codec == requested.codec) {
        if (std::find(eligible.begin(), eligible.end(), id) == eligible.end()) eligible.push_back(id);
      } else if (first_refusal.empty()) {
        first_refusal = contract.reason;
      }
    }
  };
  Config configured = requested;
  configured.dynamic_range = "hdr";
  collect(configured);
  if (configured.encoder != "auto") {
    Config automatic = configured;
    automatic.encoder = "auto";
    collect(automatic);
  }
  if (!eligible.empty()) return true;
  error = first_refusal.empty()
              ? "No compatible " + std::string(requested.codec == "av1" ? "AV1 10-bit" : "HEVC Main10") +
                    " HDR encoder is registered on this PC."
              : "No compatible HDR encoder is available: " + first_refusal;
  return false;
}

// Builds the video encoder for one candidate with the settings the level, the user and the governor chose.
// False, with `error`, when libobs or the driver refuses to create it - the caller tries the next candidate.
bool ObsHost::build_video_encoder(const std::string& encoder_id, const Config& config, std::string& error) {
  // A probe, not a setting: BUFFRX_TEST_REFUSE_ENCODER="av1,nvenc" makes encoders whose id contains one of those
  // words refuse to start, which is how a machine without them is imitated.
  {
    char refused[512] = {0};
    if (read_env("BUFFRX_TEST_REFUSE_ENCODER", refused, sizeof(refused)) > 0) {
      std::string list = refused;
      // A value that starts with @ names a file read on every build, so a probe can make an encoder
      // refuse mid-session: rewrite the file, then ask for a rebuild.
      if (!list.empty() && list[0] == '@') {
        std::ifstream file(list.substr(1).c_str());
        std::stringstream contents;
        contents << file.rdbuf();
        list = contents.str();
      }
      size_t from = 0;
      while (from <= list.size()) {
        const size_t comma = list.find(',', from);
        const std::string word = list.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
        if (!word.empty() && encoder_id.find(word) != std::string::npos) {
          error = "refused by BUFFRX_TEST_REFUSE_ENCODER";
          return false;
        }
        if (comma == std::string::npos) break;
        from = comma + 1;
      }
    }
  }
  const bool hdr_lane = hdr_lane_active(config);
  std::string hdr_profile;
  if (hdr_lane) {
    const bx::HdrEncoderContract contract = hdr_contract_for_id(encoder_id);
    if (!contract.eligible) {
      error = contract.reason;
      return false;
    }
    if (contract.codec != config.codec) {
      error = "encoder " + encoder_id + " does not produce the requested " + config.codec + " codec";
      return false;
    }
    hdr_profile = contract.profile;
  }
  obs_properties_t* properties = obs_get_encoder_properties(encoder_id.c_str());
  obs_data_t* settings = obs_encoder_defaults(encoder_id.c_str());
  const EncoderFamily family = encoder_family(encoder_id);

  // Pin VA-API to the render card first, then trigger property callbacks (vaapi_device_modified populates rate_control).
  if (family == EncoderFamily::Vaapi && video_adapter_luid_known_) {
    char card[64];
    const unsigned where = video_adapter_luid_low_;  // gpu.cpp keeps the PCI address here
    std::snprintf(card, sizeof(card), "/dev/dri/by-path/pci-%04x:%02x:%02x.%x-render", static_cast<unsigned>(video_adapter_luid_high_),
                  where >> 8, (where >> 3) & 31u, where & 7u);
    apply_encoder_setting(settings, properties, {"vaapi_device", Json(std::string(card))});
  }
  if (properties && settings) obs_properties_apply_settings(properties, settings);

  // One quality choice becomes two numbers: a constant-quality target the encoder aims at, and a peak rate it may not pass.
  const std::string quality = effective_quality(config);
  // The bit rate is planned for the pictures the encoder keeps: a divisor halves the work and the rate that suits it.
  Config planned = config;
  planned.capture_fps = std::max(1, config.capture_fps / std::max(1, frame_divisor_));
  const int cap_kbps = peak_kbps_for(planned, canvas_width_, canvas_height_);
  // The ring's disk reservation is sized for the highest rate this encoder may be asked to reach, which is the one with no divisor: a move back up
  // from a divided level must not outgrow a file that was sized for half.
  reserve_peak_kbps_ = peak_kbps_for(config, canvas_width_, canvas_height_);
  const int target = cq_for_codec(config.codec, quality_target(quality));
  const int speed_step = governor_step_;
  BX_LOG_INFO("encoder %s: codec %s, quality %s -> target %d, peak %d kbps, ring %d s, speed step %d", encoder_id.c_str(),
              config.codec.c_str(), quality.c_str(), target, cap_kbps, config.buffer_seconds, speed_step);
  if (family == EncoderFamily::X264) {
    // x264's names for the same idea: CRF is the target, and the VBV buffer at the peak is the cap.
    set_if_supported(settings, properties, "rate_control", OBS_DATA_STRING, 0, "CRF");
    set_if_supported(settings, properties, "crf", OBS_DATA_NUMBER, target, nullptr);
    set_if_supported(settings, properties, "use_bufsize", OBS_DATA_BOOLEAN, 1, nullptr);
    set_if_supported(settings, properties, "buffer_size", OBS_DATA_NUMBER, cap_kbps, nullptr);
    set_if_supported(settings, properties, "bitrate", OBS_DATA_NUMBER, cap_kbps, nullptr);
  } else {
    // NVENC: constant quality with a ceiling (CQVBR). An encoder without it - AMF, QSV, VA-API - gets VBR
    // averaging two thirds of the peak, with the peak as its maximum.
    const std::string mode = listed_rate_control(properties, {"CQVBR", "VBR"});
    if (mode == "CQVBR") {
      set_if_supported(settings, properties, "rate_control", OBS_DATA_STRING, 0, "CQVBR");
      set_if_supported(settings, properties, "target_quality", OBS_DATA_NUMBER, target, nullptr);
      set_if_supported(settings, properties, "max_bitrate", OBS_DATA_NUMBER, cap_kbps, nullptr);
      set_if_supported(settings, properties, "bitrate", OBS_DATA_NUMBER, cap_kbps, nullptr);
    } else if (family == EncoderFamily::Vaapi && mode.empty() && !listed_rate_control(properties, {"CQP"}).empty()) {
      // Older AMD/Intel VA-API drivers only offer CQP; drive its QP from the chosen quality instead of the QP 20 default.
      set_if_supported(settings, properties, "rate_control", OBS_DATA_STRING, 0, "CQP");
      set_if_supported(settings, properties, "qp", OBS_DATA_NUMBER, vaapi_cqp_for_quality(quality), nullptr);
    } else {
      if (!mode.empty()) set_if_supported(settings, properties, "rate_control", OBS_DATA_STRING, 0, mode.c_str());
      set_if_supported(settings, properties, "bitrate", OBS_DATA_NUMBER, cap_kbps * 2 / 3, nullptr);
      set_if_supported(settings, properties, family == EncoderFamily::Vaapi ? "maxrate" : "max_bitrate", OBS_DATA_NUMBER, cap_kbps, nullptr);
    }
  }

  // The level's encoder speed (NVENC p1..p7, x264 ultrafast..placebo), then the user's explicit
  // options from Advanced over it. Both go through apply_encoder_setting, so a value the encoder does
  // not offer is refused instead of silently ignored.
  // The mode picks the speed tier (Auto follows the quality level); the person's own rows only count in Custom.
  std::vector<EncoderSetting> encoder_settings = configured_encoder_settings(family, config, speed_step, encoder_traits());
  // The controller's effort levels (encoder_controller.h) go over what was chosen: an encoder that cannot keep up with the
  // speed settings it was given is not helped by being given them again.
  // One tuning for everyone, not a setting (decided with the user, 2026-10-25): NVENC's high-quality tune. Ultra high
  // quality encoded 30-62% of the frames, and the low-latency tunes needed 5-55% more bits for the same quality, which in a
  // RAM ring is memory (docs/measurement.md). A tune left in an older config's encoder_options is overridden here.
  apply_encoder_settings(settings, properties, encoder_settings);
  apply_encoder_rate_caps(settings, properties, family);  // after the person's own options: Custom can set the rate
  set_if_supported(settings, properties, "gpu", OBS_DATA_NUMBER, 0, nullptr);
#ifndef _WIN32
  if (family == EncoderFamily::Vaapi && !*obs_data_get_string(settings, "ffmpeg_opts") &&
      bx::card_low_power_encoder(obs_data_get_string(settings, "vaapi_device"), config.codec, hdr_lane)) {
    obs_data_set_string(settings, "ffmpeg_opts", "low_power=1");
    BX_LOG_INFO("encoder %s uses the card's fixed-function encoder", encoder_id.c_str());
  }
#endif
  // The HDR contract wins over any stale custom profile option (the Advanced page does not expose profile).
  bool hdr_profile_is_int = false;
  int64_t hdr_profile_int = 0;
  if (hdr_lane) {
    obs_property_t* profile_prop = properties ? obs_properties_get(properties, "profile") : nullptr;
    if (profile_prop && obs_property_get_type(profile_prop) == OBS_PROPERTY_LIST &&
        obs_property_list_format(profile_prop) == OBS_COMBO_FORMAT_INT) {
      const size_t count = obs_property_list_item_count(profile_prop);
      for (size_t index = 0; index < count; ++index) {
        const char* name = obs_property_list_item_name(profile_prop, index);
        if (!name) continue;
        std::string lower;
        for (const char* p = name; *p; ++p) {
          if (*p != ' ' && *p != '_' && *p != '-') lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
        }
        if (lower == hdr_profile) {
          hdr_profile_is_int = true;
          hdr_profile_int = obs_property_list_item_int(profile_prop, index);
          obs_data_set_int(settings, "profile", hdr_profile_int);
          break;
        }
      }
    } else {
      obs_data_set_string(settings, "profile", hdr_profile.c_str());
    }
  }

  video_encoder_ = obs_video_encoder_create(encoder_id.c_str(), "BuffrX video", settings, nullptr);
  obs_data_release(settings);
  if (properties) obs_properties_destroy(properties);
  if (!video_encoder_) {
    error = "encoder could not be created: " + encoder_id;
    return false;
  }
  // The frame-rate lever, set before the encoder starts. An encoder that will not take it (or takes another) is refused here, so a level that
  // needs it is never offered for this vendor.
  if (frame_divisor_ > 1 && (!obs_encoder_set_frame_rate_divisor(video_encoder_, static_cast<uint32_t>(frame_divisor_)) ||
                             obs_encoder_get_frame_rate_divisor(video_encoder_) != static_cast<uint32_t>(frame_divisor_))) {
    obs_encoder_release(video_encoder_);
    video_encoder_ = nullptr;
    error = "the encoder does not take a frame-rate divisor of " + std::to_string(frame_divisor_) + ": " + encoder_id;
    return false;
  }
  if (hdr_lane) {
    obs_data_t* created = obs_encoder_get_settings(video_encoder_);
    bool profile_ok = false;
    std::string actual_profile;
    if (hdr_profile_is_int) {
      const int64_t got = created ? obs_data_get_int(created, "profile") : -1;
      profile_ok = got == hdr_profile_int;
      actual_profile = std::to_string(got);
    } else {
      const char* reported = created ? obs_data_get_string(created, "profile") : nullptr;
      actual_profile = reported ? reported : "";
      profile_ok = actual_profile == hdr_profile;
    }
    if (created) obs_data_release(created);
    if (!profile_ok) {
      obs_encoder_release(video_encoder_);
      video_encoder_ = nullptr;
      const std::string made = encoder_id + (actual_profile.empty() ? std::string() : " (reported " + actual_profile + ")");
      error = "encoder did not create the requested HDR " + hdr_profile + " profile: " + made;
      return false;
    }
  }
  encoder_id_ = encoder_id;
  encoder_spent_ = false;
  obs_encoder_set_video(video_encoder_, obs_get_video());
  if (hdr_lane) obs_encoder_set_preferred_video_format(video_encoder_, VIDEO_FORMAT_P010);
  // The bitrate the encoder was created with, and its peak: the ring's disk tier sizes itself from the peak.
  {
    obs_data_t* created = obs_encoder_get_settings(video_encoder_);
    const std::string rate_control = obs_data_get_string(created, "rate_control");
    const bool has_bitrate = rate_control != "CQP" && rate_control != "ICQ" && rate_control != "Lossless";
    created_kbps_ = has_bitrate ? static_cast<int>(obs_data_get_int(created, "bitrate")) : 0;
    created_max_kbps_ = has_bitrate ? static_cast<int>(obs_data_get_int(created, encoder_family(encoder_id) == EncoderFamily::Vaapi ? "maxrate" : "max_bitrate")) : 0;
    const char* profile = created ? obs_data_get_string(created, "profile") : nullptr;
    encoder_profile_ = profile ? profile : "";
    obs_data_release(created);
  }
  return true;
}

bool ObsHost::configure_encoders(const Config& requested, std::string& error) {
  const Config config = layered(requested);
  const bool explicit_hdr = explicit_hdr_requested(config);
  const bool hdr_lane = hdr_lane_active(config);
  if (hdr_lane && !hdr_output_preflight(config, error)) {
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
    hdr_policy_reason_ = error;
    hdr_pending_ = false;
    if (!explicit_hdr) {
      hdr_auto_failed_ = true;
      hdr_auto_failure_reason_ = hdr_startup_layer_reason(error);
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_ = hdr_auto_failure_reason_;
    }
    return false;
  }
  if (video_encoder_) {
    obs_encoder_release(video_encoder_);
    video_encoder_ = nullptr;
  }
  encoder_id_.clear();

  // HDR always starts from full speed here; the controller below restores a remembered HDR level if it has one.
  if (hdr_lane) {
    governor_step_ = 0;
    frame_divisor_ = 1;
  }
  for (auto* encoder : audio_encoders_) obs_encoder_release(encoder);
  audio_encoders_.clear();

  // What is tried, in order: the choice as made; the automatic choice if that vendor is not here; and, for a
  // codec this machine has no encoder for (AV1 on a card from before it) or whose encoders all refuse to
  // start, H.264 - which every machine can do, in software if it must. A machine that cannot be given what
  // was asked for is given something that works, and told so.
  // Explicit HDR is stricter: only same-codec HEVC Main10 / AV1 10-bit encoders, no codec override,
  // no ladder layer and no H.264 fallback.
  struct Attempt {
    Config config;
    std::string id;
  };
  std::vector<Attempt> attempts;
  Config effective = config;
  const auto add_attempt = [&](const Config& candidate_config, const std::string& id) {
    bool known = false;
    for (const Attempt& attempt : attempts) known = known || attempt.id == id;
    const buffrx::RefusedEncoder key = refusal_key(id, candidate_config);
    if (buffrx::encoder_refused(refused_encoders_, key.id, key.codec, key.width, key.height, key.fps, key.hdr)) return;
    if (key.codec == "h264" && buffrx::h264_locked(buffrx::encoder_vendor_of(id) != "software", key.width)) return;
    if (!known) attempts.push_back({candidate_config, id});
  };
  if (hdr_lane) {
    const auto add_hdr = [&](const Config& candidate_config) {
      for (const std::string& id : choose_encoder_ids(candidate_config)) {
        if (encoder_codec(id) != effective.codec) continue;
        const bx::HdrEncoderContract contract = hdr_contract_for_id(id);
        if (!contract.eligible || contract.codec != effective.codec) continue;
        add_attempt(candidate_config, id);
      }
    };
    add_hdr(effective);
    if (effective.encoder != "auto") {
      Config automatic = effective;
      automatic.encoder = "auto";
      add_hdr(automatic);
    }
  } else {
    if (!codec_override_.empty()) effective.codec = codec_override_;
    const int ladder_rung = ladder_rung_now();
    const buffrx::LadderLayer ladder = buffrx::ladder_layer(ladder_rung, ladder_vendor_, effective.codec, effective.encoder);
    effective.codec = ladder.codec;
    effective.encoder = ladder.encoder;
    effective = with_wide_plan(effective);
    for (const std::string& id : buffrx::ladder_order_ids(choose_encoder_ids(effective), ladder.system_first)) {
      add_attempt(effective, id);
    }
    if (effective.encoder != "auto") {
      Config automatic = effective;
      automatic.encoder = "auto";
      for (const std::string& id : choose_encoder_ids(automatic)) add_attempt(automatic, id);
    }
    if (effective.codec != "h264") {
      Config h264 = effective;
      h264.codec = "h264";
      h264.encoder = "auto";
      for (const std::string& id : choose_encoder_ids(h264)) add_attempt(h264, id);
    }
  }
  if (attempts.empty()) {
    error = hdr_lane ? "No compatible " + std::string(effective.codec == "av1" ? "AV1 10-bit" : "HEVC Main10") +
                           " HDR encoder is available."
                     : "no usable encoder found for codec " + config.codec;
    if (explicit_hdr) {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
      hdr_policy_reason_ = error;
      hdr_pending_ = false;
    } else if (hdr_lane) {
      hdr_auto_failed_ = true;
      hdr_auto_failure_reason_ = hdr_startup_layer_reason(error);
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_ = hdr_auto_failure_reason_;
      hdr_pending_ = false;
    }
    return false;
  }
  std::string failures;
  for (const Attempt& attempt : attempts) {
    std::string attempt_error;
    if (!build_video_encoder(attempt.id, attempt.config, attempt_error)) {
      BX_LOG_WARN("encoder %s could not be used: %s", attempt.id.c_str(), attempt_error.c_str());
      failures += (failures.empty() ? "" : "; ") + attempt.id + " (" + attempt_error + ")";
      continue;
    }
    if (!hdr_lane) {
      if (attempt.config.codec != effective.codec) {
        codec_override_ = attempt.config.codec;
        if (start_notice_due(effective, attempt.id)) {
          pending_notice_title_ = "Using H.264";
          // Says what was observed: no encoder for this codec started (none was registered, or each one failed to start).
          pending_notice_detail_ = "No " + std::string(effective.codec == "av1" ? "AV1" : "HEVC") +
                                   " encoder started on this PC, so BuffrX is recording H.264. Your setting is unchanged.";
        }
        BX_LOG_WARN("no %s encoder could be started here (%s); recording H.264", effective.codec.c_str(), failures.c_str());
      } else if (attempt.config.encoder != effective.encoder) {
        last_error_ = bx::ui::encoder_fallback_note(effective.encoder, attempt.id);
        BX_LOG_WARN("%s", last_error_.c_str());
      } else if (!failures.empty() && start_notice_due(effective, attempt.id)) {
        pending_notice_title_ = "Encoder changed";
        pending_notice_detail_ = "The first encoder would not start, so BuffrX is using " + bx::ui::encoder_name(attempt.id) + ".";
      }
      // Against what the person asked for: `requested` can have the plan in it already.
      const Config asked = layered(config_);
      const buffrx::WidePlan wide = wide_plan(asked);
      if (attempt.config.codec == wide.codec && buffrx::encoder_vendor_of(attempt.id) != "software" && (wide.scaled || wide.codec_changed)) {
        const std::string name = wide.codec == "av1" ? "AV1" : wide.codec == "hevc" ? "HEVC" : "H.264";
        const std::string size = std::to_string(wide.width) + " x " + std::to_string(wide.height);
        const std::string told = wide.scaled ? size : name;
        if (wide_told_ != told) {
          wide_told_ = told;
          wide_notice_ = true;
          pending_notice_title_ = wide.scaled ? "Recording at " + size : "Using " + name;
          pending_notice_detail_ =
              wide.scaled ? "This graphics card cannot record your full width, so BuffrX scales the picture. Your setting is unchanged."
              : asked.codec == "h264"
                  ? std::string(buffrx::kH264WideReason) + ", so BuffrX is recording " + name + ". Your setting is unchanged."
                  : "Your codec would not start at this width, so BuffrX is recording " + name + ". Your setting is unchanged.";
          BX_LOG_NOTE("wide picture: %s", pending_notice_detail_.c_str());
        }
      }
    } else if (attempt.config.encoder != effective.encoder) {
      last_error_ = bx::ui::encoder_fallback_note(effective.encoder, attempt.id);
      BX_LOG_WARN("%s", last_error_.c_str());
    } else if (!failures.empty() && start_notice_due(effective, attempt.id)) {
      pending_notice_title_ = "Encoder changed";
      pending_notice_detail_ = "The first HDR encoder would not start, so BuffrX is using " + bx::ui::encoder_name(attempt.id) + ".";
    }
    break;
  }
  if (!video_encoder_) {
    error = "no encoder could be created: " + failures;
    pending_notice_title_.clear();  // it names an encoder that is gone
    pending_notice_detail_.clear();
    if (explicit_hdr) {
      error += "; explicit HDR does not fall back to H.264 or a lower profile";
    } else if (hdr_lane) {
      error += "; HDR does not fall back to H.264 or a lower profile";
      hdr_auto_failed_ = true;
      hdr_auto_failure_reason_ = hdr_startup_layer_reason(error);
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_ = hdr_auto_failure_reason_;
      hdr_pending_ = false;
    }
    return false;
  }
  if (hdr_lane) {
    codec_override_.clear();
    hdr_encoder_verified_ = true;
    hdr_native_active_ = hdr_video_verified_;
    hdr_pending_ = false;
    if (hdr_native_active_) {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_.clear();
    } else {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::deferred);
      hdr_policy_reason_ = "HDR video is not verified; the encoder alone is not enough.";
    }
    // The controller also runs on HDR: a slower card can use a lighter NVENC effort preset or a frame-rate
    // level while the output stays 10-bit HDR.
    controller_prepare();
  } else {
    hdr_encoder_verified_ = false;
    hdr_native_active_ = false;
    // The level table of the encoder that started, and the level this run starts at (the controller, plan 008).
    controller_prepare();
    if (dynamic_range_name(config) == "auto") {
      if (hdr_auto_failed_) {
        hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
        hdr_policy_reason_ = hdr_auto_failure_reason_;
        hdr_pending_ = false;
      } else {
        const bx::HdrPolicyDecision decision = hdr_policy_for(config, false, hdr_source_for_auto_screen(hdr_auto_screen_));
        hdr_policy_state_ = hdr_policy_state_name(decision.state);
        hdr_policy_reason_ = decision.reason;
        const bx::HdrAutoDecision auto_decision =
            hdr_auto_policy_decision(config, hdr_auto_screen_, hdr_codec_can_record(config) && !hdr_auto_failed_);
        if (!auto_decision.reason.empty()) hdr_policy_reason_ = auto_decision.reason;
        hdr_pending_ = hdr_auto_screen_ == bx::HdrAutoScreen::unknown;
      }
    } else {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_.clear();
      hdr_pending_ = false;
    }
    sync_hdr_layer_state();
  }

  // Tracks 1..6 as OBS counts them. `separate_tracks` is the older two-source alias: on means three
  // tracks unless the explicit count asks for more. audio_track_count is the spill's own answer too.
  const int track_count = audio_track_count(config);
  if (config.mixer_enabled) {
    const std::vector<AutoAudioLane> no_lanes;
    audio_plan_ = plan_mixer_audio(config, game_target_,
                                   auto_pipeline(config) ? auto_plan_.lanes : no_lanes);
  } else {
    audio_plan_ = plan_audio_routing(config, game_target_);
  }
  for (int track = 0; track < track_count; ++track) {
    obs_data_t* audio_settings = obs_data_create();
    obs_data_set_int(audio_settings, "bitrate", std::max(64, config.audio_bitrate_kbps));
    // The encoder's title is the track's recorded-time label ("BuffrX Mix", "BuffrX Discord"). OBS's muxer
    // writes no stream title, so the sidecar beside a multitrack file is what an editor reads (audio_routing.h).
    const std::string title = track < static_cast<int>(audio_plan_.tracks.size())
                                  ? audio_plan_.tracks[static_cast<size_t>(track)].title
                                  : "BuffrX Track " + std::to_string(track + 1);
    obs_encoder_t* encoder =
        obs_audio_encoder_create("ffmpeg_aac", title.c_str(), audio_settings, static_cast<size_t>(track), nullptr);
    obs_data_release(audio_settings);
    if (!encoder) {
      error = "audio encoder could not be created";
      return false;
    }
    obs_encoder_set_audio(encoder, obs_get_audio());
    audio_encoders_.push_back(encoder);
  }
  return true;
}

bool ObsHost::create_outputs(std::string& error) {
  if (!video_encoder_ || audio_encoders_.empty()) {
    error = "outputs need an encoder first";
    return false;
  }
  const std::string clips_dir = config_.clips_dir;

  obs_data_t* settings = obs_data_create();
  // The ring keeps the length asked for, at the quality asked for: a clip is always that long and never lowered to fit memory. The
  // time is the only limit the user sets. The byte limit is a safety ceiling, an eighth of the machine's memory, so a runaway cannot
  // take the whole machine (a failed allocation ends the engine); a scene that needs more than the ceiling for the whole length is
  // not something a setting can fix, and the ring then holds what the ceiling allows rather than lowering the picture.
  obs_data_set_int(settings, "max_time_sec", std::max(1, config_.buffer_seconds) + 2);
  obs_data_set_int(settings, "max_size_mb", ring_safety_mb(machine_memory_bytes()));
  // The disk part (ring_spill.h): footage beyond the RAM limit goes to one reserved file, so a clip stays the length chosen. Its size comes from the
  // peak rate the encoder may reach, so it cannot be outgrown. None when the footage fits in RAM, and none with BUFFRX_NO_SPILL=1 (today's
  // behaviour exactly). BUFFRX_RING_RAM_MB shrinks the RAM limit so a test can overflow it in seconds; it is a probe, not a setting.
  spill_wanted_ = false;
  spill_problem_.clear();
  {
    const int64_t ceiling_bytes = static_cast<int64_t>(ring_safety_mb(machine_memory_bytes())) * 1024 * 1024;
    int64_t limit = ring_ram_limit_bytes(ceiling_bytes);
    char probe[32] = {0};
    if (read_env("BUFFRX_RING_RAM_MB", probe, sizeof(probe)) > 0 && std::atoll(probe) > 0) {
      limit = std::min<int64_t>(ceiling_bytes, std::atoll(probe) * 1024 * 1024);
    }
    const bool disabled = read_env("BUFFRX_NO_SPILL", nullptr, 0) > 0;
    const int64_t peak_kbps = std::max<int64_t>(std::max(created_max_kbps_, created_kbps_), reserve_peak_kbps_);  // 0 for a rate control with no peak (CQP)
    const int64_t audio_kbps = static_cast<int64_t>(audio_track_count(config_)) * std::max(64, config_.audio_bitrate_kbps);
    const int64_t file_bytes = disabled ? 0 : spill_reservation_bytes(peak_kbps, audio_kbps, std::max(1, config_.buffer_seconds), limit);
    if (file_bytes > 0) {
      const SpillPlacement placement = place_spill_file(clips_dir, data_root_, file_bytes, process_id());
      if (placement.path.empty()) {
        spill_problem_ = placement.problem;
        BX_LOG_WARN("the replay ring needs a %lld MB file for a %d s buffer and has no place for it (%s)", static_cast<long long>(file_bytes / (1024 * 1024)),
                    config_.buffer_seconds, placement.problem.c_str());
      } else {
        obs_data_set_int(settings, "spill_bytes", file_bytes);
        obs_data_set_int(settings, "ram_limit_mb", limit / (1024 * 1024));
        obs_data_set_string(settings, "spill_path", placement.path.c_str());
        spill_wanted_ = true;
        if (dedupe_wanted()) obs_data_set_bool(settings, "dedupe", true);
      }
    }
  }
  // Forward slashes throughout: libobs splits these paths with strrchr('/'), and a Windows-style
  // backslash path makes that lookup fail (the same trap as effect includes).
  obs_data_set_string(settings, "path", slashify(clips_dir + fs::kSep).c_str());
  obs_data_set_string(settings, "format", config_.filename_format.c_str());
  obs_data_set_string(settings, "extension", config_.container.c_str());
  // The custom muxer settings field: passed to the muxer as-is. Empty means the muxer's own defaults.
  if (!config_.muxer_settings.empty()) obs_data_set_string(settings, "muxer_settings", config_.muxer_settings.c_str());
  // BuffrX's own ring (ring_output.h): the same packets and the same muxer process as OBS's replay buffer, with its own readout.
  replay_ = obs_output_create("buffrx_ring", "BuffrX replay buffer", settings, nullptr);
  if (!replay_) {
    obs_data_release(settings);
    error = "replay buffer output could not be created";
    return false;
  }
  // The file destination is a hidden setting OBS's own frontend applies *after* creation. Applying it
  // the same way is what makes the save procedure know where to write.
  obs_data_t* destination = obs_data_create();
  const std::string destination_path = slashify(clips_dir + fs::kSep);
  obs_data_set_string(destination, "path", destination_path.c_str());
  obs_data_set_string(destination, "directory", destination_path.c_str());
  obs_data_set_string(destination, "format", config_.filename_format.c_str());
  obs_data_set_string(destination, "filename_format", config_.filename_format.c_str());
  obs_data_set_string(destination, "extension", config_.container.c_str());
  obs_data_set_string(destination, "prefix", "");
  obs_data_set_string(destination, "suffix", "");
  obs_output_update(replay_, destination);
  obs_data_release(destination);
  obs_data_t* readback = obs_output_get_settings(replay_);
  if (readback) {
    BX_LOG_INFO("replay settings: path='%s' format='%s' extension='%s' max_time=%lld max_size=%lld",
                obs_data_get_string(readback, "path"), obs_data_get_string(readback, "format"),
                obs_data_get_string(readback, "extension"),
                static_cast<long long>(obs_data_get_int(readback, "max_time_sec")),
                static_cast<long long>(obs_data_get_int(readback, "max_size_mb")));
    obs_data_release(readback);
  }
  obs_data_release(settings);
  obs_output_set_video_encoder(replay_, video_encoder_);
  for (size_t index = 0; index < audio_encoders_.size(); ++index) {
    obs_output_set_audio_encoder(replay_, audio_encoders_[index], index);
  }
  signal_handler_t* signals = obs_output_get_signal_handler(replay_);
  signal_handler_connect(signals, "saved", &ObsHost::on_replay_saved, this);
  signal_handler_connect(signals, "stop", &ObsHost::on_replay_stopped, this);

  recording_ = nullptr;
  return true;
}

// True once `output` is down and may be released: obs_output_release waits without a limit for an output's end. An output ends on a packet,
// and an encoder that went silent sends none: past `packet_wait_ms` it is ended from here. An idle output needs its end reported too, because
// libobs force-stops every output of an encoder that died, also one that never ran, and that end would never come. False means its encoder is
// stuck in the driver.
static bool bring_output_down(obs_output_t* output, uint32_t packet_wait_ms, bool ended = false) {
  const auto down_within = [output](uint32_t ms) {
    const uint32_t since = tick_ms();
    while (obs_output_active(output) && tick_ms() - since < ms) sleep_ms(5);
    return !obs_output_active(output);
  };
  if (ended) {
    if (!down_within(500)) return false;  // told to end already: only its encoder holds it
  } else if (!down_within(packet_wait_ms)) {
    BX_LOG_WARN("%s got no packet to stop on; ending it", obs_output_get_name(output));
    obs_output_signal_stop(output, OBS_OUTPUT_ERROR);  // not an encode error: whether the encoder died is end_silent_encoder's to say
    if (!down_within(1000)) return false;
  }
  obs_output_end_data_capture(output);
  return true;
}

// The last step of an output: released here when it is down, else on the reaper, which may wait for the driver.
void ObsHost::release_output(obs_output* output) {
  if (bring_output_down(output, 3000, silent_ended_)) {
    obs_output_release(output);
    return;
  }
  BX_LOG_ERROR("%s does not end: its encoder is stuck in the graphics driver", obs_output_get_name(output));
  ++abandoned_outputs_;
  reap_output(output, std::string());
}

void ObsHost::destroy_outputs(bool exiting) {
  // A save belongs to the output that was asked. File one that has already finished before the
  // signal is cut, and fail what is still waiting: the new ring would otherwise save an empty clip,
  // or the request would sit in the queue until its timeout and the person would be told nothing.
  if (replay_ && replay_saved_ && save_worker_.running()) process_saved_replay();
  if (save_in_flight_ || !save_queue_.empty()) {
    save_in_flight_ = false;
    save_timeout_reported_ = false;
    save_queue_.clear();
    last_error_ = "the clip was not saved because the buffer restarted";
    BX_LOG_WARN("%s", last_error_.c_str());
    if (on_error) on_error("save", last_error_);
  }
  if (replay_) {
    signal_handler_t* signals = obs_output_get_signal_handler(replay_);
    signal_handler_disconnect(signals, "saved", &ObsHost::on_replay_saved, this);
    signal_handler_disconnect(signals, "stop", &ObsHost::on_replay_stopped, this);
    if (obs_output_active(replay_)) stop_replay(true);  // its footage goes with it: no last packet to wait for
    release_output(replay_);
    replay_ = nullptr;
  }
  ring_kept_for_salvage_ = false;
  // Tearing down mid-recording still leaves a finished session: releasing the output stops it and waits
  // for its file, then the open chunk is indexed and the session closed, exactly as a stop would.
  std::lock_guard<std::mutex> lock(recording_mutex_);
  release_manual_recording();
  release_recording_output();
  // A file the muxer split before the release: its change is still queued, and that file is the one that was
  // open. Taken before the wait below, so the wait is on the last file rather than the one before it.
  poll_timeline_split(tick_ms());
  // The file is normally closed the moment the output is released; a muxer handle that outlives that
  // by a moment is waited for here, on the one thread nothing else needs, so the last chunk of a
  // session still reaches the index.
  const uint32_t released = tick_ms();
  while (!current_chunk_.empty() && !file_writer_closed(current_chunk_) &&
         tick_ms() - released < kShutdownFinalWaitMs) {
    sleep_ms(10);
  }
  const uint32_t now = tick_ms();
  index_open_chunk(now);
  timeline_chunks_ = TimelineFileIndex{};
  pending_chunk_publish_locked(now);
  if (!pending_chunks_.empty()) {
    const std::string left = std::to_string(pending_chunks_.size()) +
                             " chunk(s) were still held by their writer at shutdown and are left out of the index";
    BX_LOG_ERROR("%s", left.c_str());
  }
  const bool pending_this_session =
      exiting && !session_.id.empty() &&
      std::any_of(pending_chunks_.begin(), pending_chunks_.end(), [&](const PendingChunk& pending) {
        return pending.session_id == session_.id;
      });
  if (pending_this_session) {
    BX_LOG_INFO("the session %s is left open so the next start recovers its pending chunk(s)", session_.id.c_str());
  } else {
    close_session(now);
  }
  chunk_closed_ = false;
  stop_requested_ms_ = 0;
}

void ObsHost::release_recording_output() {
  release_current_output();
}

void ObsHost::release_current_output() {
  // The open chunk's path is NOT cleared here. The chunk is indexed by the tick once libobs says it
  // closed, and the output can be released before that - by a pipeline rebuild, or by a stop - so
  // clearing it here loses a recording the user cannot find or export.
  if (recording_) {
    signal_handler_t* signals = obs_output_get_signal_handler(recording_);
    signal_handler_disconnect(signals, "stop", &ObsHost::on_recording_stopped, this);
    signal_handler_disconnect(signals, "file_changed", &ObsHost::on_recording_file_changed, this);
    if (obs_output_active(recording_)) obs_output_stop(recording_);
    // Asked before the output is released: afterwards there is no output to ask, and a chunk that wrote
    // no frame is a header with no footage that the library would list as a zero second clip.
    closed_chunk_frames_ = static_cast<uint64_t>(obs_output_get_total_frames(recording_));
    closed_chunk_path_ = current_chunk_;
    release_output(recording_);
    recording_ = nullptr;
  }
  destroy_recording_encoders();
}

static bool source_has_frame(obs_source_t* source) {
  return source && obs_source_get_width(source) > 0 && obs_source_get_height(source) > 0;
}

bool ObsHost::capture_item_ready() const {
  if (hook_standby_) return false;
  // H10: a hooked game that never delivers a frame. Window and display sources are unaffected.
  if (hook_test_mode_ == buffrx::HookTestMode::no_frame && capture_source_id_ == "game_capture") return false;
  if (drop_fired_ && capture_source_id_ == "game_capture") return false;  // H10: the drop test has taken the hook's frames away
  return source_has_frame(capture_source());
}

buffrx::HookState ObsHost::hook_state() const {
  buffrx::HookStateInput input;
  input.block = hook_block_;
  input.source_id = capture_source_id_;
  input.source_exists = capture_item_ != nullptr;
  input.frame_ready = capture_item_ready();
  input.ms_since_created = tick_ms() - hook_attempt_started_ms_;
  input.grace_ms = buffrx::kHookSlowAttachMs;
  input.target_is_game = capture_mode_now() == "game";
  input.backdrop_delivering = backdrop_delivering();
  input.standby_given_up = hook_standby_;
  return buffrx::hook_state_of(input);
}

// OBS parity (CHANGE 3/4): the two reads of the game's process that the hook decision needs. Each is made at most once per
// target (set_target_pid and set_target_anticheat forget them), and every answer is kept, unknown and empty included, so a
// refused process is not opened again on each capture. A game with an anti-cheat hint is never opened: the probe is not called.
bx::TargetElevation ObsHost::target_elevation() {
  if (!target_elevation_read_) {
    target_elevation_ = bx::target_elevation_for(target_anticheat_, [this] { return bx::process_target_elevation(target_pid_); });
    target_elevation_read_ = true;
  }
  return target_elevation_;
}

std::string ObsHost::target_stamp() {
  if (!target_stamp_read_) {
    // An anti-cheat-hinted game has no stamp: hook memory never skips it and never records one for it.
    target_stamp_ = target_anticheat_ ? std::string() : bx::process_image_stamp(target_pid_);
    target_stamp_read_ = true;
  }
  return target_stamp_;
}

bool ObsHost::hook_crash_policy(const std::string& exe) const {
  // Only a named game with a window to fall back to: an exclusive-fullscreen game cannot be captured that way.
  return !runtime_exclusive_ && buffrx::hook_memory_crashed(hook_memory_, exe);
}

bool ObsHost::clear_hook_crash(const std::string& exe) {
  // A crash block or plain misses: the Undo and "Try again" both mean "use the hook for this game".
  const bool unblocked = buffrx::hook_memory_clear_crash(hook_memory_, exe);
  const bool forgotten = buffrx::hook_memory_forget(hook_memory_, exe);
  if (!unblocked && !forgotten) return false;
  buffrx::hook_memory_save(hook_memory_path_, hook_memory_, BUFFRX_VERSION);
  reset_hook_crash_watch();  // the game may be launched again: allow a fresh watch on its next capture
  return true;
}

std::vector<std::string> ObsHost::hook_skipped_games() const {
  return buffrx::hook_memory_skipped(hook_memory_, static_cast<int64_t>(std::time(nullptr)));
}

std::vector<std::string> ObsHost::hook_crashed_games() const {
  std::vector<std::string> names;
  for (const buffrx::HookEntry& entry : hook_memory_) {
    if (entry.crashed) names.push_back(entry.exe);
  }
  return names;
}

bool ObsHost::capture_source_ready() const {
  if (capture_item_ready() || backdrop_delivering()) return true;
  return retiring_item_ && source_has_frame(obs_sceneitem_get_source(retiring_item_));
}

bool ObsHost::recording_capture_ready() const {
  // A retiring source can keep a running buffer fed while the selected source starts. Its frames
  // cannot start a new recording. A window source may also retain its size after being minimized.
  return (capture_item_ready() || backdrop_delivering()) &&
         (capture_mode_now() != "window" || window_id_available(config_.window_id));
}

bool ObsHost::backdrop_delivering() const {
  return backdrop_item_ && source_has_frame(obs_sceneitem_get_source(backdrop_item_));
}

obs_source_t* ObsHost::delivering_source() const {
  if (capture_item_ready()) return capture_source();
  if (retiring_item_ && source_has_frame(obs_sceneitem_get_source(retiring_item_))) return obs_sceneitem_get_source(retiring_item_);
  if (backdrop_delivering()) return obs_sceneitem_get_source(backdrop_item_);
  return capture_source();
}

const char* ObsHost::backdrop_status() const { return buffrx::backdrop_state_name(backdrop_item_ != nullptr, backdrop_shown_); }

const char* ObsHost::hook_standby_status() const { return hook_standby_ ? "paused" : "off"; }

// F2: the standing window is one window_capture of the game's window, under the game source, with the window fallback's settings.
// A failure is not an error: the game source still works, and the hook's own fallback applies as before.
bool ObsHost::create_backdrop(const Config& config) {
  if (backdrop_item_ || capture_source_id_ != "game_capture" || config.game_title.empty() || runtime_exclusive_ || !window_wgc_) {
    return false;
  }
  obs_data_t* settings = obs_data_create();
  obs_data_set_string(settings, "window", config.game_title.c_str());
  obs_data_set_int(settings, "method", 2);  // WGC, as the window fallback
  obs_data_set_int(settings, "priority", 2);
  obs_data_set_bool(settings, "cursor", config.capture_cursor);
  obs_data_set_bool(settings, "client_area", true);
  obs_data_set_bool(settings, "force_sdr", false);  // keep the source's color signal; libobs maps it to the canvas
  obs_source_t* source = create_source("window_capture", "BuffrX standby", settings);
  obs_data_release(settings);
  if (!source) {
    BX_LOG_NOTE("standby window capture could not be created; the game hook has no standing window");
    return false;
  }
  obs_sceneitem_t* item = obs_scene_add(scene_, source);
  if (!item) {
    obs_source_release(source);
    BX_LOG_NOTE("standby window capture could not be added to the scene");
    return false;
  }
  obs_sceneitem_set_order(item, OBS_ORDER_MOVE_BOTTOM);  // under the game source
  // The game source's own fit (update_capture_fit), so the picture keeps its size when the window stands in.
  obs_sceneitem_set_bounds_type(item, capture_stretched_ ? OBS_BOUNDS_STRETCH : OBS_BOUNDS_SCALE_INNER);
  obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
  obs_sceneitem_set_scale_filter(item, static_cast<obs_scale_type>(capture_scale_filter_));
  struct vec2 bounds{};
  bounds.x = static_cast<float>(canvas_width_ > 0 ? canvas_width_ : (config.output_width > 0 ? config.output_width : 1920));
  bounds.y = static_cast<float>(canvas_height_ > 0 ? canvas_height_ : (config.output_height > 0 ? config.output_height : 1080));
  obs_sceneitem_set_bounds(item, &bounds);
  obs_sceneitem_set_visible(item, true);
  obs_source_release(source);  // the scene holds its own reference
  backdrop_item_ = item;
  backdrop_state_ = buffrx::BackdropState{};
  backdrop_shown_ = true;
  BX_LOG_NOTE("standby window capture made: it carries the picture while the game hook has no frame");
  return true;
}

// F2: removes the standing window and forgets its standby. Called wherever the game source it sits under is removed or replaced.
void ObsHost::destroy_backdrop() {
  if (backdrop_item_) {
    obs_sceneitem_remove(backdrop_item_);
    backdrop_item_ = nullptr;
  }
  backdrop_state_ = buffrx::BackdropState{};
  backdrop_shown_ = false;
  hook_standby_ = false;
}

// F2: the tick shows or hides the standing window without creating or destroying a source.
void ObsHost::update_backdrop() {
  if (!capture_item_) return;
  const uint32_t now = tick_ms();
  // H10 drop test: the hook delivers for N seconds, then its frames are taken away (capture_item_ready reads the latch).
  if (hook_test_mode_ == buffrx::HookTestMode::drop_after && capture_source_id_ == "game_capture" && !drop_fired_) {
    if (!capture_item_ready()) {
      drop_ready_since_ms_ = 0;
    } else {
      if (drop_ready_since_ms_ == 0) drop_ready_since_ms_ = now ? now : 1;
      if (now - drop_ready_since_ms_ >= hook_test_drop_seconds_ * 1000u) {
        drop_fired_ = true;
        BX_LOG_NOTE("SIMULATED game hook drop: the hook's frames are taken away now");
      }
    }
  }
  const bool game_ready = capture_item_ready();
  // A simulated loss (no-frame, or drop-after once it fired) must look like a real one to the picture: a real failed hook draws
  // nothing, so while the test says the hook has no frame the game item is hidden and the standing window shows through.
  // Only on an isolated data root, like every test mode.
  if (capture_source_id_ == "game_capture" &&
      (hook_test_mode_ == buffrx::HookTestMode::no_frame ||
       (hook_test_mode_ == buffrx::HookTestMode::drop_after && drop_fired_)) &&
      obs_sceneitem_visible(capture_item_)) {
    obs_sceneitem_set_visible(capture_item_, false);
  }
  if (backdrop_item_) {
    const bool visible = buffrx::backdrop_visible(backdrop_state_, game_ready, now);
    if (visible != backdrop_shown_) {
      obs_sceneitem_set_visible(backdrop_item_, visible);
      backdrop_shown_ = visible;
    }
  }
}

// One of the ring's own procedures (ring_output.cpp), with one bool out of its answer when it is asked for.
bool ObsHost::ring_call(const char* name, const char* flag, bool* value) const {
  if (!replay_) return false;
  calldata_t call{};
  calldata_init(&call);
  const bool called = proc_handler_call(obs_output_get_proc_handler(replay_), name, &call);
  if (value) *value = called && flag && calldata_bool(&call, flag);
  calldata_free(&call);
  return called;
}

// Every stop of the ring by the engine itself. The ring takes a stop it was not told about for a dead encoder, and keeps its footage.
void ObsHost::stop_replay(bool force) {
  ring_call("stop_asked");
  if (force) obs_output_force_stop(replay_);
  else if (obs_output_active(replay_)) obs_output_stop(replay_);
}

buffrx::RefusedEncoder ObsHost::refusal_key(const std::string& id, const Config& config) const {
  obs_video_info video{};
  const bool known = obs_get_video_info(&video);
  return {id, encoder_codec(id), known ? static_cast<int>(video.output_width) : 0, known ? static_cast<int>(video.output_height) : 0,
          config.capture_fps, hdr_lane_active(config)};
}

// Counts the runs of the video encoder, so one run's death is counted once however often it is reported.
void ObsHost::count_encoder_start() {
  silent_ended_ = false;
  if (!video_encoder_ || obs_encoder_active(video_encoder_)) return;
  ++encoder_start_number_;
  if (speed_check_mode_) return;
  if (buffrx::encoder_vendor_of(encoder_id_) == "software") {
    // A crash from here on is not the hardware encoder's that ran a moment ago.
    if (std::exchange(encoder_started_ms_, 0) != 0) libobs_encoder_start_over(false);
    return;
  }
  encoder_started_ms_ = std::max<uint32_t>(1, tick_ms());
  libobs_encoder_starting(ladder_key_now(), encoder_id_);
}

// The crash marker's end: a few seconds of packets, or a start that came to nothing.
void ObsHost::watch_encoder_start(uint32_t now) {
  if (encoder_started_ms_ == 0 || now - encoder_started_ms_ < buffrx::kEncoderProvenMs) return;
  encoder_started_ms_ = 0;
  start_notice_.encoder_ran();
  libobs_encoder_start_over(video_encoder_ && obs_encoder_active(video_encoder_) && obs_encoder_get_encoded_frames(video_encoder_) > 0);
}

bool ObsHost::start_notice_due(const Config& asked, const std::string& used) {
  if (speed_check_mode_) return true;  // its own process, with no cards: it must not mark this as told
  const std::string key = "start|" + gpu_identity_ + "|" + asked.codec + "|" + asked.encoder + "|" + used;
  const bool told = capacity_read_step(ladder_path_, key) != 0;
  if (!start_notice_.due(key, told)) return false;
  if (!told) capacity_write_step(ladder_path_, key, 1);
  return true;
}

// Said once: the processor records because an encoder closed BuffrX, or because an AMD or Intel PC has no working one.
void ObsHost::note_processor_recording() {
  if (processor_checked_ || !video_encoder_ || !obs_encoder_active(video_encoder_)) return;
  if (config_.encoder == "software" || buffrx::encoder_vendor_of(encoder_id_) != "software") return;
  if (!encoder_crash_reason_.empty()) {
    processor_checked_ = true;
    const std::string path = data_root_ + fs::kSep + "driver_crash.json";
    buffrx::CrashMarker marker;
    if (!buffrx::crash_marker_read(path, marker) || marker.encoder_told) return;
    pending_notice_title_ = "Recording on the processor";
    pending_notice_detail_ = encoder_crash_reason_ + ". Games may run slower. Your settings are unchanged.";
    marker.encoder_told = true;
    write_file_atomic(path, buffrx::crash_marker_to_json(marker).dump(2));
    return;
  }
  std::string vendor = render_vendor();
  if (vendor.empty()) {
    uint32_t vendor_id = 0;
    std::string adapter_name;
    if (gpu_adapter(vendor_id, adapter_name)) vendor = gpu_vendor_from_id(vendor_id);
  }
#ifndef _WIN32
  // nouveau has no encoder: an NVIDIA card on it records on the processor too, and there is a driver to name.
  if (vendor != "amd" && vendor != "intel" && vendor != "nvidia") return;
#else
  if (vendor != "amd" && vendor != "intel") return;
#endif
  processor_checked_ = true;
  const std::string key = "cpu|" + gpu_identity_;
  if (capacity_read_step(ladder_path_, key) != 0) return;
  capacity_write_step(ladder_path_, key, 1);
  if (ladder_rung_now() == buffrx::kMaxLadderRung) return;
  pending_notice_title_ = "Recording on the processor";
  pending_notice_detail_ = "BuffrX found no working video encoder on this graphics card. Games may run slower.";
  const std::string advice = encode_driver_advice_here(vendor);
  if (!advice.empty()) pending_notice_detail_ = "Games may run slower. " + advice;
}

// After an encode error on the texture path libobs's encode thread waits for itself and never marks the encoder inactive
// (obs-encoder.c full_stop, obs.c stop_gpu_encode): starting that object again gives an output without a single packet. The next run
// gets a new one, built the same way.
bool ObsHost::renew_video_encoder(std::string& error) {
  if (!video_encoder_ || encoder_id_.empty()) return true;
  if (replay_ && obs_output_active(replay_)) {
    error = "the buffer is still stopping";
    return false;
  }
  obs_encoder_t* const old_encoder = video_encoder_;
  video_encoder_ = nullptr;
  if (!build_video_encoder(encoder_id_, effective_config(), error)) {
    video_encoder_ = old_encoder;
    return false;
  }
  if (replay_) obs_output_set_video_encoder(replay_, video_encoder_);
  obs_encoder_release(old_encoder);
  silence_watch_ = buffrx::SilenceWatch{};
  return true;
}

// The video encoder would not initialize. Three in a row over six seconds and the next encoder is tried (apply_ladder_step); with the CPU
// encoder failing too the encoder is not the cause, so it is said once and retried slowly.
void ObsHost::note_encoder_start_failed() {
  const uint32_t now = tick_ms();
  const uint32_t lost = static_cast<uint32_t>(libobs_device_lost_at_ms());
  if (capture_device_recovering() || buffrx::encoder_step_held(true, lost != 0, lost, now)) return;
  if (!buffrx::note_start_failure(start_failures_, now)) return;
  if (buffrx::encoder_vendor_of(encoder_id_) != "software") {
    refuse_step_ = true;
    ladder_pending_ = true;
    return;
  }
  every_encoder_failed_ = true;
  if (every_encoder_told_) return;
  every_encoder_told_ = true;
  BX_LOG_ERROR("no video encoder starts on this PC, the CPU encoder included; trying again every minute");
  if (on_notice) on_notice("Recording can't start", "No video encoder works right now. BuffrX tries again every minute.");
}

void ObsHost::retry_refused_encoders(bool rebuild) {
  if (!rebuild && refused_encoders_.empty() && !every_encoder_failed_) return;
  refused_encoders_.clear();
  start_failures_ = buffrx::StartFailures{};
  every_encoder_failed_ = every_encoder_told_ = false;
  if (std::exchange(refuse_step_, false)) ladder_pending_ = false;
  if (!initialized_ || deep_idle_) return;  // the next build asks them all again
  if (recording_busy() || save_busy()) {
    reask_encoders_ = ladder_pending_ = true;  // after the recording or the save, as a step of the ladder
    return;
  }
  std::string error;
  force_encoder_rebuild_ = true;
  if (!apply(config_, true, error)) BX_LOG_WARN("the encoders could not be asked again: %s", error.c_str());
  force_encoder_rebuild_ = false;
}

// The encoder died and the ring kept what it held: it is saved first, and only then may the buffer start again. The tick comes back here until
// the save has answered, so nothing waits.
void ObsHost::poll_ring_fault(uint32_t now) {
  if (!replay_) return;
  if (!ring_kept_for_salvage_) {
    // Asked whether or not the output is down yet: an encoder stuck in its driver keeps the output up, and the footage is whole.
    bool kept = false;
    ring_call("run_state", "fault_kept", &kept);
    if (!kept) return;
    ring_kept_for_salvage_ = true;
    ring_fault_since_ = now;
    buffer_active_ = false;
    buffer_stopping_ = false;
    restart_after_fault_ = buffer_intent_;
    salvage_buffer("the video encoder stopped", false, true);
  }
  if ((save_in_flight_ || !save_queue_.empty()) && now - ring_fault_since_ < kSaveTimeoutMs) return;
  ring_kept_for_salvage_ = false;
  buffer_stopping_ = obs_output_active(replay_) != 0;  // an encoder stuck in its driver holds the output up: that is not a running buffer
  if (buffer_stopping_) buffer_stop_issued_ms_ = now;
  ring_call("swap_cancel");
}

bool ObsHost::start_buffer(std::string& error) {
  buffer_intent_ = true;
  if (ring_kept_for_salvage_) {
    error = "saving what the buffer held before it starts again";
    return false;
  }
  if (capture_device_recovering()) {
    error = "waiting for the graphics device after a driver reset";
    return false;
  }
  // libobs locks up when an encoder starts while an old one is still inside a driver call.
  if (stuck_outputs_ > 0) {
    error = "waiting for the graphics driver to answer";
    return false;
  }
  // Asleep there are no outputs: they are built again here, before they are looked for.
  if (!wake_from_deep_idle(error)) return false;
  if (!replay_) {
    error = "replay buffer is not available";
    return false;
  }
  // The sources were released while the engine was idle: they are made again here, before the ring
  // waits for the first frame.
  if (!ensure_capture_sources(error)) return false;
  if (obs_output_active(replay_)) {
    if (!buffer_stopping_) {
      buffer_active_ = true;
      return true;
    }
    // The previous stop is still unwinding. Calling the output "running" here is what made stop-then-
    // start look like it worked and then flicker off: let the stop finish so this start is real.
    if (!force_replay_stopped()) {
      error = "the buffer is still stopping";
      return false;
    }
  }
  buffer_stopping_ = false;
  // A capture source with no frames yet would buffer black; waiting for the first frame is why the
  // engine does not start the output at initialisation.
  if (!capture_source_ready()) {
    error = "waiting for the capture source to produce frames";
    buffer_active_ = false;
    return false;
  }
  if (encoder_spent_ && !renew_video_encoder(error)) return false;
  count_encoder_start();
  buffer_active_ = obs_output_start(replay_);
  if (!buffer_active_) {
    error = obs_output_get_last_error(replay_) ? obs_output_get_last_error(replay_) : "replay buffer failed to start";
    bool encoder_failed = false;
    ring_call("run_state", "encoder_failed", &encoder_failed);
    if (encoder_failed) note_encoder_start_failed();
    return false;
  }
  run_frames_ = 0;
  silence_watch_ = buffrx::SilenceWatch{};
  dedupe_ring_started();
  last_error_.clear();
  return true;
}

void ObsHost::stop_buffer() {
  buffer_intent_ = false;
  stall_reported_ = false;  // a stop is a new chapter: a start after it is not "restarted after a freeze"
  restart_after_fault_ = false;
  if (replay_ && obs_output_active(replay_)) {
    // An accepted save that waits for a picture would be lost when the ring goes: start it on what the ring holds.
    if (!save_queue_.empty() && !save_in_flight_) process_save_queue();
    if (save_in_flight_ && !in_flight_.now && save_waits_for_picture()) begin_save_now();
    stop_replay(false);
    buffer_stopping_ = true;
    buffer_stop_issued_ms_ = tick_ms();
  }
  buffer_active_ = false;
  // "Not producing frames" describes a running buffer: left behind by a stop it read as a fault on a buffer that is
  // simply off (a pause for games only, or the person's own stop).
  if (last_error_ == "the capture source is not producing frames") last_error_.clear();
}

// True once the output is down. It never waits: every caller runs on the tick or on a pipe command,
// under the engine lock, where a sleep is a stalled window thread and a stalled command. A stop that is
// still unwinding is forced once and reported here; the buffer's watchdog comes round again and starts
// the ring when it really is down.
bool ObsHost::force_replay_stopped() {
  if (!replay_) return true;
  if (obs_output_active(replay_)) {
    BX_LOG_WARN("the replay buffer was still stopping; forcing it");
    stop_replay(true);
  }
  const bool down = !obs_output_active(replay_);
  if (down) buffer_stopping_ = false;
  return down;
}

int ObsHost::save_clip(int seconds, std::string& error) {
  if (!replay_ || (!obs_output_active(replay_) && !ring_kept_for_salvage_) || buffer_stopping_) {
    // A buffer waiting for its first frame is starting, not stopping: the save was refused either way,
    // but the person reading the message was told the opposite of what the engine was doing.
    error = buffer_stopping_ ? "the buffer is still stopping"
                             : (buffer_intent_ ? "the buffer is still starting" : "the buffer is not running");
    return 1;
  }
  if (!buffer_intent_) {
    error = "the buffer is paused while a recording runs";
    return 3;
  }
  if (save_queue_.size() >= 8) {
    error = "too many saves queued at once";
    return 2;
  }
  if (seconds <= 0) seconds = config_.buffer_seconds;
  seconds = std::min(seconds, config_.buffer_seconds);
  SaveRequest request;
  request.seconds = seconds;
  request.whole_buffer = seconds >= config_.buffer_seconds;
  request.folder = capture_folder();
  request.stem = formatted_stem_now("Replay", config_.filename_format);
  request.queued_at = tick_ms();
  save_queue_.push_back(request);
  return 0;
}

bool ObsHost::create_recording_encoders(std::string& error) {
  if (!video_encoder_) {
    error = "there is no video encoder to copy";
    return false;
  }
  // Copied from the ring's encoder so both outputs encode identically without sharing an instance.
  obs_data_t* settings = obs_encoder_get_settings(video_encoder_);
  recording_video_encoder_ =
      obs_video_encoder_create(encoder_id_.c_str(), "BuffrX recording video", settings, nullptr);
  obs_data_release(settings);
  if (!recording_video_encoder_) {
    error = "the recording video encoder could not be created";
    return false;
  }
  if (hdr_native_active_ ||
      (explicit_hdr_requested(config_) && !hdr_startup_sdr_layer_ &&
       hdr_auto_screen_ != bx::HdrAutoScreen::sdr)) {
    obs_data_t* created = obs_encoder_get_settings(recording_video_encoder_);
    const char* reported = created ? obs_data_get_string(created, "profile") : nullptr;
    const std::string profile = reported ? reported : "";
    if (created) obs_data_release(created);
    const std::string expected =
        encoder_profile_.empty() ? bx::hdr_required_profile(encoder_codec(encoder_id_)) : encoder_profile_;
    if (profile != expected) {
      obs_encoder_release(recording_video_encoder_);
      recording_video_encoder_ = nullptr;
      error = "the recording encoder did not keep the HDR profile " + expected + ": " + encoder_id_;
      return false;
    }
    obs_encoder_set_preferred_video_format(recording_video_encoder_, VIDEO_FORMAT_P010);
  }
  obs_encoder_set_video(recording_video_encoder_, obs_get_video());

  for (size_t index = 0; index < audio_encoders_.size(); ++index) {
    obs_data_t* audio_settings = obs_encoder_get_settings(audio_encoders_[index]);
    // These encoders coexist with the buffer's encoders, so their libobs names must be distinct.
    const std::string title = "BuffrX recording audio " + std::to_string(index + 1);
    obs_encoder_t* encoder = obs_audio_encoder_create(
        "ffmpeg_aac", title.c_str(), audio_settings, static_cast<size_t>(index), nullptr);
    obs_data_release(audio_settings);
    if (!encoder) {
      error = "a recording audio encoder could not be created";
      destroy_recording_encoders();
      return false;
    }
    obs_encoder_set_audio(encoder, obs_get_audio());
    recording_audio_encoders_.push_back(encoder);
  }
  return true;
}

void ObsHost::destroy_recording_encoders() {
  if (recording_video_encoder_) {
    obs_encoder_release(recording_video_encoder_);
    recording_video_encoder_ = nullptr;
  }
  for (obs_encoder* encoder : recording_audio_encoders_) obs_encoder_release(encoder);
  recording_audio_encoders_.clear();
}

obs_output_t* ObsHost::create_chunk_output(const std::string& path, obs_encoder_t* video,
                                           const std::vector<obs_encoder_t*>& audio, void (*on_stop)(void*, calldata_t*),
                                           bool timeline, std::string& error) {
  obs_data_t* settings = obs_data_create();
  obs_data_set_string(settings, "path", slashify(path).c_str());
  obs_data_set_string(settings, "format", config_.filename_format.c_str());
  const std::string container = timeline ? "mp4" : config_.container;
  obs_data_set_string(settings, "extension", container.c_str());
  // One file for the whole recording, so it must survive a crash: an MP4 normally gets its index at the very end, and a
  // recording the engine did not get to finish would be unreadable. Fragmented, the index is written as it goes.
  const bool mov_family = container == "mp4" || container == "mov";
  if (timeline) {
    // Every Timeline segment is joined to the next by a MediaSource in the preview, so it carries its own
    // init and offsets that are not relative to the file. Forced, never the user's own muxer settings:
    // those belong to a saved clip. Half-second fragments let Live read the same encoded stream without
    // waiting for the next keyframe; chunk starts remain keyframe-aligned for seeking and recovery.
    // obs-ffmpeg-mux writes through a 64 KB buffer of its own (flush_packets=1 was tried and changes
    // nothing): at game bitrates that is milliseconds, on a still desktop it is about two seconds of Live.
    obs_data_set_string(settings, "muxer_settings", "movflags=frag_keyframe+empty_moov+default_base_moof frag_duration=500000");
    // The splitter names every file it opens from these, so it needs the whole destination set: a missing one
    // faults inside libobs's own name helper (a null string handed to strrchr). One muxer process writes the
    // whole session and cuts it on a keyframe; the engine indexes what `file_changed` reports.
    const std::string directory = slashify(session_media_dir(session_.id));
    obs_data_set_string(settings, "directory", directory.c_str());
    obs_data_set_bool(settings, "allow_spaces", true);
    obs_data_set_bool(settings, "split_file", true);
    obs_data_set_int(settings, "max_time_sec", kTimelineSplitSeconds);
    obs_data_set_int(settings, "max_size_mb", 0);
    obs_data_set_bool(settings, "allow_overwrite", false);
  } else if (!config_.muxer_settings.empty()) obs_data_set_string(settings, "muxer_settings", config_.muxer_settings.c_str());
  else if (mov_family) obs_data_set_string(settings, "muxer_settings", "movflags=frag_keyframe+empty_moov");
  obs_output_t* output = obs_output_create("ffmpeg_muxer", timeline ? "BuffrX Timeline" : "BuffrX recording", settings, nullptr);
  obs_data_release(settings);
  if (!output) {
    error = "recording output could not be created";
    return nullptr;
  }
  obs_output_set_video_encoder(output, video);
  for (size_t index = 0; index < audio.size(); ++index) obs_output_set_audio_encoder(output, audio[index], index);
  signal_handler_t* signals = obs_output_get_signal_handler(output);
  signal_handler_connect(signals, "stop", on_stop, this);
  if (timeline) signal_handler_connect(signals, "file_changed", &ObsHost::on_recording_file_changed, this);
  return output;
}

// Creates the encoders and the output for one recording and starts it. Called once per recording (a manual
// one) and once per Timeline segment, which is the same call: the segment's own output splits itself.
//
// A Timeline session is one `ffmpeg_muxer` output with OBS's split writer on, so one muxer process writes every
// file of the session and cuts them on keyframes, instead of one output per chunk with an overlap handover. A
// manual recording is one file and never splits. Caller holds recording_mutex_.
bool ObsHost::start_recording_output(std::string& error) {
  if (capture_device_recovering()) {
    error = "waiting for the graphics device after a driver reset";
    return false;
  }
  release_recording_output();
  if (stuck_outputs_ > 0) {  // the one just released can be the stuck one
    error = "waiting for the graphics driver to answer";
    return false;
  }
  if (encoder_spent_ && !renew_video_encoder(error)) return false;
  const bool timeline = timeline_writer_.load();
  // A manual file's labels are its own for its whole life, whichever encoder path it took.
  if (!timeline) manual_audio_plan_ = audio_plan_;
  const bool shared = shared_encoders_ok_ && video_encoder_ && !audio_encoders_.empty();
  recording_shared_ = shared;
  if (!shared) {
    // Timeline has no encoders of its own and never takes the RAM ring's place: without the ring's it
    // writes nothing and says so.
    if (timeline) {
      error = "Timeline records on the buffer's encoders and they are not running";
      return false;
    }
    if (!create_recording_encoders(error)) return false;
  }

  const bool chunked = !session_.id.empty();
  const std::string directory =
      chunked ? session_media_dir(session_.id) : manual_recording_dir(config_, capture_folder());
  if (!chunked) fs::make_dir(directory);
  const std::string path = reserve_output_path(directory, formatted_stem_now("Recording", config_.filename_format), std::string(".") + chunk_container());

  recording_ = create_chunk_output(path, shared ? video_encoder_ : recording_video_encoder_,
                                   shared ? audio_encoders_ : recording_audio_encoders_, &ObsHost::on_recording_stopped, timeline, error);
  if (!recording_) {
    destroy_recording_encoders();
    return false;
  }
  count_encoder_start();
  const bool encoder_ready = obs_output_initialize_encoders(recording_, 0);
  recording_active_ = encoder_ready && obs_output_start(recording_);
  if (!recording_active_) {
    error = obs_output_get_last_error(recording_) ? obs_output_get_last_error(recording_) : "recording failed to start";
    release_recording_output();
    if (!encoder_ready) {
      error = "the video encoder would not start";
      note_encoder_start_failed();
      return false;
    }
    if (shared && !timeline) {
      // libobs refused the shared encoders: the recording gets its own, as it always did, and the buffer
      // pauses for it. Said once, and sharing stays off until the engine restarts.
      BX_LOG_WARN("the recording could not share the ring's encoders (%s); using its own", error.c_str());
      shared_encoders_ok_ = false;
      return start_recording_output(error);
    }
    return false;
  }
  current_chunk_ = path;
  current_chunk_start_ms_ = tick_ms();
  chunk_start_unconfirmed_ = true;
  // The automatic lanes' names for this file start being summarised now. A manual recording keeps every
  // identity it carries until it stops, even after the rolling journal has pruned the buffer's window.
  if (!timeline) auto_journal_.start_output(uptime_ms());
  if (timeline) {
    const Config running = effective_config();
    const int width = running.output_width > 0 ? running.output_width : canvas_width_;
    const int height = running.output_height > 0 ? running.output_height : canvas_height_;
    const std::string layout = timeline_layout_key(encoder_id_, width, height, audio_plan_.track_count);
    timeline_epoch_ = next_timeline_epoch(timeline_epoch_, timeline_layout_, layout);
    timeline_layout_ = layout;
  }
  // The session index follows the files the splitter opens from here; the first one is the file just started.
  if (timeline && !timeline_chunks_.begin(path, current_chunk_start_ms_)) {
    BX_LOG_WARN("the timeline segment's first span was not opened: %s", path.c_str());
  }
  // The labels and roles of the tracks this segment is being written with, beside its first file. A
  // chunk written later in the same segment writes its own, so every file is labelled on its own and a
  // save never has to guess which segment a file belonged to (audio_layout.h). A manual recording is one
  // file and gets its sidecar when it stops, so a recording that is thrown away leaves none.
  if (timeline) note_chunk_audio_layout(path);
  // The library neither lists nor opens the chunk while it is being written: a file that is still
  // growing has no index yet, and handing it to a decoder is how the engine used to die on a
  // half-written recording.
  library_hold(path);
  BX_LOG_INFO("recording chunk started: %s", path.c_str());
  return true;
}

// A manual file and Timeline have separate output lifetimes, but receive the same encoded packets.
bool ObsHost::start_shared_manual_recording(std::string& error) {
  if (buffrx::abandoned_outputs_exhausted(abandoned_outputs_)) {
    error = "the recording output stopped responding earlier; restart BuffrX to record again";
    return false;
  }
  std::string space;
  if (!recording_space_guard(config_, volume_free_bytes, space)) {
    error = last_error_ = space;
    if (on_error) on_error("recording", space);
    return false;
  }

  if (encoder_spent_ && !renew_video_encoder(error)) return false;
  bool sharing_refused = false;
  bool encoder_ready = true;
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    if (manual_recording_) {
      if (obs_output_active(manual_recording_)) {
        error = manual_active_ ? "a recording is already running" : "the last recording is still being finished; try again in a moment";
        return false;
      }
      release_manual_recording();
    }
    const std::string directory = manual_recording_dir(config_, capture_folder());
    fs::make_dir(directory);
    // The routing this file is written with, kept for the sidecar a stop writes: a settings change while
    // the file runs must not rename tracks that were already recorded.
    manual_audio_plan_ = audio_plan_;
    manual_file_ = reserve_output_path(directory, formatted_stem_now("Recording", config_.filename_format), std::string(".") + config_.container);
    auto_journal_.start_output(uptime_ms());
    manual_closed_ = false;
    manual_stop_requested_ms_ = 0;
    manual_stop_code_ = 0;
    manual_opened_ms_ = tick_ms();
    manual_started_ms_ = 0;
    manual_start_unconfirmed_ = true;
    manual_recording_ = create_chunk_output(manual_file_, video_encoder_, audio_encoders_,
                                             &ObsHost::on_manual_recording_stopped, false, error);
    if (!manual_recording_) { manual_file_.clear(); return false; }
    library_hold(manual_file_);
    count_encoder_start();
    encoder_ready = obs_output_initialize_encoders(manual_recording_, 0);
    manual_active_ = encoder_ready && obs_output_start(manual_recording_);
    if (!manual_active_) {
      error = obs_output_get_last_error(manual_recording_) ? obs_output_get_last_error(manual_recording_) : "recording failed to start";
      release_manual_recording();
      sharing_refused = true;
    } else {
      BX_LOG_INFO("manual recording started on shared encoders: %s", manual_file_.c_str());
      last_error_.clear();
    }
  }
  if (!sharing_refused) {
    prune_sessions("");
    return true;
  }
  if (!encoder_ready) {
    // The encoder failed, not the sharing. Record is one press with no loop behind it, so the request waits here while the next
    // encoder is found (poll_recording), and only a PC where none works hears that it did not start.
    note_encoder_start_failed();
    if (every_encoder_failed_) {
      error = "no video encoder works right now";
      return false;
    }
    recording_request_ms_ = tick_ms();
    record_retry_ms_ = tick_ms();
    recording_pending_ = true;
    recording_start_due_ = false;
    error.clear();
    return true;
  }

  // Keep the pre-existing separate-encoder fallback when libobs refuses sharing.
  BX_LOG_WARN("the recording could not share the ring's encoders (%s); using its own", error.c_str());
  shared_encoders_ok_ = false;
  if (defer_recording_start(error)) return true;
  return start_recording_inner(error);
}

// Called outside libobs's callback, with recording_mutex_ held.
void ObsHost::release_manual_recording() {
  if (!manual_recording_) return;
  signal_handler_disconnect(obs_output_get_signal_handler(manual_recording_), "stop", &ObsHost::on_manual_recording_stopped, this);
  if (obs_output_active(manual_recording_)) obs_output_stop(manual_recording_);
  const uint64_t frames = static_cast<uint64_t>(obs_output_get_total_frames(manual_recording_));
  release_output(manual_recording_);
  manual_recording_ = nullptr;
  bool remux_queued = false;
  bool heard_blocked = false;  // a removed or muted program the backup copy holds
  int heard_spare = -1;
  if (!manual_file_.empty()) {
    // A muxer that died before writing a byte still counted encoded frames, and its empty file would be
    // listed as a clip that cannot play.
    const bool empty = frames == 0 || file_size_now(manual_file_) == 0;
    if (empty) {
      fs::remove_file(manual_file_);
    } else {
      // Automatic lanes are named by everyone who occupied them while the file ran, not by the program
      // that happened to be on the lane at the start. The bus ids keep the decomposition exact.
      const AudioRoutingPlan plan =
          auto_pipeline(config_)
              ? audio_plan_for_span(0, uptime_ms(), true)
              : manual_audio_plan_;
      if (mixer_group_audio(config_)) {
        const int spare = spare_track_index(plan);
        if (spare >= 0) {
          const uint64_t now64 = uptime_ms();
          const uint64_t start64 =
              (manual_started_ms_ != 0 || manual_opened_ms_ != 0)
                  ? auto_tick64(manual_started_ms_ != 0 ? manual_started_ms_ : manual_opened_ms_, now64)
                  : now64;
          RecordingRemux job;
          job.path = manual_file_;
          job.plan = plan;
          // The file's own clock starts about here, not exactly: the wider guard covers the difference.
          job.decision = decide_spare_range(plan.track_count, spare, leak_journal_, start64, now64, 1500);
          for (SpareSpan& span : job.decision.spans) {
            span.start -= static_cast<int64_t>(start64);
            span.end -= static_cast<int64_t>(start64);
          }
          heard_blocked = !leak_journal_.blocked_in(start64, now64).empty();
          heard_spare = spare;
          job.blocked = heard_blocked;
          remux_queued = remux_worker_.push(std::move(job));
        }
      }
      if (!remux_queued) {
        if (heard_blocked) silence_backup_finally(manual_file_, heard_spare);
        if (!write_audio_sidecar(manual_file_, plan)) {
          BX_LOG_WARN("the audio track labels for %s were not written", manual_file_.c_str());
        }
      }
    }
    auto_journal_.end_output(uptime_ms());
    if (!remux_queued) library_release(manual_file_);
    if (!remux_queued && !empty && on_recording_saved) on_recording_saved(manual_file_);
    if (frames != 0 && on_session_changed) on_session_changed(std::string(), false);
  }
  manual_file_.clear();
  manual_active_ = false;
  manual_closed_ = false;
  manual_stop_requested_ms_ = 0;
  manual_opened_ms_ = 0;
  manual_started_ms_ = 0;
  manual_start_unconfirmed_ = false;
}

// A finished manual recording whose spare decision the stop made: the remux runs off the tick, so the
// recording is not held up and the library lists it only once the copy has verified. The original file
// stays untouched until the verified copy replaces it; on any failure the full layout is labelled.
void ObsHost::finish_recording_remux(const RecordingRemux& job) {
  const std::string& path = job.path;
  if (job.silence_only) {
    silence_backup_finally(path, spare_track_index(job.plan));
    if (!write_audio_sidecar(path, job.plan)) BX_LOG_WARN("the audio track labels for %s were not written", path.c_str());
    return;
  }
  const size_t slash = path.find_last_of("/\\");
  const size_t dot = path.find_last_of('.');
  const std::string extension =
      dot != std::string::npos && (slash == std::string::npos || dot > slash) ? path.substr(dot) : std::string();
  const std::string staged = path + ".remux.part" + extension;
  fs::remove_file(staged);  // a copy left by an earlier failed attempt is not this one's
  MediaJoinRequest request;
  request.files = {path};
  request.output = staged;
  request.start_in_first_seconds = 0.0;
  request.end_in_last_seconds = 1e9;
  request.carry_audio_labels = false;
  request.audio_map = job.decision.map;
  request.spare_track = job.decision.spare_track;
  request.spare_spans = job.decision.spans;
  MediaJoinResult result;
  std::string error;
  const bool joined = media_join_process(request, result, error);
  const ClipCheck check = joined ? check_clip_file(staged) : ClipCheck{};
  unsigned long move_error = 0;
  bool moved = false;
  if (joined && check.ok) {
    moved = fs::move_file(staged, path, fs::Move::replace);
    if (!moved) move_error = fs::last_error();
  }
  if (moved) {
    fs::remove_file(media_join_spec_path(staged));
    fs::remove_file(media_join_result_path(staged));
    if (!write_audio_sidecar(path, plan_after_spare(job.plan, job.decision))) {
      BX_LOG_WARN("the audio track labels for %s were not written", path.c_str());
    }
    if (job.decision.used) BX_LOG_INFO("the spare copy is track 1 of %s", path.c_str());
    if (!job.decision.missed.empty()) {
      std::string names;
      for (const std::string& name : job.decision.missed) {
        if (!names.empty()) names += ", ";
        names += name;
      }
      BX_LOG_INFO("some sound was not recorded into %s: %s", path.c_str(), names.c_str());
      if (on_notice) on_notice("Some sound wasn't recorded", names);
    }
  } else {
    std::string reason;
    if (!joined) reason = error.empty() ? "the join failed" : error;
    else if (!check.ok) reason = check.reason;
    else reason = "the finished copy could not replace the recording (error " + std::to_string(move_error) + ")";
    fs::remove_file(staged);
    fs::remove_file(media_join_spec_path(staged));
    fs::remove_file(media_join_result_path(staged));
    BX_LOG_WARN("the recording %s was kept as recorded: %s", path.c_str(), reason.c_str());
    if (job.blocked) silence_backup_finally(path, spare_track_index(job.plan));
    if (!write_audio_sidecar(path, job.plan)) {
      BX_LOG_WARN("the audio track labels for %s were not written", path.c_str());
    }
  }
  library_release(path);
}

bool ObsHost::defer_recording_start(std::string& error) {
  if (!timeline_writer_active() && !recording_) return false;
  // The writer is closing its final chunk; the output slot is free once it has.
  if (timeline_writer_active()) close_timeline(tick_ms());
  recording_request_ms_ = tick_ms();
  recording_pending_ = true;
  recording_start_due_ = false;
  error.clear();
  return true;
}

bool ObsHost::start_recording(std::string& error) {
  // The recording path runs on the tick, on libobs's output thread and on the trim worker, and a
  // C++ exception in any of them ends the process. They are caught here, where the runtime is safe
  // to use, and named.
  try {
    if (capture_device_recovering()) {
      error = "waiting for the graphics device after a driver reset";
      return false;
    }
    if (recording_pending_) { error.clear(); return true; }
    if (!ensure_capture_sources(error)) return false;
    if (!recording_capture_ready() || stuck_outputs_ > 0) {
      recording_request_ms_ = tick_ms();
      recording_pending_ = true;
      recording_start_due_ = false;
      error.clear();
      return true;
    }
    drop_retiring_capture();
    if (!shared_encoders_ok_ || !video_encoder_ || audio_encoders_.empty()) {
      // The existing fallback needs the original output slot and pauses the buffer. Wait for a Timeline
      // writer to close instead of replacing it while its final chunk is still being published.
      if (defer_recording_start(error)) return true;
      return start_recording_inner(error);
    }
    return start_shared_manual_recording(error);
  } catch (const std::exception& failure) {
    error = std::string("the recording could not start: ") + failure.what();
    BX_LOG_ERROR("%s", error.c_str());
    return false;
  } catch (...) {
    error = "the recording could not start: an unknown error";
    BX_LOG_ERROR("%s", error.c_str());
    return false;
  }
}

bool ObsHost::start_timeline(std::string& error) {
  try {
    return start_recording_inner(error, true);
  } catch (const std::exception& failure) {
    error = std::string("the timeline could not start: ") + failure.what();
    BX_LOG_ERROR("%s", error.c_str());
    return false;
  } catch (...) {
    error = "the timeline could not start: an unknown error";
    BX_LOG_ERROR("%s", error.c_str());
    return false;
  }
}

void ObsHost::stop_timeline() {
  // The output is stopped the way a manual recording is: the tick that sees it closed indexes its last
  // segment and closes the session. Capture and the RAM buffer are not touched.
  stop_primary_recording();
  timeline_writer_ = false;
}

// One tick of the Timeline writer. The rule that decides whether it writes is timeline_state.h's; this is
// the lifecycle around the one recording output: a session opens on the first Writing tick, its segment is
// closed when the rule says anything else, and the session stays open for a pause so the footage either side
// of a look at the desktop is one session, one reader, one thing.
void ObsHost::poll_timeline(uint32_t now, const TimelineFacts& facts) {
  if (!facts.enabled || !facts.buffer_on) timeline_wake_gap_pending_ = false;
  const TimelineState state = timeline_next_state(facts);
  timeline_state_ = state;
  // A manual stop asked for the end of the session: it closes as soon as its writer has let go, and this
  // tick may neither keep it for a pause (the sleep, the lock, a rebuild) nor open a new one behind it.
  if (timeline_closing_) {
    finish_timeline_close(now);
    return;
  }
  const bool writing = timeline_writes(state);
  const bool session_open = timeline_writer_.load();
  bool segment_open = false;
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    // Timeline's own segment only: a separate-encoder fallback manual recording occupies this output with no
    // Timeline writer behind it, and a session it does not write must not wait for it (recording_blocks_timeline).
    segment_open = timeline_writer_.load() && (recording_ != nullptr || recording_active_);
  }
  // One session spans a game, a look at the desktop and the next game: only Timeline switched off ends it
  // here. A change of game is written as a marker, so the strip says where one game's footage ends.
  if (session_open && !facts.enabled) {
    close_timeline(now);
    return;
  }
  if (session_open && timeline_game_changed(timeline_game_exe_, facts.game_exe)) {
    std::string session_id, marker_error;
    SessionMarker marker;
    const std::string label = program_folder_name(facts.game_exe);
    if (add_marker("game", label, session_id, marker, marker_error)) {
      BX_LOG_INFO("timeline marker: the game is %s", facts.game_exe.c_str());
    } else if (marker_error != "no session open") {
      BX_LOG_WARN("the timeline game marker was not written: %s", marker_error.c_str());
    }
    if (marker_error != "no session open") timeline_game_exe_ = facts.game_exe;
  }
  // A start or a resume that is refused is asked for again next tick, so it is said once, not four times a
  // second: "waiting for the capture source to produce frames" is the usual one while a game hooks.
  const auto refuse = [this](const std::string& reason) {
    if (reason.empty() || reason == timeline_last_error_) return;
    timeline_last_error_ = reason;
    BX_LOG_INFO("timeline not writing: %s", reason.c_str());
  };
  const auto mark_wake_gap = [this]() {
    if (!timeline_wake_gap_pending_) return;
    std::string session_id, marker_error;
    SessionMarker marker;
    if (add_marker("gap", "Recording paused while the PC slept", session_id, marker, marker_error)) {
      timeline_wake_gap_pending_ = false;
    } else if (!marker_error.empty()) {
      BX_LOG_WARN("the Timeline wake marker was not written: %s", marker_error.c_str());
    }
  };
  if (writing) {
    if (!session_open) {
      std::string error;
      if (!start_timeline(error)) {
        refuse(error);
        return;
      }
      timeline_last_error_.clear();
      timeline_game_exe_.clear();  // the next tick marks the game it starts with
      timeline_paused_ = false;
      timeline_pause_state_ = TimelineState::Off;
      timeline_last_write_ms_ = now;
      mark_wake_gap();
      return;
    }
    if (timeline_paused_) {
      // The pause's stop is still finishing: the next tick resumes into the session that is still open.
      if (segment_open) return;
      std::string error;
      if (!resume_timeline(error)) {
        refuse(error);
        return;
      }
      timeline_last_error_.clear();
      timeline_paused_ = false;
      // The footage either side of the pause is not continuous, and the preview reads the index: say where
      // the hole is. A glance at another window is under kTimelineGapMs and is not worth a marker, and the
      // marker is labelled so the strip says NO GAME rather than a bare hole.
      const uint32_t gap = timeline_gap_ms(timeline_last_write_ms_, now);
      const char* gap_label =
          timeline_gap_label(gap, kTimelineGapMs, timeline_wake_gap_pending_,
                             timeline_pause_state_ == TimelineState::PausedNoGame,
                             timeline_pause_state_ == TimelineState::PausedIdle);
      timeline_pause_state_ = TimelineState::Off;
      if (*gap_label != '\0') {
        std::string session_id, marker_error;
        SessionMarker marker;
        if (add_marker("gap", gap_label, session_id, marker, marker_error)) {
          BX_LOG_INFO("timeline resumed after a gap of %u ms", gap);
        } else {
          BX_LOG_WARN("the timeline gap marker was not written: %s", marker_error.c_str());
        }
      }
      timeline_last_write_ms_ = now;
      mark_wake_gap();
      return;
    }
    timeline_last_write_ms_ = now;
    mark_wake_gap();
    return;
  }
  if (!session_open) return;
  if (segment_open && !timeline_paused_) {
    // Left Writing: the segment is closed and indexed, the session stays for the pause window.
    timeline_paused_ = true;
    timeline_pause_state_ = state;
    timeline_paused_at_ms_ = now;
    stop_primary_recording();
    return;
  }
  if (segment_open) return;  // the pause's stop is still finishing
  const uint32_t paused_ms = timeline_gap_ms(timeline_paused_at_ms_, now);
  if (timeline_session_should_close(paused_ms)) close_timeline(now);
}

// A paused session writes again: a new segment in the session that is already open. Not start_timeline,
// which would open a second session, and not start_recording_inner, which would reset session_ and begin a
// manual recording.
bool ObsHost::resume_timeline(std::string& error) {
  try {
    if (buffrx::abandoned_outputs_exhausted(abandoned_outputs_)) {
      error = "the recording output stopped responding earlier; restart BuffrX to record again";
      return false;
    }
    if (!ensure_capture_sources(error)) return false;
    if (!capture_source_ready()) {
      error = "waiting for the capture source to produce frames";
      return false;
    }
    std::lock_guard<std::mutex> lock(recording_mutex_);
    if (session_.id.empty()) {
      error = "the timeline session closed before it could resume";
      return false;
    }
    if (recording_ || recording_active_) {
      error = "the timeline is already writing";
      return false;
    }
    if (!start_recording_output(error)) return false;
    // Zero until the first frame lands (stamp_chunk_start sets it): the file cannot begin earlier.
    recording_started_ms_ = 0;
    BX_LOG_INFO("timeline session resumed: %s", session_.id.c_str());
    return true;
  } catch (const std::exception& failure) {
    error = std::string("the timeline could not resume: ") + failure.what();
    BX_LOG_ERROR("%s", error.c_str());
    return false;
  } catch (...) {
    error = "the timeline could not resume: an unknown error";
    BX_LOG_ERROR("%s", error.c_str());
    return false;
  }
}

// Ends the session for good: the last segment is indexed and the session closed, either here (nothing is
// open) or by the tick that sees the stop (a segment was still writing). close_session resets the pause state.
void ObsHost::close_timeline(uint32_t now) {
  bool open = false;
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    open = recording_ != nullptr || recording_active_;
    if (!open) {
      timeline_writer_ = false;
      if (!session_.id.empty()) close_session(now);
      return;
    }
  }
  // Cleared first, so the tick that finishes the stop closes the session instead of keeping it for a pause.
  stop_timeline();
}

// A manual stop, from the panel, the tray, the quick panel or `buffer.stop`: the session ends now. Nothing
// here waits - stopping an output takes its time, and every caller runs under the engine lock, where a sleep
// is a stalled window thread. The segment is stopped here and the tick that sees it close indexes it and
// closes the session (finish_timeline_close from the tick that follows, or process_closed_chunk).
// Needs no lock of its own: recording_mutex_ is taken by finish_timeline_close in its own scopes, never held
// across a call that takes it again (stop_timeline and close_session are the only parts that want it).
void ObsHost::end_timeline() {
  timeline_closing_ = !session_.id.empty();
  if (!timeline_closing_) timeline_writer_ = false;  // a flag with no session behind it is a leftover
  finish_timeline_close(tick_ms());
}

void ObsHost::finish_timeline_close(uint32_t now) {
  if (!timeline_closing_) return;
  bool segment_open = false;
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    // Only the segment this stop asked for is waited for. timeline_segment_stopping_ covers the tick after the
    // stop: the writer flag is already down while its output flushes its last chunk, and that chunk must reach
    // the index. Any other output in the slot is a manual recording the session does not own.
    segment_open = (timeline_writer_.load() || timeline_segment_stopping_) &&
                   (recording_ != nullptr || recording_active_);
  }
  const TimelineEndAction action = timeline_end_action(!session_.id.empty(), segment_open);
  if (action == TimelineEndAction::none) {
    timeline_closing_ = false;
    timeline_writer_ = false;
    timeline_segment_stopping_ = false;
    return;
  }
  if (action == TimelineEndAction::stop_writer) {
    // Asked once: asking again would restart the stop's grace period on an output that is slow to let go.
    if (timeline_writer_.load()) {
      timeline_segment_stopping_ = true;
      stop_timeline();
    }
    return;
  }
  // A save still reading the session is not waited for: its pin (kTimelineSaveOwner) is what keeps the footage
  // it copies, and the index closes under it. Holding this lock is this function's one long scope, and every
  // other close_session call site (close_timeline, process_closed_chunk, destroy_outputs) holds it too.
  std::lock_guard<std::mutex> lock(recording_mutex_);
  close_session(now);  // clears timeline_closing_ with the rest of the session's state
}

bool ObsHost::start_recording_inner(std::string& error, bool timeline) {
  if (stuck_outputs_ > 0) {
    error = "waiting for the graphics driver to answer";
    return false;
  }
  if (capture_device_recovering()) {
    error = "waiting for the graphics device after a driver reset";
    return false;
  }
  // A request is already waiting for the capture source: this click is the same request, not a second
  // one. Starting now would be the double start this flag exists to prevent.
  if (!timeline && recording_pending_) {
    error.clear();
    return true;
  }
  // The sources were released while the engine was idle: a record needs them.
  if (!ensure_capture_sources(error)) return false;
  // Past the ceiling of abandoned outputs the encode thread is wedged, not unlucky. Starting another
  // recording here would leave its encoders and GPU surfaces behind too, one per attempt, for as long
  // as the engine runs. Clipping and screenshots are untouched: only the recording output is involved.
  if (buffrx::abandoned_outputs_exhausted(abandoned_outputs_)) {
    error = "the recording output stopped responding earlier; restart BuffrX to record again";
    BX_LOG_WARN("not starting a recording: %llu outputs have already been abandoned",
                static_cast<unsigned long long>(abandoned_outputs_));
    last_error_ = error;
    if (on_error) on_error("recording", error);
    return false;
  }
  // An idle engine released the source, and a fresh one has no frame until the graphics thread has
  // ticked it (a game until it hooks). The buffer waits for the same first frame; this request waits
  // too, and the tick starts it. The old instant failure is why the first record click did nothing.
  if (!(timeline ? capture_source_ready() : recording_capture_ready())) {
    if (timeline) {
      // Timeline's start comes from the tick, not a click: it says why and the next tick that wants to
      // write asks again. It must not arm the manual recording's pending start, which would start a
      // recording instead of a timeline session.
      error = "waiting for the capture source to produce frames";
      return false;
    }
    recording_request_ms_ = tick_ms();
    recording_pending_ = true;
    recording_start_due_ = false;
    BX_LOG_INFO("recording will start when the capture source has a frame");
    error.clear();
    return true;
  }
  // Timeline writes on the ring's encoders, never on its own and never by pausing the buffer: a machine
  // that cannot share them records no timeline rather than taking the ring's place (Task 5 retries).
  if (timeline && !(shared_encoders_ok_ && video_encoder_ && !audio_encoders_.empty())) {
    error = "Timeline records on the buffer's encoders and they are not running";
    return false;
  }
  // Start the recording first; the replay buffer is paused right after, so the click does not wait
  // for the buffer to finish stopping.
  const bool was_buffer = buffer_intent_;
  std::lock_guard<std::mutex> lock(recording_mutex_);
  // The output object lives until the tick has indexed its last chunk, so a start during a stop's
  // flush cannot replace a session that is still closing.
  if (recording_ && !obs_output_active(recording_)) {
    // Finished, but its stop signal came after the engine let go: the tick would release it on the next
    // pass, and a click must not be refused with "still being finished" while it waits.
    release_current_output();
    chunk_closed_ = false;
    stop_requested_ms_ = 0;
    recording_active_ = false;
  } else if (!recording_ && recording_active_) {
    // A flag with no output behind it is the same leftover from another angle: nothing to release, and
    // nothing is recording, so it must not pause the Timeline or answer a click.
    recording_active_ = false;
  }
  if (buffrx::recording_start_blocked(recording_ != nullptr, recording_ && obs_output_active(recording_)) || recording_active_) {
    if (timeline) {
      error = "the timeline is already writing";
      return false;  // and it never started a manual recording, so there is no buffer to restore
    }
    error = recording_active_ ? "a recording is already running"
                              : "the last recording is still being finished; try again in a moment";
    if (restore_buffer_after_recording_) {
      restore_buffer_after_recording_ = false;
      buffer_intent_ = true;
      std::string restore_error;
      start_buffer(restore_error);
    }
    return false;
  }
  session_ = SessionEntry{};
  note_open_timeline("");
  current_chunk_.clear();
  current_chunk_start_ms_ = 0;
  // A manual recording is one file, however long it runs (decided with the user, 2026-10-25): it is no longer cut
  // into chunks. The guard runs before anything is created: a recording that cannot be finished is not started. It is
  // asked on the volume recordings go to (recordings_base_dir, recording_space.h), which is where this file lands.
  std::string space;
  if (!recording_space_guard(config_, volume_free_bytes, space)) {
    error = space;
    last_error_ = space;
    BX_LOG_WARN("recording refused: %s", space.c_str());
    if (on_error) on_error("recording", space);
    if (restore_buffer_after_recording_) {
      restore_buffer_after_recording_ = false;
      buffer_intent_ = true;
      std::string restore_error;
      start_buffer(restore_error);
    }
    return false;
  }
  prune_sessions("");
  if (timeline) {
    // The session is the directory every segment goes into and the index the preview reads. Opened before
    // the first segment is written, because the segment's path is inside it.
    // A session records the range it was written in, so its preview can carry the HDR mark.
    const bool hdr_session = hdr_native_active_ && !hdr_startup_sdr_layer_;
    if (!session_store_begin("timeline", session_, error, hdr_session)) return false;
    note_open_timeline(session_.id);
    timeline_writer_ = true;
    // A new session starts with no span open and nothing the last output's splitter may have left queued.
    timeline_chunks_ = TimelineFileIndex{};
    clear_split_queue();
  }
  if (!start_recording_output(error)) {
    if (timeline) {
      // A session that never wrote a segment must not load as interrupted: it is closed with nothing.
      timeline_writer_ = false;
      std::string close_error;
      if (!session_store_close(session_, tick_ms(), close_error)) {
        BX_LOG_WARN("the empty timeline session was not closed: %s", close_error.c_str());
      }
    }
    session_ = SessionEntry{};
    note_open_timeline("");
    return false;
  }
  // On the ring's own encoders the buffer simply keeps running; only a recording with encoders of its
  // own takes the buffer's place.
  if (!timeline && was_buffer && !recording_shared_) {
    restore_buffer_after_recording_ = true;
    stop_buffer();
  }
  // A start that went through is the newest thing the engine did: a refusal from before it - "the disk is
  // short", "the encoder is missing" - would otherwise sit in the status while a recording runs fine.
  if (!timeline) last_error_.clear();
  // Zero until the first frame lands (stamp_chunk_start sets it), so the clock the panel shows
  // measures the file instead of the wait for its first keyframe.
  recording_started_ms_ = 0;
  if (timeline) BX_LOG_INFO("timeline session started: %s", session_.id.c_str());
  // The mark on the screen goes up with the recording (the engine's own window, not the scene, so it
  // is never burned into the clip). The engine's tick watches the recording state and shows it.
  return true;
}

bool ObsHost::start_pending_recording(std::string& error) {
  if (!recording_pending_) {
    error.clear();
    return true;  // stopped while the start waited in the action queue
  }
  if (!recording_capture_ready()) {
    error.clear();
    return true;  // still waiting; the next tick asks again if a frame has arrived
  }
  if (encoder_spent_ && replay_ && obs_output_active(replay_)) {
    error.clear();
    return true;  // the encoder died and its buffer is still coming down: only then can it be replaced (renew_video_encoder)
  }
  if (!shared_encoders_ok_ && (timeline_writer_active() || recording_)) {
    if (timeline_writer_active()) close_timeline(tick_ms());
    error.clear();
    return true;
  }
  recording_pending_ = false;
  recording_start_due_ = false;
  return start_recording(error);
}

bool ObsHost::take_recording_start_due() { return recording_start_due_.exchange(false); }

void ObsHost::stop_recording() {
  // It also cancels a click that is still waiting for the capture source.
  recording_pending_ = false;
  recording_start_due_ = false;
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    if (manual_recording_) {
      manual_stop_requested_ms_ = tick_ms() == 0 ? 1 : tick_ms();
      if (obs_output_active(manual_recording_)) obs_output_stop(manual_recording_);
      else manual_closed_ = true;
      manual_active_ = false;
      return;
    }
  }
  // The old, separate-encoder fallback is still a manual recording; Timeline owns this slot otherwise.
  if (!timeline_writer_active()) stop_primary_recording();
}

void ObsHost::stop_primary_recording() {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  if (recording_) {
    // An output libobs no longer calls active will never send "stop": the tick finishes it now.
    if (obs_output_active(recording_)) {
      obs_output_stop(recording_);
    } else {
      chunk_closed_ = true;
    }
    stop_requested_ms_ = tick_ms();
  }
  recording_active_ = false;
}

int ObsHost::chunk_seconds_now() const {
  // A Timeline segment is asked for in 5 s steps so the index and the preview see footage regularly; the
  // splitter cuts on a keyframe, which is why a segment lands nearer 8 s than 5. A manual recording is one
  // file and never rotates.
  return chunk_seconds_clamped(timeline_writer_.load() ? kTimelineSplitSeconds : config_.chunk_seconds,
                               config_.keyframe_seconds);
}

const char* ObsHost::chunk_container() const { return timeline_writer_.load() ? "mp4" : config_.container.c_str(); }

// A recording's clock and its chunk's start time both begin with the first frame the output writes. A shared
// encoder hands a new output one only at its next keyframe, so a clock started at the click ran up to
// `keyframe_seconds` ahead of the file for the whole recording. A Timeline segment's first file is the same,
// and its index entry is moved with the clock. A manual recording has no session and still needs its clock.
void ObsHost::stamp_chunk_start() {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  if (!recording_active_) return;
  if (!chunk_start_unconfirmed_ || !recording_ || obs_output_get_total_frames(recording_) == 0) return;
  current_chunk_start_ms_ = tick_ms();
  recording_started_ms_ = current_chunk_start_ms_;
  chunk_start_unconfirmed_ = false;
  if (timeline_writer_.load()) timeline_chunks_.retime_current(current_chunk_start_ms_);
}

Config ObsHost::effective_config() const { return effective_for(config_); }

Config ObsHost::sized_for_target(const Config& user) const {
  Config sized = user;
  const Config effective = effective_for(user);
  sized.codec = effective.codec;
  sized.encoder = effective.encoder;
  return sized;
}

Config ObsHost::effective_for(const Config& user, bool ignore_codec_override, bool ignore_hdr_layer) const {
  Config config = layered(user, ignore_hdr_layer);
  // Explicit HDR never takes a stale H.264 codec override or a recovery-ladder rung.
  if (explicit_hdr_requested(config)) return config;
  if (!ignore_codec_override && !codec_override_.empty()) config.codec = codec_override_;
  // The encoder ladder (encoder_ladder.h) is a layer over the person's settings, like the codec fallback above.
  const int rung = ladder_rung_now();
  if (rung > 0) {
    const buffrx::LadderLayer layer = buffrx::ladder_layer(rung, ladder_vendor_, config.codec, config.encoder);
    config.codec = layer.codec;
    config.encoder = layer.encoder;
  }
  return with_wide_plan(config);
}

bool ObsHost::set_capture_follow(bool display, bool reconfigure, std::string& error) {
  if constexpr (buffrx::kLaunchQuietBuild) display = true;
  if (follow_display_ == display) return true;
  // Only recording the state touches no source, so it needs no gate.
  if (!reconfigure || !initialized_ || deep_idle_) {
    follow_display_ = display;
    return true;
  }
  // A swap is refused, not waited for, while a rebuild holds the gate: the gate is not recursive, so a call from inside a rebuild
  // would deadlock, and the tick (the caller) must never wait. Nothing changes; the caller asks again next tick.
  if (rebuild_gate_.busy()) {
    error = "a rebuild is running; the next tick follows";
    return false;
  }
  RebuildGuard rebuilding(rebuild_gate_);  // the same one-rebuild-at-a-time rule apply() keeps
  follow_display_ = display;
  enum_cache_.windows_at = 0;
  enum_cache_.games_at = 0;
  if (configure_capture(config_, error, false, true)) return true;
  follow_display_ = !display;
  return false;
}

bool ObsHost::set_performance_game(bool listed, std::string& error) {
  if (performance_game_ == listed) return true;
  const bool was_active = performance_active();
  const bool previous = performance_game_;
  performance_game_ = listed;
  if (performance_active() == was_active) return true;  // the user's switch already had it on
  BX_LOG_INFO("Performance mode %s: a listed game %s", listed ? "on" : "off", listed ? "is running" : "left");
  struct Done {
    bool& flag;
    ~Done() { flag = false; }
  } done{hdr_layer_internal_apply_};
  hdr_layer_internal_apply_ = true;  // internal change keeps a startup SDR layer; it does not retry HDR
  const bool ok = apply(config_, true, error);
  if (!ok) performance_game_ = previous;  // explicit HDR refuses the H.264 performance layer
  return ok;
}

bool ObsHost::rebuild_for_auto_hdr(std::string& error) {
  if (!initialized_) {
    error = "engine is not initialized";
    return false;
  }
  const std::string mode = dynamic_range_name(config_);
  if (mode != "auto" && mode != "hdr") return true;
  if (rebuild_gate_.busy()) {
    // The gate is not recursive: refuse and let the next tick ask again.
    hdr_auto_replan_due_ = true;
    error = "a rebuild is already running; the next tick asks again";
    return false;
  }
  const uint32_t now = tick_ms();
  refresh_hdr_auto_screen(config_, now);
  bx::HdrAutoInput auto_in;
  auto_in.mode = dynamic_range_name(config_);
  auto_in.screen = hdr_auto_screen_;
  auto_in.effective_hdr = hdr_native_active_;
  auto_in.codec_can_hdr = hdr_codec_can_record(config_) && !hdr_auto_failed_;
  auto_in.manual_recording = recording_busy();
  auto_in.rebuilding = rebuild_gate_.busy();
  auto_in.capture_handoff = retiring_item_ != nullptr || capture_recovery_.pending();
  auto_in.now_ms = now;
  auto_in.screen_since_ms = hdr_auto_screen_since_ms_;
  const bx::HdrAutoDecision decision = bx::hdr_auto_decide(auto_in);
  if (!decision.switch_due) return true;
  // A recording or a capture handoff that started since the tick queued this holds the switch off;
  // the tick asks again once it ends.
  if (recording_busy()) {
    error = "a recording is running";
    return false;
  }
  if (retiring_item_ != nullptr || capture_recovery_.pending()) {
    error = "a capture handoff is running";
    return false;
  }
  const bool want_hdr = decision.want_hdr;
  if (mode == "hdr") {
    BX_LOG_NOTE("explicit HDR: the captured screen is %s, switching to %s (the buffer restarts)",
                hdr_auto_screen_name(hdr_auto_screen_), want_hdr ? "HDR" : "SDR");
  } else {
    BX_LOG_NOTE("auto dynamic range: the captured screen is %s, switching to %s (the buffer restarts)",
                hdr_auto_screen_name(hdr_auto_screen_), want_hdr ? "HDR" : "SDR");
  }
  force_video_rebuild_ = true;
  const bool ok = apply(config_, true, error);
  force_video_rebuild_ = false;
  return ok;
}

PictureSize ObsHost::desk_size(const Config& user) const {
  PictureSize fake;
  if (test_desk(fake.width, fake.height)) return fake;
  Config on_screen = sized_for_target(user);
  if (on_screen.capture_mode != "display") on_screen.capture_all_displays = false;
  on_screen.capture_mode = "display";
  PictureSize size;
  if (!desktop_target_size(on_screen, size.width, size.height)) primary_monitor_size(size.width, size.height);
  if (stitched_capture(on_screen)) return size;
  const std::string device = monitor_device_name(on_screen);
  for (const Screen& screen : screens()) {
    if (device.empty() ? !screen.primary : screen.device != device) continue;
    if (screen.desk_width && screen.desk_height) size = {static_cast<int>(screen.desk_width), static_cast<int>(screen.desk_height)};
    break;
  }
  return size;
}

bool ObsHost::picture_now(PictureSize& picture, bool& game) const {
  const bool display = capture_mode_now() == "display";
  if (display != (config_.capture_mode == "display")) return false;  // alt-tabbed: the game comes back
  if (!display && !window_id_available(capture_window_target(config_))) return false;
  PictureSize target;
  if (!desktop_target_size(sized_for_target(config_), target.width, target.height)) return false;
  const PictureSize desk = desk_size(config_);
  picture = picture_shape_of(desk, target);
  game = !display || !same_picture_shape(picture.width, picture.height, desk.width, desk.height);
  return desk.width > 0 && desk.height > 0;
}

bool ObsHost::output_fits(PictureSize picture) const {
  if (config_.output_width <= 0 || config_.output_height <= 0) {
    // A display's own size is check_display_present's to follow, except after a game that left its canvas behind.
    if (config_.capture_mode == "display" && !native_game_canvas_) return true;
    PictureSize target;
    return !desktop_target_size(sized_for_target(config_), target.width, target.height) ||
           native_canvas_fits({canvas_width_, canvas_height_}, desk_size(config_), target);
  }
  const Config wanted = layered_on(config_, picture.width, picture.height);
  const Config running = layered(config_);
  return same_picture_shape(wanted.output_width, wanted.output_height, running.output_width, running.output_height);
}

void ObsHost::check_picture_shape() {
  const uint32_t now = tick_ms();
  if (now - picture_check_at_ < kDisplayCheckMs) return;
  picture_check_at_ = now;
  PictureSize picture;
  bool game = false;
  if (!capture_wanted() || deep_idle_ || recovery_paused() || rebuild_gate_.busy() || !picture_now(picture, game) || output_fits(picture)) {
    picture_seen_ = {};
    return;
  }
  if (!same_picture_shape(picture.width, picture.height, picture_seen_.width, picture_seen_.height)) {
    picture_seen_ = picture;
    picture_seen_at_ = now;
  }
  if (recording_busy() || save_busy() || same_picture_shape(picture.width, picture.height, picture_tried_.width, picture_tried_.height)) return;
  if (now - picture_seen_at_ >= picture_shape_hold_ms(game, config_.buffer_seconds)) picture_replan_due_ = true;
}

bool ObsHost::rebuild_for_picture(std::string& error) {
  PictureSize picture;
  bool game = false;
  // Anything that changed since the tick asked: the tick looks again.
  if (!initialized_ || deep_idle_ || recovery_paused() || rebuild_gate_.busy() || recording_busy() || save_busy() ||
      capture_device_recovering() || !buffrx::video_init_allowed(video_backoff_, tick_ms()) || !picture_now(picture, game) || output_fits(picture)) return true;
  BX_LOG_NOTE("the picture is %dx%d now; the output takes its shape (the buffer restarts)", picture.width, picture.height);
  picture_tried_ = picture;
  force_video_rebuild_ = true;
  const bool ok = apply(config_, true, error);
  force_video_rebuild_ = false;
  if (ok && output_fits(picture)) picture_tried_ = {};  // kept after a failure, so the same shape is not tried again and again
  return ok;
}

bool ObsHost::capture_device_recovering() const {
  const uint32_t report = static_cast<uint32_t>(libobs_device_lost_at_ms());
  return capture_device_invalid_ || device_probe_pending_.load() || device_reset_recovery_.waiting(report);
}

bool ObsHost::device_reset_recovery_due() {
  const uint32_t report = static_cast<uint32_t>(libobs_device_lost_at_ms());
  return initialized_ && device_reset_recovery_.ready(report, tick_ms()) &&
         buffrx::device_recovery_may_run(recovery_paused(), rebuild_gate_.busy(), save_busy(), save_waits_for_picture());
}

bool ObsHost::save_waits_for_picture() const { return save_in_flight_ && !in_flight_.now && ring_info().save_waiting; }

// A save that waits for the next picture writes what the ring holds instead: the capture that would have
// sent that picture may be gone for good.
void ObsHost::begin_save_now() {
  if (!replay_ || !save_in_flight_) return;
  proc_handler_t* handler = obs_output_get_proc_handler(replay_);
  if (!handler) return;
  calldata_t data{};
  calldata_set_int(&data, "seconds", in_flight_.seconds);
  calldata_set_int(&data, "now", 1);
  calldata_set_int(&data, "late_ms", in_flight_.late_ms);
  if (!in_flight_.spare_spans.empty()) calldata_set_string(&data, "spare_spans", in_flight_.spare_spans.c_str());
  if (!in_flight_.audio_map.empty()) calldata_set_string(&data, "audio_map", in_flight_.audio_map.c_str());
  proc_handler_call(handler, "save_seconds", &data);
  calldata_free(&data);
  in_flight_.now = true;
}

// The device is gone and BuffrX is about to restart: a save that waits for the next picture writes what the ring holds instead.
void ObsHost::finish_saves_without_device() {
  if (save_waits_for_picture()) begin_save_now();
  drain_saves(kSalvageDrainMs);
}

long ObsHost::capture_device_removed_reason() {
  long removed = 0;
  // obs_get_video() reads through the canvas mix, which a failed wake leaves null: asleep, only the device is asked. It outlives
  // every video reset, so an idle engine whose device was reset is found here too. No device at all is the video backoff's to handle.
  if (deep_idle_ || obs_get_video()) {
    obs_enter_graphics();
    void* device = gs_get_device_obj();
    if (device || !deep_idle_) removed = gpu_device_removed_reason(device);
    obs_leave_graphics();
  }
  if (const char* test = std::getenv("BUFFRX_TEST_AMF_DEVICE_LOSS");
      test && (std::strcmp(test, "removed") == 0 || std::strcmp(test, "silent-removed") == 0) &&
      read_env("BUFFRX_DATA_ROOT", nullptr, 0)) {
    removed = static_cast<long>(static_cast<int32_t>(0x887A0007u));  // DXGI_ERROR_DEVICE_RESET
  }
  return removed;
}

void ObsHost::release_lost_capture() {
  if (!capture_device_invalid_ || sources_released_ || recording_busy() || save_busy()) return;
  release_idle_sources();
  BX_LOG_NOTE("the capture was let go: its graphics device is lost and BuffrX could not restart itself");
}

void ObsHost::quiet_for_launch() {
  stop_buffer();
  if (!sources_released_) release_idle_sources();  // the tick then drops the canvas and the encoder (deep_idle_due)
}

uint32_t ObsHost::check_device_after_launch() {
  const long removed = capture_device_removed_reason();
  if (removed >= 0) return 0;
  lost_in_launch_pause_ = true;  // no encoder ran: the restart keeps the one there is
  bx::libobs_note_device_lost();
  return static_cast<uint32_t>(removed);
}

bool ObsHost::take_device_probe_due() {
  return device_probe_pending_.load() && !device_probe_queued_.exchange(true);
}

void ObsHost::probe_capture_device() {
  device_probe_pending_ = false;
  device_probe_queued_ = false;
  const long removed = capture_device_removed_reason();
  if (removed >= 0) return;
  bx::libobs_note_device_lost();
  BX_LOG_WARN("capture device is removed (0x%08lx) after an encoder failure; checking recovery after the hold",
              static_cast<unsigned long>(removed));
}

bool ObsHost::capture_device_needs_restart() {
  if (!device_reset_recovery_due()) return false;
  const uint32_t report = static_cast<uint32_t>(libobs_device_lost_at_ms());
  const long removed = capture_device_removed_reason();
  device_reset_recovery_.checked(report, tick_ms());
  capture_device_invalid_ = removed < 0;
  if (!capture_device_invalid_) {
    BX_LOG_NOTE("capture device recovery check passed; output starts may resume");
    return false;
  }
  // obs_reset_video retains libobs's D3D11 device. A new process gives capture a new device.
  BX_LOG_WARN("capture device still removed (0x%08lx); capture needs a fresh device", static_cast<unsigned long>(removed));
  if constexpr (buffrx::kLaunchQuietBuild) {
    // The restart below forgets this death, so the ladder would never see a second one. The next start records on the processor.
    if (buffer_intent_ && !lost_in_launch_pause_ && renders_on_amd() && capacity_read_step(ladder_path_, ladder_key_now()) < buffrx::kMaxLadderRung) {
      capacity_write_step(ladder_path_, ladder_key_now(), buffrx::kMaxLadderRung);
      BX_LOG_WARN("AMD tester build: the driver was reset while %s ran; from the next start the processor encodes", encoder_id_.c_str());
    }
  }
  finish_saves_without_device();
  return true;
}

bool ObsHost::recover_after_sleep(std::string& error) {
  // The driver starts afresh after a sleep: the rebuild below asks every encoder again.
  refused_encoders_.clear();
  start_failures_ = buffrx::StartFailures{};
  every_encoder_failed_ = every_encoder_told_ = false;
  controller_grace(tick_ms());
  // Nothing inside libobs reports a lost device after a sleep: the outputs keep their old state and the next frame
  // never comes. The pipeline is therefore built from the settings that were running, through the same teardown a
  // video change uses (sources down before obs_reset_video). A sleeping engine has nothing to rebuild.
  if (!initialized_) {
    error = "engine is not initialized";
    return false;
  }
  if (deep_idle_) {
    BX_LOG_INFO("woke from sleep with the pipeline already asleep: nothing to rebuild");
    return true;
  }
  if (buffer_intent_ && config_.timeline_minutes > 0) timeline_wake_gap_pending_ = true;
  force_video_rebuild_ = true;
  const bool ok = apply(config_, true, error);
  force_video_rebuild_ = false;
  return ok;
}

void ObsHost::reset_display_replan() {
  display_replan_failed_for_.clear();
  display_replan_attempts_ = 0;
  display_replan_retry_at_ = 0;
  display_replan_told_for_.clear();
  display_replan_topology_.clear();
  display_replan_topology_at_ = 0;
}

bool ObsHost::take_display_device_restart(DisplayDeviceRestartRequest& request) {
  if (display_restart_request_.target.empty()) return false;
  request = std::move(display_restart_request_);
  display_restart_request_ = {};
  return true;
}

void ObsHost::set_display_recovery_chain(const DisplayRecoveryChain& chain) {
  if (valid_display_recovery_chain(chain)) display_recovery_chain_ = chain;
}

void ObsHost::retry_display_device() {
  capture_recovery_.explicit_retry();
  capture_recovery_due_ = false;
  capture_recovery_noticed_ = false;
  display_recovery_chain_ = {};
  display_restart_request_ = {};
  reset_display_replan();
}

void ObsHost::note_display_restart_failure(const std::string& error) {
  const std::string wanted = monitor_device_name(config_);
  if (wanted.empty()) return;
  last_error_ = error;
  note_display_replan_failure(wanted);
  report_display_replan_failure(wanted, error);
}

std::string ObsHost::display_topology() const {
  // The choice as the config means it now, and which adapters list it: what the retry rule compares
  // (display_target.h: display_topology_signature). The warning is not raised here; the follow check owns it.
  const DisplayPick display = pick_display(enumerate_displays(), config_.display_id, config_.display_name);
  return display_topology_signature(display, gpu_adapters());
}

void ObsHost::refresh_capture_topology() {
  const auto facts = capture_recovery_facts();
  if (!facts.wanted || !facts.awake || facts.driver_backoff) {
    capture_topology_dirty_ = true;
    return;
  }
  const std::string topology = display_topology();
  if (topology != capture_topology_) {
    capture_topology_ = topology;
    ++capture_topology_revision_;
  }
}

void ObsHost::note_display_replan_failure(const std::string& wanted) {
  if (display_replan_failed_for_ != wanted) display_replan_attempts_ = 0;
  display_replan_failed_for_ = wanted;
  ++display_replan_attempts_;
  display_replan_retry_at_ = tick_ms();
  // The desk this refusal belongs to: equal next time means the same failed state, a different one a new episode.
  display_replan_topology_ = capture_topology_;
  display_replan_topology_at_ = display_replan_retry_at_;
  if (display_replan_attempts_ == kDisplayReplanMaxAttempts) {
    BX_LOG_WARN("display recovery for %s was refused %d times; it is not tried again until the desk changes",
                wanted.c_str(), display_replan_attempts_);
  }
}

void ObsHost::report_display_replan_failure(const std::string& wanted, const std::string& error) {
  if (!on_notice) return;
  if (!display_replan_report_due(display_replan_told_for_, wanted, display_replan_attempts_, kDisplayReplanMaxAttempts)) return;
  display_replan_told_for_ = wanted;
  const bool gave_up = display_replan_attempts_ >= kDisplayReplanMaxAttempts;
  on_notice(gave_up ? "Display recovery stopped" : "Display recovery failed",
            error + " " + (gave_up ? "BuffrX will not retry until the display changes." : "It will try again in a moment."));
}

bool ObsHost::rebuild_for_display(std::string& error) {
  display_restart_request_ = {};
  if (!initialized_) {
    error = "engine is not initialized";
    return false;
  }
  // Asleep there is no device to move: the wake plans the canvas and the card from config_ (configure_video
  // picks the display's own adapter), so nothing here has to be remembered.
  if (deep_idle_ || recovery_paused() || !capture_wanted() || capture_mode_now() != "display") return true;
  // A queued display change must not split a manual recording. The follow check asks again after it ends.
  // Nothing automatic resets the video while the driver is in backoff; the tick asks again.
  if (!buffrx::video_init_allowed(video_backoff_, tick_ms())) return true;
  if (capture_device_recovering()) return true;
  // Nothing to do when no display is captured any more, and nothing when the capture is already right: the device
  // reaches the display (a queued ask another rebuild answered, or the display moved back) and, with a Native output,
  // the canvas is the display's own size. An explicit Windows Graphics Capture choice needs no card, but it does need
  // the canvas planned again when its display's size changed: the size is the reason there, never the card. Each try
  // is a video reset and an emptied ring.
  const std::string wanted = capture_mode_now() == "display" ? monitor_device_name(config_) : std::string();
  if (wanted.empty()) return true;
  refresh_capture_topology();
  if (display_replan_attempts_ > 0 && capture_topology_ != display_replan_topology_) reset_display_replan();
  display_replan_topology_at_ = tick_ms();
  if (!display_replan_due(display_replan_failed_for_, wanted, display_replan_attempts_, tick_ms(),
                          display_replan_retry_at_, kDisplayReplanRetryMs, kDisplayReplanMaxAttempts, false)) return true;
  const bool all_displays = stitched_capture(config_);
  const bool follow_needed =
      all_displays ? stitch_rebuild_due(all_displays, stitched_signature_, buffrx::mm::layout_signature(multi_monitor_rects()),
                                        stitched_skipped_, tick_ms(), stitched_built_ms_, kStitchRetryMs)
                   : display_follow_needed(capture_display_device_, wanted);
  if (follow_needed) {
    if (rebuild_gate_.busy()) return true;
    {
      RebuildGuard rebuilding(rebuild_gate_);
      if (!configure_capture(config_, error, false, true)) {
        note_display_replan_failure(wanted);
        report_display_replan_failure(wanted, error);
        return false;
      }
    }
    if (on_notice && !all_displays) {
      const bool lost = pick_display(enumerate_displays(), config_.display_id, config_.display_name).primary_fallback;
      on_notice(lost ? "Display disconnected" : "Display reconnected",
                lost ? "Capturing the primary display until it comes back" : "Capturing the chosen display again");
    }
  }
  if (recording_busy() || save_busy()) return true;
  const auto target_size = [&](int& width, int& height) {
    // The mode the device serves: a followed game is the display, and the canvas was planned at the display's size.
    Config served = config_;
    if (follow_display_ && served.capture_mode == "game") served.capture_mode = "display";
    return desktop_target_size(sized_for_target(served), width, height);
  };
  const auto native_size_stale = [&]() {
    int width = 0;
    int height = 0;
    if (!target_size(width, height)) return false;  // the display's size is not known: nothing to plan
    const Config running = effective_config();
    return display_native_size_needs_replan(width, height, canvas_width_, canvas_height_,
                                            native_game_canvas_ || (running.output_width > 0 && running.output_height > 0),
                                            config_.capture_mode == "game" && follow_display_);
  };
  // The stitched picture has no one device to reach or restart: only its size can need a new plan.
  const bool needs_card = !all_displays && display_capture_needs_card(config_.display_method);
  if (needs_card) snapshot_device_outputs(device_outputs_, device_outputs_known_);
  auto reachability = device_reachability(device_outputs_, device_outputs_known_, wanted);
  const DisplayPick pick = pick_display(enumerate_displays(), config_.display_id, config_.display_name);
  const auto adapters = gpu_adapters();
  bool owner_known = false;
  for (const auto& adapter : adapters)
    if (adapter.luid.known && adapter.outputs_known && device_outputs_have(adapter.outputs, wanted)) owner_known = true;
  bool ready = capture_item_ready();
  const bool current = capture_display_device_ == wanted;
  char simulated_ms[32] = {};
  const size_t len = read_env("BUFFRX_TEST_DISPLAY_DEVICE_RESTART_MS", simulated_ms, sizeof(simulated_ms));
  const bool simulated = len > 0 && len < sizeof(simulated_ms) && read_env("BUFFRX_DATA_ROOT", nullptr, 0) &&
      needs_card && tick_ms() - capture_created_ms_ >= std::strtoul(simulated_ms, nullptr, 10) &&
      (config_.display_method == "dxgi" || (config_.display_method == "auto" && !(ready && current)));
  if (simulated) {
    reachability = DeviceReachability::unreachable;
    owner_known = true;
    BX_LOG_INFO("SIMULATED display device restart preflight");
  }
  if (wanted.empty()) return true;
  if (!all_displays && config_.display_method == "auto" && current && !ready &&
      capture_recovery_.backend_pending(capture_recovery_facts())) return true;
  if (!all_displays && display_device_restart_eligible(config_.display_method, reachability, owner_known, ready, current,
                                      tick_ms() - capture_created_ms_)) {
    auto proposed = display_recovery_chain_;
    if (advance_display_recovery(proposed, display_recovery_key(pick, adapters))) {
      display_restart_request_ = {wanted, proposed, follow_display_};
    } else {
      const std::string message = "Display capture could not reach the selected display after two restarts. Check the display connection or retry.";
      if (display_replan_attempts_ < kDisplayReplanMaxAttempts || display_replan_failed_for_ != wanted) {
        display_replan_failed_for_ = wanted;
        display_replan_attempts_ = kDisplayReplanMaxAttempts - 1;
        note_display_restart_failure(message);
      }
    }
    return true;
  }
  // An unreachable duplication route cannot be repaired by resetting the retained device. A working Auto
  // source can still need a canvas-only resize.
  if (needs_card && reachability == DeviceReachability::unreachable &&
      !(config_.display_method == "auto" && ready && current && native_size_stale())) return true;
  if (!native_size_stale()) {
    reset_display_replan();
    return true;
  }
  // What a video reset interrupts, read before it runs: the person is told the truth afterwards, once.
  const bool was_buffer = buffer_wanted();
  const bool was_recording = recording_busy();
  const bool was_timeline = timeline_writer_active();
  // The buffer's own words: "restarted" only while it is running, otherwise what it is doing. The reset empties the
  // ring either way, and a start that is still waiting for its first frame is not a restart.
  const auto buffer_words = [&]() -> std::string {
    if (buffer_active_) return "The buffer was cleared and restarted.";
    if (buffer_wanted()) return "The buffer was cleared and is starting again.";
    return "The buffer was stopped.";
  };
  // What the reset cost, read after it ran: the ring is empty and a recording that was running is a new file (or
  // gone). Said with the outcome either way, so nobody has to guess what happened to the footage.
  const auto footage_cost = [&]() {
    std::string detail;
    if (was_recording) detail = recording_busy() ? "The recording continued in a new file." : "The recording was stopped.";
    if (was_buffer) detail += std::string(detail.empty() ? "" : " ") + buffer_words();
    if (was_timeline) {
      detail += std::string(detail.empty() ? "" : " ") +
                (timeline_writer_active() ? "Timeline continued in a new segment." : "Timeline is paused.");
    }
    return detail;
  };
  force_video_rebuild_ = true;
  display_replan_running_ = true;
  const bool applied = apply(config_, false, error);
  display_replan_running_ = false;
  force_video_rebuild_ = false;
  // Each failed try advances the retry state once, whichever way it failed: the follow check waits half a minute
  // and stops after kDisplayReplanMaxAttempts until the desk changes (display_target.h has the rule).
  if (!applied) {
    note_display_replan_failure(wanted);
    const std::string cost = footage_cost();
    if (!cost.empty()) error += " " + cost;
    BX_LOG_WARN("the capture could not be rebuilt for the display: %s", error.c_str());
    report_display_replan_failure(wanted, error);
    return false;
  }
  // The canvas is planned from the display's size, so the size asked for is the size it should have now. One that did
  // not take is bounded like a refused card: a reset every tick for a size that never arrives would cut every
  // recording and empty the ring for nothing.
  if (native_size_stale()) {
    note_display_replan_failure(wanted);
    const std::string cost = footage_cost();
    error = "The display's size could not be applied to the capture.";
    if (!cost.empty()) error += " " + cost;
    BX_LOG_WARN("the canvas was not planned at the display's size after a rebuild", wanted.c_str());
    report_display_replan_failure(wanted, error);
    return false;
  }
  reset_display_replan();
  if ((was_buffer || was_recording || was_timeline) && on_notice) {
    // A failed snapshot cannot prove the device reached the display.
    std::string detail;
    if (was_recording) detail = recording_busy() ? "The recording continued in a new file." : "The recording was stopped.";
    if (was_buffer) detail += std::string(detail.empty() ? "" : " ") + buffer_words();
    // Timeline is brought back by the tick after every rebuild, in a new segment.
    if (was_timeline) detail += std::string(detail.empty() ? "" : " ") + "Timeline starts a new segment.";
    on_notice("The display's size changed", detail);
  }
  return true;
}

// The latest of: a stall restart, a game-capture stall stop, an output stopped on an encode error, a device reset in libobs.
uint32_t ObsHost::last_fault_ms() const {
  const uint32_t ours = fault_tick_.load();
  const uint32_t lost = static_cast<uint32_t>(libobs_device_lost_at_ms());
  if (ours == 0) return lost;
  if (lost == 0) return ours;
  return static_cast<int32_t>(ours - lost) >= 0 ? ours : lost;
}

// Runs on libobs's thread (an output's stop signal): only sets what the tick reads.
void ObsHost::note_output_stop_code(long long code) {
  if (code != -8) return;  // OBS_OUTPUT_ENCODE_ERROR
  const uint32_t now = tick_ms();
  fault_tick_ = now == 0 ? 1 : now;
  encoder_spent_ = true;
  encoder_death_pending_ = true;
}

namespace {
const char* ladder_rung_name(int rung) {
  if (rung == 1) return "its system-memory variant";
  return rung == 2 ? "H.264" : "software H.264";
}
}  // namespace

// The encoder died twice in ten minutes: one rung down, as a layer, remembered for this GPU and driver.
bool ObsHost::apply_ladder_step(std::string& error) {
  if (manual_recording_active() || manual_closed_ || save_busy() || ring_kept_for_salvage_ || stuck_outputs_ > 0) {
    ladder_pending_ = true;  // a rebuild would cut the recording in two, or drop a save: it waits for them to end
    return false;
  }
  // A recording that is only waiting to start is not in the way: it is put back once the new encoder is there.
  struct HoldRequest {
    ObsHost& host;
    const bool pending;
    ~HoldRequest() {
      if (!pending) return;
      host.recording_request_ms_ = tick_ms();
      host.recording_pending_ = true;
    }
  } hold{*this, recording_pending_.exchange(false)};
  if (std::exchange(reask_encoders_, false) && !refuse_step_) {
    retry_refused_encoders(true);
    return true;
  }
  const Config running = effective_config();
  const bool hdr = hdr_lane_active(running);
  const std::string failed = encoder_id_;
  // A picture wider than hardware H.264 takes has no H.264 rung, and the CPU cannot keep up with it: a codec that dies there is given
  // up at that size, and the wide plan picks the other one or scales to 4096, where the ladder works as usual.
  const bool wide = !hdr && buffrx::h264_locked(buffrx::encoder_vendor_of(failed) != "software", refusal_key(failed, running).width);
  const bool will_not_start = std::exchange(refuse_step_, false);
  if (will_not_start || wide) {
    buffrx::refuse_encoder(refused_encoders_, refusal_key(failed, running));
    if (wide) {
      for (const std::string& id : hardware_ids(running, encoder_codec(failed))) {
        buffrx::refuse_encoder(refused_encoders_, refusal_key(id, running));
      }
    }
    // HDR may only move to another HDR encoder. With none left it takes the way out below, to SDR.
    bool next_there = !hdr;
    if (hdr) {
      Config automatic = running;
      automatic.encoder = "auto";
      for (const std::string& id : choose_encoder_ids(automatic)) {
        const buffrx::RefusedEncoder key = refusal_key(id, running);
        if (encoder_codec(id) == running.codec && hdr_contract_for_id(id).eligible &&
            !buffrx::encoder_refused(refused_encoders_, key.id, key.codec, key.width, key.height, key.fps, key.hdr)) {
          next_there = true;
        }
      }
    }
    if (next_there) {
      BX_LOG_WARN("the video encoder %s%s; trying the next one", failed.c_str(), will_not_start ? " would not start" : " stopped twice within ten minutes");
      force_encoder_rebuild_ = true;
      const bool ok = apply(config_, true, error);
      force_encoder_rebuild_ = false;
      // One card for one fault. The one about the width says more than this one, and this one more than the codec fallback's.
      if (!wide_notice_ && ok && (!will_not_start || start_notice_due(running, encoder_id_))) {
        pending_notice_title_ = "Encoder changed";
        pending_notice_detail_ = "The " + failed + (will_not_start ? " encoder would not start" : " encoder stopped twice within ten minutes") + ", so BuffrX now uses " + encoder_id_ +
                                 ". Your settings are unchanged.";
      }
      return ok;
    }
  }
  const bx::HdrDeathFallback hdr_fallback = bx::hdr_death_fallback(
      hdr_native_active_ || (explicit_hdr_requested(config_) && !hdr_startup_sdr_layer_ &&
                             hdr_auto_screen_ != bx::HdrAutoScreen::sdr),
      explicit_hdr_requested(config_));
  if (hdr_fallback.sdr_layer || hdr_fallback.auto_failed) {
    const std::string reason = "The HDR encoder " + encoder_id_ + (will_not_start ? " would not start" : " stopped twice within ten minutes") +
                               ", so BuffrX records SDR for now. Choose HDR again to retry.";
    if (hdr_fallback.sdr_layer) {
      hdr_startup_sdr_layer_ = true;
      hdr_startup_sdr_reason_ = reason;
      sync_hdr_layer_state();
    }
    if (hdr_fallback.auto_failed) {
      hdr_auto_failed_ = true;  // until the screen's reading changes (refresh_hdr_auto_screen)
      hdr_auto_failure_reason_ = reason;
    }
    BX_LOG_WARN("%s", reason.c_str());
    // An internal rebuild: apply keeps the layer (only a person's apply retries HDR).
    force_encoder_rebuild_ = true;
    const bool ok = apply(config_, true, error);
    force_encoder_rebuild_ = false;
    if (hdr_fallback.sdr_layer) sync_hdr_layer_state();
    if (on_notice) on_notice("HDR stopped", reason);
    return ok;
  }
  const std::string failed_id = encoder_id_;
  const bool has_system_variant = [&] {
    for (const std::string& id : choose_encoder_ids(effective_config())) {
      if (buffrx::encoder_is_system_memory(id)) return true;
    }
    return false;
  }();
  const int before = ladder_rung_now();
  const int next = buffrx::ladder_next_rung(before, has_system_variant, effective_config().codec == "h264",
                                            buffrx::encoder_vendor_of(failed_id) == "software");
  if (next == before) return false;
  ladder_key_ = ladder_key_now();
  ladder_rung_ = next;
  capacity_write_step(ladder_path_, ladder_key_, next);
  BX_LOG_WARN("the video encoder %s died twice within ten minutes: stepping down to rung %d of %d (%s)", failed_id.c_str(), next,
              buffrx::kMaxLadderRung, ladder_rung_name(next));
  force_encoder_rebuild_ = true;
  const bool ok = apply(config_, true, error);
  force_encoder_rebuild_ = false;
  if (on_notice) {
    on_notice("Encoder changed", "The " + failed_id + " encoder kept stopping, so BuffrX now uses " + std::string(ladder_rung_name(next)) +
                                     ". Your settings are unchanged.");
  }
  return ok;
}

// "Start from full speed again" also forgets the rung: the layer goes and so does its record.
void ObsHost::clear_encoder_ladder() {
  const std::string crash_path = data_root_ + fs::kSep + "driver_crash.json";
  if (buffrx::CrashMarker marker; buffrx::crash_marker_read(crash_path, marker) && marker.encoder_crashes > 0) {
    buffrx::crash_marker_forget_encoder(marker);
    write_file_atomic(crash_path, buffrx::crash_marker_to_json(marker).dump(2));
  }
  const bool stepped = ladder_rung_now() > 0;
  if (ladder_rung_ != 0 || !ladder_key_.empty()) {
    capacity_forget_key(ladder_path_, ladder_key_);
    ladder_rung_ = 0;
    ladder_key_.clear();
    encoder_crash_reason_.clear();
    encoder_deaths_ = buffrx::EncoderDeaths{};
  }
  start_notice_.asked_again();  // a press is answered, also when the encoder still will not start
  retry_refused_encoders(stepped);  // the press is about now, not about the next start
}

// Gives the running buffer another video encoder, built at effort `step`, without emptying it (plan 008). One encoder at a time: Timeline's
// segment and the ring's output stop, the new encoder is bound to the ring and the ring starts again with its footage kept (a new epoch,
// ring_output.cpp), and Timeline's own tick opens a new segment on the new encoder as it does after any rebuild. The gap is the encoder's
// start, a tenth of a second or so. Runs on the action worker, which holds the engine lock, so nothing here waits for the tick.
bool ObsHost::swap_encoder(int step, int divisor, std::string& error) {
  if (!initialized_ || deep_idle_) {
    error = "the buffer is not running";
    return false;
  }
  if (dedupe_wanted()) {
    error = "encoder swaps are unavailable while Timeline deduplication is enabled";
    return false;
  }
  // One rebuild at a time. Let go before the fallback below, which is a rebuild itself.
  auto rebuilding = std::make_unique<RebuildGuard>(rebuild_gate_);
  if (!replay_ || !obs_output_active(replay_) || buffer_stopping_ || !buffer_intent_ || !video_encoder_) {
    error = "the buffer is not running";
    return false;
  }
  // A manual recording is one file that never splits; a save in flight is reading the ring; a driver that just faulted is not to be
  // asked for a new encoder session (the encoder step that hung the engine once).
  if (recording_busy()) {
    error = "a recording is running";
    return false;
  }
  if (save_in_flight_ || !save_queue_.empty()) {
    error = "a clip is being saved";
    return false;
  }
  if (buffrx::governor_held(tick_ms(), last_fault_ms())) {
    error = "the graphics driver faulted a moment ago";
    return false;
  }
  const uint32_t began = tick_ms();
  bool prepared = false;
  ring_call("swap_prepare", "ok", &prepared);
  if (!prepared) {
    error = "the ring is being written";
    return false;
  }
  encoder_swapping_ = true;
  struct Done {
    std::atomic<bool>& flag;
    ~Done() { flag = false; }
  } done{encoder_swapping_};

  // The new encoder is built before anything stops: creating it opens no hardware session (the start does), so this costs the gap nothing.
  obs_encoder_t* const old_encoder = video_encoder_;
  const int old_step = governor_step_;
  const int old_divisor = frame_divisor_;
  video_encoder_ = nullptr;
  governor_step_ = step;
  frame_divisor_ = std::max(1, divisor);
  std::string build_error;
  if (!build_video_encoder(encoder_id_, effective_config(), build_error)) {
    video_encoder_ = old_encoder;
    governor_step_ = old_step;
    frame_divisor_ = old_divisor;
    ring_call("swap_cancel");
    error = "the new encoder could not be created: " + build_error;
    return false;
  }
  obs_encoder_t* const new_encoder = video_encoder_;

  // Timeline's segment shares the encoder, so it closes first and the tick resumes it on the new one (the path a rebuild takes).
  bool segment = false;
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    segment = timeline_writer_.load() && (recording_ != nullptr || recording_active_);
  }
  if (segment) {
    if (!timeline_paused_) {
      timeline_paused_ = true;
      timeline_pause_state_ = TimelineState::PausedRebuild;
      timeline_paused_at_ms_ = tick_ms();
    }
    stop_primary_recording();
    const uint32_t waited = tick_ms();
    for (;;) {
      bool active = false;
      {
        std::lock_guard<std::mutex> lock(recording_mutex_);
        active = recording_ && obs_output_active(recording_);
      }
      if (!active) break;
      if (tick_ms() - waited > 3000) {
        // The old Timeline output still owns an active encoder session. Starting another one here can exceed the device's session limit.
        obs_encoder_release(new_encoder);
        video_encoder_ = old_encoder;
        governor_step_ = old_step;
        frame_divisor_ = old_divisor;
        ring_call("swap_cancel");
        error = "the Timeline segment did not stop in time";
        BX_LOG_WARN("the encoder swap was given up: %s", error.c_str());
        return false;
      }
      sleep_ms(2);
    }
  }

  stop_replay(false);
  const uint32_t stop_began = tick_ms();
  while (obs_output_active(replay_) && tick_ms() - stop_began < 5000) sleep_ms(1);
  if (obs_output_active(replay_)) {
    // Neither forced nor cancelled: the ring is still asked to keep its footage, and the stop finishes with the next packet. The old encoder is
    // still the one it is bound to, so the watchdog's restart continues the same footage (the ask is good for twenty seconds).
    buffer_active_ = false;
    if (video_encoder_ != old_encoder) obs_encoder_release(video_encoder_);
    video_encoder_ = old_encoder;
    governor_step_ = old_step;
    frame_divisor_ = old_divisor;
    error = "the buffer did not stop in time";
    BX_LOG_WARN("the encoder swap was given up: %s", error.c_str());
    return false;
  }
  const uint32_t stopped_ms = tick_ms() - stop_began;

  const auto start_with = [&](obs_encoder_t* encoder, int fail_when) {
    obs_output_set_video_encoder(replay_, encoder);
    if (swap_test_fail_ >= fail_when) return false;
    count_encoder_start();
    run_frames_ = 0;
    silence_watch_ = buffrx::SilenceWatch{};
    return obs_output_start(replay_);
  };
  bool started = start_with(new_encoder, 1);
  bool restored_old = false;
  if (!started) {
    BX_LOG_WARN("the new encoder would not start (%s); starting the previous settings again",
                obs_output_get_last_error(replay_) ? obs_output_get_last_error(replay_) : "no reason given");
    started = start_with(old_encoder, 2);
    restored_old = started;
    if (!started) {
      // Neither would start: what the ring holds is written out while it still can be, and the buffer is rebuilt the ordinary way.
      BX_LOG_ERROR("neither the new nor the previous encoder would start; saving the ring, then rebuilding the buffer");
      ring_kept_for_salvage_ = true;
      salvage_buffer("the encoder could not be swapped", true);
      ring_kept_for_salvage_ = false;
      ring_call("swap_cancel");
      obs_output_set_video_encoder(replay_, old_encoder);
      obs_encoder_release(new_encoder);
      video_encoder_ = old_encoder;
      governor_step_ = old_step;
      frame_divisor_ = old_divisor;
      buffer_active_ = false;
      error = "the buffer could not restart on a new encoder; it is rebuilt";
      std::string rebuild_error;
      force_encoder_rebuild_ = true;
      Config again = config_;
      encoder_swapping_ = false;
      rebuilding.reset();
      const bool rebuilt = apply(again, true, rebuild_error);
      force_encoder_rebuild_ = false;
      if (!rebuilt) error += " (" + rebuild_error + ")";
      return false;
    }
  }
  if (restored_old) {
    obs_encoder_release(new_encoder);
    video_encoder_ = old_encoder;
    governor_step_ = old_step;
    frame_divisor_ = old_divisor;
    error = "the new encoder would not start; the previous settings carry on";
  } else {
    obs_encoder_release(old_encoder);  // the ring's output and Timeline's old output let go of theirs
  }
  encoder_watch_ = buffrx::EncoderWatch{};  // the new encoder counts its frames from zero: that is not a frozen encoder
  buffer_active_ = true;
  BX_LOG_NOTE("encoder swap: %s at effort step %d -> %d, divisor %d -> %d, output down %u ms, whole swap %u ms%s", encoder_id_.c_str(), old_step, step,
              old_divisor, frame_divisor_, stopped_ms, tick_ms() - began, restored_old ? " (the new encoder failed; the old one carries on)" : "");
  return !restored_old;
}

// The splitter's word that the session is writing a new file. It runs on the output's own thread, inside
// libobs, where no engine lock may be taken and nothing may block, so the signal only queues the path and the
// tick does the rest here: the span that closed goes into the index queue (pending_chunk_publish writes it
// once its writer has let go of the file) and the open span follows the new file. Caller holds recording_mutex_.
void ObsHost::poll_timeline_split(uint32_t now) {
  std::vector<SplitChange> changes;
  {
    std::lock_guard<std::mutex> lock(split_mutex_);
    changes.swap(split_changes_);
  }
  for (const SplitChange& change : changes) {
    const uint32_t boundary = change.at_ms != 0 ? change.at_ms : now;
    if (!timeline_chunks_.change(change.file, boundary)) {
      BX_LOG_WARN("a timeline file change was not taken: %s", change.file.c_str());
      continue;
    }
    current_chunk_ = change.file;
    current_chunk_start_ms_ = timeline_chunks_.current_start_ms();
    // The muxer's own split: this file is written with the same plan as the segment it belongs to.
    note_chunk_audio_layout(change.file);
    // The new file begins on the frame the splitter cut on, so no first-frame correction is owed for it.
    chunk_start_unconfirmed_ = false;
    library_hold(change.file);
    BX_LOG_INFO("timeline segment file: %s", change.file.c_str());
  }
  for (const TimelineSpan& span : timeline_chunks_.take_closed()) {
    queue_session_chunk(span.file, span.start_ms, span.end_ms);
    // Closed and filed: the library may list it again. Its index entry still waits for the writer.
    library_release(span.file);
  }
}

void ObsHost::clear_split_queue() {
  std::lock_guard<std::mutex> lock(split_mutex_);
  split_changes_.clear();
}

void ObsHost::note_chunk_audio_layout(const std::string& file) {
  if (file.empty() || audio_plan_.track_count <= 1) return;
  // The labels are recorded now, at the routing this segment was started with; the media's identity is
  // bound when the writer has closed (pending_chunk_publish_locked), so an unfinished chunk is an import
  // rather than a claim about bytes that are still growing.
  if (!write_audio_sidecar_pending(file, audio_plan_)) {
    BX_LOG_WARN("the audio track labels for the timeline chunk %s were not written", file.c_str());
  }
}

// One closed span into the index queue, with the session's wall clock. Filed, not yet indexed: the entry waits
// until nobody holds the file (pending_chunk_publish_locked), because an index that names a file a writer still
// holds is a cut or a playback that fails. Caller holds recording_mutex_.
void ObsHost::queue_session_chunk(const std::string& file, uint32_t start_ms, uint32_t end_ms) {
  if (file.empty() || session_.id.empty()) return;
  SessionChunk chunk;
  chunk.file = file;
  chunk.start_ms = start_ms;
  chunk.end_ms = end_ms;
  // The session's wall start plus the span's offset on the tick clock; a manual recording never changes
  // encoder, so it stays in epoch 0.
  const int64_t session_wall_ms = session_.started_at * 1000;
  chunk.wall_start_ms = session_wall_ms + static_cast<int64_t>(start_ms - session_.started_ms);
  chunk.wall_end_ms = chunk.wall_start_ms + static_cast<int64_t>(end_ms - start_ms);
  chunk.published = true;
  chunk.epoch = timeline_epoch_;
  pending_chunks_.push_back(PendingChunk{session_.id, chunk, tick_ms()});
}

void ObsHost::reap_output(obs_output* output, const std::string& delete_path, obs_encoder* video_encoder,
                          std::vector<obs_encoder*> audio_encoders) {
  const bool stuck = obs_output_active(output);
  if (stuck) ++stuck_outputs_;
  if (!reaper_.push(ReapJob{output, delete_path, video_encoder, audio_encoders, stuck})) {
    // The reaper is shutting down: nothing else is running, so waiting here starves nobody. A stuck one is waited for as well, because its
    // encoder must not be torn down inside a driver call; shutdown's own limit ends a wait that never ends.
    obs_output_release(output);
    if (video_encoder) obs_encoder_release(video_encoder);
    for (obs_encoder* encoder : audio_encoders) obs_encoder_release(encoder);
    if (!delete_path.empty()) {
      fs::remove_file(delete_path);
      library_release(delete_path);
    }
  }
}

void ObsHost::index_open_chunk(uint32_t now) {
  // An output that wrote no frame left a container with nothing in it. It is deleted, not indexed: the
  // library listed it as a zero second clip that no player opens (a double tap on the record key made one).
  // This only matches a segment's first file: one the splitter opened just before the stop is seen when it is published.
  const bool empty = closed_chunk_frames_ == 0 && closed_chunk_path_ == current_chunk_ && !current_chunk_.empty() &&
                     !closed_chunk_path_.empty();
  if (!empty) queue_session_chunk(current_chunk_, current_chunk_start_ms_, now);
  // The chunk is closed and filed, so the library may show it again. An empty one is deleted first, and
  // its hold with it, so the library never lists a file that is gone.
  if (!current_chunk_.empty()) {
    if (empty && fs::remove_file(current_chunk_)) {
      BX_LOG_INFO("an empty recording chunk was dropped: %s", current_chunk_.c_str());
    }
    // A manual recording kept on the fallback encoder path has no session to publish it, so its labels
    // are written here, once the writer has closed. A file still held by its writer gets none: it reads
    // as an import, and no claim is made about bytes that can still change.
    // shortcut: the fallback encoder path keeps the backup track (silenced where a removed or muted program
    // was heard); remux it like release_manual_recording if that path is ever common.
    if (!empty && session_.id.empty()) {
      if (file_writer_closed(current_chunk_)) {
        const AudioRoutingPlan plan =
            auto_pipeline(config_)
                ? audio_plan_for_span(0, uptime_ms(), true)
                : manual_audio_plan_;
        const uint64_t now64 = uptime_ms();
        bool queued = false;
        if (mixer_group_audio(config_) && spare_track_index(plan) >= 0 &&
            !leak_journal_.blocked_in(auto_tick64(current_chunk_start_ms_, now64), now64).empty()) {
          RecordingRemux job;
          job.path = current_chunk_;
          job.plan = plan;
          job.silence_only = true;
          queued = remux_worker_.push(std::move(job));
          if (!queued) silence_backup_track(current_chunk_, spare_track_index(plan), std::chrono::milliseconds(200));
        }
        if (!queued && !write_audio_sidecar(current_chunk_, plan)) {
          BX_LOG_WARN("the audio track labels for %s were not written", current_chunk_.c_str());
        }
        if (!queued && on_recording_saved) on_recording_saved(current_chunk_);
      } else {
        BX_LOG_WARN("the audio track labels for %s were not written: its writer had not closed",
                    current_chunk_.c_str());
      }
    }
    library_release(current_chunk_);
  }
  current_chunk_.clear();
}

// The other half of index_open_chunk. A closed chunk goes into the index only once its file is final:
// an entry written while a writer still holds the file names footage that cannot be read yet, and a
// cut or a playback made from it would fail. The file is never deleted on a timeout - what the encoder
// wrote is still the person's footage - and the chunk stays pending, logged once, until the writer closes.
void ObsHost::pending_chunk_publish(uint32_t now) {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  pending_chunk_publish_locked(now, true);
}

void ObsHost::pending_chunk_publish_locked(uint32_t now, bool settle) {
  const uint64_t now64 = uptime_ms();
  for (std::ptrdiff_t index = 0; index < static_cast<std::ptrdiff_t>(pending_chunks_.size());) {
    PendingChunk& pending = pending_chunks_[static_cast<size_t>(index)];
    if (file_writer_closed(pending.chunk.file)) {
      // The writer had opened the next piece when it was stopped, and never wrote a frame into it.
      if (mp4_header_only(pending.chunk.file) && fs::remove_file(pending.chunk.file)) {
        fs::remove_file(audio_sidecar_path(pending.chunk.file));
        BX_LOG_INFO("an empty timeline piece was dropped: %s", pending.chunk.file.c_str());
        pending_chunks_.erase(pending_chunks_.begin() + index);
        continue;
      }
      // Stopped within a frame of a split, the last piece holds sound and no picture: it is not footage.
      if (mp4_video_missing(pending.chunk.file)) {
        BX_LOG_INFO("a timeline piece with no picture was left out: %s", pending.chunk.file.c_str());
        pending_chunks_.erase(pending_chunks_.begin() + index);
        continue;
      }
      // Automatic lanes collect the names that were on them during this chunk; a program that arrived
      // after the chunk opened is named before the labels are bound to the final bytes. A chunk's span is
      // kept on Windows' 32-bit tick, so it is placed on the journal's 64-bit clock here.
      if (auto_pipeline(config_) && audio_plan_.track_count > 1) {
        const uint64_t start64 = auto_tick64(pending.chunk.start_ms, now64);
        const uint64_t end64 = auto_tick64(pending.chunk.end_ms, now64);
        const bool spare = mixer_group_audio(config_) && spare_track_index(audio_plan_) >= 0;
        // The session meters are read once a tick: a chunk is judged after the reading that covers its end.
        if (settle && spare && now - pending.chunk.end_ms < kSpareSettleMs) {
          ++index;
          continue;
        }
        std::vector<LeakInterval> leaks = spare ? leak_journal_.slice(start64, end64)
                                                : std::vector<LeakInterval>{};
        const AudioRoutingPlan plan = audio_plan_for_span(start64, end64, false);
        if (spare && !leak_journal_.blocked_in(start64, end64).empty()) {
          if (!silence_backup_track(pending.chunk.file, spare_track_index(plan), std::chrono::milliseconds(0))) {
            ++index;
            continue;
          }
          // Its backup copy is silence now: no later save may put it in front.
          leaks.push_back(LeakInterval{LeakKind::unavailable, "", 0, end64 - start64});
        }
        write_audio_sidecar_pending(pending.chunk.file, plan, spare ? &leaks : nullptr);
      }
      // The writer has let go: the bytes are final, so the pending labels can name them. A failure here
      // costs the labels, not the footage: the chunk reads as an import and both files stay.
      if (!bind_audio_layout(pending.chunk.file)) {
        BX_LOG_WARN("the audio track labels for the timeline chunk %s could not be bound to its final file",
                    pending.chunk.file.c_str());
      }
      std::string error;
      // The session may have closed in the pass that queued the chunk (the last chunk of a recording), and
      // then session_ is empty: the entry goes to the index on disk instead, under the session it belongs to.
      SessionEntry closed;
      SessionEntry* target = &session_;
      if (pending.session_id != session_.id) {
        if (!session_store_load_one(pending.session_id, closed, error)) {
          // A session deleted or pruned has no index left to publish into; anything else is a failed read
          // and the entry waits for a later tick.
          const std::string index_path = session_store_root() + fs::kSep + pending.session_id + fs::kSep + "index.json";
          if (!fs::exists(index_path)) {
            if (!pending.failure_logged) {
              pending.failure_logged = true;
              BX_LOG_WARN("a chunk was not indexed: %s", error.c_str());
            }
            pending_chunks_.erase(pending_chunks_.begin() + index);
            continue;
          }
          if (!pending.failure_logged) {
            pending.failure_logged = true;
            BX_LOG_WARN("a chunk was not indexed: %s", error.c_str());
          }
          ++index;
          continue;
        }
        target = &closed;
      }
      if (!session_store_append_chunk(*target, pending.chunk, error)) {
        if (!pending.failure_logged) {
          pending.failure_logged = true;
          BX_LOG_WARN("a chunk was not indexed: %s", error.c_str());
        }
        ++index;
        continue;
      } else if (target == &session_) {
        dedupe_note_chunk(session_.id, pending.chunk);
      }
      pending_chunks_.erase(pending_chunks_.begin() + index);
      continue;
    }
    if (now - pending.since_ms >= kPendingPublishTimeoutMs) {
      // A file that is not there has no writer to wait for: kept, it would leave the session open at shutdown.
      if (!fs::exists(pending.chunk.file) &&
          fs::error_is_missing(fs::last_error())) {
        BX_LOG_ERROR("a chunk has no file and is left out of the index: %s", pending.chunk.file.c_str());
        pending_chunks_.erase(pending_chunks_.begin() + index);
        continue;
      }
      if (!pending.timeout_logged) {
        pending.timeout_logged = true;
        BX_LOG_ERROR("a chunk stayed open for %u ms; it stays pending until its writer closes: %s",
                     now - pending.since_ms, pending.chunk.file.c_str());
      }
    }
    ++index;
  }
}

void ObsHost::close_session(uint32_t now) {
  recording_active_ = false;
  if (session_.id.empty()) return;
  // A chunk whose file is already final goes into the index now, before the session is measured for
  // retention, so the budget counts the last chunk of the session it just closed.
  pending_chunk_publish_locked(now);
  const std::string session_id = session_.id;
  std::string error;
  if (!session_store_close(session_, now, error)) {
    BX_LOG_WARN("the session index was not closed: %s", error.c_str());
  }
  session_ = SessionEntry{};
  // The next session starts at epoch 0 with no layout before it.
  timeline_layout_.clear();
  timeline_epoch_ = 0;
  note_open_timeline("");
  // No session is open any more, so the Timeline writer is not active: a failed rotation, a stop the tick
  // finished and a plain stop all end here, and a manual recording must not be refused for ever by one.
  timeline_writer_ = false;
  // A manual stop that was waiting for this close is done with it too.
  timeline_closing_ = false;
  timeline_segment_stopping_ = false;
  // A closed session keeps nothing of the pause: the next one begins where it began.
  timeline_paused_ = false;
  timeline_pause_state_ = TimelineState::Off;
  timeline_paused_at_ms_ = 0;
  timeline_game_exe_.clear();
  BX_LOG_INFO("recording session closed: %s", session_id.c_str());
  // A clips folder moved during the session: the store follows it now that nothing is open.
  const std::string wanted_root = sessions_dir(config_);
  if (session_store_root() != wanted_root) session_store_init(wanted_root);
  prune_sessions("");
  if (on_session_changed) on_session_changed(session_id, true);
}

void ObsHost::process_closed_chunk() {
  // A stop libobs never answered (no "stop" signal within the grace period) is finished anyway, so a
  // session can never stay open behind the user's back.
  const uint32_t asked = stop_requested_ms_;
  const uint32_t grace_ms = buffrx::recording_stop_grace_ms();
  const bool overdue = !chunk_closed_ && asked != 0 && tick_ms() - asked > grace_ms;
  if (!overdue && !chunk_closed_.exchange(false)) return;
  bool restore_after = false;
  // A fault that should cost the ring nothing: set inside the lock, acted on after it.
  bool salvage = false;
  {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  // A signal from an output the engine has already let go of (a stop it forced, then the output's own
  // answer arriving late) is nothing: handling it would close a recording that is running now.
  if (!recording_ && !overdue) {
    stop_requested_ms_ = 0;
    return;
  }
  // Nobody asked for this stop - not the user, not a chunk boundary - so the output ended by itself: the
  // encoder or the muxer failed, or the disk refused a write. That used to close the session in silence.
  const bool unexpected =
      buffrx::recording_stop_unexpected(recording_ != nullptr, stop_requested_ms_ != 0, overdue);
  stop_requested_ms_ = 0;
  bool resume = false;
  if (unexpected) {
    // A shared encoder that was refused shows up as an output that stops within moments of starting: the
    // recording then gets encoders of its own (the way it always had) rather than failing again. Timeline
    // has none of its own, so one of its segments dying says nothing about sharing the encoders.
    if (recording_shared_ && !timeline_writer_.load() && tick_ms() - current_chunk_start_ms_ < 3000) {
      BX_LOG_WARN("the recording stopped moments after starting on the ring's encoders; using its own from now on");
      shared_encoders_ok_ = false;
    }
    const long long code = recording_stop_code_.exchange(0);
    const char* reason = recording_ ? obs_output_get_last_error(recording_) : nullptr;
    const std::string detail = std::string("code ") + std::to_string(code) + (reason && *reason ? std::string(": ") + reason : std::string());
    BX_LOG_WARN("the recording stopped by itself (%s)", detail.c_str());
    salvage = true;
    // Whether a session is open or not: a manual recording is one file with no index, and it used to be
    // finished here, so one output failure took the rest of the recording with it. The budget is what
    // keeps an output that fails again and again from being restarted for ever.
    resume = buffrx::recording_resume_allowed(recording_resume_budget_, tick_ms());
    last_error_ = resume ? "the recording stopped by itself and carries on in a new file (" + detail + ")"
                         : "the recording stopped by itself (" + detail + ")";
    // A Timeline that carries on lost nothing the person started: the card about the encoder says what happened.
    if (on_error && !(resume && timeline_writer_.load())) on_error("recording", last_error_);
  }
  if (overdue && recording_) {
    // libobs never finished this stop, and releasing an output whose stop is still pending blocks
    // forever. Ask it to stop once more, then abandon only if that does not land either.
    BX_LOG_WARN("the recording output did not report its stop within %u ms; forcing it", grace_ms);
    const char* last_err = obs_output_get_last_error(recording_);
    if (last_err && *last_err) BX_LOG_WARN("recording output last error: %s", last_err);
    obs_output_force_stop(recording_);
    // Two seconds, not a token wait: this is the one place a wait protects footage. An output that lands
    // here has written its moov and can be indexed; one that does not is unreadable and must not be.
    if (!bring_output_down(recording_, 1000)) {
      BX_LOG_WARN("the recording output did not report its stop after a forced stop; abandoning it");
      signal_handler_disconnect(obs_output_get_signal_handler(recording_), "stop", &ObsHost::on_recording_stopped, this);
      // The chunk writer is fragmented MP4, so the prefix it wrote is playable even without its final moov:
      // the file stays, and a restart's recovery indexes it into the session. It is not indexed now, while
      // its writer may still hold it. The release waits on a thread of its own; the window thread must not.
      const std::string abandoned = current_chunk_;
      obs_output* output = recording_;
      recording_ = nullptr;
      current_chunk_.clear();
      // The abandoned output still uses its own encoders until it lets go of them: the reaper releases ours after the
      // output. Dropping these here leaked the NVENC or x264 session for the rest of the process.
      obs_encoder* abandoned_video = recording_video_encoder_;
      std::vector<obs_encoder*> abandoned_audio;
      abandoned_audio.swap(recording_audio_encoders_);
      recording_video_encoder_ = nullptr;
      ++abandoned_outputs_;
      // Its splitter's queue goes with it: the prefix that was written is left for recovery, not indexed now.
      timeline_chunks_ = TimelineFileIndex{};
      clear_split_queue();
      reap_output(output, std::string(), abandoned_video, std::move(abandoned_audio));
      BX_LOG_WARN("the abandoned chunk is kept for recovery: %s", abandoned.c_str());
      last_error_ = "the recording output stopped responding; the recording was closed with what was written";
      if (on_error) on_error("recording", last_error_);
    } else {
      // Forced down: let go of it now, so its own late answer finds nothing to act on and a new recording
      // can start. The file is closed with what the encoder had delivered.
      release_current_output();
      chunk_closed_ = false;
    }
  } else {
    // Outside libobs's signal now, so the finished output and its encoders can be released safely.
    release_current_output();
  }

  const uint32_t now = tick_ms();
  const bool has_session = !session_.id.empty();
  // A file the splitter opened between the last tick and this stop: that one is what was open, and the file
  // before it is a closed span. Taken before the last span is indexed, so the index ends at the real file.
  poll_timeline_split(now);
  index_open_chunk(now);
  // The segment's file index ends with its output: a resume begins a new first span.
  timeline_chunks_ = TimelineFileIndex{};

  std::string error;
  const bool continuing = resume;
  // chunk_closed_action's rule is written per session, and a manual recording has none: a resume there is
  // still "open the next file on the running encoder", never "finish".
  const ChunkClosedAction action =
      (!has_session && resume) ? ChunkClosedAction::rotate : chunk_closed_action(has_session, continuing);
  bool keep_session = false;
  switch (action) {
    case ChunkClosedAction::finish_single:
      recording_active_ = false;
      restore_after = restore_buffer_after_recording_;
      break;
    case ChunkClosedAction::rotate:
      if (start_recording_output(error)) {
        if (has_session && on_session_changed) on_session_changed(session_.id, false);
        return;
      }
      BX_LOG_WARN("the next chunk could not start: %s", error.c_str());
      last_error_ = error;
      if (on_error) on_error("recording", error);
      break;  // the session closes with the chunks it has
    case ChunkClosedAction::close_session:
      // A Timeline pause closes the segment, not the session: the writer may resume into it until
      // timeline_session_should_close says otherwise. A real stop has already cleared timeline_writer_.
      keep_session = timeline_paused_ && timeline_writer_.load();
      break;
  }
  if (keep_session) {
    recording_active_ = false;
  } else {
    close_session(now);
    // A manual recording has no session, so close_session returns before it tells anyone. The output is released
    // above and the file is closed: say so now, or the library waits for the refresh button.
    if (action == ChunkClosedAction::finish_single && !has_session && on_session_changed) {
      on_session_changed(std::string(), false);
    }
  }
  restore_after = restore_buffer_after_recording_;
  }
// Before the restore below: what the ring holds now is about to be replaced by a fresh start.
if (salvage) salvage_buffer("the recording stopped by itself");
if (restore_after) {
  restore_buffer_after_recording_ = false;
  buffer_intent_ = true;
  std::string restore_error;
  start_buffer(restore_error);
}
}

void ObsHost::process_manual_recording() {
  std::unique_lock<std::mutex> lock(recording_mutex_);
  if (!manual_recording_) return;
  if (manual_active_ && manual_start_unconfirmed_ && obs_output_get_total_frames(manual_recording_) > 0) {
    manual_started_ms_ = tick_ms();
    manual_start_unconfirmed_ = false;
  }
  const uint32_t requested = manual_stop_requested_ms_;
  const bool overdue = requested != 0 && !manual_closed_ &&
                       tick_ms() - requested > buffrx::recording_stop_grace_ms();
  if (!overdue && !manual_closed_.exchange(false)) return;

  const bool unexpected = requested == 0 && !overdue;
  if (unexpected) {
    // An encoder that died is the ladder's business: encoders of its own would only fail the same way.
    if (manual_stop_code_ != OBS_OUTPUT_ENCODE_ERROR && tick_ms() - manual_opened_ms_ < 3000) {
      BX_LOG_WARN("the recording stopped moments after starting on shared encoders; using its own from now on");
      shared_encoders_ok_ = false;
    }
    const long long code = manual_stop_code_.exchange(0);
    const char* reason = obs_output_get_last_error(manual_recording_);
    const std::string detail = std::string("code ") + std::to_string(code) +
                               (reason && *reason ? std::string(": ") + reason : std::string());
    const bool resume = buffrx::recording_resume_allowed(manual_resume_budget_, tick_ms());
    last_error_ = resume ? "the recording stopped by itself and carries on in a new file (" + detail + ")"
                         : "the recording stopped by itself (" + detail + ")";
    BX_LOG_WARN("%s", last_error_.c_str());
    if (on_error) on_error("recording", last_error_);
    release_manual_recording();
    if (resume) {
      recording_request_ms_ = tick_ms();
      recording_pending_ = true;
      recording_start_due_ = true;
    }
    lock.unlock();
    salvage_buffer("the recording stopped by itself");
    return;
  }

  if (overdue) {
    BX_LOG_WARN("the manual recording did not finish its stop; forcing it");
    obs_output_force_stop(manual_recording_);
    if (!bring_output_down(manual_recording_, 1000)) {
      signal_handler_disconnect(obs_output_get_signal_handler(manual_recording_), "stop", &ObsHost::on_manual_recording_stopped, this);
      obs_output* output = manual_recording_;
      manual_recording_ = nullptr;
      // Keep the unfinished file held until restart. Its fragmented prefix remains available for recovery.
      BX_LOG_WARN("the abandoned recording is kept for recovery: %s", manual_file_.c_str());
      manual_file_.clear();
      manual_active_ = false;
      manual_closed_ = false;
      manual_stop_requested_ms_ = 0;
      ++abandoned_outputs_;
      reap_output(output, std::string());
      last_error_ = "the recording output stopped responding; the recording was closed with what was written";
      if (on_error) on_error("recording", last_error_);
      return;
    }
  }
  release_manual_recording();
}

bool ObsHost::capture_screenshot(const std::string& format, const std::string& game_title, CapturedScreenshot& shot,
                                 std::string& error) {
  // The sources may have been released while the engine was idle: a screenshot needs them back.
  if (!ensure_capture_sources(error)) return false;
  // A window source may retain its size after being minimized or closed. Wait for the configured
  // window before reading pixels so a stale frame is never saved.
  if (capture_mode_now() == "window" && !window_id_available(config_.window_id)) {
    error = "waiting for the selected window to be on screen; restore or reopen it, or choose another capture target";
    return false;
  }
  // The frame that exists now: only the selected source, or the current game's delivering backdrop.
  // A retiring source during a swap cannot start a new screenshot. Nothing waits here: the capture
  // phase runs under the engine lock, and a first frame can be a second away.
  obs_source_t* source = nullptr;
  if (capture_item_ready()) source = capture_source();
  else if (backdrop_delivering()) source = obs_sceneitem_get_source(backdrop_item_);
  if (!source) {
    error = "waiting for the capture source to produce frames";
    return false;
  }
  shot.jpeg = format == "jpg" || format == "jpeg";
  const std::string extension = shot.jpeg ? ".jpg" : ".png";
  // Prefer the detected foreground game, even when its picture is coming from display capture.
  // Keep the received-files folder distinct.
  std::string folder = game_title.empty() ? capture_folder() : media_folder_name(game_title);
  std::string lower_folder = folder;
  std::transform(lower_folder.begin(), lower_folder.end(), lower_folder.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (lower_folder == "shared with me" || lower_folder == "received") folder += " (game)";
  // A second screenshot inside the same second gets " (1)". The path is reserved here, under the
  // lock, so concurrent screenshots can never be handed the same name.
  shot.path = reserve_output_path(config_.screenshots_dir + fs::kSep + folder, formatted_stem_now("Screenshot", config_.filename_format), extension);
  shot.bgra.clear();
  shot.width = 0;
  shot.height = 0;
  return capture_screenshot_pixels(source, shot, error);
}

void ObsHost::screenshot_saved(const std::string& path) {
  if (on_screenshot_saved) on_screenshot_saved(path);
}

void ObsHost::process_save_queue() {
  if (save_in_flight_) {
    // The buffer went down under a save and never answered: waiting out the full timeout would refuse every
    // clip for a minute, including the ones after the buffer is started again. A salvage that was started
    // without a packet is the exception: its buffer is stopped on purpose while the ring writes itself out,
    // and a long ring takes longer than five seconds to write.
    const uint32_t down_limit_ms = in_flight_.now ? kSaveTimeoutMs : 5000;
    if ((!replay_ || (!obs_output_active(replay_) && !ring_kept_for_salvage_)) && tick_ms() - in_flight_since_ > down_limit_ms) {
      save_in_flight_ = false;
      save_timeout_reported_ = false;
      last_error_ = "the buffer stopped before the clip was saved";
      BX_LOG_WARN("%s", last_error_.c_str());
      if (on_error) on_error("save", last_error_);
      return;
    }
    // One save at a time: the file the output reports next must belong to this request's length. A save
    // that passes the timeout is NOT dropped: it stays outstanding, so a save slower than a minute still
    // reports its own file to its own request instead of the next one being trimmed to it. The timeout is
    // reported once, not every tick.
    if (!save_timeout_reported_ && tick_ms() - in_flight_since_ > kSaveTimeoutMs) {
      if (bx::save_wait_past_deadline(save_waits_for_picture(), tick_ms() - in_flight_since_, kSaveTimeoutMs)) {
        // A game that closed or a capture that stopped delivering sends no packet: save the ring as it is
        // instead of waiting for a picture that may never come, and give the forced save its own timeout.
        BX_LOG_WARN("replay save waited %u ms for a picture; saving what the ring holds now", kSaveTimeoutMs);
        begin_save_now();
        in_flight_since_ = tick_ms();
        return;
      }
      save_timeout_reported_ = true;
      last_error_ = "the clip save did not finish";
      BX_LOG_ERROR("replay save did not report a file within %u ms; it is still waited for", kSaveTimeoutMs);
      if (on_error) on_error("save", last_error_);
    }
    return;
  }
  if (save_queue_.empty()) return;
  if (!replay_ || (!obs_output_active(replay_) && !ring_kept_for_salvage_)) {
    if (tick_ms() - save_queue_.front().queued_at > 5000) {
      last_error_ = "the buffer stopped before the clip could be saved";
      if (on_error) on_error("buffer", last_error_);
      save_queue_.clear();
    }
    return;
  }
  // One save a second, so a burst of presses cannot stack muxers over one buffer. It is not a naming rule: a save
  // claims its own free name (ring_save.h), so saves inside the same second land side by side.
  if (tick_ms() - last_save_tick_ < 1100) return;
  SaveRequest request = save_queue_.front();
  save_queue_.erase(save_queue_.begin());
  last_save_tick_ = tick_ms();
  const uint32_t late_ms = queued_save_late_ms(last_save_tick_ - request.queued_at, request.seconds,
                                               request.now || request.salvage || request.whole_buffer);

  proc_handler_t* handler = obs_output_get_proc_handler(replay_);
  if (!handler) {
    last_error_ = "the replay buffer would not save a clip";
    return;
  }
  // OBS's own frontend calls "save" with an empty calldata: the output builds the file name from its
  // configured path/format/extension. Passing a path here is what a third-party host is tempted to
  // do, and it is not part of the documented procedure.
  // The procedure takes no length: it writes the whole ring, and process_saved_replay trims the file
  // to the request afterwards.
  calldata_t data{};
  calldata_init(&data);
  const int spare_index = spare_track_index(audio_plan_);
  if (mixer_group_audio(config_) && spare_index >= 0) {
    const uint64_t end_ms = uptime_ms() - late_ms;
    const uint64_t ring_seconds = static_cast<uint64_t>(request.seconds > 0
                                                           ? request.seconds
                                                           : std::max(1, config_.buffer_seconds) + 2);
    const uint64_t span_ms = ring_seconds * 1000ull +
                             static_cast<uint64_t>(std::max(1, config_.keyframe_seconds)) * 1000ull;
    const uint64_t start_ms = end_ms > span_ms ? end_ms - span_ms : 0;
    request.spare = decide_spare_range(audio_plan_.track_count, spare_index, leak_journal_, start_ms, end_ms, 500);
    if (!request.spare.spans.empty()) {
      // The ring compares packets against system time, in microseconds.
      const int64_t offset_us =
          static_cast<int64_t>(os_gettime_ns() / 1000ull) - static_cast<int64_t>(uptime_ms()) * 1000;
      std::vector<SpareSpan> spans = request.spare.spans;
      for (SpareSpan& span : spans) {
        span.start = span.start * 1000 + offset_us;
        span.end = span.end * 1000 + offset_us;
      }
      request.spare_spans = format_spare_spans(request.spare.spare_track, spans);
      calldata_set_string(&data, "spare_spans", request.spare_spans.c_str());
    }
    if (!request.spare.map.empty()) {
      for (size_t i = 0; i < request.spare.map.size(); ++i) {
        if (i) request.audio_map += ',';
        request.audio_map += std::to_string(request.spare.map[i]);
      }
      calldata_set_string(&data, "audio_map", request.audio_map.c_str());
    }
  }
  // The length is part of the ask: the ring cuts the clip at a keyframe before it writes, so the file is already the
  // length chosen and does not have to be copied again afterwards. A ring without the procedure writes the whole ring,
  // and finish_save trims it as before.
  calldata_set_int(&data, "seconds", request.seconds);
  // A salvage from a capture that froze: no packet will come to start the save on, so the ring starts it at once.
  calldata_set_int(&data, "now", request.now || ring_kept_for_salvage_ || capture_device_invalid_ ? 1 : 0);
  request.late_ms = late_ms;
  calldata_set_int(&data, "late_ms", late_ms);
  bool asked = proc_handler_call(handler, "save_seconds", &data);
  if (!asked) {
    request.spare = SpareDecision{};
    calldata_free(&data);
    calldata_init(&data);
    asked = proc_handler_call(handler, "save", &data);
  }
  calldata_free(&data);
  if (!asked) {
    // The output refused the save outright. Treating it as one in flight is what left the next minute
    // of clips failing with "the clip save did not finish" and no file: the request is reported now.
    last_error_ = "the replay buffer would not save a clip";
    BX_LOG_ERROR("replay save was refused by the buffer's own save procedure");
    if (on_error) on_error("save", last_error_);
    return;
  }
  save_in_flight_ = true;
  save_timeout_reported_ = false;
  in_flight_ = request;
  in_flight_since_ = tick_ms();
}

void ObsHost::process_saved_replay() {
  if (!replay_saved_.exchange(false)) return;
  if (!replay_) return;
  // "saved" carries no path and no verdict, and it is raised on the output's own thread: both questions are asked
  // here, from the tick, after the signal. The ring writes its verdict before it signals, so what is read is this
  // save's result and never an older one's (ring_output.cpp).
  SavedReplayVerdict verdict;
  if (proc_handler_t* handler = obs_output_get_proc_handler(replay_)) {
    calldata_t data{};
    calldata_init(&data);
    if (proc_handler_call(handler, "save_result", &data)) {
      verdict.known = true;
      bool flag = false;
      if (calldata_get_bool(&data, "finished", &flag)) verdict.finished = flag;
      flag = false;
      if (calldata_get_bool(&data, "ok", &flag)) verdict.ok = flag;
      flag = false;
      if (calldata_get_bool(&data, "partial", &flag)) verdict.partial = flag;
      flag = false;
      if (calldata_get_bool(&data, "unreadable", &flag)) verdict.unreadable = flag;
      long long number = 0;
      if (calldata_get_int(&data, "skipped", &number)) verdict.skipped = number;
      number = 0;
      if (calldata_get_int(&data, "muxer_exit", &number)) verdict.muxer_exit = static_cast<int>(number);
      const char* written = nullptr;
      if (calldata_get_string(&data, "path", &written) && written) verdict.path = written;
    }
    calldata_free(&data);
  }
  const SavedReplayOutcome outcome = saved_replay_outcome(verdict);
  // The verdict's path is the one this save wrote, including a fallback's own destination. The older route is used
  // only by an output that offers no verdict (OBS's own replay buffer), exactly as it was before.
  std::string path = verdict.path;
  if (outcome == SavedReplayOutcome::unknown) {
    if (proc_handler_t* handler = obs_output_get_proc_handler(replay_)) {
      calldata_t data{};
      calldata_init(&data);
      if (proc_handler_call(handler, "get_last_replay", &data)) {
        const char* last = calldata_string(&data, "path");
        if (last) path = last;
      }
      calldata_free(&data);
    }
  }
  SaveRequest request = save_in_flight_ ? in_flight_ : SaveRequest{};
  save_in_flight_ = false;
  save_timeout_reported_ = false;
  if (outcome == SavedReplayOutcome::failed) {
    // A muxer that failed leaves bytes behind, and those bytes are not a clip: nothing is held from the library,
    // trimmed, moved or announced as saved, and the partial file is left where it is rather than deleted. The
    // failure itself is reported, with its exit code, so the log names what went wrong.
    if (path.empty()) {
      BX_LOG_ERROR("the replay ring's save produced no file");
    } else {
      BX_LOG_ERROR("the replay ring's save of %s produced no clip (muxer exit %d); the partial file is kept",
                   path.c_str(), verdict.muxer_exit);
    }
    last_error_ = "the clip was not saved";
    if (on_error) on_error("save", last_error_);
    return;
  }
  if (path.empty()) {
    last_error_ = "the clip was saved but its file could not be found";
    BX_LOG_ERROR("replay saved but %s returned no path", verdict.known ? "save_result" : "get_last_replay");
    if (on_error) on_error("save", last_error_);
    return;
  }
  if (verdict.known) {
    const SavedReplayGap gap = saved_replay_gap(verdict);
    if (gap != SavedReplayGap::none) {
      // The verdict carries a count, not a cause (saved_replay.h): only an unreadable disk part is a disk read, a
      // skipped count without it came from a part the writer could not join or a chunk file that was gone, and a
      // clip that is only part of the buffer has no reason in the verdict at all. The clip is kept either way.
      const SavedReplayGapText text = saved_replay_gap_text(gap);
      if (gap == SavedReplayGap::part_only) {
        BX_LOG_ERROR("the clip %s: %s", path.c_str(), text.log_reason);
      } else {
        BX_LOG_ERROR("the clip %s skips %lld packets: %s", path.c_str(), static_cast<long long>(verdict.skipped),
                     text.log_reason);
      }
      if (on_notice) on_notice(text.title, text.detail);
    }
  } else {
    // An output with no verdict procedure: the ring's own reported skip count is all there is, and it was the rule.
    const RingInfo ring_now = ring_info();
    if (ring_now.ok && ring_now.skipped > 0) {
      BX_LOG_ERROR("the clip %s skips %lld packets: part of the replay ring's file could not be read", path.c_str(), static_cast<long long>(ring_now.skipped));
      if (on_notice) on_notice("Clip has a gap", "Part of the buffer could not be read back from the disk, so the clip skips a few seconds");
    }
  }
  // Until it is trimmed and filed, the library neither lists nor opens it (library_hold).
  std::string held = path;
  std::replace(held.begin(), held.end(), '/', fs::kSep);
  library_hold(held);
  // Off the tick, and the tick never waits for it: a trim reads and writes the whole clip, and the
  // worker below takes one at a time. Joining here (as this used to) froze the tick — and so the
  // watchdog, the status broadcast and every hotkey — for the length of the previous trim.
  PendingSave pending{path, request, held, 0, AudioRoutingPlan{}};
  pending.peak_kbps = peak_kbps_for(config_, canvas_width_, canvas_height_);
  // A clip asks for the last N seconds of the ring: the automatic lanes are named by who occupied them in
  // that window, not by the whole buffer's history.
  const uint64_t now64_ms = uptime_ms();
  const uint64_t span_seconds = request.seconds > 0 ? static_cast<uint64_t>(request.seconds)
                                                     : static_cast<uint64_t>(std::max(1, config_.buffer_seconds) + 2);
  const uint64_t span_ms = span_seconds * 1000;
  pending.audio_plan = auto_pipeline(config_)
                            ? audio_plan_for_span(now64_ms > span_ms ? now64_ms - span_ms : 0, now64_ms, false)
                            : audio_plan_;
  if (!save_worker_.push(std::move(pending))) {
    // The queue is full or shutting down. Trimming here would run a whole remux on the tick, under the
    // engine lock, freezing the panel, the tray, the hotkeys and the watchdog for its length. The clip
    // stays in the clips root, untrimmed and unfiled, and the library lists it: nothing is lost, and the
    // person is told why it is where it is.
    library_release(held);
    BX_LOG_WARN("the trim queue is full; the clip stays in the clips root, untrimmed and unfiled: %s", path.c_str());
    last_error_ = "the clip was saved but could not be filed because the save queue was full";
    if (on_error) on_error("save", last_error_);
    // A salvage's card is not the person's: its bytes are reachable in the clips folder, so say that much and no
    // more. "Buffer saved" waits for the clip to verify and filed (finish_save).
    const SalvageNotice notice = salvage_notice(request.salvage, SalvageResult::kept_unfiled);
    if (notice.title) {
      BX_LOG_WARN("the buffer saved after %s is in the clips folder, unfiled: %s", request.salvage_reason.c_str(),
                  path.c_str());
      if (on_notice) on_notice(notice.title, notice.detail);
    }
  }
}

std::string ObsHost::capture_folder() const {
  const std::string mode = capture_mode_now();
  if (mode == "game") {
    if (config_.game_title.empty()) return kGameFolder;
    return media_folder_name(decode_window_part(config_.game_title.substr(0, config_.game_title.find(':'))));
  }
  if (mode == "window") {
    // The program, not the window's title: a title carries the page, the channel or the document ("• Discord #devlog"), and
    // every one of them used to be a folder of its own. The window's name is the fallback when no program is known.
    const size_t colon = config_.window_id.find_last_of(':');
    const std::string program = colon == std::string::npos ? std::string() : program_folder_name(decode_window_part(config_.window_id.substr(colon + 1)));
    if (!program.empty()) return program;
    const std::string title = config_.window_name.empty()
                                  ? decode_window_part(config_.window_id.substr(0, config_.window_id.find(':')))
                                  : config_.window_name;
    // A window picked in the desktop's own dialog comes without a name: its clips are filed like the screen's.
    if (!title.empty()) return media_folder_name(title);
  }
  // A display capture shows whatever is on the screen: the folder is the game being played, as a screenshot's is. The display's
  // own name ("Display 1 (Primary)") put every clip of every game into one folder.
  if (!folder_subject_.empty()) return media_folder_name(folder_subject_);
  return kDisplayFolder;
}

void ObsHost::finish_save(const std::string& saved_path, const SaveRequest& request, int peak_kbps,
                          const AudioRoutingPlan& audio_plan) {
  // The trim, the verify and the move live in save_filing.cpp, where every branch is exercised without
  // libobs or a decoder. What stays here is what belongs to the host: the counters and who to tell.
  SaveFilingMedia media;
  media.probe = [](const std::string& path) { return media_probe(path); };
  media.trim = [](const std::string& path, const std::string& output_path, double start, double length,
                  std::string& error) { return media_trim(path, output_path, start, length, error); };
  media.verify = [](const std::string& path) { return check_clip_file(path); };
  const uint32_t filing_began = tick_ms();
  const SaveFiling filed = file_saved_clip(saved_path, request.seconds, request.whole_buffer,
                                           config_.keyframe_seconds, request.folder, request.stem, media);
  const uint32_t filing_ms = tick_ms() - filing_began;
  if (!filed.error.empty()) {
    BX_LOGT_ERROR("save", "the clip %s did not verify (%u ms to file, %u ms since asked): %s", saved_path.c_str(), filing_ms,
                  request.queued_at ? tick_ms() - request.queued_at : 0u, filed.error.c_str());
    // A clip that did not verify is not footage the person can open, so a salvage says nothing more here: the
    // failure is reported below, and it is the whole report.
    if (request.salvage) {
      BX_LOG_ERROR("the buffer saved after %s is not a clip and is not announced: %s", request.salvage_reason.c_str(),
                   filed.error.c_str());
    }
    if (on_error) on_error("save", filed.error);
    return;
  }
  ++saved_clips_;
  last_clip_seconds_ = request.seconds;
  // A multitrack clip gets one sidecar beside it naming its tracks and roles. The container itself cannot
  // carry stream titles through OBS's muxer, so this is the editor's contract (audio_routing.h). A single
  // track writes none, exactly like every clip saved before the feature.
  const bool map_applied = !request.spare.map.empty() &&
                           filed.audio_streams == static_cast<int>(request.spare.map.size());
  if (!request.spare.map.empty() && !map_applied) {
    BX_LOG_INFO("the ring wrote %d audio streams to %s instead of the mapped %zu; its full layout is labelled",
                filed.audio_streams, filed.path.c_str(), request.spare.map.size());
  }
  const AudioRoutingPlan written = map_applied ? plan_after_spare(audio_plan, request.spare) : audio_plan;
  if (!write_audio_sidecar(filed.path, written)) {
    BX_LOG_WARN("the audio track labels for %s were not written", filed.path.c_str());
  }
  if (map_applied) {
    if (request.spare.used) BX_LOG_INFO("the spare copy is track 1 of %s", filed.path.c_str());
    if (!request.spare.missed.empty()) {
      std::string names;
      for (const std::string& name : request.spare.missed) {
        if (!names.empty()) names += ", ";
        names += name;
      }
      BX_LOG_INFO("some sound was not recorded into %s: %s", filed.path.c_str(), names.c_str());
      if (on_notice) on_notice("Some sound wasn't recorded", names);
    }
  }
  // A clip whose file carries a picture's worth of almost nothing is black: the display source said it was 2560x1440
  // and delivered no frames, and six minutes of it were saved without a word. This worker thread is off the tick and
  // outside the media lock (the probe took it and let it go), so the notice costs the engine nothing. The line is
  // written either way, so the next clip that looks wrong has a rate to read.
  const bool black = bx::clip_may_be_black(static_cast<uint64_t>(std::max(0, filed.video_kbps)), peak_kbps);
  if (black) {
    BX_LOG_WARN("the clip %s is %d kbps at a %d kbps peak: it is probably black", filed.path.c_str(), filed.video_kbps,
                peak_kbps);
  } else {
    // The whole save in one line: what was asked, what came out, and how long each half took. The answer to "why is this
    // clip short / late / missing" starts here.
    BX_LOGT_NOTE("save", "the clip %s: asked %s, %s%s, %d kbps at a %d kbps peak, %u ms to file, %u ms since asked%s", filed.path.c_str(),
                 request.whole_buffer ? "the whole buffer" : (std::to_string(request.seconds) + " s").c_str(),
                 filed.trimmed ? "trimmed" : "not trimmed", filed.filed ? ", filed under its game" : ", left in the clips root",
                 filed.video_kbps, peak_kbps, filing_ms, request.queued_at ? tick_ms() - request.queued_at : 0u,
                 request.salvage ? ", a salvage" : "");
  }
  if (black && on_notice) on_notice("That clip looks black", "The display capture may have stopped delivering frames");
  if (on_clip_saved) on_clip_saved(filed.path);
  // The salvage's own card, and only now: the clip has verified and reached the library, so "Buffer saved" is a
  // fact rather than a request that was merely queued. A clip that verified but could not be moved stays in the
  // clips folder, and the card says that instead.
  const SalvageNotice notice =
      salvage_notice(request.salvage, filed.filed ? SalvageResult::filed : SalvageResult::kept_unfiled);
  if (notice.title) {
    BX_LOG_WARN("saved the buffer after %s (%d s of ring)", request.salvage_reason.c_str(),
                request.salvage_ring_seconds);
    if (on_notice) on_notice(notice.title, notice.detail);
  }
}

namespace {

// Probe only (BUFFRX_TEST_FREEZE_VIDEO=<after ms>,<for ms>): libobs's graphics thread is suspended for a while, which
// is what a capture that froze looks like from here - no frame, so no packet, so a frame counter that stands still -
// and it cannot be produced any other way on demand. On a thread of its own that only sleeps between the suspend
// and the resume: the suspended thread may hold a lock everything else needs, and the resume must not wait for it.
void start_test_freeze() {
#ifdef _WIN32
  char text[64] = {0};
  if (read_env("BUFFRX_TEST_FREEZE_VIDEO", text, sizeof(text)) == 0) return;
  char* end = nullptr;
  const DWORD after_ms = std::strtoul(text, &end, 10);
  const DWORD for_ms = end && *end == ',' ? std::strtoul(end + 1, nullptr, 10) : 0;
  if (after_ms == 0 || for_ms == 0) return;
  std::thread([after_ms, for_ms] {
    sleep_ms(after_ms);
    using Describe = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    const auto describe = reinterpret_cast<Describe>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription")));
    HANDLE graphics = nullptr;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (describe && snapshot != INVALID_HANDLE_VALUE && Thread32First(snapshot, &entry)) {
      do {
        if (entry.th32OwnerProcessID != process_id()) continue;
        HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
        if (!thread) continue;
        PWSTR name = nullptr;
        const bool match = SUCCEEDED(describe(thread, &name)) && name && wcsstr(name, L"graphics") != nullptr;
        if (name) LocalFree(name);
        if (match && !graphics) graphics = thread;
        else CloseHandle(thread);
      } while (Thread32Next(snapshot, &entry));
    }
    if (snapshot != INVALID_HANDLE_VALUE) CloseHandle(snapshot);
    if (!graphics) {
      BX_LOG_WARN("test freeze: libobs's graphics thread was not found");
      return;
    }
    BX_LOG_WARN("test freeze: the graphics thread is suspended for %lu ms", for_ms);
    SuspendThread(graphics);
    sleep_ms(for_ms);
    ResumeThread(graphics);
    CloseHandle(graphics);
    BX_LOG_WARN("test freeze: the graphics thread runs again");
  }).detach();
#endif
}

}  // namespace

// libobs goes on drawing and no packet arrives: that is the encoder, not the capture, whatever is being captured. Everything it feeds ends as
// an encode error, so a recording, the Timeline and the buffer all take the way of an encoder that died: kept, counted, started on a new one.
bool ObsHost::end_silent_encoder(obs_encoder* encoder, buffrx::SilenceWatch& watch, bool rendering, uint32_t now) {
  const auto fed = [encoder](obs_output* output) {
    return encoder && output && obs_output_active(output) && obs_output_get_video_encoder(output) == encoder;
  };
  std::lock_guard<std::mutex> lock(recording_mutex_);
  const bool ring = fed(replay_) && !buffer_stopping_ && !ring_kept_for_salvage_;
  if (!ring && !fed(manual_recording_) && !fed(recording_)) {
    watch = buffrx::SilenceWatch{};
    return false;
  }
  // The CPU encoder on a starved PC can be slower than any limit here, and there is no other encoder to go to: the older stall rule has it.
  if (buffrx::encoder_vendor_of(obs_encoder_get_id(encoder)) == "software") return false;
  const uint32_t frames = obs_encoder_get_encoded_frames(encoder);
  if (watch.look(encoder, frames, rendering, now) == buffrx::WatchdogVerdict::none) return false;
  BX_LOG_WARN("the video encoder %s %s for %u ms while pictures are drawn: ending this run", obs_encoder_get_id(encoder),
              frames == 0 ? "has delivered nothing" : "has stopped answering", now - watch.quiet_since_ms);
  watch = buffrx::SilenceWatch{};
  if (ring) {
    buffer_active_ = false;
    buffer_stopping_ = true;
    buffer_stop_issued_ms_ = now;
    stall_ticks_ = 0;
    ring_call("end_now");  // the footage is kept and saved first (poll_ring_fault)
  }
  for (obs_output* output : {manual_recording_, recording_}) {
    if (!fed(output)) continue;
    silent_ended_ = true;
    obs_output_signal_stop(output, OBS_OUTPUT_ENCODE_ERROR);
  }
  return ring;
}

void ObsHost::watchdog() {
  if (!replay_) return;
  const uint32_t looked_ms = tick_ms();
  const uint64_t rendered = obs_get_total_frames();
  if (rendered != run_rendered_) {
    run_rendered_ = rendered;
    run_render_ms_ = looked_ms;
  }
  const bool rendering = looked_ms - run_render_ms_ < 1000;
  end_silent_encoder(recording_video_encoder_, recording_silence_watch_, rendering, looked_ms);
  if (end_silent_encoder(video_encoder_, silence_watch_, rendering, looked_ms)) return;
  const bool active = obs_output_active(replay_) != 0;
  // Stall detection first: a live ring always advances its frame counter, and a ring that is on its
  // way down stops advancing too. Counting ticks while the user is stopping would restart the buffer
  // they just stopped, so the count only runs for a buffer that is meant to be running.
  if (replay_ && buffer_active_ && buffer_intent_) {
    const uint64_t frames = obs_output_get_total_frames(replay_);
    if (frames == last_tick_frames_ && frames > 0) {
      ++stall_ticks_;
    } else {
      stall_ticks_ = 0;
    }
    if (frames != run_frames_) {
      run_frames_ = frames;
      start_failures_ = buffrx::StartFailures{};
      every_encoder_failed_ = every_encoder_told_ = false;
      if (std::exchange(refuse_step_, false)) ladder_pending_ = false;  // it started after all
    }
  } else {
    stall_ticks_ = 0;
  }

  // A game capture is on a shorter leash: its hook can hold the game's own present while it waits for us to take a
  // frame, so a stall that lasts seconds there is the game freezing, not just the buffer. Two and a half seconds is
  // long enough to tell a stall from a loading screen and short enough that the game is not left hanging.
  const bool game_hook = capture_mode_now() == "game" && !follow_display_ && capture_method_ == "hook";
  const bool cpu_encoder = buffrx::encoder_vendor_of(encoder_id_) == "software";
  const buffrx::WatchdogAction action = buffrx::watchdog_action(buffer_intent_, active, (!rendering || cpu_encoder) && stall_ticks_ > (game_hook ? 6 : 12));
  if (action == buffrx::WatchdogAction::stop) {
    // The user asked for no buffer and the output has not finished unwinding. Finishing the stop is
    // the whole job; calling it running is what made the stall detector restart it a moment later.
    // The stop is issued once, and forced only when libobs has not finished it within the grace.
    const uint32_t now = tick_ms();
    if (!buffer_stopping_) {
      stop_replay(false);
      buffer_stopping_ = true;
      buffer_stop_issued_ms_ = now;
    } else if (now - buffer_stop_issued_ms_ > kBufferStopGraceMs) {
      BX_LOG_WARN("replay buffer stop not finished after %u ms; forcing it", kBufferStopGraceMs);
      stop_replay(true);
      buffer_stop_issued_ms_ = now;
    }
    buffer_active_ = false;
    return;
  }
  if (action == buffrx::WatchdogAction::start) {
    // Wait for the probe of an encoder death first: restarting on top of a removed device is the loop this avoids.
    if (ring_kept_for_salvage_ || capture_device_recovering() || (encoder_death_pending_.load() && video_encoder_) || encoder_step_waiting()) {
      buffer_active_ = false;
      return;
    }
    // Either the capture source was not ready when the buffer was asked for, or the output died.
    // Recovering on its own is the difference between a tool a player trusts and one that quietly
    // stops working. A source still warming up is retried at the tick's pace, so the buffer follows
    // the fallback source by half a second instead of two; anything else keeps the slower retry.
    const uint32_t retry_ms = capture_source_ready() ? buffrx::encoder_retry_gap_ms(every_encoder_failed_) : 500;
    if (tick_ms() - last_restart_tick_ > retry_ms) {
      last_restart_tick_ = tick_ms();
      const bool was_running = buffer_active_;
      const bool after_fault = restart_after_fault_;
      const bool after_stall = stall_reported_;
      buffer_active_ = false;
      std::string error;
      if (start_buffer(error)) {
        stall_reported_ = false;
        restart_after_fault_ = false;
        if (after_stall) {
          ++restarts_;
          BX_LOG_WARN("replay buffer restarted after the capture froze");
          if (on_notice) on_notice("Buffer restarted", "The capture froze; BuffrX restarted it");
        } else if (was_running || after_fault) {
          ++restarts_;
          BX_LOG_WARN("replay buffer restarted automatically");
          // "Buffer saved" has just said it, when there was enough footage to save.
          const bool said = after_fault && last_salvage_ms_ != 0 && tick_ms() - last_salvage_ms_ < 60000;
          if (!said && on_notice) on_notice("Buffer restarted", "It stopped on its own and BuffrX started it again");
        } else {
          BX_LOG_INFO("replay buffer started once the capture source was ready");
        }
      } else {
        replay_faulted_ = true;
        last_error_ = error;
        if (was_running && on_error) on_error("buffer", error);
      }
    }
    return;
  }
  if (action == buffrx::WatchdogAction::restart) {
    // A restart empties the ring, so a frozen counter that keeps recurring is not allowed to wipe the
    // buffer every three seconds.
    if (tick_ms() - last_restart_tick_ < kStallRestartCooldownMs) return;
    // The driver has just reset the device: libobs is rebuilding it, and an output restarted on top of that rebuild is
    // what hung the engine. Ten seconds to come back; after that the ordinary restart below runs once.
    if (capture_device_recovering()) return;
    last_restart_tick_ = tick_ms();
    fault_tick_ = last_restart_tick_ == 0 ? 1 : last_restart_tick_;
    stall_ticks_ = 0;
    last_tick_frames_ = 0;
    BX_LOG_WARN("replay buffer stalled at %llu frames; restarting", static_cast<unsigned long long>(obs_output_get_total_frames(replay_)));
    if (game_hook) {
      // Under a game hook the stall is the game waiting on us. Waiting for a salvage and restarting the encoder
      // would keep the hook attached and the game waiting; letting go is the one thing that matters, so the
      // buffer stops here and the person starts it again. The ring is still asked to write itself out, on its
      // own thread and without a packet to start on: nothing here waits for it, and the footage used to be lost.
      BX_LOG_ERROR("game capture stalled: stopping the buffer so the game is released");
      salvage_buffer("the game capture froze", false, true);
      if (on_notice) on_notice("Buffer stopped", "Game released so it stays responsive. Start the buffer again.");
      stop_buffer();
      // The hook sits in the game until its source goes: without this the notice was not true yet. The next start makes it again.
      if (!recording_busy()) {
        drop_retiring_capture();
        destroy_backdrop();
        if (capture_item_) {
          obs_sceneitem_remove(capture_item_);
          capture_item_ = nullptr;
        }
      }
      return;
    }
    // Before the stop below: the restart throws the ring away, and this is the last chance to keep it.
    salvage_buffer("the capture froze", true);
    stop_buffer();
    // stop_buffer cleared the intent, and this stop is not the person's: it is put back. Without it a stop
    // that had not landed - and a frozen ring only lets go on its next packet, so it never has by now - left
    // the buffer off for good, with a log line that said "restarting" and no card.
    buffer_intent_ = true;
    // Without waiting, start_buffer found the output still unwinding, called it running, and the
    // "restart" restarted nothing. It is not waited on here either: waiting holds the engine lock the
    // whole window thread needs. A stop that has not landed leaves the intent set, and the start action
    // finishes the job on the tick that sees the output down.
    if (!force_replay_stopped()) {
      if (!stall_reported_) {
        stall_reported_ = true;
        BX_LOG_WARN("the frozen replay buffer has not let go yet; it starts again when the capture answers");
        if (on_notice) on_notice("Buffer paused", "The capture froze. The buffer starts again when it answers.");
      }
      return;
    }
    stall_reported_ = false;
    std::string restart_error;
    if (start_buffer(restart_error)) {
      ++restarts_;
      if (on_notice) on_notice("Buffer restarted", "The capture froze; BuffrX restarted it");
    } else {
      replay_faulted_ = true;
      last_error_ = restart_error;
      if (on_error) on_error("buffer", restart_error);
    }
    return;
  }
  if (active && buffer_stopping_) {
    // A stop of the engine's own has not landed yet (a stall restart, or a start asked for during a stop): the
    // ring lets go on its next packet. It is not running, so it is not called running - that re-armed the stall
    // detector on an output already being stopped - and the start action takes over the tick it is down.
    buffer_active_ = false;
    // A driver call that never returns cannot be ended from here: only a new process gets past it.
    if (encoder_spent_ && !encoder_stuck_told_ && looked_ms - buffer_stop_issued_ms_ > 30000) {
      encoder_stuck_told_ = true;
      BX_LOG_ERROR("the video encoder %s has not let go for 30 s", encoder_id_.c_str());
      if (on_notice) on_notice("Restart BuffrX", "The graphics driver stopped answering, so the buffer cannot start again.");
    }
    return;
  }
  buffer_active_ = active;
  if (!active) buffer_stopping_ = false;
  replay_faulted_ = false;
  // Without this line a clip that turned black has no trace in a bug report.
  const bool no_picture = buffer_active_ && !capture_source_ready() && !retiring_item_;
  if (no_picture != no_picture_logged_) {
    no_picture_logged_ = no_picture;
    if (no_picture) BX_LOG_WARN("the capture (%s) delivers no picture, so the buffer records black: the window can be closed or minimised", capture_mode_now().c_str());
    else if (buffer_active_) BX_LOG_NOTE("the capture delivers pictures again");
  }
  if (no_picture) {
    last_error_ = "the capture source is not producing frames";
  } else if (buffer_active_ && last_error_ == "the capture source is not producing frames") {
    last_error_.clear();
  }
}

void ObsHost::poll_recording() {
  const uint32_t waited = tick_ms() - recording_request_ms_.load();
  const bool pending = recording_pending_.load();
  const buffrx::RecordingAction action =
      buffrx::recording_action(pending, pending && recording_capture_ready(), waited);
  if (action == buffrx::RecordingAction::none) {
    recording_start_due_ = false;
    return;
  }
  if (stuck_outputs_ > 0) {
    recording_start_due_ = false;
    if (waited < 30000) return;
    recording_pending_ = false;
    last_error_ = "the graphics driver does not answer; the recording did not start";
    BX_LOG_WARN("%s", last_error_.c_str());
    if (!encoder_stuck_told_ && on_notice) on_notice("Restart BuffrX", "The graphics driver stopped answering, so nothing can be recorded.");
    encoder_stuck_told_ = true;
    return;
  }
  // The encoder is being changed, or its last start failed a moment ago: the request keeps its place and its clock waits.
  if (ring_kept_for_salvage_ || encoder_step_waiting() || (encoder_death_pending_ && video_encoder_) || capture_device_recovering() ||
      (record_retry_ms_ != 0 && tick_ms() - record_retry_ms_ < 2000)) {
    recording_request_ms_ = tick_ms();
    recording_start_due_ = false;
    return;
  }
  if (action == buffrx::RecordingAction::start) {
    record_retry_ms_ = 0;
    // The tick cannot create an encoder: main.cpp takes this and queues the action worker.
    recording_start_due_ = true;
    return;
  }
  if (action == buffrx::RecordingAction::give_up) {
    recording_pending_ = false;
    recording_start_due_ = false;
    last_error_ = "the capture source produced no frames; the recording did not start";
    BX_LOG_WARN("%s", last_error_.c_str());
    if (on_error) on_error("recording", last_error_);
  }
}

// --- Salvage on a fault (recovery_policy.h) ------------------------------------------------------------------
//
// Nothing is written while the capture works. The ring is dumped once, at the moment something goes wrong, through
// the ordinary clip path: same trim, same container check, same folder, same library listing. It is therefore a
// normal clip and needs no recovery surface of its own - and no second encoder, no session, no disk traffic in the
// hours when nothing is wrong. Called before the restart that would throw the ring away, and only by a caller that
// has seen a fault.
void ObsHost::salvage_buffer(const char* reason, bool wait_for_file, bool at_once) {
  const uint32_t now = tick_ms();
  // One dead encoder ends the ring and the recording together: the ring is saved for that once, by poll_ring_fault.
  if (!wait_for_file && !at_once) {
    if (!ring_kept_for_salvage_) poll_ring_fault(now);
    if (ring_kept_for_salvage_) return;
  }
  // The ring only holds the past while it runs, and a save needs the output that holds it. A paused ring (a
  // recording took the encoders) has nothing to dump, and saying so would be a warning about nothing.
  if (!replay_ || (!obs_output_active(replay_) && !ring_kept_for_salvage_) || buffer_stopping_ || !buffer_intent_) return;
  const uint32_t buffer_ms = static_cast<uint32_t>(stats().ring_filled * 1000.0);
  // The pause between salvages is for a capture that keeps freezing. Encoder deaths are few: the second one brings another encoder.
  const uint32_t since_last_ms = ring_kept_for_salvage_ ? buffrx::kSalvageCooldownMs : now - last_salvage_ms_;
  if (!buffrx::salvage_wanted(config_.crash_recovery, true, buffer_ms, since_last_ms)) return;
  last_salvage_ms_ = now;
  std::string error;
  const int code = save_clip(config_.buffer_seconds, error);
  if (code != 0) {
    BX_LOG_WARN("the buffer could not be saved after %s: %s", reason, error.c_str());
    return;
  }
  // Asked for, not saved: the request carries the fault, so its card is drawn where the save really ends - a clip
  // verified and filed (finish_save), or its bytes kept in the clips folder when filing was refused
  // (process_saved_replay). This line says only that the save was asked for.
  {
    SaveRequest& salvage = save_queue_.back();
    salvage.salvage = true;
    salvage.salvage_reason = reason;
    salvage.salvage_ring_seconds = static_cast<int>(buffer_ms / 1000);
    // The capture froze, so the ring receives no packet, and a save normally starts on the next packet: this one
    // would have waited for a frame that never comes and the restart below it would have emptied the ring unsaved.
    if (wait_for_file || at_once) salvage.now = true;
  }
  BX_LOG_WARN("asking the buffer to save itself after %s (%u s of ring)", reason, buffer_ms / 1000);
  if (!wait_for_file && !at_once) return;
  if (!wait_for_file) {
    // Asked for before the caller stops the buffer (a stopped output takes no ask), and not waited for.
    process_save_queue();
    return;
  }
  // The caller is about to stop the output that is writing this file, so the file has to exist first: waiting is
  // the whole point, and it is one moment in a run that has already gone wrong. The trim and the container check
  // run on the save worker afterwards, exactly as they do for a clip the person asked for. The queue is asked
  // every pass: a save from the second before holds the next one back for 1.1 s, and one call would give up on it.
  // Waiting ends when THIS request has left the pipeline - its save answered - and not when any save has answered,
  // because a clip the person asked for a moment earlier is ahead of it in the queue.
  drain_saves(kSalvageDrainMs);
}

void ObsHost::drain_saves(uint32_t limit_ms) {
  if (!ring_kept_for_salvage_) poll_ring_fault(tick_ms());  // an encoder that died since the last tick still holds the footage asked for
  const uint32_t began = tick_ms();  // elapsed, not a deadline: the tick clock wraps every 49.7 days
  while (save_in_flight_ || !save_queue_.empty()) {
    if (replay_saved_ && replay_) process_saved_replay();
    if (tick_ms() - began >= limit_ms) {
      BX_LOG_WARN("%zu saves were still pending after %u ms", save_queue_.size() + (save_in_flight_ ? 1 : 0), limit_ms);
      break;
    }
    process_save_queue();
    sleep_ms(20);
  }
  if (replay_saved_) process_saved_replay();
}

void ObsHost::tick() {
  if (!initialized_) return;
  if (const int stop_log = replay_stop_log_.exchange(0); stop_log != 0) {
    if (stop_log == 1) BX_LOG_NOTE("replay buffer stopped for an encoder swap");
    else if (stop_log == 2) BX_LOG_WARN("replay buffer stopped on its own - the watchdog will restart it");
    else BX_LOG_INFO("replay buffer stopped (as asked)");
  }
  if (memory_watch_.observe(system_free_memory_mb(), buffer_active_, tick_ms())) {
    BX_LOG_WARN("memory is nearly full while the buffer runs (%lld MB free)", static_cast<long long>(system_free_memory_mb()));
    // A machine that runs out while buffering does not fail politely: libobs faults inside the graphics device.
    // The start says so in a box; a buffer that meets it later says so on a card.
    if (on_notice) on_notice("Your memory is nearly full", "Close some programs. If memory runs out, buffering may stop.");
  }
  // A buffer that needs the disk and cannot have it keeps what memory allows: said once, in words, and in the log with the reason.
  if (!spill_noticed_ && (!spill_problem_.empty() || (spill_wanted_ && buffer_active_))) {
    std::string why = spill_problem_;
    if (why.empty() && replay_ && obs_output_active(replay_)) {
      const RingInfo held = ring_info();
      if (held.ok && held.state == 2) {
        calldata_t call{};
        if (proc_handler_call(obs_output_get_proc_handler(replay_), "spill_problem", &call)) {
          const char* text = calldata_string(&call, "text");
          why = text && *text ? text : "the disk part failed";
        }
        calldata_free(&call);
      }
    }
    if (!why.empty()) {
      spill_noticed_ = true;
      BX_LOG_WARN("the replay ring has no disk part: %s", why.c_str());
      if (on_notice) on_notice("Buffer length", "Disk too slow for this length; only memory is used");
    }
  }
  process_saved_replay();
  poll_ring_fault(tick_ms());
  process_save_queue();
  process_closed_chunk();
  process_manual_recording();
  stamp_chunk_start();
  poll_timeline_split(tick_ms());
  pending_chunk_publish(tick_ms());
  dedupe_tick(tick_ms());
  poll_recording();
  // Exercises the real log and output-stop paths on a private engine without resetting the GPU.
  if (const char* test = std::getenv("BUFFRX_TEST_AMF_DEVICE_LOSS"); test && buffer_active_ &&
      read_env("BUFFRX_DATA_ROOT", nullptr, 0)) {
    static bool fired = false;
    if (!fired && obs_output_get_total_frames(replay_) >= 120) {
      fired = true;
      if (std::strcmp(test, "silent-removed") != 0) {
        blog(LOG_ERROR, "[texture-amf-h264: 'BuffrX video'] amf_encode_tex: SubmitInput failed: AMF_NO_DEVICE");
      } else {
        note_output_stop_code(-8);  // an encode-error stop with no device-loss line in the log
      }
      obs_output_stop(replay_);
    }
  }
  watchdog();
  // A probe, not a setting: the two real triggers (a capture that froze, an output that stopped by itself) cannot be
  // produced on demand, so BUFFRX_TEST_SALVAGE_MS fires the fault path once that many milliseconds into the run.
  {
    static const uint32_t salvage_after_ms = [] {
      char text[32];
      if (read_env("BUFFRX_TEST_SALVAGE_MS", text, sizeof(text)) == 0) return 0u;
      return static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
    }();
    static const uint32_t started_ms = tick_ms();
    static bool fired = false;
    static const bool freeze_armed = (start_test_freeze(), true);
    (void)freeze_armed;
    if (salvage_after_ms && !fired && tick_ms() - started_ms > salvage_after_ms) {
      fired = true;
      // BUFFRX_TEST_SALVAGE_WAIT=1 takes the path a frozen capture takes: the save starts without a packet and is waited for.
      // =2 takes the game-hook path instead: saved without a packet, not waited for, and the buffer stopped behind it.
      char wait[8] = {0};
      read_env("BUFFRX_TEST_SALVAGE_WAIT", wait, sizeof(wait));
      salvage_buffer("a test fault", wait[0] == '1', wait[0] == '2');
      if (wait[0] == '2') stop_buffer();
    }
  }
  // A probe, not a setting: BUFFRX_TEST_ENCODER_SWAP_MS="10000,15000,20000" asks for an encoder swap that many milliseconds after the
  // buffer first ran, one per entry; BUFFRX_TEST_ENCODER_SWAP_LEVELS="0,1,3" gives each swap its effort step (default 0: the same settings).
  // BUFFRX_TEST_SWAP_FAIL=1|2 makes the new (1) or also the old (2) encoder refuse to start. tools/encoder-swap-probe.ps1 drives them.
  {
    struct SwapTest {
      std::vector<uint32_t> at;
      std::vector<int> levels;  // effort step | divisor << 8
      size_t next = 0;
      uint32_t from = 0;
    };
    static SwapTest test = [this] {
      SwapTest t;
      char text[256] = {0};
      const auto parse = [](const char* name, auto&& put) {
        char value[256] = {0};
        if (read_env(name, value, sizeof(value)) == 0) return;
        const char* cursor = value;
        while (*cursor) {
          char* end = nullptr;
          long number = std::strtol(cursor, &end, 10);
          if (end == cursor) break;
          if (*end == '/') {  // "effort/divisor"
            const long divisor = std::strtol(end + 1, &end, 10);
            number |= divisor << 8;
          }
          put(number);
          cursor = *end == ',' ? end + 1 : end;
        }
      };
      (void)text;
      parse("BUFFRX_TEST_ENCODER_SWAP_MS", [&t](long v) { t.at.push_back(static_cast<uint32_t>(v)); });
      parse("BUFFRX_TEST_ENCODER_SWAP_LEVELS", [&t](long v) { t.levels.push_back(static_cast<int>(v)); });
      char fail[8] = {0};
      if (read_env("BUFFRX_TEST_SWAP_FAIL", fail, sizeof(fail)) > 0) swap_test_fail_ = std::atoi(fail);
      return t;
    }();
    if (!test.at.empty() && test.next < test.at.size() && buffer_active_ && !encoder_swapping_) {
      const uint32_t tick_now = tick_ms();
      if (test.from == 0) test.from = tick_now == 0 ? 1 : tick_now;
      if (tick_now - test.from >= test.at[test.next]) {
        encoder_swap_due_ = test.next < test.levels.size() ? test.levels[test.next] : 0;
        ++test.next;
      }
    }
  }
  settle_retiring_capture();
  check_game_fallback();
  update_backdrop();
  check_hook_crash();
  check_display_present();
  check_picture_shape();
  observe_capture_recovery();
  update_capture_fit();
  // Auto dynamic range: read the captured screen at most every 2 s and ask for a rebuild when its
  // Windows HDR state flips, once the debounce passes and no recording, rebuild or handoff blocks it.
  {
    const uint32_t auto_now = tick_ms();
    const std::string range_mode = dynamic_range_name(config_);
    const bool game_hook = capture_item_ && capture_source_id_ == "game_capture";
    // Avoid resolving the game window every tick. A new target gets its own reading in configure_capture.
    if (!game_hook || !hdr_auto_screen_read_ || auto_now < hdr_auto_screen_read_ms_ ||
        auto_now - hdr_auto_screen_read_ms_ >= kHdrScreenReadMs) {
      refresh_hdr_auto_screen(config_, auto_now, game_hook);
      if (game_hook && hdr_auto_screen_ != bx::HdrAutoScreen::unknown && hdr_auto_screen_ != hook_screen_) {
        // A recording can defer the output switch indefinitely. Update only the input hint now.
        // win-capture's capture_needs_reset excludes rgb10a2_space, so this keeps the hook attached.
        obs_data_t* patch = obs_data_create();
        obs_data_set_string(patch, "rgb10a2_space", buffrx::game_rgb10a2_space(hdr_auto_screen_));
        obs_source_update(obs_sceneitem_get_source(capture_item_), patch);
        obs_data_release(patch);
        hook_screen_ = hdr_auto_screen_;
      }
    }
    if (range_mode == "auto" || range_mode == "hdr") {
      if (hdr_auto_screen_ != bx::HdrAutoScreen::unknown) hdr_pending_ = false;
      if (!deep_idle_) {
        bx::HdrAutoInput auto_in;
        auto_in.mode = dynamic_range_name(config_);
        auto_in.screen = hdr_auto_screen_;
        auto_in.effective_hdr = hdr_native_active_;
        auto_in.codec_can_hdr = hdr_codec_can_record(config_) && !hdr_auto_failed_;
        auto_in.manual_recording = recording_busy();
        auto_in.rebuilding = rebuild_gate_.busy();
        auto_in.capture_handoff = retiring_item_ != nullptr || capture_recovery_.pending();
        auto_in.now_ms = auto_now;
        auto_in.screen_since_ms = hdr_auto_screen_since_ms_;
        const bx::HdrAutoDecision decision = bx::hdr_auto_decide(auto_in);
        if (!decision.reason.empty() && !hdr_native_active_ && !hdr_auto_failed_) {
          hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
          hdr_policy_reason_ = decision.reason;
          hdr_pending_ = false;
        }
        if (decision.switch_due) hdr_auto_replan_due_ = true;
      }
    }
  }
  poll_audio_health();

  // Idle: the buffer off and no manual record means nobody is watching, so the capture and audio
  // sources go away and the engine stops pulling frames. The next buffer start makes them again.
  if (!buffer_intent_ && !recording_active_ && !manual_active_ && !recording_pending_ &&
      (capture_item_ || desktop_ || mic_ || !app_channels_.empty() || !mixer_devices_.empty() ||
       !auto_channels_.empty() || !sources_released_)) {
    const uint32_t idle_now = tick_ms();
    if (idle_since_ms_ == 0) {
      idle_since_ms_ = idle_now;
    } else if (idle_now - idle_since_ms_ >= kIdleReleaseGraceMs) {
      idle_since_ms_ = 0;
      release_idle_sources();
    }
  } else {
    idle_since_ms_ = 0;
  }
  // Past the grace and released: ask the action worker to drop the canvas to the idle rate.
  {
    const buffrx::IdleView view{.buffer_wanted = buffer_intent_, .recording = recording_active_ || manual_active_ || recording_pending_,
                        .sources_released = sources_released_ && !capture_item_ && !desktop_ && !mic_, .asleep = deep_idle_};
    if (buffrx::deep_idle_due(view, effective_config().capture_fps, tick_ms(), deep_idle_failed_ms_)) deep_idle_due_ = true;
  }

  const uint32_t now = tick_ms();
  if (replay_) {
    const uint64_t frames = obs_output_get_total_frames(replay_);
    if (last_tick_time_ != 0) {
      const uint32_t elapsed = now - last_tick_time_;
      if (elapsed > 0 && frames >= last_tick_frames_) {
        capture_fps_ = static_cast<double>(frames - last_tick_frames_) * 1000.0 / static_cast<double>(elapsed);
      }
    }
    last_tick_frames_ = frames;
    last_tick_time_ = now;
  }
  // What the crash handler reads to decide whether BuffrX comes back by itself: it may not take the engine lock.
  libobs_set_capture_wanted(capture_wanted() || timeline_writer_.load());
  if (!deep_idle_) {  // asleep there is no encoder, no tap and no ring to look at
    watch_encoder(now);
  }
  if (now - display_hz_at_ >= 5000 || display_hz_at_ == 0) {
    display_hz_at_ = now == 0 ? 1 : now;
    display_hz_ = display_refresh_hz(config_);
  }
  watch_encoder_start(now);
  if (pending_notice_title_.empty()) note_processor_recording();
  // Said once the encoder it names records: the ones tried on the way there may not start either.
  const bool encoder_runs = video_encoder_ && obs_encoder_active(video_encoder_) && obs_encoder_get_encoded_frames(video_encoder_) > 0;
  if (!pending_notice_title_.empty() && on_notice && (encoder_runs || !capture_wanted())) {
    on_notice(pending_notice_title_, pending_notice_detail_);
    pending_notice_title_.clear();
    pending_notice_detail_.clear();
    wide_notice_ = false;
  }
}

void ObsHost::watch_encoder(uint32_t now_ms) {
  if (!video_encoder_) {
    encoder_death_pending_ = false;
    return;
  }
  const bool was_frozen = encoder_watch_.frozen;
  // A divisor makes the encoder keep every n-th picture: that is the rate it is judged by, not the canvas's.
  const bool changed = buffrx::encoder_watch_feed(encoder_watch_, now_ms, obs_get_total_frames() / static_cast<uint64_t>(std::max(1, frame_divisor_)),
                                                  obs_encoder_get_encoded_frames(video_encoder_),
                                                  obs_encoder_active(video_encoder_));
  // An output that stopped on an encode error (-8) is a death of the encoder, as a frozen verdict is. Two inside ten minutes
  // on one id step the encoder down a rung (encoder_ladder.h). Explicit HDR never takes a fallback rung.
  bool encoder_died = encoder_death_pending_.exchange(false);
  if (encoder_watch_.frozen && !was_frozen) {
    encoder_died = true;
    if (!encoder_frozen_told_) {
      encoder_frozen_told_ = true;
      // The one thing this must not say is "slow": the encoder is not running (a driver reset or a failed encoder), and no
      // speed setting changes that.
      BX_LOG_WARN("the video encoder produced %d%% of the frames at %d fps (%s): it is not running (a driver reset or an encoder failure), not slow; "
                  "the controller stays out of it",
                  static_cast<int>(std::lround(encoder_watch_.ratio * 100.0)), effective_config().capture_fps, encoder_id_.c_str());
    }
  }
  if (!encoder_watch_.frozen) encoder_frozen_told_ = false;
  // HDR counts deaths too: its step is SDR for the session (apply_ladder_step), never an H.264 rung.
  if (encoder_died && !encoder_id_.empty()) {
    death_waiting_ = true;
    death_id_ = encoder_id_;
    death_start_ = encoder_start_number_;
  }
  // A death that came with a device reset counts too, once the device is back: an encoder that keeps dying that way is the usual AMD case.
  const uint32_t lost_ms = static_cast<uint32_t>(libobs_device_lost_at_ms());
  const bool step_held = buffrx::encoder_step_held(!capture_device_recovering(), lost_ms != 0, lost_ms, now_ms);
  if (death_waiting_ && !step_held) {
    death_waiting_ = false;
    if (buffrx::encoder_death_note(encoder_deaths_, death_id_, now_ms, death_start_) && death_id_ == encoder_id_) {
      ladder_vendor_ = buffrx::encoder_vendor_of(encoder_id_);
      ladder_pending_ = true;
    }
  }
  // The step rebuilds the encoder: not while the driver is settling, not under a manual recording and not under a save.
  if (ladder_pending_ && !step_held && !manual_recording_active() && !manual_closed_ && stuck_outputs_ == 0 && !save_busy() && !ring_kept_for_salvage_) {
    ladder_pending_ = false;
    ladder_due_ = true;
  }
  // No device-loss line arrived: check the D3D11 device off the window thread before restarting anything.
  if (encoder_died && !capture_device_recovering()) device_probe_pending_ = true;
  if (encoder_watch_.frozen) return;
  // The controller (plan 008) decides what to do about an encoder that is short, in both directions and without emptying the buffer; this
  // function only says when something is wrong that it cannot fix.
  controller_tick(now_ms);
  if (!changed || !encoder_watch_.behind) return;
  const int percent = static_cast<int>(std::lround(encoder_watch_.ratio * 100.0));
  BX_LOG_WARN("the video encoder is not keeping up: %d%% of the frames at %d fps (%s), level %d of %d", percent, effective_config().capture_fps,
              encoder_id_.c_str(), controller_.level, std::max(0, static_cast<int>(controller_levels_.size()) - 1));
}

OutputStats ObsHost::output_stats() const {
  OutputStats stats;
  stats.buffer_active = buffer_active_;
  stats.buffer_state = buffrx::buffer_state_name(buffer_intent_, buffer_active_, buffer_stopping_);
  // `recording` is the manual output, never a Timeline segment.
  stats.recording = recording_busy();
  stats.recording_pending = recording_pending_;
  if (manual_active_ && manual_started_ms_ != 0) {
    stats.recording_seconds = (tick_ms() - manual_started_ms_) / 1000.0;
  } else if (recording_ && recording_active_ && !timeline_writer_.load() && recording_started_ms_ != 0) {
    stats.recording_seconds = (tick_ms() - recording_started_ms_) / 1000.0;
  }
  stats.capture_fps = capture_fps_;
  if (replay_) stats.dropped_frames = obs_output_get_frames_dropped(replay_);
  return stats;
}

EngineStats ObsHost::stats() const {
  EngineStats stats{};
  static_cast<OutputStats&>(stats) = output_stats();
  // The method follows the source that actually delivers. During a swap the new source can still be empty while the
  // old one has frames; with no source at all the method is "none", never a stale one from the last build.
  const bool current_ready = capture_item_ready();
  const bool old_ready = retiring_item_ && source_has_frame(obs_sceneitem_get_source(retiring_item_));
  const buffrx::CaptureDelivery delivery = buffrx::capture_delivery_with_backdrop(
      current_ready, capture_method_.c_str(), old_ready, retiring_method_.c_str(), backdrop_delivering(),
      capture_item_ != nullptr || retiring_item_ != nullptr || backdrop_item_ != nullptr);
  stats.capture_ready = delivery.ready;
  stats.encoder_fps = capture_fps_;
  stats.capture_mode = capture_mode_now();
  stats.capture_method = delivery.method;
  stats.fallback_reason = fallback_reason_.empty() && !hook_block_reason_.empty() ? hook_block_reason_ : fallback_reason_;
  // The name a person reads ("Counter-Strike 2", "Display Capture"): the same one the clip's folder gets.
  stats.capture_target = capture_folder();
  if (stats.capture_mode == "display" && config_.capture_all_displays && stitched_capture(config_)) {
    // Every screen is captured: there is no one display to name, and none the capture could have fallen back from.
    stats.capture_display.clear();
    stats.capture_display_fallback = false;
    stats.capture_target = "All displays";
  } else if (stats.capture_mode == "display") {
    // The screen the capture source was actually built for, never the saved index and never a pick that has not been
    // applied: a source that has not switched yet, or a rebuild that failed, leaves the running screen reported with
    // its own name. Only while the sources are released (nothing is capturing) does the choice the settings mean now
    // stand in, and the fallback flag still says the chosen screen is gone. Nothing here claims a frame was delivered.
    const std::vector<DisplayInfo> displays = enumerate_displays();
    const DisplayPick pick = pick_display(displays, config_.display_id, config_.display_name);
    const std::string configured = capture_display_device_;
    stats.capture_display = configured.empty() ? pick.device : configured;
    stats.capture_display_requested = config_.display_name;
    stats.capture_display_fallback =
        configured.empty() ? (pick.found && pick.primary_fallback)
                           : (pick.found && pick.primary_fallback && configured == pick.device);
    if (!configured.empty() && (stats.capture_display_fallback || configured != pick.device)) {
      // Off the choice: the screen actually captured says so, rather than the monitor the settings ask for.
      for (const DisplayInfo& display : displays) {
        if (display.device != configured || display.name.empty()) continue;
        stats.capture_target = display.name;
        break;
      }
    } else if (stats.capture_display_fallback && !pick.name.empty()) {
      stats.capture_target = pick.name;
    }
  }
  const Config running = effective_config();
  stats.width = running.output_width;
  stats.height = running.output_height;
  stats.fps = running.capture_fps;
  stats.encoder_id = encoder_id_;
  stats.asleep = deep_idle_;
  stats.last_error = last_error_;
  stats.restarts = restarts_;
  stats.saved_clips = saved_clips_;
  // libobs's own video-thread counters: these are the ones that show render lag, where the output's
  // counters show nothing.
  stats.video_frames = obs_get_total_frames();
  stats.video_lagged = obs_get_lagged_frames();
  stats.render_time_ms = static_cast<double>(obs_get_average_frame_time_ns()) / 1000000.0;
  stats.active_fps = obs_get_active_fps();
  if (video_encoder_) stats.encoder_frames = obs_encoder_get_encoded_frames(video_encoder_);
  if (replay_) {
    stats.total_frames = obs_output_get_total_frames(replay_);
  }
  if (obs_source_t* source = delivering_source()) {
    stats.width = static_cast<int>(obs_source_get_width(source));
    stats.height = static_cast<int>(obs_source_get_height(source));
  }
  stats.bitrate_kbps = peak_kbps_for(running, canvas_width_, canvas_height_);
  stats.display_hz = display_hz_.load();
  stats.process_mb = process_memory_mb();
  stats.encoder_behind = encoder_watch_.behind;
  stats.encoder_ratio = encoder_watch_.ratio;
  stats.ring_seconds = static_cast<double>(std::max(1, config_.buffer_seconds));
  // What the ring holds right now, read from the ring itself: the bytes, the footage they span, and the rate that makes.
  const RingInfo held = ring_info();
  stats.ring_measured = buffer_active_ && held.ok && held.span_ms >= 3000;
  if (held.ok) {
    stats.ring_used_bytes = static_cast<uint64_t>(held.bytes);
    stats.ring_ram_bytes = static_cast<uint64_t>(held.ram_bytes);
    stats.ring_disk_bytes = static_cast<uint64_t>(held.disk_bytes);
    stats.ring_spilled_bytes = static_cast<uint64_t>(held.spilled_bytes);
    stats.ring_received_bytes = static_cast<uint64_t>(held.total_bytes);
    stats.total_bytes = stats.ring_received_bytes;
    stats.ring_chunk_bytes = static_cast<uint64_t>(held.chunk_bytes);
    stats.ring_deduped_bytes = static_cast<uint64_t>(held.deduped_bytes);
    stats.ring_chunks_linked = static_cast<int>(held.chunks_linked);
    stats.ring_chunks_waiting = static_cast<int>(held.chunks_waiting);
    stats.ring_epoch = static_cast<int>(held.epoch);
    stats.ring_swaps = static_cast<int>(held.swaps);
    stats.ring_disk_state = static_cast<int>(held.state);
    stats.ring_stalled = held.stalled != 0;
    stats.ring_held_seconds = static_cast<double>(held.span_ms) / 1000.0;
    if (held.span_ms >= 3000) stats.ring_avg_kbps = static_cast<double>(held.bytes) * 8.0 / static_cast<double>(held.span_ms);
    // The footage held, up to the length asked for (the ring keeps a little more than that).
    stats.ring_filled = std::min(stats.ring_seconds, static_cast<double>(held.span_ms) / 1000.0);
  } else if (replay_) {
    stats.total_bytes = obs_output_get_total_bytes(replay_);
  }
  stats.level_desktop = level_desktop_.load(std::memory_order_relaxed);
  stats.level_mic = level_mic_.load(std::memory_order_relaxed);
  stats.audio_meters_active = audio_meters_active();
  return stats;
}

HdrOutputState ObsHost::hdr_output_state() const {
  HdrOutputState state;
  const uint32_t now = tick_ms();
  if (hdr_display_checked_ms_ == 0 || now - hdr_display_checked_ms_ >= 10000) {
    bool known = false;
    hdr_display_supported_ = bx::any_display_supports_hdr(known);
    hdr_display_checked_ms_ = now == 0 ? 1 : now;
  }
  state.display_supported = hdr_display_supported_;
  state.requested_mode = dynamic_range_name(config_);
  state.native_hdr = hdr_native_active_ && !hdr_startup_sdr_layer_;
  state.effective_mode = state.native_hdr ? "hdr" : "sdr";
  state.policy_state = hdr_startup_sdr_layer_
                           ? "refused"
                           : (hdr_policy_state_.empty() ? "allowed" : hdr_policy_state_);
  state.reason = hdr_startup_sdr_layer_ ? hdr_startup_sdr_reason_ : hdr_policy_reason_;
  state.pending = hdr_startup_sdr_layer_ ? false : hdr_pending_;
  state.hdr_video_verified = hdr_video_verified_ && !hdr_startup_sdr_layer_;
  state.hdr_encoder_verified = hdr_encoder_verified_ && !hdr_startup_sdr_layer_;
  if (state.requested_mode == "hdr" && !state.native_hdr && !hdr_startup_sdr_layer_ &&
      hdr_auto_screen_ == bx::HdrAutoScreen::sdr) {
    state.policy_state = "deferred";
    state.reason = bx::kHdrAutoSdrScreenReason;
    state.pending = false;
  }
  switch (hdr_auto_screen_) {
    case bx::HdrAutoScreen::sdr: state.source = "sdr"; break;
    case bx::HdrAutoScreen::hdr: state.source = "hdr"; break;
    case bx::HdrAutoScreen::unknown:
    default: state.source = "unknown"; break;
  }
  state.requested_codec = config_.codec;
  state.encoder_id = encoder_id_;
  state.encoder_profile = encoder_profile_;
  if (!encoder_id_.empty()) state.actual_codec = encoder_codec(encoder_id_);
  if (actual_video_info_valid_) {
    state.pixel_format = video_format_state_name(static_cast<enum video_format>(actual_video_format_));
    state.colorspace = colorspace_state_name(static_cast<enum video_colorspace>(actual_colorspace_));
    state.range = range_state_name(static_cast<enum video_range_type>(actual_range_));
    state.canvas_width = actual_canvas_width_;
    state.canvas_height = actual_canvas_height_;
    state.output_width = actual_output_width_;
    state.output_height = actual_output_height_;
    state.fps_num = actual_fps_num_;
    state.fps_den = actual_fps_den_;
  }
  return state;
}

ObsHost::RingInfo ObsHost::ring_info() const {
  RingInfo info;
  if (!replay_ || (!obs_output_active(replay_) && !ring_kept_for_salvage_)) return info;
  calldata_t call{};
  if (proc_handler_call(obs_output_get_proc_handler(replay_), "ring_info", &call)) {
    long long value = 0;
    info.ok = true;
    if (calldata_get_int(&call, "bytes", &value)) info.bytes = value;
    if (calldata_get_int(&call, "packets", &value)) info.packets = value;
    if (calldata_get_int(&call, "span_ms", &value)) info.span_ms = value;
    if (calldata_get_int(&call, "total_bytes", &value)) info.total_bytes = value;
    if (calldata_get_int(&call, "ram_bytes", &value)) info.ram_bytes = value;
    if (calldata_get_int(&call, "disk_bytes", &value)) info.disk_bytes = value;
    if (calldata_get_int(&call, "spilled_bytes", &value)) info.spilled_bytes = value;
    if (calldata_get_int(&call, "state", &value)) info.state = value;
    if (calldata_get_int(&call, "stalled", &value)) info.stalled = value;
    if (calldata_get_int(&call, "backstop", &value)) info.backstop = value;
    if (calldata_get_int(&call, "skipped", &value)) info.skipped = value;
    if (calldata_get_int(&call, "chunk_bytes", &value)) info.chunk_bytes = value;
    if (calldata_get_int(&call, "deduped_bytes", &value)) info.deduped_bytes = value;
    if (calldata_get_int(&call, "chunks_linked", &value)) info.chunks_linked = value;
    if (calldata_get_int(&call, "chunks_waiting", &value)) info.chunks_waiting = value;
    if (calldata_get_int(&call, "epoch", &value)) info.epoch = value;
    if (calldata_get_int(&call, "swaps", &value)) info.swaps = value;
    calldata_get_bool(&call, "save_waiting", &info.save_waiting);
  }
  calldata_free(&call);
  return info;
}

std::string ObsHost::obs_version() const { return obs_get_version_string() ? obs_get_version_string() : "unknown"; }

// The record of what encoded in real time on this machine, keyed by what changes the encoder work: codec, size, rate and
// the quality preset. One small JSON file in the data root; nothing else reads it.
std::string ObsHost::preferred_codec() const {
  // Hardware AV1 on NVENC only: FFmpeg's own AV1 encoder is software and would not keep up with a game at any setting.
  for (size_t index = 0;; ++index) {
    const char* id = nullptr;
    if (!obs_enum_encoder_types(index, &id) || !id) break;
    const std::string name = id;
    // NVENC only (decided with the owner, 2026-11-14): AMD's AV1 texture encoder is the least proven path and ended a user in
    // driver resets. H.264 is what every vendor's driver has been through; AV1 stays a choice on the Video page.
    if (name.find("obs_nvenc_av1") == 0) return "av1";
  }
#ifndef _WIN32
  // Fedora and openSUSE ship Mesa without H.264 and HEVC, for the patents, and with AV1: a card that can encode AV1
  // records with it, not the processor.
  Config automatic;
  automatic.encoder = "auto";
  if (hardware_ids(automatic, "h264").empty()) {
    for (const std::string& id : hardware_ids(automatic, "av1")) {
      if (id.find("vaapi") != std::string::npos) return "av1";
    }
  }
#endif
  return "h264";
}

std::string ObsHost::replay_diagnostics() const {
  if (!replay_) return "no replay output";
  const char* last_error = obs_output_get_last_error(replay_);
  const int active = obs_output_active(replay_) ? 1 : 0;
  const uint64_t frames = obs_output_get_total_frames(replay_);
  const uint64_t dropped = obs_output_get_frames_dropped(replay_);
  char buffer[400];
  std::snprintf(buffer, sizeof(buffer), "active=%d frames=%llu dropped=%llu last_error='%s'", active,
                static_cast<unsigned long long>(frames), static_cast<unsigned long long>(dropped),
                last_error ? last_error : "");
  return buffer;
}

Json ObsHost::encoder_properties(bool configured) const {
  // An idle encoder is gone, and its snapshot predates any settings changed since sleep. Build the
  // values from the current plan without creating an encoder or waking the capture pipeline.
  configured = configured || deep_idle_;
  const Config planned = configured ? effective_for(config_) : config_;
  std::string property_id = encoder_id_;
  if (configured) {
    std::vector<std::string> candidates = choose_encoder_ids(planned);
    if (candidates.empty() && planned.encoder != "auto") {
      Config automatic = planned;
      automatic.encoder = "auto";
      candidates = choose_encoder_ids(automatic);
    }
    if (candidates.empty() && planned.codec != "h264" && !explicit_hdr_requested(planned)) {
      Config fallback = planned;
      fallback.codec = "h264";
      fallback.encoder = "auto";
      candidates = choose_encoder_ids(fallback);
    }
    // What actually runs wins over the first candidate: a vendor that refused to start left the engine on
    // another encoder (x264), and the Advanced page must show that one's knobs, not the absent vendor's.
    const bool running_matches = !encoder_id_.empty() && encoder_codec(encoder_id_) == planned.codec;
    property_id = running_matches ? encoder_id_ : candidates.empty() ? std::string() : candidates.front();
  }
  Json out = Json::object();
  out.set("id", Json(property_id));
  out.set("family", Json(encoder_family_name(encoder_family(property_id))));
  out.set("hardware", hardware_json());
  Json properties_out = Json::array();
  if (property_id.empty()) {
    out.set("properties", properties_out);
    return out;
  }
  obs_properties_t* properties = obs_get_encoder_properties(property_id.c_str());
  if (!properties) {
    out.set("properties", properties_out);
    return out;
  }
  obs_data_t* live = configured ? obs_encoder_defaults(property_id.c_str()) :
                     video_encoder_ ? obs_encoder_get_settings(video_encoder_) : nullptr;
  // `value` is what the encoder runs: its defaults with the settings it accepts written over them, governor relief
  // included. `base` (configured only) is the person's own choice: the same build from the settings before relief. A
  // setting the encoder refuses shows the encoder's own default, and a setting nobody set shows its real default.
  obs_data_t* requested = nullptr;
  if (live) obs_properties_apply_settings(properties, live);
  if (configured && live) {
    const EncoderFamily family = encoder_family(property_id);
    apply_encoder_settings(live, properties, configured_encoder_settings(family, planned, governor_step_, encoder_traits()));
    obs_properties_apply_settings(properties, live);
    requested = obs_encoder_defaults(property_id.c_str());
    if (requested) apply_encoder_settings(requested, properties, configured_encoder_settings(family, planned, 0, encoder_traits()));
  }
  Json base = Json::object();
  for (obs_property_t* property = obs_properties_first(properties); property; obs_property_next(&property)) {
    const char* name = obs_property_name(property);
    if (!name) continue;
    const obs_property_type type = obs_property_get_type(property);
    Json field = Json::object();
    field.set("name", Json(name));
    const char* label = obs_property_description(property);
    field.set("label", Json(label && *label ? label : name));
    const char* long_description = obs_property_long_description(property);
    if (long_description && *long_description) field.set("description", Json(long_description));
    switch (type) {
      case OBS_PROPERTY_BOOL:
        field.set("kind", Json("bool"));
        break;
      case OBS_PROPERTY_INT:
        field.set("kind", Json("int"));
        field.set("min", Json(obs_property_int_min(property)));
        field.set("max", Json(obs_property_int_max(property)));
        field.set("step", Json(std::max(1, obs_property_int_step(property))));
        break;
      case OBS_PROPERTY_FLOAT:
        field.set("kind", Json("float"));
        field.set("min", Json(obs_property_float_min(property)));
        field.set("max", Json(obs_property_float_max(property)));
        break;
      case OBS_PROPERTY_LIST: {
        field.set("kind", Json("list"));
        Json options = Json::array();
        Json labels = Json::array();
        const obs_combo_format format = obs_property_list_format(property);
        const size_t count = obs_property_list_item_count(property);
        for (size_t index = 0; index < count; ++index) {
          if (obs_property_list_item_disabled(property, index)) continue;
          const char* text = obs_property_list_item_name(property, index);
          if (format == OBS_COMBO_FORMAT_INT) {
            const int64_t value = obs_property_list_item_int(property, index);
            options.push(Json(value));
            labels.push(Json(text && *text ? text : std::to_string(value)));
          } else {
            const char* value = obs_property_list_item_string(property, index);
            options.push(Json(value ? value : ""));
            labels.push(Json(text && *text ? text : (value ? value : "")));
          }
        }
        field.set("options", options);
        field.set("option_labels", labels);
        break;
      }
      case OBS_PROPERTY_TEXT:
        field.set("kind", Json("text"));
        break;
      default:
        continue;  // group/colour/font/button/editable-list: not a simple knob
    }
    if (live) field.set("value", encoder_value_of(live, name, type, property));
    if (requested) base.set(name, encoder_value_of(requested, name, type, property));
    properties_out.push(std::move(field));
  }
  // Only a configured reply carries `base`: a running encoder's reply is its own settings and has no requested side.
  if (requested) {
    out.set("base", base);
    obs_data_release(requested);
  }
  if (live) obs_data_release(live);
  obs_properties_destroy(properties);
  out.set("properties", properties_out);
  return out;
}

std::vector<WindowInfo> ObsHost::windows() {
  const uint32_t now = tick_ms();
  if (!enum_cache_.windows.empty() && (now - enum_cache_.windows_at) < kEnumCacheTtlMs) return enum_cache_.windows;
  // Direct Win32 enumeration: no temporary capture source, which is where win-capture.dll crashed.
  const std::vector<WindowInfo> list = enumerate_windows();
  enum_cache_.windows = list;
  enum_cache_.windows_at = now;
  return list;
}

std::vector<WindowInfo> ObsHost::game_windows() {
  const uint32_t now = tick_ms();
  if (!enum_cache_.games.empty() && (now - enum_cache_.games_at) < kEnumCacheTtlMs) return enum_cache_.games;
  const std::vector<WindowInfo> list = enumerate_game_windows();
  enum_cache_.games = list;
  enum_cache_.games_at = now;
  return list;
}

std::vector<DisplayInfo> ObsHost::displays() { return enumerate_displays(); }

void ObsHost::invalidate_audio_device_cache() {
  enum_cache_.audio_inputs.clear();
  enum_cache_.audio_outputs.clear();
  enum_cache_.audio_inputs_at = 0;
  enum_cache_.audio_outputs_at = 0;
}

std::string ObsHost::default_audio_device_id(bool input) const { return default_audio_endpoint_id(input); }

std::vector<AudioDeviceInfo> ObsHost::audio_devices(bool inputs) {
  const uint32_t now = tick_ms();
  auto& cache = inputs ? enum_cache_.audio_inputs : enum_cache_.audio_outputs;
  uint32_t& cached_at = inputs ? enum_cache_.audio_inputs_at : enum_cache_.audio_outputs_at;
  if (!cache.empty() && (now - cached_at) < kEnumCacheTtlMs) return cache;
  std::vector<AudioDeviceInfo> devices;
  // The type's properties, never a throwaway source: a "default" output capture matches the monitoring
  // device, libobs queues it as the audio thread's deduplication source, and a source released before
  // that task runs is installed after it was freed. The audio thread then reads it every tick and
  // faults in obs.dll (+0x443e, should_silence_monitored_source) once the heap reuses the memory.
  obs_properties_t* properties =
      obs_get_source_properties(source_type(inputs ? "wasapi_input_capture" : "wasapi_output_capture"));
  obs_property_t* property = properties ? obs_properties_get(properties, "device_id") : nullptr;
  if (property) {
    const size_t count = obs_property_list_item_count(property);
    for (size_t index = 0; index < count; ++index) {
      AudioDeviceInfo info;
      const char* value = obs_property_list_item_string(property, index);
      const char* name = obs_property_list_item_name(property, index);
      info.id = value ? value : "";
      info.name = name ? name : info.id;
      info.is_default = info.id == "default" || info.id == "Default";
      if (!info.id.empty()) devices.push_back(info);
    }
  }
  if (properties) obs_properties_destroy(properties);
  if (inputs) enum_cache_.audio_inputs = devices;
  else enum_cache_.audio_outputs = devices;
  cached_at = tick_ms();
  return devices;
}

// Whether two mixer source lists change what the outputs record rather than only a live control:
// identity, enablement and track layout are topology; device, gain, mute, threshold and labels apply
// in place. Mirrors config_change_bits without needing its internal helper.
static bool mixer_topology_same(const std::vector<MixerSource>& left, const std::vector<MixerSource>& right) {
  if (left.size() != right.size()) return false;
  for (size_t i = 0; i < left.size(); ++i) {
    const MixerSource& a = left[i];
    const MixerSource& b = right[i];
    if (a.id != b.id || mixer_kind_of(a) != mixer_kind_of(b) || a.exe != b.exe || a.window != b.window ||
        a.enabled != b.enabled || a.track != b.track) {
      return false;
    }
  }
  return true;
}

bool ObsHost::apply(const Config& config, bool restart_outputs, std::string& error) {
  if (!initialized_) {
    error = "engine is not initialized";
    return false;
  }
  // One rebuild at a time. This is reached from a pipe thread, a hotkey, a profile switch and the
  // tick, and the work below tears the pipeline down and builds it again - obs_reset_video included,
  // which takes seconds. Two of those overlapping is the hang libobs does not survive, so the second
  // waits here for the first rather than entering a pipeline that is halfway destroyed.
  RebuildGuard rebuilding(rebuild_gate_);
  if (!ring_kept_for_salvage_) poll_ring_fault(tick_ms());  // an encoder that died since the last tick: its footage is a save in progress
  // Any setting may change what the enumeration helpers should report; drop the caches.
  enum_cache_.windows_at = 0;
  enum_cache_.games_at = 0;
  enum_cache_.audio_inputs_at = 0;
  enum_cache_.audio_outputs_at = 0;
  // What the pipeline runs now, and what it would run after this change. The mode is a layer over the user's
  // settings, never a video setting of its own: Auto -> On with the listed game already running leaves both
  // identical. A rebuild for that reset the video under a live game hook, which is how the interface hung.
  const std::string requested_mode = dynamic_range_name(config);
  if (requested_mode != "sdr" && requested_mode != "auto" && requested_mode != "hdr") {
    const bx::HdrPolicyDecision decision = hdr_policy_for(config, false);
    error = decision.reason.empty() ? "Unknown dynamic range mode. Choose SDR, Auto or HDR." : decision.reason;
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
    hdr_policy_reason_ = error;
    hdr_pending_ = false;
    last_error_ = error;
    return false;
  }
  const bool explicit_apply = !force_video_rebuild_ && !force_encoder_rebuild_ && !hdr_layer_internal_apply_;
  const bool retry_hdr = hdr_startup_sdr_layer_ && explicit_apply && explicit_hdr_requested(config);
  const Config running = built_config_valid_ ? built_config_ : effective_for(config_);
  const bool clear_codec_override = config.codec != config_.codec || config.encoder != config_.encoder;
  // Kept before the screen is read for the asked settings: asking for SDR clears the verdict.
  const bool auto_failed_before = hdr_auto_failed_;
  const std::string auto_reason_before = hdr_auto_failure_reason_;
  refresh_hdr_auto_screen(config, tick_ms());
  const Config next = effective_for(config, clear_codec_override, retry_hdr);
  bool video_changed = next.scale_filter != running.scale_filter || next.capture_fps != running.capture_fps ||
                       next.output_width != running.output_width ||
                       next.output_height != running.output_height ||
                       next.dynamic_range != running.dynamic_range || force_video_rebuild_;
  const bool all_displays_changed = config.capture_all_displays != config_.capture_all_displays;
  const bool asked_again = std::exchange(make_capture_again_, false);
  const bool capture_changed = all_displays_changed || asked_again || config.capture_mode != config_.capture_mode ||
                               config.display_id != config_.display_id ||
                               config.display_name != config_.display_name ||
                               config.window_id != config_.window_id ||
                               config.game_title != config_.game_title ||
                               config.display_method != config_.display_method ||
                               config.capture_cursor != config_.capture_cursor;
  // A different display is very often a different native size. Swapping the source under the old canvas
  // scales the picture to a canvas it does not belong to; a display switch that changes the size re-plans
  // the canvas once, at the new display's own resolution. A switch to another card re-plans it even at the
  // same size: the running device can only duplicate its own adapter's outputs, so leaving the source to
  // swap alone would hand the capture to Windows Graphics Capture (display_target.h). A switch into display
  // capture from a window or a game moves the device the same way when it cannot see the screen.
  // The mode the device serves, follow layer included: while a game is followed the display is what it has to
  // reach, so a switch into that display is a display switch like any other.
  Config before_display = config_;
  Config after_display = config;
  if (follow_display_ && before_display.capture_mode == "game") before_display.capture_mode = "display";
  if (follow_display_ && after_display.capture_mode == "game") after_display.capture_mode = "display";
  // The size is read from the mode that is actually served: a followed game is the display, and its own native
  // size is what a reset would plan the canvas at.
  int display_target_width = 0;
  int display_target_height = 0;
  if (after_display.capture_mode == "display")
    desktop_target_size(sized_for_target(after_display), display_target_width, display_target_height);
  const bool after_stitched = after_display.capture_mode == "display" && stitched_capture(after_display);
  const std::string wanted_display =
      after_display.capture_mode == "display" && !after_stitched ? monitor_device_name(after_display) : std::string();
  // A person who chose Windows Graphics Capture explicitly needs no card: it crosses cards by itself, so only the
  // canvas rule below can ask for a rebuild.
  const bool device_sees_display =
      after_stitched || !display_capture_needs_card(config.display_method) ||
      actual_device_can_duplicate(device_outputs_, device_outputs_known_, wanted_display);
  // Whether the canvas already has the configured output's shape. Then the video output scale is even whatever the
  // capture's own size, the source is fitted inside the canvas, and a switch of native size must not reset the
  // video (which would clear the ring and split a recording) for a picture that is already right.
  const bool output_configured = next.output_width > 0 && next.output_height > 0;
  // The shape the output takes on the display that is asked for: a chosen height is as wide as that screen.
  const Config on_display = display_target_width > 0 ? layered_on(config, display_target_width, display_target_height) : next;
  const bool canvas_is_output =
      native_game_canvas_ || (output_configured && same_picture_shape(canvas_width_, canvas_height_, on_display.output_width,
                                                                      on_display.output_height));
  // The person's own change to a display, never the follow layer's alt-tab swap: that one is a source swap under the
  // running ring (set_capture_follow) and does not come through here with different modes.
  const bool explicit_display_switch = config.capture_mode == "display" && config_.capture_mode != "display";
  const bool affinity_pending = after_display.capture_mode == "display" && !device_sees_display;
  const bool display_replan = !affinity_pending &&
      ((!after_stitched &&
        display_switch_needs_replan(before_display, after_display, display_target_width, display_target_height, canvas_width_,
                                    canvas_height_, canvas_is_output, true, output_configured, explicit_display_switch)) ||
       display_all_toggle_needs_replan(all_displays_changed, after_display.capture_mode == "display", display_target_width,
                                       display_target_height, canvas_width_, canvas_height_, canvas_is_output,
                                       output_configured));
  if (display_replan) video_changed = true;
  const bool encoder_changed = next.codec != running.codec || next.encoder != running.encoder ||
                               next.quality != running.quality || next.custom_kbps != running.custom_kbps ||
                               next.peak_mode != running.peak_mode ||
                               next.encoder_options.dump() != running.encoder_options.dump() ||
                               next.encoder_mode != running.encoder_mode ||
                               next.buffer_seconds != running.buffer_seconds ||
                               next.keyframe_seconds != running.keyframe_seconds ||
                               next.container != running.container ||
                               next.muxer_settings != running.muxer_settings;
  // Only the audio encoders need the outputs rebuilt. Sources reach the outputs through libobs's global
  // mixer, so a device change, a channel switched on or off and the mic filters apply live and the
  // ring is kept (a noise-gate toggle used to empty the buffer).
  const bool mixer_changed =
      (next.mixer_enabled || running.mixer_enabled) &&
      (next.mixer_enabled != running.mixer_enabled ||
       !mixer_topology_same(next.audio_sources, running.audio_sources));
  const bool audio_changed = next.separate_tracks != running.separate_tracks ||
                             next.audio_tracks != running.audio_tracks ||
                             audio_track_count(next) != audio_track_count(running) ||
                             next.audio_bitrate_kbps != running.audio_bitrate_kbps ||
                             next.audio_capture_mode != running.audio_capture_mode ||
                             mixer_changed ||
                             !audio_apps_equal(effective_audio_apps(next), effective_audio_apps(running));
  const bool audio_sources_changed = config.desktop_device != config_.desktop_device ||
                                     config.mic_device != config_.mic_device ||
                                     config.desktop_enabled != config_.desktop_enabled ||
                                     config.mic_enabled != config_.mic_enabled ||
                                     config.mic_noise_suppress != config_.mic_noise_suppress ||
                                     config.mic_noise_gate != config_.mic_noise_gate ||
                                     config.mic_mono != config_.mic_mono ||
                                     config.mic_limiter != config_.mic_limiter ||
                                     config.audio_app_prefs != config_.audio_app_prefs ||
                                     config.audio_other_volume != config_.audio_other_volume ||
                                     config.audio_other_muted != config_.audio_other_muted ||
                                     // A universal mixer control edit is a live source change too: faders,
                                     // mutes, thresholds, labels and device ids update the existing sources
                                     // in place and never rebuild the outputs.
                                     ((config.mixer_enabled || config_.mixer_enabled) &&
                                      !mixer_sources_equal(config.audio_sources, config_.audio_sources)) ||
                                     // A fader or a mute on a selected program is a live source change, never
                                     // a rebuild: the channel keeps its capture and only its volume changes.
                                     !audio_app_controls_equal(effective_audio_apps(config),
                                                               effective_audio_apps(config_));

  // Refuse incompatible explicit HDR before any teardown: the previous working pipeline and its
  // buffer/recording stay untouched. Other live changes use pipeline_rebuild_allowed below.
  if (explicit_hdr_requested(next) && !hdr_output_preflight(next, error)) {
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::refused);
    hdr_policy_reason_ = error;
    hdr_pending_ = false;
    sync_hdr_layer_state();
    last_error_ = error;
    return false;
  }
  // Auto HDR qualification happens before any teardown: no HDR-capable encoder means staying SDR
  // with the reason, never refusing the settings change. A change between the verified HDR video and
  // what Auto asks for now forces the video reset so the pipeline lands on the right range at once.
  // A refused change changes nothing: the verdict above was about settings that are not being applied.
  const auto refuse = [&]() {
    hdr_auto_failed_ = auto_failed_before;
    hdr_auto_failure_reason_ = auto_reason_before;
    return false;
  };
  if (auto_mode_requested(next) && hdr_auto_failed_ &&
      (next.codec != config_.codec || next.encoder != config_.encoder)) {
    hdr_auto_failed_ = false;
    hdr_auto_failure_reason_.clear();
  }
  if (auto_mode_requested(next) && hdr_auto_screen_ == bx::HdrAutoScreen::hdr &&
      hdr_codec_can_record(next) && !hdr_auto_failed_) {
    std::string preflight_error;
    if (!hdr_output_preflight(next, preflight_error)) {
      hdr_auto_failed_ = true;
      hdr_auto_failure_reason_ = hdr_startup_layer_reason(preflight_error);
      BX_LOG_WARN("%s", hdr_auto_failure_reason_.c_str());
    }
  }
  if (auto_mode_requested(next)) {
    const bool auto_next_hdr_video =
        hdr_auto_screen_ == bx::HdrAutoScreen::hdr && hdr_codec_can_record(next) && !hdr_auto_failed_;
    if (auto_next_hdr_video != hdr_video_verified_) video_changed = true;
  }
  const bool range_changed = next.dynamic_range != running.dynamic_range;

  const bool rebuild_outputs = !deep_idle_ && (video_changed || encoder_changed || audio_changed || force_encoder_rebuild_);
  const bool was_recording = recording_busy();
  if (!pipeline_rebuild_allowed(rebuild_outputs || (!deep_idle_ && restart_outputs), was_recording, save_busy())) {
    error = was_recording ? "Finish the recording before changing settings that rebuild outputs."
                          : "Wait for the accepted save to finish before rebuilding outputs.";
    return refuse();
  }
  if (capture_changed && affinity_pending && config.display_method == "dxgi" && was_recording) {
    error = "Finish the recording before selecting a display that requires another graphics device.";
    return refuse();
  }
  // The startup SDR layer is cleared only by a successful explicit apply (SDR switch or HDR retry).
  bx::HdrLayerApplyInput layer_apply;
  layer_apply.layer_active = hdr_startup_sdr_layer_;
  layer_apply.explicit_apply = explicit_apply;
  layer_apply.requested_hdr = explicit_hdr_requested(config);
  layer_apply.hdr_allowed = layer_apply.requested_hdr && explicit_hdr_requested(next);
  const bx::HdrLayerApplyDecision layer_decision = bx::hdr_apply_layer_decide(layer_apply);
  const bool had_layer = hdr_startup_sdr_layer_;
  const std::string had_layer_reason = hdr_startup_sdr_reason_;
  const std::string previous_policy_state = hdr_policy_state_;
  const std::string previous_policy_reason = hdr_policy_reason_;
  const bool previous_policy_pending = hdr_pending_;
  if (had_layer && layer_decision.cleared) {
    hdr_startup_sdr_layer_ = false;
    hdr_startup_sdr_reason_.clear();
  }
  if (clear_codec_override) codec_override_.clear();
  if (explicit_apply && (clear_codec_override || config.encoder_mode != config_.encoder_mode ||
                         config.encoder_options.dump() != config_.encoder_options.dump())) {
    refused_encoders_.clear();  // the person changed what is asked of the encoder: a fresh ask
    start_notice_.asked_again();
  }
  // A new capture target or canvas costs pictures that are not the encoder's: the controller waits them out.
  if (video_changed || capture_changed) controller_grace(tick_ms());
  const bool clips_moved = config.clips_dir != config_.clips_dir;
  if (config.stretch_mode != config_.stretch_mode) capture_fit_applied_ = false;  // the tick re-fits, live
  // The settings that are running now. A rebuild that does not finish puts them back, so the engine is
  // never left running settings that do not match the encoders it has.
  const Config previous = config_;
  config_ = config;
#ifndef _WIN32
  if (config.game_layer != previous.game_layer) game_layer_sync(config.game_layer);
#endif
  // What the user asked for, not what happens to be running this instant: a buffer that was still
  // waiting for its first frame, or one between a stop and a restart, is still wanted.
  const bool buffer_wanted = buffer_intent_;
  // The person's own recording only: Timeline's segment shares the output and the flag, and the tick brings it back by
  // itself (paused_rebuild, then writing). Resuming it here started a manual recording out of every rebuild.
  if (deep_idle_) {
    // Nothing is built while the engine sleeps (no outputs, no encoders, no sources, a canvas at the idle rate),
    // and the wake builds all of it from config_: a change only has to be remembered. The canvas is re-planned so
    // the readouts quote the size the next start will use. Anything that wants frames wakes the engine first
    // (start_buffer, start_recording, capture_screenshot), so a rebuild is never needed from here.
    if (range_changed) {
      hdr_video_verified_ = false;
      hdr_encoder_verified_ = false;
      hdr_native_active_ = false;
    }
    if (explicit_hdr_requested(config)) {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::deferred);
      hdr_policy_reason_ = "HDR video is waiting for encoder qualification.";
      hdr_pending_ = false;
    } else if (dynamic_range_name(config) == "auto") {
      if (hdr_auto_failed_) {
        hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
        hdr_policy_reason_ = hdr_auto_failure_reason_;
        hdr_pending_ = false;
      } else {
        const bool qualified = hdr_auto_screen_ == bx::HdrAutoScreen::hdr && hdr_codec_can_record(config);
        const bx::HdrPolicyDecision decision =
            hdr_policy_for(config, qualified, hdr_source_for_auto_screen(hdr_auto_screen_));
        hdr_policy_state_ = hdr_policy_state_name(decision.state);
        hdr_policy_reason_ = decision.reason;
        const bx::HdrAutoDecision auto_decision =
            hdr_auto_policy_decision(config, hdr_auto_screen_, hdr_codec_can_record(config) && !hdr_auto_failed_);
        if (!auto_decision.reason.empty()) hdr_policy_reason_ = auto_decision.reason;
        hdr_pending_ = hdr_auto_screen_ == bx::HdrAutoScreen::unknown;
      }
    } else {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_.clear();
      hdr_pending_ = false;
    }
    if (video_changed || capture_changed || encoder_changed) plan_canvas_for(config);
    sync_hdr_layer_state();
    return true;
  }
  // The tear-down and the build as one step, so a build that fails can run again with the settings that
  // were working. create_outputs reads config_, so it is only ever called with config_ already the
  // config being built.
  const auto build_pipeline = [&](const Config& wanted, std::string& build_error) {
    bool sdr_retry = false;
    for (;;) {
      // A second obs_reset_video while the capture source exists hangs libobs (recorded in ISSUES.md),
      // so a video change tears the whole pipeline down first: outputs, the capture source (its canvas
      // just changed) and the encoders, which hold the old video handler.
      stop_buffer();
      stop_recording();
      destroy_outputs();
      const bool video_reset = video_changed || sdr_retry;
      if (video_reset) drop_retiring_capture();
      if (video_reset) destroy_backdrop();  // F2: the standing window is a capture source too; it goes before the video is reset
      if (video_reset && capture_item_) {
        obs_sceneitem_remove(capture_item_);
        capture_item_ = nullptr;
      }
      if (video_reset && !configure_video(wanted, build_error)) return false;
      // The video build may have found another screen: the encoder is made for the size worked out there.
      const Config built = video_reset ? effective_config() : wanted;
      if ((video_reset || capture_changed) && !configure_capture(built, build_error)) return false;
      if (audio_changed && !sdr_retry) configure_audio(built);
      if (!configure_encoders(built, build_error)) {
        // Auto's HDR encoder could not start after the HDR video was built: rebuild the same settings
        // in SDR once, with the reason kept, so the buffer is never left off.
        if (!sdr_retry && auto_mode_requested(wanted) && hdr_video_verified_ && hdr_auto_failed_) {
          sdr_retry = true;
          continue;
        }
        return false;
      }
      if (!create_outputs(build_error)) return false;
      // What the pipeline runs from here, so the next change is compared with it rather than with the last ask.
      built_config_ = effective_config();
      built_config_valid_ = true;
      return true;
    }
  };
  // The old session closed with the old settings; a recording that was running carries on in a new one.
  const auto resume_recording = [&]() -> bool {
    if (!was_recording) return false;
    std::string recording_error;
    if (!start_recording(recording_error)) {
      BX_LOG_WARN("recording did not resume after the change: %s", recording_error.c_str());
      last_error_ = "the recording stopped when the settings changed: " + recording_error;
      if (on_error) on_error("recording", last_error_);
      return false;
    }
    return true;
  };
  bool recording_resumed = false;
  if (rebuild_outputs) {
    if (!build_pipeline(effective_config(), error)) {
      // The change did not build. The outputs are gone and config_ still names the settings that could
      // not be built, so the settings that were running go back and the pipeline is built again. The
      // failure goes on the status line (last_error) and to the interface: a buffer that cannot be built
      // is off with a reason, not "starting" for ever.
      const std::string failure = error;
      if (had_layer && !hdr_startup_sdr_layer_) {
        hdr_startup_sdr_layer_ = true;
        hdr_startup_sdr_reason_ = had_layer_reason;
        hdr_policy_state_ = previous_policy_state;
        hdr_policy_reason_ = previous_policy_reason;
        hdr_pending_ = previous_policy_pending;
      }
      config_ = previous;
#ifndef _WIN32
      if (config.game_layer != previous.game_layer) game_layer_sync(previous.game_layer);
#endif
      std::string restore_error;
      const bool restored = build_pipeline(previous, restore_error);
      bool recording_back = false;
      if (restored) {
        recording_back = resume_recording();
        if (buffer_wanted) {
          std::string buffer_error;
          if (!start_buffer(buffer_error)) BX_LOG_INFO("buffer will start when ready: %s", buffer_error.c_str());
        }
      }
      last_error_ = "the new settings did not start: " + failure;
      if (!restored) {
        last_error_ += " (the settings that were running did not come back either: " + restore_error + ")";
        // Nothing can start on a pipeline that is not there, and the watchdog's retry would fail the
        // same way every tick: it is built again when the settings change or the person starts it.
        buffer_intent_ = false;
      }
      // A failed reset still tore the pipeline down: the ring is empty and a recording that was running is a new
      // file (or gone). The failure card says what it cost, not only that it failed.
      if (display_replan || display_replan_running_) {
        if (was_recording) last_error_ += recording_back ? " The recording continued in a new file." : " The recording was stopped.";
        if (buffer_wanted) {
          last_error_ += buffer_active_ ? " The buffer was cleared and restarted."
                          : buffer_intent_ ? " The buffer was cleared and is starting again."
                                           : " The buffer was stopped.";
        }
      }
      BX_LOG_ERROR("%s", last_error_.c_str());
      // rebuild_for_display reports its own failure with the footage it cost; the generic settings card would be a
      // second card for the same attempt.
      if (on_error && !display_replan_running_) on_error("settings", last_error_);
      error = last_error_;
      return false;
    }
    recording_resumed = resume_recording();
  } else if (capture_changed) {
    // The outputs encode the canvas, not the source, so the source is swapped under a running ring:
    // the footage before the swap stays in the buffer (an alt-tab out of a game used to empty it), and the
    // source being replaced stays under the new one until the new one has a frame, so the ring has no gap.
    if (!configure_capture(config, error, false, true)) {
      config_ = previous;
#ifndef _WIN32
      if (config.game_layer != previous.game_layer) game_layer_sync(previous.game_layer);
#endif
      return false;
    }
  }
  if (audio_sources_changed && !audio_changed) configure_audio(effective_config());
  // A moved clips folder applies live: the save procedure reads "directory" when it writes, so the ring
  // is kept (verified: frames kept counting, no restart, the next clip landed in the new folder). A
  // rebuild above already created the output with the new path.
  if (clips_moved && replay_ && !rebuild_outputs) {
    obs_data_t* moved = obs_data_create();
    const std::string moved_path = slashify(config_.clips_dir + fs::kSep);
    obs_data_set_string(moved, "path", moved_path.c_str());
    obs_data_set_string(moved, "directory", moved_path.c_str());  // what the save procedure reads
    obs_output_update(replay_, moved);
    obs_data_release(moved);
  }
  if (!rebuild_outputs && restart_outputs) {
    stop_buffer();
    force_replay_stopped();
  }
  if ((rebuild_outputs || restart_outputs) && buffer_wanted) {
    // A new source has no size until the graphics thread has ticked it (game capture: until it hooks),
    // so this start may only record the intent; the watchdog starts the ring on the first frame.
    std::string buffer_error;
    if (!start_buffer(buffer_error)) BX_LOG_INFO("buffer will start when ready: %s", buffer_error.c_str());
  }
  // Legacy settings only. In the mixer these channels hold the first output and input source, which configure_audio
  // levels from the source itself: desktop_volume and desktop_muted mirror the Desktop group, so writing them here
  // unmuted a muted output device on every settings change.
  if (!config.mixer_enabled) {
    if (desktop_) {
      obs_source_set_volume(desktop_, static_cast<float>(config.desktop_volume));
      obs_source_set_muted(desktop_, config.desktop_muted);
    }
    if (mic_) {
      const double gain = std::pow(10.0, config.mic_gain_db / 20.0);
      obs_source_set_volume(mic_, static_cast<float>(config.mic_volume * gain));
      obs_source_set_muted(mic_, config.mic_muted);
    }
  }
  if (affinity_pending && capture_wanted()) display_replan_due_ = true;
  if (display_replan && (buffer_wanted || was_recording) && on_notice) {
    // A video reset ends the ring and, when a manual recording runs, carries it into a new file. Both are said, so
    // nobody has to guess what happened to the footage. Nothing here claims a frame: the new source has not
    // delivered one yet.
    std::string detail;
    if (was_recording) {
      detail = recording_resumed ? "The recording continues in a new file."
                                 : "The recording did not resume (see the error above).";
    }
    if (buffer_wanted) {
      // "Restarted" only while the ring is actually running: a start still waiting for its first frame is not one.
      const std::string size = std::to_string(canvas_width_) + " x " + std::to_string(canvas_height_);
      if (!detail.empty()) detail += " ";
      detail += buffer_active_ ? "The buffer was cleared and restarted at " + size + "." : "The buffer was cleared and is starting again at " + size + ".";
    }
    on_notice("Display changed", detail);
  }
  if (hdr_native_active_) {
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
    hdr_policy_reason_.clear();
    hdr_pending_ = false;
  } else if (dynamic_range_name(config_) == "auto") {
    if (hdr_auto_failed_) {
      hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
      hdr_policy_reason_ = hdr_auto_failure_reason_;
      hdr_pending_ = false;
    } else {
      const bool qualified = hdr_auto_screen_ == bx::HdrAutoScreen::hdr && hdr_codec_can_record(config_);
      const bx::HdrPolicyDecision decision =
          hdr_policy_for(config_, qualified, hdr_source_for_auto_screen(hdr_auto_screen_));
      hdr_policy_state_ = hdr_policy_state_name(decision.state);
      hdr_policy_reason_ = decision.reason;
      const bx::HdrAutoDecision auto_decision =
          hdr_auto_policy_decision(config_, hdr_auto_screen_, hdr_codec_can_record(config_) && !hdr_auto_failed_);
      if (!auto_decision.reason.empty()) hdr_policy_reason_ = auto_decision.reason;
      hdr_pending_ = hdr_auto_screen_ == bx::HdrAutoScreen::unknown;
    }
  } else if (!explicit_hdr_requested(config_)) {
    hdr_policy_state_ = hdr_policy_state_name(bx::HdrDecisionState::allowed);
    hdr_policy_reason_.clear();
    hdr_pending_ = false;
  }
  sync_hdr_layer_state();
  return true;
}

void ObsHost::shutdown() {
  if (!owns_obs_) return;
#ifndef _WIN32
  pulse_watch_stop();
#endif
  // A save that has already finished is filed before its worker stops; the queue then drains, so a
  // save the user was told about is still trimmed and filed.
  if (replay_ && replay_saved_) process_saved_replay();
  // The one place a wait belongs: nothing else can be starved, and the process is ending.
  save_worker_.stop();
  remux_worker_.stop();
  // Every accepted save is written by now. A driver call that never returns would hold what follows, and the process, for ever, and an update
  // waits for the process: past this the end is forced, and the next start finds the marker of an unclean end.
  std::thread([] {
    sleep_ms(60000);
    BX_LOG_ERROR("the teardown did not finish in 60 s (a driver call that does not return): ending the process");
    end_process_now(0);
  }).detach();
  prune_worker_.stop();
  reaper_.stop();
  // The dedupe worker may be inside a chunk probe on the media lock, which outlives nothing here: joined while a wait
  // is still allowed, before libobs and the runtime's FFmpeg are unloaded under it.
  dedupe_shutdown();
  if (initialized_) {
    stop_buffer();
    stop_recording();
  }
  destroy_outputs(true);
  for (auto* encoder : audio_encoders_) obs_encoder_release(encoder);
  audio_encoders_.clear();
  if (video_encoder_) {
    obs_encoder_release(video_encoder_);
    video_encoder_ = nullptr;
  }
  encoder_id_.clear();
  if (encoder_snapshot_) {
    obs_data_release(encoder_snapshot_);
    encoder_snapshot_ = nullptr;
  }
  drop_retiring_capture();
  destroy_backdrop();  // F2: the standing window goes before the scene does
  if (capture_item_) {
    obs_sceneitem_remove(capture_item_);
    capture_item_ = nullptr;
  }
  detach_meter(&desktop_volmeter_);
  detach_meter(&mic_volmeter_);
  // Same rule as the scene on channel 0: the canvas keeps its own reference to each audio source, so the
  // channel is cleared before the source is released or the device stays open past shutdown.
  obs_set_output_source(kDesktopViewChannel, nullptr);
  obs_set_output_source(kMicViewChannel, nullptr);
  release_app_audio();
  release_auto_audio();
  release_mixer_audio();
  if (desktop_) {
    obs_source_release(desktop_);
    desktop_ = nullptr;
  }
  detach_mic_watch();
  release_mixer_mic_gate();
  if (mic_noise_suppress_) { obs_source_release(mic_noise_suppress_); mic_noise_suppress_ = nullptr; }
  if (mic_noise_gate_) { obs_source_release(mic_noise_gate_); mic_noise_gate_ = nullptr; }
  if (mic_limiter_) { obs_source_release(mic_limiter_); mic_limiter_ = nullptr; }
  if (mic_) {
    obs_source_release(mic_);
    mic_ = nullptr;
  }
  if (scene_) {
    // The output source is a weak reference: clear it before the scene goes away.
    obs_set_output_source(0, nullptr);
    obs_scene_release(scene_);
    scene_ = nullptr;
  }
  if (obs_data_path_added_) {
    const std::string core_data = slashify(runtime_core_data(runtime_root_));
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    obs_remove_data_path(core_data.c_str());
#pragma clang diagnostic pop
  }
  obs_data_path_added_ = false;
  end_picked_screens();
  obs_shutdown();
  owns_obs_ = false;
  audio_ready_ = false;
  initialized_ = false;
  hdr_video_verified_ = false;
  hdr_encoder_verified_ = false;
  hdr_native_active_ = false;
  hdr_startup_sdr_layer_ = false;
  hdr_startup_sdr_reason_.clear();
  hdr_layer_internal_apply_ = false;
  actual_video_info_valid_ = false;
  encoder_id_.clear();
  encoder_profile_.clear();
  BX_LOG_INFO("engine shut down");
}

// Runs on the output's thread. OBS sends "saved" with empty calldata, so the path is asked for on the
// tick (process_saved_replay); this only raises the flag.
void ObsHost::on_replay_saved(void* data, calldata* call) {
  (void)call;
  auto* self = static_cast<ObsHost*>(data);
  if (self) self->replay_saved_ = true;
}

void ObsHost::on_replay_stopped(void* data, calldata* call) {
  auto* self = static_cast<ObsHost*>(data);
  if (!self) return;
  // Runs on libobs's own thread inside obs_output_signal_stop, right after end_data_capture_thread is spawned.
  // Never block on log I/O here: full_stop() must clear encoder->callbacks immediately or a GPU texture encoder
  // can deadlock end_data_capture_thread on gpu_encode_inactive.
  self->note_output_stop_code(calldata_int(call, "code"));
  const int kind = self->encoder_swapping_ ? 1 : (self->buffer_intent_ ? 2 : 3);
  self->replay_stop_log_.store(kind);
}

// Runs on the output's own thread, inside libobs's "file_changed" signal: the splitter has just opened a new
// file, before its headers are written and before the old one is closed. It must not take an engine lock, touch
// session state or block, so it only copies the path (Windows form) with the tick it fired on, and the tick
// takes it (poll_timeline_split). The old file is indexed only after its writer lets go of it.
void ObsHost::on_recording_file_changed(void* data, calldata* call) {
  auto* self = static_cast<ObsHost*>(data);
  if (!self) return;
  try {
    const char* next = calldata_string(call, "next_file");
    if (!next || !*next) return;
    std::string file = next;
    std::replace(file.begin(), file.end(), '/', fs::kSep);
    const uint32_t at_ms = tick_ms();
    std::lock_guard<std::mutex> lock(self->split_mutex_);
    // A session writes one file every few seconds, so a queue this long means the tick has stopped: dropping
    // the change loses index entries but never the footage, which stays in the session's own media folder.
    if (self->split_changes_.size() < 64) self->split_changes_.push_back(SplitChange{std::move(file), at_ms});
  } catch (...) {
    // Inside libobs's thread, where an exception has nowhere to go. A change that cannot be copied is a
    // segment the index misses, never a file that is lost.
  }
}

void ObsHost::on_recording_stopped(void* data, calldata* call) {
  auto* self = static_cast<ObsHost*>(data);
  if (!self) return;
  // The flag comes first, before anything that can fail. It is what tells the tick that this chunk
  // is finished and has to be indexed - and a chunk that is not indexed is a recording the user
  // cannot export, find or recover. Logging is a nicety; this is the job.
  self->recording_active_ = false;
  self->chunk_closed_ = true;
  // This runs on libobs's own thread, where an exception has nowhere to go.
  try {
    const char* path = calldata_string(call, "path");
    if (path && *path) BX_LOG_INFO("recording chunk closed: %s", path);
    const long long code = calldata_int(call, "code");
    self->recording_stop_code_ = code;
    self->note_output_stop_code(code);
    if (code != 0) BX_LOG_WARN("the recording output stopped with code %lld", code);
    const char* last_error = calldata_string(call, "last_error");
    if (last_error && *last_error) BX_LOG_WARN("recording output last error: %s", last_error);
  } catch (const std::exception& failure) {
    BX_LOG_ERROR("the recording output's stop handler failed: %s", failure.what());
  } catch (...) {
    BX_LOG_ERROR("the recording output's stop handler failed with an unknown error");
  }
}

void ObsHost::on_manual_recording_stopped(void* data, calldata* call) {
  auto* self = static_cast<ObsHost*>(data);
  if (!self) return;
  self->manual_stop_code_ = calldata_int(call, "code");
  self->note_output_stop_code(self->manual_stop_code_);
  self->manual_active_ = false;
  self->manual_closed_ = true;
}

std::string ObsHost::current_session_id() const {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  return session_.id;
}

namespace {
// A fresh handle sees the true size of a file another process is still writing; the directory entry
// keeps saying zero until the writer closes it, which is why the listing must ask the file itself.
int64_t file_size_now(const std::string& file) {
  const fs::SharedReader reader(file);
  if (reader.ok()) return reader.size();
  // Another program (a virus scanner) may refuse reading for a moment. That is not an empty recording, which would be deleted.
  fs::Info info;
  return fs::info(file, info) ? info.size : 0;
}
}  // namespace

ObsHost::LiveChunk ObsHost::live_chunk() const {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  LiveChunk live;
  live.chunk_seconds = chunk_seconds_now();
  if (session_.id.empty() || current_chunk_.empty()) return live;
  live.file = current_chunk_;
  live.start_ms = current_chunk_start_ms_;
  live.bytes = file_size_now(current_chunk_);
  return live;
}

// Queued, never walked here: this is called from the tick and from a command, both under the engine lock,
// and the sweep lists the sessions directory and deletes whole sessions from disk. The worker takes it;
// what the sweep may not touch (an open session) is copied with the job, and the leases are read under the
// retention gate when it decides, never from the list as it stood when this was queued.
void ObsHost::prune_sessions(const std::string& open_id) {
  PruneJob job;
  job.budget_bytes = config_.recordings_budget_gb > 0
                         ? static_cast<int64_t>(config_.recordings_budget_gb) * 1024 * 1024 * 1024
                         : 0;
  job.open_id = open_id;
  // Footage left by a stopped session keeps the Timeline window while it records; otherwise the keep-hours decide.
  job.timeline_minutes = config_.timeline_minutes > 0 ? config_.timeline_minutes : config_.timeline_keep_hours * 60;
  job.now_wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
  // The leases are not copied with the job: the sweep reserves what it deletes under the retention gate at the moment
  // it decides (timeline_retention.h), so a save that pins footage while this waits in the queue still keeps it.
  if (!prune_worker_.push(std::move(job))) {
    BX_LOG_INFO("a retention sweep is already waiting; the next session boundary sweeps again");
  }
}

void ObsHost::note_open_timeline(const std::string& id) {
  std::lock_guard<std::mutex> lock(open_timeline_mutex_);
  open_timeline_id_ = id;
}

void ObsHost::run_prune(const PruneJob& job) {
  // Footage the open Timeline session let go of: its files leave here, off the tick. A file Windows still holds waits for the
  // next sweep (prune_timeline_now hands it back).
  if (!job.delete_chunks.empty()) {
    std::vector<DroppedChunk> still_held;
    session_store_delete_chunk_files(job.delete_chunks, still_held);
    if (!still_held.empty()) {
      std::lock_guard<std::mutex> lock(held_mutex_);
      held_chunks_.insert(held_chunks_.end(), still_held.begin(), still_held.end());
    }
  }
  if (job.budget_bytes > 0) {
    std::vector<std::string> removed;
    int64_t freed = 0;
    int64_t total = 0;
    std::string error;
    if (!session_prune(job.budget_bytes, job.open_id, removed, freed, total, error)) {
      BX_LOG_WARN("pruning to the recordings budget was incomplete: %s", error.c_str());
    }
  }
  // The Timeline's footage is temporary and leaves on its own window, never through the recordings budget
  // above (session_prune skips kind == "timeline"). Its wall clock decides, so the window survives a reboot.
  // The tick sweeps once a minute as well; this is the boundary's extra sweep.
  if (job.timeline_minutes <= 0) return;
  std::string error;
  std::string open_timeline;
  {
    std::lock_guard<std::mutex> lock(open_timeline_mutex_);
    open_timeline = open_timeline_id_;
  }
  // The store reserves what it deletes under the retention gate, at the moment it decides each session's chunks
  // (timeline_retention.h): the leases in force when this job was queued are not what decides, and no disk work runs
  // under the gate.
  if (!session_store_prune_timeline(job.timeline_minutes, job.now_wall_ms, error, open_timeline)) {
    BX_LOG_WARN("the timeline retention was incomplete: %s", error.c_str());
  }
}

std::string ObsHost::take_timeline_lease(const TimelinePin& pin, int64_t now_wall_ms, uint64_t seen_generation) {
  return timeline_lease_take(pin, now_wall_ms, seen_generation);
}

bool ObsHost::release_timeline_lease(const std::string& id, int64_t now_wall_ms) {
  return timeline_lease_revoke(id, now_wall_ms);
}

size_t ObsHost::release_timeline_leases(const std::string& owner, const std::string& session_id, int64_t now_wall_ms) {
  return timeline_lease_revoke_owner(owner, session_id, now_wall_ms);
}

bool ObsHost::request_timeline_rotation() {
  if (!timeline_writer_.load()) return false;
  bool enabled = false;
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    obs_output_t* output = recording_;
    if (!output || !obs_output_active(output)) {
      BX_LOG_WARN("a timeline save asked for a new segment, but nothing is being written");
      return false;
    }
    // OBS's own split procedure: it asks the muxer for a boundary on the next keyframe. The output is not
    // stopped - one process keeps writing the session, and the ring keeps its encoders - and the new file
    // reaches the index through `file_changed` like every other one.
    proc_handler_t* handler = obs_output_get_proc_handler(output);
    calldata_t data{};
    calldata_init(&data);
    const bool called = handler && proc_handler_call(handler, "split_file", &data);
    enabled = called && calldata_bool(&data, "split_file_enabled");
    calldata_free(&data);
  }
  if (!enabled) {
    // Said as the reason a save waits rather than fails: the next file the splitter opens on its own (5 s ask,
    // a keyframe away) still closes this segment and reaches the index.
    BX_LOG_WARN("the timeline output could not split its file; the save waits for the next segment");
    return false;
  }
  BX_LOG_INFO("timeline save asked for the open segment to close now");
  return true;
}

// Retention follows the lock: the tick trims the open session's list under recording_mutex_; the sweep runs on
// prune_worker_ and skips that session by open_id.
void ObsHost::prune_timeline_now(int64_t now_wall_ms) {
  if (config_.timeline_minutes <= 0) return;
  // The walk and the deletions run on the prune worker: the tick calls this with the engine lock held.
  PruneJob job;
  job.timeline_minutes = config_.timeline_minutes;
  job.now_wall_ms = now_wall_ms;
  // The session being written trims its own list here, under the lock that guards it; the store decides with the leases
  // in force and reserves what it drops in one short step under the retention gate (timeline_retention.h), then renames
  // and rewrites the index with the gate free, so a save that pins footage as this runs is refused those chunks rather
  // than waiting on the tick. Its expired files go with the job; the sweep leaves this session alone (run_prune). Slow
  // deletion is not here: the worker deletes the files.
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    if (!session_.id.empty() && session_.kind == "timeline") {
      std::string drop_error;
      const int64_t footage_now_ms = timeline_session_now_ms(session_.started_at, session_.started_ms, tick_ms());
      if (!session_store_drop_expired(session_, config_.timeline_minutes, now_wall_ms, footage_now_ms, job.delete_chunks,
                                      drop_error)) {
        BX_LOG_WARN("the open timeline session's expired footage was not dropped: %s", drop_error.c_str());
      }
    }
  }
  {
    std::lock_guard<std::mutex> lock(held_mutex_);
    job.delete_chunks.insert(job.delete_chunks.end(), held_chunks_.begin(), held_chunks_.end());
    held_chunks_.clear();
  }
  PruneJob queued = job;
  if (!prune_worker_.push(std::move(queued))) {
    // Nothing is lost: the dropped chunks wait for the next sweep with the ones Windows was holding.
    std::lock_guard<std::mutex> lock(held_mutex_);
    held_chunks_.insert(held_chunks_.end(), job.delete_chunks.begin(), job.delete_chunks.end());
    BX_LOG_INFO("a retention sweep is already waiting; the next one sweeps the timeline again");
  }
}

bool ObsHost::add_marker(const std::string& kind, const std::string& label, std::string& session_id,
                         SessionMarker& marker, std::string& error, uint32_t* session_start) {
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    if (session_.id.empty()) {
      error = "no session open";
      return false;
    }
    if (!session_store_add_marker(session_, kind, label, tick_ms(), error)) return false;
    session_id = session_.id;
    if (session_start) *session_start = session_.started_ms;
    marker = session_.markers.back();
  }
  if (on_marker_added) on_marker_added(session_id, marker);
  return true;
}

bool ObsHost::add_marker_at(const std::string& session_id, const std::string& kind, const std::string& label,
                            uint32_t at_tick, SessionMarker& marker, std::string& error) {
  {
    std::lock_guard<std::mutex> lock(recording_mutex_);
    if (session_.id.empty() || session_.id != session_id) {
      error = "not the open session";
      return false;
    }
    if (!session_store_add_marker(session_, kind, label, at_tick, error)) return false;
    marker = session_.markers.back();
  }
  if (on_marker_added) on_marker_added(session_id, marker);
  return true;
}

bool ObsHost::remove_marker_at(const std::string& session_id, uint32_t at_tick, const std::string& kind,
                               const std::string& label, std::string& error) {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  if (session_.id.empty() || session_.id != session_id) {
    error = "not the open session";
    return false;
  }
  return session_store_remove_marker(session_, at_tick, kind, label, error);
}

bool ObsHost::remove_marker_by_id(const std::string& session_id, const std::string& marker_id,
                                  std::string& error) {
  std::lock_guard<std::mutex> lock(recording_mutex_);
  if (session_.id.empty() || session_.id != session_id) {
    error = "not the open session";
    return false;
  }
  return session_store_remove_marker(session_, marker_id, error);
}

}  // namespace bx
