// BuffrX configuration: one JSON file under the data root, atomic writes, per-key defaults.
//
// Deliberately one flat object rather than nested sections: the alpha's surface is small enough to
// read at a glance, and a flat map means an older build ignores keys it does not know instead of
// failing to load.
#pragma once

#include <cctype>
#include <cstdint>
#include <map>
#include <numeric>
#include <string>
#include <vector>

#include "../shared/json.h"
#include "audio_auto.h"
#include "hotkey_defaults.h"

namespace bx {

// Audio tracks a file carries: libobs's MAX_AUDIO_MIXES. The Linux runtime is built with sixteen
// (tools/linux/libobs-16-tracks.patch); Windows ships OBS's own six. Tracks 1..6 keep one layout on both.
#ifdef _WIN32
inline constexpr int kMaxAudioTracks = 6;
#define BX_ROUTE_LIMIT "Four"
#else
inline constexpr int kMaxAudioTracks = 16;
#define BX_ROUTE_LIMIT "Fourteen"
#endif
// Track 1 is the mix and track 2 the microphone: every other one can hold an app of its own.
inline constexpr int kAudioAppTrackSlots = kMaxAudioTracks - 2;
// Apps the Desktop group layout can move to a track of their own: track 5, then 7 and up.
inline constexpr int kOwnTrackAppMax = kMaxAudioTracks - 5;

// libobs's enum obs_scale_type, spelled here so this header needs no libobs (obs_host.cpp checks the values).
inline constexpr int kScaleDisable = 0;
inline constexpr int kScaleBilinear = 3;

// The scale filter the capture's scene item is given. Any filter but "disable" makes libobs draw the item into a
// texture of its own first (obs-scene.c), a whole extra GPU pass: skip it when the source already has the canvas's
// size, and when bilinear can sample it straight onto the canvas (no more than twice as big). A size not yet known
// keeps the chosen filter.
inline int effective_capture_scale_filter(int configured_filter, int src_w, int src_h, int canvas_w, int canvas_h) {
  if (src_w <= 0 || src_h <= 0) return configured_filter;
  if (src_w == canvas_w && src_h == canvas_h) return kScaleDisable;
  if (configured_filter == kScaleBilinear && src_w <= canvas_w * 2 && src_h <= canvas_h * 2) return kScaleDisable;
  return configured_filter;
}

// The static link page that makes a BuffrX link clickable in a chat.
inline constexpr char kDefaultLinkPage[] = "https://buffrx.app/l/";

// When Performance mode is used: off = never, games = only while a listed game is captured,
// always = the user's manual switch. Replaces the old performance_mode boolean; older files are
// migrated in config_from_json. Not a profile key.
enum class PerformanceWhen { off, games, always };

// One selected application slot (audio_routing.h). `window` is the win-capture id
// ("title:class:exe") at the moment it was picked; `exe` is the stable part a restart or a retitled
// window is matched on. `kind` is empty for a named program and "game" for the Current game slot, whose
// window and executable follow what BuffrX is capturing. `track` is written for older builds; the plan
// assigns tracks by slot position (3..6) and never reads it.
struct AudioApp {
  std::string window;
  std::string exe;
  std::string title;
  std::string kind;
  int track = 2;
  // The program's own live gain, 0..1, and whether its capture is muted. audio.set writes them beside
  // the route; they change the running source in place and are not part of the routing identity
  // (audio_routing.h), so a fader never rebuilds the encoders or clears the ring.
  double volume = 1.0;
  bool muted = false;
};

// One universal mixer source (audio_routing.h): a device loopback, a process route or the automatic
// group. The stored list is aligned with AudioRoutingPlan::source_mixers and source_warnings.
struct MixerSource {
  std::string id;
  std::string kind;       // desktop | output | input | app | game | auto (old kinds migrate)
  std::string device_id;
  std::string exe;
  std::string window;
  std::string name;
  bool enabled = true;
  bool muted = false;
  double volume = 1.0;
  int threshold_db = -60;  // -60 = noise gate off
  int track = -1;          // -1 automatic, 0 mix only, 2..kMaxAudioTracks explicit
  // True only for a blocked process route carried from an older file: it stays in the list disabled
  // so it can be seen, edited or removed, never enabled or newly added by a patch.
  bool legacy_blocked = false;
  int device_track = 0;   // group mixer: 0 uses the shared track, 4..kMaxAudioTracks takes one of its own
  // Input devices only. The microphone boost in dB (the legacy mic_gain_db range), applied before the volume
  // slider, and a force-to-one-channel switch for a mic that is only heard on one side.
  int gain_db = 0;
  bool mono = false;
};

// At most twelve output/input device sources together and four (Linux: fourteen) active manual app/game routes.
inline constexpr int kMixerDeviceSourceMax = 12;
// An input's boost range in dB; the same limits the legacy mic_gain_db always had.
inline constexpr int kMixerGainMinDb = -12;
inline constexpr int kMixerGainMaxDb = 20;
inline constexpr int kMixerActiveManualMax = kAudioAppTrackSlots;
inline constexpr int kMixerFirstDeviceTrack = 4;
inline constexpr int kMixerLastDeviceTrack = kMaxAudioTracks;

struct Config {
  std::string capture_mode = "display";  // display | window | game
  int display_id = 0;
  std::string display_name;              // device name from the capture source, e.g. \\.\DISPLAY1
  bool capture_all_displays = false;     // every display in one wide capture, left to right
  std::string window_id;                 // window handle as a decimal string
  std::string window_name;
  std::string game_title;                // empty = any fullscreen game
  int capture_fps = 60;
  int output_width = 0;                  // 0 = native
  int output_height = 0;
  bool capture_cursor = true;
  // How a source whose shape differs from the canvas is fitted: "stretch" fills the frame (a 4:3
  // stretched-resolution game recorded the way the player sees it), "fit" and the older "auto" keep its
  // aspect with bars. Applied live, never a restart.
  std::string stretch_mode = "auto";

  std::string codec = "h264";            // h264 | hevc | av1; the first start picks AV1 when the GPU has it (codec_auto_picked)
  std::string encoder = "auto";          // auto | nvenc | amf | qsv | vaapi | software
  // low | standard | high | highest. A level is a constant-quality target; its peak rate follows the
  // codec, size and frame rate (encoder_settings.h) while `peak_mode` is "auto". "fixed" is the rate
  // the user set on the slider, in custom_kbps, under whichever level is chosen. Version 4's "custom"
  // level is read as High with a fixed peak (config_from_json).
  std::string quality = "standard";
  std::string peak_mode = "auto";  // auto | fixed
  int custom_kbps = 0;
  // low | standard | high | highest | custom: the one Video choice, which sets quality, rate and effort together
  // (encoder_settings.h video_preset_patch). "custom" means the rate and effort are the user's own.
  std::string video_preset = "standard";
  int keyframe_seconds = 2;
  // Read from an older config as the level the encoder controller (encoder_controller.h) starts at, once; never written. The Video page's
  // "Try full quality again" sends 0 as a trigger. The memory is capacity.json, keyed by GPU and driver.
  int encoder_speed_step = 0;
  // auto | fast | balanced | quality | custom. Fast, Balanced and Quality are the speed tiers whatever the quality
  // level; Auto follows the level; Custom is `encoder_options` on top of Auto. Editing a speed row on the page
  // makes the mode Custom. `encoder_options` is only applied in Custom.
  std::string encoder_mode = "auto";
  // Display capture: auto | dxgi (desktop duplication) | wgc (Windows graphics capture). Some PCs capture one
  // way and not the other; Auto lets win-capture choose.
  std::string display_method = "auto";
  // The filter that scales the canvas to a smaller output size: bilinear | bicubic | lanczos.
  std::string scale_filter = "bicubic";
  // Requested output dynamic range (hdr_policy.h): exact sdr | auto | hdr. Missing in an older
  // file means SDR. A change replans the video pipeline, never a mere encoder hot swap.
  std::string dynamic_range = "sdr";

  // Explicit encoder settings, keyed by the libobs setting name ("preset", "multipass", "bf", ...).
  // They override the tier's defaults and a null value removes one. The advanced encoder page writes
  // here from the encoder's own property list, so a vendor knob needs no engine change.
  Json encoder_options = Json::object();
  // Extra muxer options handed to the output, the "custom muxer settings" field.
  std::string muxer_settings;

  // The length the ring keeps, always, at the quality chosen: a saved clip is this long and never lowered to fit memory.
  int buffer_seconds = 60;
  int quick_clip_seconds = 20;
  // The gameplay Timeline: how many minutes of footage the disk keeps while a buffer runs, 0 (off) or one
  // of 30, 60, 120. Off by default; the ring is untouched by it. timeline_minutes_allowed is the one rule
  // for what a window is, so a hand-edited file cannot invent a fifth.
  int timeline_minutes = 0;
  // Stopped Timeline footage deletes itself after this many hours (0: kept until erased). With Timeline on, its own window
  // governs the footage; this is for what is left once recording stops or Timeline is turned off.
  int timeline_keep_hours = 24;
  // Opt-in: a framed window that is not fullscreen counts as a game for Timeline when its program lives in a game store's
  // library folder (windowed_game.h: the path only, never the game's memory or module list). Off by default.
  bool timeline_windowed_games = false;
  // Record the desktop too when no game runs, not only games. Off by default: it is every minute of the PC on the disk.
  bool timeline_everywhere = false;
  // With everywhere on: stop writing desktop footage after this many minutes without keyboard or mouse (0: never).
  int timeline_idle_minutes = 0;
  // Whether the ring starts with the engine. Off means the tray says "not buffering" until the user
  // asks for it, which is what someone who only wants the hotkeys and the editor wants.
  bool start_buffering = true;

  bool desktop_enabled = true;
  double desktop_volume = 1.0;
  bool desktop_muted = false;
  std::string desktop_device = "default";
  bool mic_enabled = false;
  double mic_volume = 1.0;
  int mic_gain_db = 0;
  bool mic_muted = false;
  std::string mic_device = "default";
  bool mic_noise_suppress = false;   // RNNoise/Speex noise suppression on the microphone
  bool mic_noise_gate = false;      // noise gate on the microphone
  bool mic_mono = false;            // force the microphone to one channel (a source flag, not a filter)
  bool mic_limiter = false;         // -1 dB limiter after the noise filters, so a shout cannot clip
  bool separate_tracks = false;     // deprecated alias: on means "three tracks" unless audio_tracks says otherwise
  int audio_tracks = 1;             // 1..kMaxAudioTracks mixer tracks / audio encoders (OBS's track numbers)
  int audio_bitrate_kbps = 192;
  // What the audio encoders capture: "auto" is the normal mode (audio_auto.h: the programs Windows says
  // are playing, three isolated lanes and Other audio), "desktop" is the output loopback and the
  // microphone, "apps" is only the selected programs and the microphone. The saved routes below are kept
  // in every mode and are only recorded in "apps", so switching modes never loses a selection
  // (audio_routing.h). A directly constructed Config still says "desktop"; first run is desktop, and a
  // file written before version 13 keeps the mode it recorded with through a direct upgrade to 14.
  std::string audio_capture_mode = "desktop";
  // The universal mixer selection. False is the legacy behaviour: the fields below stay in force and
  // audio_sources is kept intact but ignored. True routes the enabled sources through plan_mixer_audio
  // and keeps the legacy fields synchronised from the first output/input and the enabled app/game routes.
  bool mixer_enabled = false;
  std::vector<MixerSource> audio_sources;
  // Applications on their own tracks (Discord, a game), recorded only while audio_capture_mode is
  // "apps". Four slots at most; each slot's track follows its position (3..6). While they record the
  // desktop loopback is off, because Windows cannot record the desktop without the app that is also
  // recorded on its own track (audio_routing.h). A file written by an older build may hold more than four:
  // they are kept as written and the extra ones are reported as not recorded, never silently dropped.
  std::vector<AudioApp> audio_apps;
  // Whether the application selection has ever been written, including an intentionally empty one. Kept for
  // compatibility with older files; it no longer seeds a list.
  bool audio_apps_chosen = false;
  // Automatic mode's per-program controls, keyed by the lower-case executable name (audio_auto.h). A
  // fader, mute or exclude change is applied live and is never part of the routing identity: it does
  // not rebuild the encoders or clear the ring. Unknown keys are kept, so a newer build's preferences
  // survive a save by this one.
  std::map<std::string, AutoAudioPref> audio_app_prefs;
  // The Other audio group's own controls, applied on top of each member's saved gain/mute.
  double audio_other_volume = 1.0;
  bool audio_other_muted = false;
  // The mode a file recorded with before automatic mode became the normal one ("desktop" or "apps"). It
  // is read for compatibility and never used to pick a route again; the saved routes stay in audio_apps.
  std::string audio_capture_legacy_mode;

  // Rewind's bindings, carried over: Alt+1 saves, Ctrl+Alt+1 saves a quick clip, Alt+2 screenshots,
  // Alt+3 records. Every default comes from hotkey_defaults.h, the table Settings' Default and Reset
  // write too.
  std::string hotkey_save = default_hotkey("save_replay", false);
  std::string hotkey_quick = default_hotkey("quick_clip", false);
  std::string hotkey_screenshot = default_hotkey("screenshot", false);
  std::string hotkey_record = default_hotkey("toggle_record", false);
  std::string hotkey_toggle_ui = default_hotkey("toggle_ui", false);
  // Opens the last saved clip in the small viewer (and closes it again); never Alt+F4, which is Windows' own.
  std::string hotkey_view_clip = default_hotkey("view_clip", false);
  std::string hotkey_marker = default_hotkey("add_marker", false);
  std::string hotkey_expand = default_hotkey("expand_notification", false);
  // The same actions on a controller, as `Pad:A+B`; empty is unbound.
  std::string hotkey_save_pad = default_hotkey("save_replay", true);
  std::string hotkey_quick_pad = default_hotkey("quick_clip", true);
  std::string hotkey_screenshot_pad = default_hotkey("screenshot", true);
  std::string hotkey_record_pad = default_hotkey("toggle_record", true);
  std::string hotkey_toggle_ui_pad = default_hotkey("toggle_ui", true);
  std::string hotkey_view_clip_pad = default_hotkey("view_clip", true);
  std::string hotkey_marker_pad = default_hotkey("add_marker", true);
  std::string hotkey_expand_pad = default_hotkey("expand_notification", true);

  std::string clips_dir;
  std::string screenshots_dir;
  std::string recordings_dir;  // empty = <clips_dir>; recordings and session chunks live here
  std::string filename_format = "%CCYY-%MM-%DD %hh-%mm-%ss";
  std::string screenshot_format = "png";  // "png" or "jpg"; anything else reads as png
  bool screenshot_clipboard = false;      // put a saved screenshot on the clipboard as an image and a file
  // The theme the interface paints, one of the ids in themes.h. An older config's cockpit (auto, green,
  // red, blue) is kept as written and paints the main theme.
  std::string theme = "clutch";
  std::string language = "auto";  // an id of locales/languages.json; "auto" is the system's language, or English
  int ui_scale_percent = 100;  // native panel and quick panel, relative to their existing DPI-aware size
  // mp4 | mkv. MP4 by default: it is what Discord, browsers and phones play. A replay save is written
  // in one go from the ring, so MKV's crash safety buys nothing for clips.
  std::string container = "mp4";
  // The upload limit a shared clip is made to fit, in MiB as Discord counts it: 20 for a free account,
  // 50 or 100 for a boosted server, 500 with Nitro. The Discord webhook is not here: it is a secret,
  // sealed in share.json, and config.json is sent to every client on the pipe.
  int share_limit_mib = 20;
  // BuffrX links (link.h). The page a link points to: the project's page unless a fork sets another
  // (https, ending in "/"; a malformed value falls back to the default, so a link is always clickable),
  // the name the page shows as "Shared by" (empty: it says only that a friend sent it; self-declared,
  // never proof), and the upload cap while serving in kbit/s (0: Unlimited; any other value is a
  // ceiling, lowered to 25 Mbit/s while a game has the focus).
  std::string share_link_page = kDefaultLinkPage;
  std::string share_sender_name;
  int share_upload_kbps = 0;

  // Performance mode (performance.h): the fewest frames lost in a game. `performance_when` chooses off, listed games,
  // or always; `performance_games` are the executables the games choice turns on for while they run. The engine layers
  // the plan over these settings and never rewrites them. Not profile keys.
  PerformanceWhen performance_when = PerformanceWhen::off;
  std::vector<std::string> performance_games;  // lowercase, no ".exe" (normalized_exe_name)

  bool notifications = true;
  int notification_seconds = 5;
  bool notify_game = true;
  bool notify_marker = true;
  bool notify_session = true;
  bool notify_saves = true;
  bool notify_sound_while_recording = true;  // the chime is heard while the buffer records it, so it is in the clip's audio
  bool notification_sound = true;   // a chime with every notice, unless it is turned off
  // The sound set (sound_sets.h), per-event set picks and per-event custom files imported into
  // <data root>\sounds\. All are machine-wide: game profiles never carry or apply them.
  std::string sound_set = "wood";                      // a set, or "custom": the person's own mix, kept in the two maps below
  std::map<std::string, std::string> sound_event_set;  // event key -> sound set id
  std::map<std::string, std::string> sound_custom;
  int sound_volume = 100;  // percent, 0 to 200
  // Opt-in sound-only mode while notifications are on: no desktop card is drawn, and requested chimes still follow
  // notification_sound and notify_sound_while_recording. Off by default; never inferred from a suppressed card.
  bool hide_notification_cards = false;
  // Cards are skipped over a fullscreen game (a topmost window can take it out of independent flip and stutter
  // the game and the clip); true draws them anyway. Warnings always draw.
  bool notify_over_fullscreen = true;  // cards are topmost over a game: the person asked for notices that always arrive
  // On by default: the ring only protects a game while it runs, and a person who installs this wants it
  // waiting before they launch anything. Settings > System turns it off, and the installer's own entry is
  // the only thing written (HKCU Run, one value, removed the moment the switch is off).
  bool launch_on_startup = true;
  bool start_minimized = false;
  // Run the engine elevated. Off until the user turns it on, and then it stays on: an anti-cheat
  // title, an installer-launched game and Windows' own firewall prompt all need it, and a person who
  // has asked for it once does not want to be asked again.
  bool run_as_admin = false;
  bool pause_on_lock = true;
  bool pause_on_battery = false;
  // Keep the newest seconds of the buffer on disk while it runs, so a crash, a power cut or a kill leaves footage
  // behind (recovery_policy.h). On by default: it is about 20 MB and one flush every five seconds, and the RAM ring
  // itself is untouched.
  // A detected fault saves the ring once as a normal clip; nothing is written while capture works
  // (recovery_policy.h).
  bool crash_recovery = true;
  bool codec_auto_picked = false;  // the first start chose a codec from the hardware; a later choice is the person's
  // The one-time move of an auto-picked AV1 on a machine whose AV1 encoder is not NVENC to H.264 has been looked at (2026-11-14).
  bool codec_h264_default_migrated = false;

  int chunk_seconds = 30;
  int recordings_budget_gb = 0;          // 0 = unlimited
  int min_free_gb = 2;
  // Focus-based game capture: switch the capture target to the game the user has focused (fullscreen,
  // not in the exclusion list) and back when it leaves. On by default, as Rewind's detector is.
  bool auto_game_capture = true;
  // Linux game layer: the Vulkan layer, OpenGL preload and source files are installed for games started with buffrx-game.
  // Off by default; the setting only writes those files under the person's data and bin folders (game_layer.cpp).
  bool game_layer = false;
  // With detection on: capture only while a game is on screen. The buffer pauses when the game is gone and starts on
  // the next one (game_only.h). Off by default: the display stays the fallback, and a press outside a game still saves.
  bool game_only = false;
  std::vector<std::string> game_exclusions;  // extra process names never treated as games
  std::vector<std::string> game_inclusions;  // Games only treats these executables as games even in a window
  Json game_inclusion_labels = Json::object();  // executable key to the title shown in Remembered games
  std::vector<std::string> game_auto_remember_ignored;  // Forget prevents adding the game automatically again
  // Games the person has refused the hook for. Unlike an exclusion these are still games; they just start on window
  // capture and the game_capture source is never built for them (docs/hook-plan.md Round 1 item 9).
  std::vector<std::string> hook_off_games;
  std::vector<std::string> hook_allowed_games;  // built-in never-inject games (game_watch.h) the person allowed

  int active_profile = -1;  // the profile applied last (index into profiles.json), -1 none
  int config_version = kConfigVersion;
  static constexpr int kConfigVersion = 18;
};

// Registration, conflict detection and live config changes must cover the same actions.
struct HotkeyField {
  const char* action;
  const char* name;  // the word a conflict names it by ("save clip")
  std::string Config::*keyboard;
  std::string Config::*pad;
};
inline constexpr HotkeyField kHotkeyFields[] = {
    {"save_replay", "save clip", &Config::hotkey_save, &Config::hotkey_save_pad},
    {"quick_clip", "quick clip", &Config::hotkey_quick, &Config::hotkey_quick_pad},
    {"screenshot", "screenshot", &Config::hotkey_screenshot, &Config::hotkey_screenshot_pad},
    {"toggle_record", "record", &Config::hotkey_record, &Config::hotkey_record_pad},
    {"toggle_ui", "panel", &Config::hotkey_toggle_ui, &Config::hotkey_toggle_ui_pad},
    {"view_clip", "timeline", &Config::hotkey_view_clip, &Config::hotkey_view_clip_pad},
    {"add_marker", "marker", &Config::hotkey_marker, &Config::hotkey_marker_pad},
    {"expand_notification", "expand notification", &Config::hotkey_expand, &Config::hotkey_expand_pad},
};

inline bool hotkeys_changed(const Config& before, const Config& after) {
  for (const HotkeyField& field : kHotkeyFields) {
    if (before.*field.keyboard != after.*field.keyboard || before.*field.pad != after.*field.pad) return true;
  }
  return false;
}

// True when the universal mixer carries the Desktop group source (the redesigned group layout).
inline bool mixer_has_desktop_group(const Config& config) {
  for (const MixerSource& source : config.audio_sources) {
    size_t first = 0;
    while (first < source.kind.size() && std::isspace(static_cast<unsigned char>(source.kind[first]))) ++first;
    size_t last = source.kind.size();
    while (last > first && std::isspace(static_cast<unsigned char>(source.kind[last - 1]))) --last;
    std::string kind = source.kind.substr(first, last - first);
    for (char& c : kind) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (kind == "desktop") return true;
  }
  return false;
}

// The redesigned group layout is on: universal mixer with its Desktop group source.
inline bool mixer_group_audio(const Config& c) { return c.mixer_enabled && mixer_has_desktop_group(c); }

// What a settings change does to the running pipeline. One table, so the refusal that protects a
// manual recording and ObsHost::apply cannot drift apart: a field that rebuilds the encoder but is
// missing here let a settings change cut a recording in two.
inline constexpr unsigned kConfigSpeedInput = 1u << 0;  // what the governor settled on no longer applies
inline constexpr unsigned kConfigRebuilds = 1u << 1;    // outputs and encoders are made again
inline constexpr unsigned kConfigVideoReplan = 1u << 2; // the video pipeline is re-planned, not an encoder hot swap
unsigned config_change_bits(const Config& before, const Config& after);

// Whether a dynamic range mode is one of the exact values "sdr", "auto" or "hdr". A live patch
// checks this before config_from_json, so an invalid request never mutates the stored value.
bool valid_dynamic_range(const std::string& mode);

// The buffer length the engine and the interface both accept, in seconds.
inline constexpr int kBufferSecondsMin = 5;
inline constexpr int kBufferSecondsMax = 1800;

// The lengths the Quick clip row offers, smallest first. One list, read by the engine's fallback and by the interface's
// row, so neither can offer a length the other does not know.
inline constexpr int kQuickClipChoices[] = {10, 15, 20, 30, 45, 60, 90};

// The quick clip length to keep with this buffer: the chosen one when it is a listed length the buffer can keep, else
// the closest listed length at or below the buffer. 0 only when the buffer is shorter than every listed length (5 s).
// A caller must never hand that 0 to ObsHost::save_clip: there 0 means the whole buffer, which is Save clip's job. A
// press refuses it and explains instead (ui::quick_clip_press).
int quick_clip_for_buffer(int chosen_seconds, int buffer_seconds);

// The tracks the Desktop group layout can give to apps kept apart, after track 5: 7 and up, less those a device
// holds. None on Windows, whose six are all spoken for.
inline std::vector<int> group_extra_own_tracks(const Config& config) {
  std::vector<int> tracks;
  for (int track = 7; track <= kMaxAudioTracks; ++track) {
    bool device = false;
    for (const MixerSource& source : config.audio_sources)
      device = device || (source.enabled && source.device_track == track);
    if (!device) tracks.push_back(track);
  }
  return tracks;
}

// The Desktop group layout: the six fixed tracks, and as many more as a device or an app kept apart reaches. Only
// what is used is built, so the default layout costs no extra encoder.
inline int group_track_count(const Config& config) {
  int highest = 6;
  bool app_track_device = false;
  for (const MixerSource& source : config.audio_sources) {
    if (!source.enabled || source.device_track < 4 || source.device_track > kMaxAudioTracks) continue;
    if (source.device_track == 5) app_track_device = true;
    if (source.device_track > highest) highest = source.device_track;
  }
  const std::vector<int> extra = group_extra_own_tracks(config);
  int own = 0;
  for (const auto& entry : config.audio_app_prefs) {
    if (!entry.second.excluded && entry.second.place == "own") ++own;
  }
  const size_t beyond = static_cast<size_t>(own > 0 ? own - (app_track_device ? 0 : 1) : 0);
  if (beyond > 0 && !extra.empty()) {
    const int last = extra[(beyond < extra.size() ? beyond : extra.size()) - 1];
    if (last > highest) highest = last;
  }
  return highest;
}

// Mixer tracks actually built: 1..kMaxAudioTracks, with the older `separate_tracks` alias meaning three when the
// explicit count does not ask for more. The spill reservation and the encoders must agree on this.
// The universal mixer allocates the mix plus the stems used by its enabled sources; its plan's
// track_count is always this answer.
inline int mixer_track_count(const Config& config) {
  if (mixer_has_desktop_group(config)) return group_track_count(config);
  bool auto_on = false;
  for (const MixerSource& source : config.audio_sources) {
    if (source.enabled && source.kind == "auto") {
      auto_on = true;
      break;
    }
  }
  bool used[kMaxAudioTracks + 1] = {};
  int highest = 0;
  // Automatic lanes keep their fixed tracks 3..6 and the build keeps those six encoders once it is on.
  if (auto_on) {
    for (int track = 3; track <= 6; ++track) used[track] = true;
    highest = 6;
  }
  int manual = 0;
  for (const MixerSource& source : config.audio_sources) {
    if (!source.enabled || source.kind == "auto") continue;
    if (source.kind == "app" || source.kind == "game") {
      if (manual >= kMixerActiveManualMax) continue;
      ++manual;
    }
    if (source.track >= 2 && source.track <= kMaxAudioTracks) {
      used[source.track] = true;
      if (source.track > highest) highest = source.track;
    }
  }
  int free_tracks[kMaxAudioTracks] = {};
  int free_count = 0;
  for (int track = 2; track <= kMaxAudioTracks; ++track) {
    if (!used[track]) free_tracks[free_count++] = track;
  }
  int automatic = 0;
  manual = 0;
  for (const MixerSource& source : config.audio_sources) {
    if (!source.enabled || source.kind == "auto") continue;
    if (source.kind == "app" || source.kind == "game") {
      if (manual >= kMixerActiveManualMax) continue;
      ++manual;
    }
    if (source.track != -1) continue;
    if (automatic >= free_count) continue;
    const int assigned = free_tracks[automatic++];
    if (assigned > highest) highest = assigned;
  }
  return highest > 1 ? highest : 1;
}

inline int audio_track_count(const Config& config) {
  if (mixer_has_desktop_group(config)) return group_track_count(config);
  if (config.mixer_enabled) return mixer_track_count(config);
  // Automatic capture always builds six: the mix, the microphone, three isolated lanes and Other audio.
  // They are made once and never rebuilt because a program arrived or left, so a lane keeps its encoder
  // through a whole recording.
  if (config.audio_capture_mode == "auto") return 6;
  int tracks = config.audio_tracks >= 1 && config.audio_tracks <= kMaxAudioTracks ? config.audio_tracks : 1;
  if (config.separate_tracks && tracks < 2) tracks = 3;
  if (config.separate_tracks && config.mic_enabled && tracks < 3) tracks = 3;
  // An app slot needs its own encoder even when the explicit count says one: the plan puts slot i on
  // track 3 + i (audio_routing.h), so the plan and the spill reservation must agree on every track the
  // mixer writes to. Saved routes count only while the app mode records them; a route kept for later must
  // not build encoders in desktop mode.
  if (config.audio_capture_mode == "apps") {
    const size_t most = static_cast<size_t>(kAudioAppTrackSlots);  // kAudioAppMax
    const size_t slots = config.audio_apps.size() < most ? config.audio_apps.size() : most;
    if (slots > 0 && tracks < static_cast<int>(slots) + 2) tracks = static_cast<int>(slots) + 2;
  }
  return tracks;
}

// Brings a config written by an older build up to kConfigVersion. Version 2: clips default to MP4,
// and the hotkeys move to Rewind's Alt+1 / Ctrl+Alt+1 / Alt+2 / Alt+3 — each only where the stored
// value is still the old default, so a choice the user made is kept. Version 3: rate_control,
// save_accuracy and audio_codec are gone; they were saved and loaded but never read, so a file
// carrying them is simply a version 3 file without them. Version 4: quality_tier, cqp, bitrate_kbps,
// duration_first and buffer_memory_mb become one quality choice; config_from_json translates them
// wherever they arrive (a file, a profile, an older client), so an explicit rate survives as custom.
// Version 6 adds the Timeline's retention window (`timeline_minutes`), off unless one of the four lengths
// is stored: nothing to carry over, and anything else reads as off.
// Version 7 adds the crash-recovery tail (`crash_recovery`), on unless a file says otherwise.
// Version 8 fixes the shipped pad bindings: the old defaults had Record unbound and the panel on
// View+Menu, while four actions are meant to ship bound (Record on View+Menu, panel on View+Y). A file
// still carrying that exact pair moves; a chord the person chose is kept.
// Version 9 adds application audio routes (`audio_apps`), empty in every file written before it: no
// desktop loopback is lost and no existing recording's layout changes.
// Version 10 adds `audio_capture_mode` ("desktop" or "apps"). A file that already has routes reads as
// "apps", because that is what it recorded until now; a file without them reads as "desktop". The routes
// are kept either way, so switching back to "apps" restores them. A file that already carries a valid mode
// chose it, whatever its version says, so `mode_stored` keeps that value (config_from_json has parsed it).
// Version 11 makes the application selection four slots whose tracks follow their position (3..6) and adds
// the optional Current game slot (`kind`). A version 10 file's stored `track` numbers are ignored from now
// on: its first four apps still record, each on its own track, and entries past the fourth are kept in the
// file and reported as not recorded (status.audio.legacy_over) instead of being silently dropped.
// Version 12 adds `audio_apps_chosen`: whether the application selection was ever written. It is kept for
// compatibility with files that carry it; a selection is never seeded from it, so a new switch to Selected
// apps starts empty and the person adds the programs to record.
// Version 13 made automatic capture the normal mode; files already at version 13 or later keep their stored
// mode, including Auto. A file from before version 13 upgrading directly to 14 keeps the mode it actually
// recorded with (version 9's absent mode still infers apps when routes exist, else desktop), keeps that
// mode in `audio_capture_legacy_mode`, seeds automatic preferences from its routes, and does not widen
// capture to auto. Each route's gain and mute seed an automatic preference for the same executable.
// Version 14 adds the universal mixer (`mixer_enabled`, `audio_sources`). A legacy file moves to the new list
// with only the sources the old mode actually captured enabled: output (desktop), input (microphone) and, in
// automatic mode, the Auto group; saved app/game routes stay in the list disabled so switching never loses them.
// A legacy microphone noise gate is consumed into the input source's threshold (-26 when on, -60 when off),
// without implicit suppression or mono. Blocked legacy process routes migrate disabled and `legacy_blocked`, inert but
// visible and removable. Legacy volume, mute, device and route choices are carried into the matching sources
// and the legacy fields stay synchronised with the first output/input and the enabled app/game routes.
void migrate_config(Config& config, bool mode_stored = false);

// Whether a Timeline window is one the engine offers: 0 (off), 30, 60 or 120 minutes.
bool timeline_minutes_allowed(int minutes);
bool timeline_idle_minutes_allowed(int minutes);  // 0, 5, 15, 30 or 60

// libobs's obs_scale_type for a filter name (bicubic when unknown), and win-capture's monitor `method` for a capture
// method name (0, automatic, when unknown).
int scale_type_for_filter(const std::string& filter);
int capture_method_for(const std::string& method);

// Data root: <exe>\data when a portable marker sits beside the executable, else %LOCALAPPDATA%\BuffrX.
// Returns false only when neither location can be created.
bool resolve_data_root(std::string& data_root, bool& portable);

// How the video canvas and the encoder output are sized.
struct CanvasPlan {
  int canvas_width = 0;
  int canvas_height = 0;
  int output_width = 0;
  int output_height = 0;
};

// Whether two picture sizes have the same shape, within a rounding tolerance: 1366x768 and 1280x720 are the same
// 16:9 (0.03% apart), 16:9 and 21:9 are not (31% apart). Integer math, so a caller (and a test) needs nothing else.
inline bool same_picture_shape(int width_a, int height_a, int width_b, int height_b) {
  if (width_a <= 0 || height_a <= 0 || width_b <= 0 || height_b <= 0) return false;
  const int64_t left = static_cast<int64_t>(width_a) * height_b;
  const int64_t right = static_cast<int64_t>(height_a) * width_b;
  const int64_t difference = left > right ? left - right : right - left;
  return difference * 200 <= (left < right ? left : right);  // 0.5%: a pixel of rounding is not a different shape
}

// Whether the canvas has to take the configured output's shape instead of the capture's.
// libobs scales the finished canvas straight to the output, so a canvas of another shape is squeezed there, and no
// scene bounds can undo it: a 21:9 display recorded at a configured 1920x1080 was stretched to 16:9 by the output
// scale. With the canvas at the output's shape the source is fitted inside it (bars) and the output scale is even.
// Only when the output is configured and the target's size is known. A Stretch choice still fills the canvas.
inline bool canvas_takes_output_shape(const Config& config, int target_width, int target_height) {
  if (config.output_width <= 0 || config.output_height <= 0) return false;
  if (target_width <= 0 || target_height <= 0) return false;
  return !same_picture_shape(target_width, target_height, config.output_width, config.output_height);
}

struct PictureSize {
  int width = 0;
  int height = 0;
};

// The picture a chosen output size gives on a screen of `screen_width` x `screen_height`.
// The Resolution row stores a 16:9 pair, but what the person picks is a height: on a screen of another shape the width
// follows the screen (3440x1440 at 1080p is 2580x1080), so a clip has no bars, and it is never larger than the screen.
// On an upright screen the picked number is the short side, as it is everywhere: 1080p of 1080x1920 is 1080x1920, not 608x1080.
// `inside` keeps both sides within the chosen pair instead: Performance mode, where every pixel costs (1920x804).
// A 16:9 screen at a chosen height, a size written by hand in another shape, and an unknown screen keep the pair as it is.
inline PictureSize output_on_screen(int width, int height, int screen_width, int screen_height, bool inside = false) {
  const PictureSize chosen{width, height};
  if (width <= 0 || height <= 0 || screen_width <= 0 || screen_height <= 0) return chosen;
  if (screen_height > screen_width && same_picture_shape(width, height, 16, 9)) {
    const PictureSize lying = output_on_screen(width, height, screen_height, screen_width, inside);
    return {lying.height, lying.width};
  }
  const auto even = [](int64_t value) { return static_cast<int>(value < 2 ? 2 : value & ~int64_t{1}); };
  // side * by / of, to the nearest even number (at least 2): an encoder takes no odd or zero side.
  const auto scaled = [&](int64_t side, int64_t by, int64_t of) { return even((side * by + of) / (of * 2) * 2); };
  if (inside && screen_width <= width && screen_height <= height) return {even(screen_width), even(screen_height)};
  if (same_picture_shape(width, height, screen_width, screen_height) || !same_picture_shape(width, height, 16, 9)) return chosen;
  if (inside && static_cast<int64_t>(screen_width) * height > static_cast<int64_t>(screen_height) * width)
    return {width, scaled(width, screen_height, screen_width)};
  const int rows = even(height < screen_height ? height : screen_height);
  return {scaled(rows, screen_width, screen_height), rows};
}

// The size whose shape a chosen height takes: the desktop's, except when what is captured is 16:9 on a desktop that is not (or
// 21:9 on a 32:9 one) -
// a game's window, or the mode a fullscreen game has set. That picture has no bars at the chosen 16:9 pair, and side bars at
// the desktop's shape. Nothing changes on a 16:9 desktop, whatever mode a game sets there. The size is the largest of that shape the
// desktop holds, not the window's own: a game that opens as a small window and then fills the screen keeps its sharpness.
inline PictureSize picture_shape_of(PictureSize desk, PictureSize target) {
  if (desk.width <= 0 || desk.height <= 0 || target.width <= 0 || target.height <= 0) return desk;
  if (same_picture_shape(desk.width, desk.height, 16, 9)) return desk;
  PictureSize shape{32, 18};
  if (!same_picture_shape(target.width, target.height, 16, 9)) {
    // A 21:9 game on a 32:9 desktop has side bars just the same. What is sold as 21:9 runs from 2560x1080 (2.37) to 3840x1600 (2.4).
    const auto is_21_9 = [](PictureSize size) { return size.width * 100 >= size.height * 235 && size.width * 100 <= size.height * 242; };
    if (!is_21_9(target) || desk.width <= desk.height * 3) return desk;
    const int step = std::gcd(target.width, target.height);
    shape = {target.width / step * 2, target.height / step * 2};
    if (shape.width > desk.width || shape.height > desk.height) return desk;  // no such picture in even numbers
  }
  // Exactly the game's shape in even numbers: half a row too many is a dark line under the picture.
  const int across = desk.width / shape.width, down = desk.height / shape.height;
  const int unit = across < down ? across : down;
  const PictureSize fit{unit * shape.width, unit * shape.height};
  return target.height > fit.height ? target : fit;
}

// Whether a canvas that is the picture's own size (Native) still suits it: it has the shape the picture should have, or the
// capture's own, which has no bars either.
inline bool native_canvas_fits(PictureSize canvas, PictureSize desk, PictureSize target) {
  if (canvas.width <= 0 || canvas.height <= 0) return true;
  if (same_picture_shape(desk.width, desk.height, 16, 9)) return true;
  const PictureSize wanted = picture_shape_of(desk, target);
  return same_picture_shape(canvas.width, canvas.height, wanted.width, wanted.height) ||
         same_picture_shape(canvas.width, canvas.height, target.width, target.height);
}

// How long a picture has to keep its new shape before the output takes it. Taking it empties the buffer, so a game's shape is
// taken as soon as it has settled, and the desktop's comes back only when the buffer holds nothing but the desktop: the last
// moments of a game, and an alt-tab, are never lost to it.
inline uint32_t picture_shape_hold_ms(bool game, int buffer_seconds) {
  if (game) return 5000;
  return static_cast<uint32_t>(buffer_seconds > 60 ? buffer_seconds : 60) * 1000u;
}

// The canvas follows the capture target's native size and the output is what the user asked to record
// at, so the frame is scaled once, by the video thread, and never inside the scene. `target_width`
// and `target_height` come from Win32 before the first obs_reset_video (0 when the target is not
// known yet); a configured size of 0 means "the same as the canvas".
// One exception: a configured output of another shape takes the canvas (canvas_takes_output_shape), because the
// output scale would squeeze the picture otherwise. A target whose size is not known cannot offer a shape to keep.
inline CanvasPlan plan_canvas(const Config& config, int target_width, int target_height) {
  // A size counts only as a complete pair of positive dimensions: half a size is a mistake, not a
  // request for the other half to be guessed.
  const bool target_known = target_width > 0 && target_height > 0;
  const bool configured = config.output_width > 0 && config.output_height > 0;
  const bool output_shape = canvas_takes_output_shape(config, target_width, target_height);

  CanvasPlan plan;
  if (target_known && !output_shape) {
    plan.canvas_width = target_width;
    plan.canvas_height = target_height;
  } else if (configured) {
    plan.canvas_width = config.output_width;
    plan.canvas_height = config.output_height;
  } else {
    plan.canvas_width = 1920;
    plan.canvas_height = 1080;
  }
  plan.output_width = configured ? config.output_width : plan.canvas_width;
  plan.output_height = configured ? config.output_height : plan.canvas_height;
  return plan;
}

// The size the video encoder actually receives: the configured output when there is one, else the
// canvas. Both configured halves must be present to count — half a size is not a size, and asking
// for a 1920-wide stream of height 1 is worse than falling back to the canvas. The bitrate ladder
// reads this, so a configured 1080p output asks for less than a native 1440p one.
void encoder_size(const Config& config, int canvas_width, int canvas_height, int& width, int& height);
// The same rule on four plain numbers, for the settings page, which reads the config as JSON and
// never holds a Config. One implementation of the rule, so the page cannot disagree with the engine
// about what the encoder is being fed.
void encoder_size(int output_width, int output_height, int canvas_width, int canvas_height, int& width, int& height);

// Whether the capture fills the canvas (true) or keeps its aspect inside it (false). Only the explicit
// "stretch" fills: a 21:9 game on a 16:9 canvas is letterboxed, never distorted. "auto" is kept as the
// older name for "fit", so a saved config reads the same way it always did.
bool capture_fills_canvas(const std::string& stretch_mode, int source_width, int source_height, int canvas_width,
                          int canvas_height);

// The window whose size the canvas follows before the first video reset. Only a window or game target has
// one: a display target is sized from its monitor, never from a window id an earlier mode left behind (a
// stale panel id sized a 2560x1440 display's canvas to the 1440x1008 panel and recorded black).
std::string capture_window_target(const Config& config);

// Whether a capture rate gives an even picture on a display at `refresh_hz`. The capture takes the newest
// frame the source has at each of its own ticks, so a rate that divides the refresh (60 on 120 Hz) steps
// evenly and a rate that does not (120 on 144 Hz, 165) skips or repeats a frame in a pattern that shows as
// judder however smooth the game is. Within a hertz counts: displays report 164 for 165. An unknown refresh
// (0) is never a complaint, and a rate at or above the refresh has nothing to be uneven against.
bool capture_rate_is_even(int capture_fps, int refresh_hz);

// Default clips/screenshots locations: the user's Videos known folder, or the data root as fallback.
void apply_path_defaults(Config& config, const std::string& data_root);

// Where recordings and session chunks live: the configured recordings folder, or the clips folder when
// none is set.
// A chosen folder must leave room for the names written under it: past Windows' 260-character limit the muxer
// cannot open the file. Only a change is refused, so a folder that already works keeps working.
std::string long_folder_refusal(const Config& before, const Config& after);
std::string recordings_base_dir(const Config& config);
// The one folder a manual recording is filed in, and the one holding the sessions: both under the base,
// so a moved recordings folder moves them together.
inline constexpr const char* kRecordingsFolder = "Recordings";
std::string recordings_folder(const Config& config);
// Where a manual recording is written when no session holds it: the Recordings folder under the recordings base
// (<clips>\Recordings by default, or <recordings_dir>\Recordings when one is chosen). `game_folder` is ignored.
std::string manual_recording_dir(const Config& config, const std::string& game_folder);
// The Timeline's footage: <base>\Timeline, or <base>\sessions while the one-time tidy has not renamed it (library_layout.h).
std::string sessions_dir(const Config& config);

// First-run audio defaults: universal mixer on with the enabled Desktop source and disabled default microphone.
void apply_first_run_audio(Config& config);

// Load and merge over defaults. A missing file is not an error: defaults are written on first save.
bool load_config(const std::string& path, Config& config, std::string& error);

// Atomic save: write beside the target, then replace. A half-written config must never be readable.
bool save_config(const std::string& path, const Config& config, std::string& error);

Json config_to_json(const Config& config);
Json hotkey_config_json(const Config& config);
void config_from_json(const Json& json, Config& config);

// The audio fields of a stored file or a patch. The config file and the pipe's `config.set` are two writers
// of these values, so the parse and the floor/ceiling on each live here once: a track count outside 1..6
// would build encoders libobs has no track for, and a hand-edited volume would reach obs_source_set_volume
// as inf and blast the track.
void config_apply_audio(const Json& json, Config& config);
// The universal mixer selection wire shape (`audio_sources`): same fields and defaults as MixerSource.
Json mixer_sources_json(const std::vector<MixerSource>& sources);
// First-run/migration defaults: enabled Desktop source and a disabled default microphone.
std::vector<MixerSource> default_mixer_sources();
// Strict validation before a live config patch mutates anything: an array of source objects with unique
// stable ids, a known kind, at most twelve output/input devices together, four active app/game routes and
// one automatic source, no duplicate device per direction (an empty device_id counts as the default
// endpoint) or program/game, an app executable, no unsafe process target and no non-finite control value.
// A blocked legacy route stays valid only while disabled and marked legacy_blocked, so unrelated edits and
// removal pass; enabling it or adding a blocked executable by a normal patch is refused. With
// `group_layout` (the current config has a Desktop source) the array must carry exactly one desktop source
// and only desktop, input and output kinds. On failure `error` explains it and the patch must be rejected
// whole.
bool valid_mixer_sources(const Json& array, std::string& error, bool group_layout = false);
// Converts old source kinds to the desktop/input/output group model and seeds per-app preferences from
// legacy app routes. Idempotent; syncs the legacy mirror fields.
void normalize_group_sources(Config& config);
// The automatic preferences as the pipe and the config file carry them: one object keyed by the lower-case
// executable, each with volume, muted and excluded. A patch merges fields; this writes them all.
Json auto_audio_prefs_json(const std::map<std::string, AutoAudioPref>& prefs);

// A profile's patch with the machine-wide settings taken out: game switching and its bindings, the
// library folders and retention. A profile is a saved config, and applying one must only change how a
// game is captured and encoded.
Json profile_patch(const Json& patch);

}  // namespace bx
