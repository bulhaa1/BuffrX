#include "config.h"
#include "gamepad.h"
#include "notice_policy.h"
#include "audio_router.h"
#include "audio_routing.h"
#include "encoder_settings.h"
#include "game_watch.h"
#include "library_layout.h"
#include "media_math.h"
#include "performance.h"
#include "platform.h"
#include "hotkey_chord.h"
#include "sound_sets.h"
#include "themes.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>

#include "../shared/files.h"
#include "../shared/log.h"

namespace bx {
namespace {

bool directory_exists(const std::string& path) { return fs::is_dir(path); }

// A directory that merely exists may still be unwritable: a copy unzipped into Program Files passes an
// existence check and then every write fails. Ask for a real write before calling it usable.
bool directory_writable(const std::string& path) {
  // Launches and media workers can check the same directory before single-instance arbitration.
  // Each check owns its file; CREATE_NEW also preserves any file left by a reused process ID.
  static std::atomic<unsigned long long> sequence{0};
  for (int attempt = 0; attempt < 16; ++attempt) {
    const std::string probe = path + fs::kSep + ".buffrx-write-" + std::to_string(process_id()) + "-" +
                              std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    if (fs::probe_write(probe)) return true;
    if (!fs::error_is_exists(fs::last_error())) return false;
  }
  return false;
}

bool ensure_directory(const std::string& path) {
  if (path.empty()) return false;
  return fs::make_dirs(path) && directory_writable(path);
}

Json strings_to_json(const std::vector<std::string>& values) {
  Json json = Json::array();
  for (const std::string& value : values) json.push(Json(value));
  return json;
}

void strings_from_json(const Json& json, std::vector<std::string>& values) {
  values.clear();
  for (const Json& item : json.items()) {
    if (item.is_string()) values.push_back(item.as_string());
  }
}

// The application routes ride in the config file and on the pipe as one array of objects. Normalizing on
// the way in keeps a hand-edited duplicate from building an encoder nobody reads, and keeps every entry a
// legacy file holds (up to the stored ceiling): the four slots are chosen from the list, never by deleting
// what is beyond them here.
void audio_apps_from_json(const Json& json, std::vector<AudioApp>& apps) {
  if (!json.is_array()) return;
  std::vector<AudioApp> parsed;
  for (const Json& item : json.items()) {
    if (!item.is_object()) continue;
    AudioApp app;
    app.window = item["window"].as_string();
    app.exe = item["exe"].as_string();
    app.title = item["title"].as_string();
    app.kind = item["kind"].as_string();
    app.track = static_cast<int>(item["track"].as_int(2));
    // Missing in every file written before faders existed: 1.0 and unmuted, exactly as those files recorded.
    app.volume = audio_app_volume(item["volume"].as_double(1.0));
    app.muted = item["muted"].as_bool(false);
    parsed.push_back(std::move(app));
  }
  apps = normalize_audio_apps(parsed);
}

// Automatic mode's per-program controls (audio_auto.h). The object is keyed by the lower-case executable,
// and a patch merges field by field: a client that changes one fader must not wipe another program's saved
// mute or exclusion. Legacy pin fields are ignored.
Json audio_prefs_to_json(const std::map<std::string, AutoAudioPref>& prefs) {
  Json out = Json::object();
  for (const auto& [key, pref] : prefs) {
    Json entry = Json::object();
    entry.set("volume", Json(auto_volume(pref.volume)));
    entry.set("muted", Json(pref.muted));
    entry.set("excluded", Json(pref.excluded));
    entry.set("place", Json(pref.place));
    entry.set("pinned", Json(pref.pinned));
    out.set(key, entry);
  }
  return out;
}

void audio_prefs_from_json(const Json& json, std::map<std::string, AutoAudioPref>& prefs) {
  if (!json.is_object()) return;
  for (const auto& [raw_key, value] : json.fields()) {
    const std::string key = auto_pref_key(raw_key);
    if (key.empty()) continue;
    AutoAudioPref& pref = prefs[key];
    if (!value.is_object()) continue;
    if (value.has("volume")) pref.volume = auto_volume(value["volume"].as_double(pref.volume));
    if (value.has("muted")) pref.muted = value["muted"].as_bool(pref.muted);
    if (value.has("excluded")) pref.excluded = value["excluded"].as_bool(pref.excluded);
    if (value.has("place")) {
      const std::string place = value["place"].as_string();
      pref.place = place == "own" || place == "desktop" || place == "selected" ? place : "";
    }
    if (value.has("pinned")) pref.pinned = value["pinned"].as_bool(pref.pinned);
  }
}

// A program's saved route seeds its automatic preference once. Additive: a preference the file already
// carries keeps every field, so seeding never overwrites a choice made in automatic mode.
void seed_audio_apps_prefs(const std::vector<AudioApp>& apps, std::map<std::string, AutoAudioPref>& prefs) {
  for (const AudioApp& app : apps) {
    const std::string key = auto_pref_key(app.exe);
    if (key.empty() || prefs.count(key) != 0) continue;
    AutoAudioPref pref;
    pref.volume = auto_volume(app.volume);
    pref.muted = app.muted;
    prefs[key] = pref;
  }
}

std::string mixer_lower(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

std::string mixer_trim_lower(std::string text) {
  size_t first = 0;
  while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first]))) ++first;
  size_t last = text.size();
  while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) --last;
  return mixer_lower(text.substr(first, last - first));
}

bool mixer_kind_known(const std::string& raw) {
  const std::string kind = mixer_trim_lower(raw);
  return kind == "output" || kind == "input" || kind == "app" || kind == "game" || kind == "auto" ||
         kind == "desktop";
}

double mixer_volume_value(double value) {
  if (!std::isfinite(value)) return 1.0;
  return std::clamp(value, 0.0, 1.0);
}

int mixer_threshold_value(double value) {
  if (!std::isfinite(value)) return -60;
  const double rounded = std::clamp(std::round(value), -2147483648.0, 2147483647.0);
  return static_cast<int>(rounded);
}

int mixer_track_value(double value) {
  if (!std::isfinite(value)) return -1;
  const int track = static_cast<int>(std::llround(std::clamp(value, -1000.0, 1000.0)));
  if (track == -1 || track == 0 || (track >= 2 && track <= kMaxAudioTracks)) return track;
  return -1;
}

std::string unique_mixer_id(const std::set<std::string>& used, const std::string& base) {
  for (int suffix = 1; suffix < 1000; ++suffix) {
    const std::string candidate = base + "-" + std::to_string(suffix);
    if (used.count(candidate) == 0) return candidate;
  }
  return base + "-1";
}

std::vector<MixerSource> default_mixer_sources_impl() {
  MixerSource desktop;
  desktop.id = "desktop-1";
  desktop.kind = "desktop";
  desktop.name = "Desktop";
  desktop.enabled = true;
  desktop.muted = false;
  desktop.volume = 1.0;
  desktop.threshold_db = -60;
  desktop.track = -1;
  MixerSource input;
  input.id = "input-1";
  input.kind = "input";
  input.device_id = "default";
  input.name = "Microphone";
  input.enabled = false;
  input.muted = false;
  input.volume = 1.0;
  input.threshold_db = -60;
  input.track = -1;
  return {desktop, input};
}

// Parses the stored/patched `audio_sources` array defensively. A live patch is validated strictly by
// valid_mixer_sources before this runs; a hand-edited stored file is clamped and kept usable instead of
// breaking the engine. Missing fields take the MixerSource defaults.
void mixer_sources_from_json(const Json& array, std::vector<MixerSource>& out) {
  if (!array.is_array()) return;
  std::vector<MixerSource> parsed;
  std::set<std::string> used_ids;
  std::set<int> used_device_tracks;
  for (const Json& item : array.items()) {
    if (!item.is_object()) continue;
    MixerSource source;
    source.kind = mixer_trim_lower(item["kind"].as_string());
    if (!mixer_kind_known(source.kind)) continue;
    source.id = item["id"].as_string();
    if (source.id.empty() || used_ids.count(source.id) != 0) {
      source.id = unique_mixer_id(used_ids, source.kind);
    }
    used_ids.insert(source.id);
    source.device_id = item["device_id"].as_string();
    source.exe = item["exe"].as_string();
    source.window = item["window"].as_string();
    source.name = item["name"].as_string();
    source.enabled = item.has("enabled") ? item["enabled"].as_bool(true) : true;
    source.muted = item.has("muted") ? item["muted"].as_bool(false) : false;
    source.volume = item.has("volume") ? mixer_volume_value(item["volume"].as_double(1.0)) : 1.0;
    source.threshold_db =
        item.has("threshold_db") ? mixer_threshold_value(item["threshold_db"].as_double(-60.0)) : -60;
    source.track = item.has("track") ? mixer_track_value(item["track"].as_double(-1.0)) : -1;
    const double device_track = item["device_track"].as_double();
    const std::string device_key = mixer_trim_lower(source.device_id);
    if ((source.kind == "input" || (source.kind == "output" && !device_key.empty() && device_key != "default")) &&
        device_track >= kMixerFirstDeviceTrack && device_track <= kMixerLastDeviceTrack &&
        std::floor(device_track) == device_track && used_device_tracks.insert(static_cast<int>(device_track)).second) {
      source.device_track = static_cast<int>(device_track);
    }
    if (source.kind == "input") {
      source.gain_db = item.has("gain_db") ? std::clamp(static_cast<int>(std::lround(item["gain_db"].as_double(0.0))), kMixerGainMinDb, kMixerGainMaxDb) : 0;
      source.mono = item["mono"].as_bool(false);
    }
    if ((source.kind == "app" || source.kind == "game") && !source.exe.empty() &&
        !audio_target_allowed(source.exe)) {
      // A blocked route in a stored file is legacy: keep it visible and removable, never active.
      source.enabled = false;
      source.legacy_blocked = true;
    }
    parsed.push_back(std::move(source));
  }
  out = std::move(parsed);
}

int first_source_of_kind(const std::vector<MixerSource>& sources, const char* kind) {
  const std::string wanted = mixer_trim_lower(kind ? kind : "");
  for (size_t i = 0; i < sources.size(); ++i) {
    if (mixer_trim_lower(sources[i].kind) == wanted) return static_cast<int>(i);
  }
  return -1;
}

// Legacy fields mirror the first output/input and the enabled app/game routes. Called after the source
// list changes and before it is written, so hotkeys/tray and the universal mixer cannot disagree.
void sync_legacy_from_sources(Config& config) {
  if (!config.mixer_enabled) return;
  const int desktop = first_source_of_kind(config.audio_sources, "desktop");
  const int output = first_source_of_kind(config.audio_sources, "output");
  if (desktop >= 0) {
    const MixerSource& source = config.audio_sources[static_cast<size_t>(desktop)];
    config.desktop_enabled = source.enabled;
    config.desktop_volume = mixer_volume_value(source.volume);
    config.desktop_muted = source.muted;
    config.desktop_device = source.device_id.empty() ? "default" : source.device_id;
  } else if (output >= 0) {
    const MixerSource& source = config.audio_sources[static_cast<size_t>(output)];
    config.desktop_enabled = source.enabled;
    config.desktop_volume = mixer_volume_value(source.volume);
    config.desktop_muted = source.muted;
    config.desktop_device = source.device_id;
  } else {
    config.desktop_enabled = false;
  }
  const int input = first_source_of_kind(config.audio_sources, "input");
  if (input >= 0) {
    const MixerSource& source = config.audio_sources[static_cast<size_t>(input)];
    config.mic_enabled = source.enabled;
    config.mic_volume = mixer_volume_value(source.volume);
    config.mic_muted = source.muted;
    config.mic_device = source.device_id;
    config.mic_gain_db = source.gain_db;
    config.mic_mono = source.mono;
  } else {
    config.mic_enabled = false;
  }
  if (desktop >= 0) {
    config.audio_apps.clear();
    config.audio_capture_mode = config.audio_sources[static_cast<size_t>(desktop)].enabled ? "auto" : "desktop";
    return;
  }
  config.audio_apps.clear();
  bool manual = false;
  bool auto_on = false;
  for (const MixerSource& source : config.audio_sources) {
    const std::string kind = mixer_trim_lower(source.kind);
    if (kind == "auto" && source.enabled) auto_on = true;
    if (!source.enabled || (kind != "app" && kind != "game")) continue;
    manual = true;
    AudioApp app;
    app.window = source.window;
    app.exe = source.exe;
    app.title = source.name;
    app.kind = kind == "game" ? std::string(kAudioGameKind) : std::string();
    app.track = source.track;
    app.volume = mixer_volume_value(source.volume);
    app.muted = source.muted;
    config.audio_apps.push_back(std::move(app));
  }
  config.audio_capture_mode = auto_on ? "auto" : (manual ? "apps" : "desktop");
}

// A legacy patch (a hotkey, the tray or an older page) changes desktop_*/mic_*. Keep the first matching
// source in step; create the default desktop/input source when the list does not carry one yet.
void sync_legacy_to_sources(Config& config, bool desktop_changed, bool mic_changed) {
  if (!config.mixer_enabled) return;
  std::set<std::string> ids;
  for (const MixerSource& source : config.audio_sources) ids.insert(source.id);
  if (desktop_changed) {
    int index = first_source_of_kind(config.audio_sources, "desktop");
    if (index < 0) {
      MixerSource source;
      source.id = unique_mixer_id(ids, "desktop");
      source.kind = "desktop";
      source.name = "Desktop";
      source.threshold_db = -60;
      source.track = -1;
      source.enabled = config.desktop_enabled;
      source.volume = mixer_volume_value(config.desktop_volume);
      source.muted = config.desktop_muted;
      ids.insert(source.id);
      config.audio_sources.push_back(std::move(source));
      index = static_cast<int>(config.audio_sources.size()) - 1;
    }
    MixerSource& source = config.audio_sources[static_cast<size_t>(index)];
    source.enabled = config.desktop_enabled;
    source.volume = mixer_volume_value(config.desktop_volume);
    source.muted = config.desktop_muted;
  }
  if (mic_changed) {
    int index = first_source_of_kind(config.audio_sources, "input");
    if (index < 0) {
      MixerSource source;
      source.id = unique_mixer_id(ids, "input");
      source.kind = "input";
      source.name = "Microphone";
      ids.insert(source.id);
      config.audio_sources.push_back(std::move(source));
      index = static_cast<int>(config.audio_sources.size()) - 1;
    }
    MixerSource& source = config.audio_sources[static_cast<size_t>(index)];
    source.enabled = config.mic_enabled;
    source.device_id = config.mic_device;
    source.volume = mixer_volume_value(config.mic_volume);
    source.muted = config.mic_muted;
    source.gain_db = std::clamp(config.mic_gain_db, kMixerGainMinDb, kMixerGainMaxDb);
    source.mono = config.mic_mono;
  }
}

// Version 14 migration: the legacy fields stay the source of the saved preferences, while only the
// captures that were active under the old mode become enabled sources. Saved app/game routes stay in
// the list disabled, so a later switch restores them without widening capture on upgrade.
std::vector<MixerSource> migrated_mixer_sources(const Config& config) {
  std::vector<MixerSource> out;
  std::set<std::string> ids;
  const std::string mode = config.audio_capture_mode;
  const auto append = [&out, &ids](MixerSource source) {
    if (source.id.empty() || ids.count(source.id) != 0) source.id = unique_mixer_id(ids, source.kind);
    ids.insert(source.id);
    out.push_back(std::move(source));
  };
  MixerSource output;
  output.id = "output-1";
  output.kind = "output";
  output.device_id = config.desktop_device;
  const std::string endpoint = mixer_trim_lower(output.device_id);
  output.name = endpoint.empty() || endpoint == "default" ? "Desktop" : "Output device";
  output.enabled = mode == "desktop" && config.desktop_enabled;
  output.muted = config.desktop_muted;
  output.volume = mixer_volume_value(config.desktop_volume);
  append(output);
  MixerSource input;
  input.id = "input-1";
  input.kind = "input";
  input.device_id = config.mic_device;
  input.name = "Microphone";
  input.enabled = config.mic_enabled;
  input.muted = config.mic_muted;
  input.volume = mixer_volume_value(config.mic_volume);
  input.gain_db = std::clamp(config.mic_gain_db, kMixerGainMinDb, kMixerGainMaxDb);
  input.mono = config.mic_mono;
  input.threshold_db = config.mic_noise_gate ? -26 : -60;
  append(input);
  if (mode == "auto") {
    MixerSource automatic;
    automatic.id = "auto-1";
    automatic.kind = "auto";
    automatic.name = "Auto";
    automatic.enabled = true;
    append(automatic);
  }
  const std::vector<AudioApp> apps = normalize_audio_apps(config.audio_apps);
  int app_number = 0;
  int game_number = 0;
  for (size_t i = 0; i < apps.size(); ++i) {
    const AudioApp& app = apps[i];
    MixerSource source;
    if (audio_app_is_game(app)) {
      source.kind = "game";
      source.id = "game-" + std::to_string(++game_number);
      source.name = "Game";
    } else {
      source.kind = "app";
      source.id = "app-" + std::to_string(++app_number);
      source.name = auto_display_name(app.exe);
      source.exe = app.exe;
      source.window = app.window;
    }
    const bool blocked =
        !audio_app_is_game(app) && (app.exe.empty() || !audio_target_allowed(app.exe));
    source.enabled = mode == "apps" && i < static_cast<size_t>(kAudioAppMax) && !blocked;
    source.legacy_blocked = blocked;
    source.muted = app.muted;
    source.volume = audio_app_volume(app.volume);
    append(source);
  }
  return out;
}

// Topology is what routes sound and can require new encoders: the set of sources, their identity,
// enablement and assigned tracks. Volume, mute, gate threshold, display name and a live device switch
// are live controls; the device id is deliberately excluded (ObsHost swaps the device in place, as
// the legacy desktop_device/mic_device fields always did).
bool mixer_topology_equal(const std::vector<MixerSource>& left, const std::vector<MixerSource>& right) {
  if (left.size() != right.size()) return false;
  for (size_t i = 0; i < left.size(); ++i) {
    const MixerSource& a = left[i];
    const MixerSource& b = right[i];
    if (a.id != b.id || mixer_trim_lower(a.kind) != mixer_trim_lower(b.kind) || a.exe != b.exe ||
        a.window != b.window || a.enabled != b.enabled || a.track != b.track || a.device_track != b.device_track) {
      return false;
    }
  }
  return true;
}

}  // namespace

void normalize_group_sources(Config& config) {
  std::vector<MixerSource>& sources = config.audio_sources;
  std::set<std::string> ids;
  for (const MixerSource& source : sources) {
    if (!source.id.empty()) ids.insert(source.id);
  }
  const int existing_desktop = first_source_of_kind(sources, "desktop");
  if (existing_desktop < 0) {
    const int output_index = first_source_of_kind(sources, "output");
    const int auto_index = first_source_of_kind(sources, "auto");
    const MixerSource* output = output_index >= 0 ? &sources[static_cast<size_t>(output_index)] : nullptr;
    const MixerSource* automatic = auto_index >= 0 ? &sources[static_cast<size_t>(auto_index)] : nullptr;
    const std::string endpoint = output ? mixer_trim_lower(output->device_id) : std::string();
    const bool use_default_output = output && (endpoint.empty() || endpoint == "default");
    MixerSource desktop;
    desktop.id = unique_mixer_id(ids, "desktop");
    desktop.kind = "desktop";
    desktop.name = "Desktop";
    desktop.enabled = (use_default_output && output->enabled) || (automatic != nullptr && automatic->enabled);
    desktop.volume = mixer_volume_value(output ? output->volume : (automatic ? automatic->volume : 1.0));
    desktop.muted = output ? output->muted : (automatic ? automatic->muted : false);
    desktop.threshold_db = -60;
    desktop.track = -1;
    std::vector<MixerSource> kept;
    kept.reserve(sources.size());
    kept.push_back(std::move(desktop));
    for (size_t i = 0; i < sources.size(); ++i) {
      if (use_default_output && static_cast<int>(i) == output_index) continue;
      if (mixer_trim_lower(sources[i].kind) == "auto") continue;
      kept.push_back(sources[i]);
    }
    sources = std::move(kept);
  } else {
    std::vector<MixerSource> kept;
    bool seen_desktop = false;
    for (const MixerSource& source : sources) {
      if (mixer_trim_lower(source.kind) == "desktop") {
        if (seen_desktop) continue;
        seen_desktop = true;
      }
      kept.push_back(source);
    }
    sources = std::move(kept);
  }

  std::map<std::string, AutoAudioPref>& prefs = config.audio_app_prefs;
  const int desktop_index = first_source_of_kind(sources, "desktop");
  const bool desktop_enabled =
      desktop_index >= 0 && sources[static_cast<size_t>(desktop_index)].enabled;
  bool own_assigned = false;
  for (const MixerSource& source : sources) {
    if (mixer_trim_lower(source.kind) != "app") continue;
    if (!source.enabled || source.legacy_blocked || source.exe.empty()) continue;
    const std::string key = auto_pref_key(source.exe);
    if (key.empty()) continue;
    const bool existed = prefs.count(key) != 0;
    AutoAudioPref pref = existed ? prefs[key] : AutoAudioPref{};
    if (!desktop_enabled) {
      pref.volume = mixer_volume_value(source.volume);
      pref.muted = source.muted;
      pref.excluded = false;
      pref.pinned = true;
      if (!own_assigned) {
        own_assigned = true;
        pref.place = "own";
      } else {
        pref.place = "selected";
      }
    } else {
      if (!existed) {
        pref.volume = mixer_volume_value(source.volume);
        pref.muted = source.muted;
      }
      if (!own_assigned) {
        own_assigned = true;
        pref.place = "own";
        pref.pinned = true;
      }
    }
    prefs[key] = std::move(pref);
  }
  sources.erase(std::remove_if(sources.begin(), sources.end(),
                               [](const MixerSource& source) {
                                 return mixer_trim_lower(source.kind) == "app";
                               }),
                sources.end());
  sources.erase(std::remove_if(sources.begin(), sources.end(),
                               [](const MixerSource& source) {
                                 const std::string kind = mixer_trim_lower(source.kind);
                                 return kind == "game" || source.legacy_blocked;
                               }),
                sources.end());

  std::vector<MixerSource> ordered;
  for (const MixerSource& source : sources) {
    if (mixer_trim_lower(source.kind) == "desktop") {
      ordered.push_back(source);
      break;
    }
  }
  for (const MixerSource& source : sources) {
    const std::string kind = mixer_trim_lower(source.kind);
    if (kind == "desktop") continue;
    if (kind == "input" || kind == "output") ordered.push_back(source);
  }
  sources = std::move(ordered);
  sync_legacy_from_sources(config);
}

Json auto_audio_prefs_json(const std::map<std::string, AutoAudioPref>& prefs) {
  return audio_prefs_to_json(prefs);
}

Json mixer_sources_json(const std::vector<MixerSource>& sources) {
  Json array = Json::array();
  for (const MixerSource& source : sources) {
    Json entry = Json::object();
    entry.set("id", Json(source.id));
    entry.set("kind", Json(source.kind));
    entry.set("device_id", Json(source.device_id));
    entry.set("exe", Json(source.exe));
    entry.set("window", Json(source.window));
    entry.set("name", Json(source.name));
    entry.set("enabled", Json(source.enabled));
    entry.set("muted", Json(source.muted));
    entry.set("volume", Json(mixer_volume_value(source.volume)));
    entry.set("threshold_db", Json(source.threshold_db));
    entry.set("track", Json(source.track));
    if (source.device_track != 0) entry.set("device_track", Json(source.device_track));
    if (source.gain_db != 0) entry.set("gain_db", Json(source.gain_db));
    if (source.mono) entry.set("mono", Json(true));
    const std::string kind = mixer_trim_lower(source.kind);
    const bool blocked = (kind == "app" || kind == "game") && !source.exe.empty() &&
                         !audio_target_allowed(source.exe);
    if (source.legacy_blocked || (blocked && !source.enabled)) entry.set("legacy_blocked", Json(true));
    array.push(entry);
  }
  return array;
}

std::vector<MixerSource> default_mixer_sources() { return default_mixer_sources_impl(); }

bool valid_mixer_sources(const Json& array, std::string& error, bool group_layout) {
  error.clear();
  if (!array.is_array()) {
    error = "audio_sources must be an array.";
    return false;
  }
  std::set<std::string> ids;
  std::set<std::string> outputs;
  std::set<std::string> inputs;
  std::set<std::string> programs;
  std::set<int> device_tracks;
  int devices = 0;
  int active_manual = 0;
  int game_sources = 0;
  int auto_sources = 0;
  int desktop_sources = 0;
  for (const Json& item : array.items()) {
    if (!item.is_object()) {
      error = "Each audio source must be an object.";
      return false;
    }
    for (const char* field : {"id", "kind", "device_id", "exe", "window", "name"}) {
      if (item.has(field) && !item[field].is_string()) {
        error = std::string("audio_sources ") + field + " must be a string.";
        return false;
      }
    }
    for (const char* field : {"enabled", "muted", "mono"}) {
      if (item.has(field) && !item[field].is_bool()) {
        error = std::string("audio_sources ") + field + " must be a boolean.";
        return false;
      }
    }
    const std::string id = item["id"].as_string();
    if (id.empty() || id.size() > 128) {
      error = "Each audio source needs a stable id of 1 to 128 characters.";
      return false;
    }
    for (unsigned char c : id) {
      if (c < 0x21 || c > 0x7E) {
        error = "An audio source id contains an invalid character.";
        return false;
      }
    }
    if (!ids.insert(id).second) {
      error = "Every audio source needs a unique id.";
      return false;
    }
    const std::string kind = mixer_trim_lower(item["kind"].as_string());
    if (group_layout && kind != "desktop" && kind != "input" && kind != "output") {
      error = "audio_sources: kind " + kind + " is no longer supported.";
      return false;
    }
    if (!mixer_kind_known(kind)) {
      error = "An audio source kind must be output, input, app, game, auto or desktop.";
      return false;
    }
    if (kind == "desktop") ++desktop_sources;
    const bool enabled = item.has("enabled") ? item["enabled"].as_bool(true) : true;
    if (item.has("volume")) {
      if (!item["volume"].is_number() || !std::isfinite(item["volume"].as_double(0.0))) {
        error = "An audio source volume must be a finite number.";
        return false;
      }
      const double volume = item["volume"].as_double(0.0);
      if (volume < 0.0 || volume > 1.0) {
        error = "An audio source volume must be between 0 and 1.";
        return false;
      }
    }
    if (item.has("threshold_db")) {
      if (!item["threshold_db"].is_number() || !std::isfinite(item["threshold_db"].as_double(0.0))) {
        error = "audio_sources threshold_db must be a finite integer.";
        return false;
      }
      const double threshold = item["threshold_db"].as_double(0.0);
      if (std::floor(threshold) != threshold || threshold < -2147483648.0 || threshold > 2147483647.0) {
        error = "audio_sources threshold_db must be a finite integer.";
        return false;
      }
    }
    if (item.has("gain_db")) {
      const double gain = item["gain_db"].as_double(0.0);
      if (!item["gain_db"].is_number() || !std::isfinite(gain) || std::floor(gain) != gain ||
          gain < kMixerGainMinDb || gain > kMixerGainMaxDb) {
        error = "audio_sources gain_db must be a whole number from -12 to 20.";
        return false;
      }
    }
    if (item.has("track")) {
      if (!item["track"].is_number() || !std::isfinite(item["track"].as_double(0.0))) {
        error = "audio_sources track must be a finite integer.";
        return false;
      }
      const double track = item["track"].as_double(0.0);
      if (std::floor(track) != track || !(track == -1.0 || track == 0.0 || (track >= 2.0 && track <= kMaxAudioTracks))) {
        error = "audio_sources track must be -1, 0 or 2 through " + std::to_string(kMaxAudioTracks) + ".";
        return false;
      }
    }
    const std::string device_id = mixer_trim_lower(item["device_id"].as_string());
    const std::string exe = item["exe"].as_string();
    if (item.has("device_track")) {
      const double track = item["device_track"].as_double(-1.0);
      if (!item["device_track"].is_number() ||
          !(track == 0 || (track >= kMixerFirstDeviceTrack && track <= kMixerLastDeviceTrack && std::floor(track) == track))) {
        error = "A device track must be shared or track 4 through " + std::to_string(kMixerLastDeviceTrack) + ".";
        return false;
      }
      if (track != 0) {
        if (kind != "input" && (kind != "output" || device_id.empty() || device_id == "default")) {
          error = "Only an input or a named output device can have a device track.";
          return false;
        }
        if (!device_tracks.insert(static_cast<int>(track)).second) {
          error = "Each device track can be assigned to one device.";
          return false;
        }
      }
    }
    if (kind == "output" || kind == "input") {
      ++devices;
      if (devices > kMixerDeviceSourceMax) {
        error = "Twelve output and input devices at most can be selected.";
        return false;
      }
      const std::string device_key = device_id.empty() ? "default" : device_id;
      std::set<std::string>& seen = kind == "output" ? outputs : inputs;
      if (!seen.insert(device_key).second) {
        error = kind == "output" ? "Each output device can be selected once."
                                 : "Each input device can be selected once.";
        return false;
      }
    } else if (kind == "app") {
      if (mixer_trim_lower(exe).empty()) {
        error = "Each application source needs an executable.";
        return false;
      }
      if (enabled && ++active_manual > kMixerActiveManualMax) {
        error = BX_ROUTE_LIMIT " active app and game routes at most can be selected.";
        return false;
      }
      if (!audio_target_allowed(exe)) {
        const bool kept_legacy = !enabled && item["legacy_blocked"].as_bool(false);
        if (!kept_legacy) {
          const std::string reason = audio_target_inactive_reason(exe);
          error = reason.empty() ? "This process cannot be captured safely." : reason;
          return false;
        }
      } else if (!programs.insert(audio_exe_key(exe)).second) {
        error = "Each program can be routed once.";
        return false;
      }
    } else if (kind == "game") {
      if (enabled && ++active_manual > kMixerActiveManualMax) {
        error = BX_ROUTE_LIMIT " active app and game routes at most can be selected.";
        return false;
      }
      if (++game_sources > 1) {
        error = "Only one game audio source can be selected.";
        return false;
      }
      if (!exe.empty() && !audio_target_allowed(exe)) {
        const bool kept_legacy = !enabled && item["legacy_blocked"].as_bool(false);
        if (!kept_legacy) {
          const std::string reason = audio_target_inactive_reason(exe);
          error = reason.empty() ? "This process cannot be captured safely." : reason;
          return false;
        }
      }
    } else if (kind == "auto") {
      if (++auto_sources > 1) {
        error = "Only one automatic audio source can be selected.";
        return false;
      }
    }
  }
  if (desktop_sources > 1 || (group_layout && desktop_sources != 1)) {
    error = "audio_sources must keep exactly one desktop source.";
    return false;
  }
  return true;
}

bool resolve_data_root(std::string& data_root, bool& portable) {
  const std::string exe_dir = fs::executable_dir();
  const std::string marker = exe_dir + fs::kSep + "portable.flag";
  if (directory_exists(exe_dir) && fs::exists(marker)) {
    portable = true;
    data_root = exe_dir + fs::kSep + "data";
    return ensure_directory(data_root);
  }
  portable = false;
  if (!fs::app_data_root(data_root)) return false;
  return ensure_directory(data_root);
}

void apply_path_defaults(Config& config, const std::string& data_root) {
  std::string videos;
  if (!fs::videos_dir(videos)) videos = data_root + fs::kSep + "media";
  if (config.clips_dir.empty()) config.clips_dir = videos + fs::kSep + "BuffrX";
  if (config.screenshots_dir.empty()) config.screenshots_dir = config.clips_dir + fs::kSep + "Screenshots";
}

void encoder_size(int output_width, int output_height, int canvas_width, int canvas_height, int& width, int& height) {
  // The configured output when both halves are there, else the canvas the video thread scales to.
  if (output_width > 0 && output_height > 0) {
    width = output_width;
    height = output_height;
  } else {
    width = canvas_width > 0 ? canvas_width : 1920;
    height = canvas_height > 0 ? canvas_height : 1080;
  }
}

void encoder_size(const Config& config, int canvas_width, int canvas_height, int& width, int& height) {
  encoder_size(config.output_width, config.output_height, canvas_width, canvas_height, width, height);
}

std::string capture_window_target(const Config& config) {
  if (config.capture_mode == "window") return config.window_id;
  if (config.capture_mode == "game") return config.game_title;
  return {};
}

bool capture_fills_canvas(const std::string& stretch_mode, int source_width, int source_height, int canvas_width,
                          int canvas_height) {
  if (source_width <= 0 || source_height <= 0 || canvas_width <= 0 || canvas_height <= 0) return false;
  // "stretch" is the person's own choice, the only one: the picture is resized to the canvas' shape
  // whatever that does to it. "auto" and "fit" keep the picture's own shape (scale inner, centred):
  // never stretched, never cropped, so a 21:9 game on a 16:9 canvas is letterboxed.
  return stretch_mode == "stretch";
}

std::string recordings_base_dir(const Config& config) {
  return config.recordings_dir.empty() ? config.clips_dir : config.recordings_dir;
}

std::string long_folder_refusal(const Config& before, const Config& after) {
  const auto too_long = [](const std::string& was, const std::string& now, size_t limit) {
    // Windows stops at 259: 110 leaves room for a game folder of 100 characters and the file name inside it. Linux stops at
    // 4095 bytes, with 255 for each name: the same room, and no shorter limit than the system's own.
#ifndef _WIN32
    limit += 4095 - 259 - 2 * 255;
#endif
    return now != was && fs::path_length(now) > limit;
  };
  // Choosing a clips folder also sets screenshots to "<clips>\Screenshots" (12 more characters), and
  // screenshot file names are short: the screenshots folder is allowed 122 characters.
  if (too_long(before.clips_dir, after.clips_dir, 110) || too_long(before.recordings_dir, after.recordings_dir, 110) ||
      too_long(before.screenshots_dir, after.screenshots_dir, 122))
    return "That folder path is too long. Choose a shorter one.";
  return {};
}

std::string recordings_folder(const Config& config) { return recordings_base_dir(config) + fs::kSep + kRecordingsFolder; }

namespace {
std::string lower_path(std::string path) {
  path = fs::path_key(path);
  while (path.size() > 3 && path.back() == fs::kSep) path.pop_back();
  return path;
}
}  // namespace

std::string manual_recording_dir(const Config& config, const std::string& game_folder) {
  // A manual recording is kept apart from clips: always the Recordings folder under the recordings base
  // (the clips folder by default, or the person's own recordings folder). The game on screen names the
  // recording's metadata, never its folder.
  (void)game_folder;
  const bool same = !config.recordings_dir.empty() && lower_path(config.recordings_dir) == lower_path(config.clips_dir);
  return config.recordings_dir.empty() || same ? config.clips_dir + fs::kSep + kRecordingsFolder : recordings_folder(config);
}

std::string sessions_dir(const Config& config) {
  const std::string base = recordings_base_dir(config);
  const std::string timeline = base + fs::kSep + kTimelineFolder;
  const std::string legacy = base + fs::kSep + kLegacySessionsFolder;
  // Footage the one-time tidy has not renamed yet (or could not: a program held the folder) is used where it is, so none of it
  // is ever out of sight.
  if (!fs::exists(timeline) && fs::exists(legacy)) {
    return legacy;
  }
  return timeline;
}

Json hotkey_config_json(const Config& c) {
  Json json = Json::object();
  json.set("hotkey_save", Json(c.hotkey_save));
  json.set("hotkey_quick", Json(c.hotkey_quick));
  json.set("hotkey_screenshot", Json(c.hotkey_screenshot));
  json.set("hotkey_record", Json(c.hotkey_record));
  json.set("hotkey_toggle_ui", Json(c.hotkey_toggle_ui));
  json.set("hotkey_view_clip", Json(c.hotkey_view_clip));
  json.set("hotkey_marker", Json(c.hotkey_marker));
  json.set("hotkey_expand", Json(c.hotkey_expand));
  json.set("hotkey_expand_pad", Json(c.hotkey_expand_pad));
  json.set("hotkey_save_pad", Json(c.hotkey_save_pad));
  json.set("hotkey_quick_pad", Json(c.hotkey_quick_pad));
  json.set("hotkey_screenshot_pad", Json(c.hotkey_screenshot_pad));
  json.set("hotkey_record_pad", Json(c.hotkey_record_pad));
  json.set("hotkey_toggle_ui_pad", Json(c.hotkey_toggle_ui_pad));
  json.set("hotkey_view_clip_pad", Json(c.hotkey_view_clip_pad));
  json.set("hotkey_marker_pad", Json(c.hotkey_marker_pad));
  return json;
}

Json config_to_json(const Config& input) {
  // A directly built Config with the universal mixer on keeps its legacy mirror truthful in the wire.
  Config synced;
  const Config* chosen = &input;
  if (input.mixer_enabled) {
    synced = input;
    sync_legacy_from_sources(synced);
    chosen = &synced;
  }
  const Config& c = *chosen;
  Json json = hotkey_config_json(c);
  json.set("capture_mode", Json(c.capture_mode));
  json.set("display_id", Json(c.display_id));
  json.set("display_name", Json(c.display_name));
  json.set("capture_all_displays", Json(c.capture_all_displays));
  json.set("window_id", Json(c.window_id));
  json.set("window_name", Json(c.window_name));
  json.set("game_title", Json(c.game_title));
  json.set("capture_fps", Json(c.capture_fps));
  json.set("output_width", Json(c.output_width));
  json.set("output_height", Json(c.output_height));
  json.set("capture_cursor", Json(c.capture_cursor));
  json.set("stretch_mode", Json(c.stretch_mode));
  json.set("codec", Json(c.codec));
  json.set("encoder", Json(c.encoder));
  json.set("quality", Json(c.quality));
  json.set("peak_mode", Json(c.peak_mode));
  json.set("custom_kbps", Json(c.custom_kbps));
  json.set("video_preset", Json(c.video_preset));
  json.set("keyframe_seconds", Json(c.keyframe_seconds));
  // encoder_speed_step is read only so it can be ignored and cleared, and never written: the controller's memory is capacity.json.
  json.set("encoder_mode", Json(c.encoder_mode));
  json.set("display_method", Json(c.display_method));
  json.set("scale_filter", Json(c.scale_filter));
  json.set("dynamic_range", Json(c.dynamic_range));
  json.set("encoder_options", c.encoder_options);
  json.set("muxer_settings", Json(c.muxer_settings));
  json.set("buffer_seconds", Json(c.buffer_seconds));
  json.set("quick_clip_seconds", Json(c.quick_clip_seconds));
  json.set("timeline_minutes", Json(c.timeline_minutes));
  json.set("timeline_keep_hours", Json(c.timeline_keep_hours));
  json.set("timeline_windowed_games", Json(c.timeline_windowed_games));
  json.set("timeline_everywhere", Json(c.timeline_everywhere));
  json.set("timeline_idle_minutes", Json(c.timeline_idle_minutes));
  json.set("start_buffering", Json(c.start_buffering));
  json.set("desktop_enabled", Json(c.desktop_enabled));
  json.set("desktop_volume", Json(c.desktop_volume));
  json.set("desktop_muted", Json(c.desktop_muted));
  json.set("desktop_device", Json(c.desktop_device));
  json.set("mic_enabled", Json(c.mic_enabled));
  json.set("mic_volume", Json(c.mic_volume));
  json.set("mic_gain_db", Json(c.mic_gain_db));
  json.set("mic_muted", Json(c.mic_muted));
  json.set("mic_device", Json(c.mic_device));
  json.set("mic_noise_suppress", Json(c.mic_noise_suppress));
  json.set("mic_noise_gate", Json(c.mic_noise_gate));
  json.set("mic_mono", Json(c.mic_mono));
  json.set("mic_limiter", Json(c.mic_limiter));
  json.set("separate_tracks", Json(c.separate_tracks));
  json.set("audio_tracks", Json(c.audio_tracks));
  json.set("audio_bitrate_kbps", Json(c.audio_bitrate_kbps));
  json.set("audio_capture_mode", Json(c.audio_capture_mode));
  json.set("audio_capture_legacy_mode", Json(c.audio_capture_legacy_mode));
  json.set("mixer_enabled", Json(c.mixer_enabled));
  json.set("audio_sources", mixer_sources_json(c.audio_sources));
  json.set("audio_apps", audio_apps_json(c.audio_apps));
  json.set("audio_apps_chosen", Json(c.audio_apps_chosen));
  json.set("audio_app_prefs", audio_prefs_to_json(c.audio_app_prefs));
  json.set("audio_other_volume", Json(auto_volume(c.audio_other_volume)));
  json.set("audio_other_muted", Json(c.audio_other_muted));
  json.set("clips_dir", Json(c.clips_dir));
  json.set("screenshots_dir", Json(c.screenshots_dir));
  json.set("recordings_dir", Json(c.recordings_dir));
  json.set("theme", Json(c.theme));
  json.set("ui_scale_percent", Json(c.ui_scale_percent));
  json.set("language", Json(c.language));
  json.set("filename_format", Json(c.filename_format));
  json.set("screenshot_format", Json(c.screenshot_format));
  json.set("screenshot_clipboard", Json(c.screenshot_clipboard));
  json.set("container", Json(c.container));
  json.set("share_limit_mib", Json(c.share_limit_mib));
  json.set("share_link_page", Json(c.share_link_page));
  json.set("share_sender_name", Json(c.share_sender_name));
  json.set("share_upload_kbps", Json(c.share_upload_kbps));
  json.set("notifications", Json(c.notifications));
  json.set("notification_sound", Json(c.notification_sound));
  json.set("notify_sound_while_recording", Json(c.notify_sound_while_recording));
  json.set("sound_set", Json(c.sound_set));
  {
    Json picks = Json::object();
    for (const auto& [key, id] : c.sound_event_set) picks.set(key, Json(id));
    json.set("sound_event_set", picks);
  }
  {
    Json custom = Json::object();
    for (const auto& [key, leaf] : c.sound_custom) custom.set(key, Json(leaf));
    json.set("sound_custom", custom);
  }
  json.set("sound_volume", Json(c.sound_volume));
  json.set("hide_notification_cards", Json(c.hide_notification_cards));
  json.set("notification_seconds", Json(c.notification_seconds));
  json.set("notify_game", Json(c.notify_game));
  json.set("notify_marker", Json(c.notify_marker));
  json.set("notify_session", Json(c.notify_session));
  json.set("notify_saves", Json(c.notify_saves));
  json.set("notify_over_fullscreen", Json(c.notify_over_fullscreen));
  json.set("performance_when", Json(performance_when_name(c.performance_when)));
  json.set("performance_games", strings_to_json(c.performance_games));
  json.set("launch_on_startup", Json(c.launch_on_startup));
  json.set("start_minimized", Json(c.start_minimized));
  json.set("run_as_admin", Json(c.run_as_admin));
  json.set("pause_on_lock", Json(c.pause_on_lock));
  json.set("pause_on_battery", Json(c.pause_on_battery));
  json.set("crash_recovery", Json(c.crash_recovery));
  json.set("codec_auto_picked", Json(c.codec_auto_picked));
  json.set("codec_h264_default_migrated", Json(c.codec_h264_default_migrated));
  json.set("chunk_seconds", Json(c.chunk_seconds));
  json.set("recordings_budget_gb", Json(c.recordings_budget_gb));
  json.set("min_free_gb", Json(c.min_free_gb));
  json.set("auto_game_capture", Json(c.auto_game_capture));
  json.set("game_layer", Json(c.game_layer));
  json.set("game_only", Json(c.game_only));
  json.set("game_exclusions", strings_to_json(c.game_exclusions));
  json.set("game_inclusions", strings_to_json(c.game_inclusions));
  json.set("game_inclusion_labels", c.game_inclusion_labels);
  json.set("game_auto_remember_ignored", strings_to_json(c.game_auto_remember_ignored));
  json.set("hook_off_games", strings_to_json(c.hook_off_games));
  json.set("hook_allowed_games", strings_to_json(c.hook_allowed_games));
  json.set("active_profile", Json(c.active_profile));
  json.set("config_version", Json(c.config_version));
  return json;
}

void config_apply_audio(const Json& j, Config& c) {
  if (!j.is_object()) return;
  if (j.has("mixer_enabled")) c.mixer_enabled = j["mixer_enabled"].as_bool(c.mixer_enabled);
  const bool desktop_touched = j.has("desktop_enabled") || j.has("desktop_volume") ||
                               j.has("desktop_muted") || j.has("desktop_device");
  const bool mic_touched = j.has("mic_enabled") || j.has("mic_volume") || j.has("mic_muted") ||
                           j.has("mic_device") || j.has("mic_gain_db") || j.has("mic_mono");
  if (j.has("desktop_enabled")) c.desktop_enabled = j["desktop_enabled"].as_bool(c.desktop_enabled);
  if (j.has("desktop_volume")) c.desktop_volume = j["desktop_volume"].as_double(c.desktop_volume);
  if (j.has("desktop_muted")) c.desktop_muted = j["desktop_muted"].as_bool(c.desktop_muted);
  if (j.has("desktop_device")) c.desktop_device = j["desktop_device"].as_string(c.desktop_device);
  if (j.has("mic_enabled")) c.mic_enabled = j["mic_enabled"].as_bool(c.mic_enabled);
  if (j.has("mic_volume")) c.mic_volume = j["mic_volume"].as_double(c.mic_volume);
  if (j.has("mic_gain_db")) c.mic_gain_db = static_cast<int>(j["mic_gain_db"].as_int(c.mic_gain_db));
  if (j.has("mic_muted")) c.mic_muted = j["mic_muted"].as_bool(c.mic_muted);
  if (j.has("mic_device")) c.mic_device = j["mic_device"].as_string(c.mic_device);
  if (j.has("separate_tracks")) c.separate_tracks = j["separate_tracks"].as_bool(c.separate_tracks);
  if (j.has("audio_tracks")) c.audio_tracks = static_cast<int>(j["audio_tracks"].as_int(c.audio_tracks));
  if (j.has("mic_noise_suppress")) c.mic_noise_suppress = j["mic_noise_suppress"].as_bool(c.mic_noise_suppress);
  if (j.has("mic_noise_gate")) c.mic_noise_gate = j["mic_noise_gate"].as_bool(c.mic_noise_gate);
  if (j.has("mic_mono")) c.mic_mono = j["mic_mono"].as_bool(c.mic_mono);
  if (j.has("mic_limiter")) c.mic_limiter = j["mic_limiter"].as_bool(c.mic_limiter);
  if (j.has("audio_bitrate_kbps")) c.audio_bitrate_kbps = static_cast<int>(j["audio_bitrate_kbps"].as_int(c.audio_bitrate_kbps));
  if (j.has("audio_capture_mode")) {
    const std::string mode = j["audio_capture_mode"].as_string(c.audio_capture_mode);
    if (mode == "desktop" || mode == "apps" || mode == "auto") c.audio_capture_mode = mode;  // an unknown mode changes nothing
  }
  if (j.has("audio_app_prefs")) audio_prefs_from_json(j["audio_app_prefs"], c.audio_app_prefs);
  if (j.has("audio_other_volume")) c.audio_other_volume = auto_volume(j["audio_other_volume"].as_double(c.audio_other_volume));
  if (j.has("audio_other_muted")) c.audio_other_muted = j["audio_other_muted"].as_bool(c.audio_other_muted);
  if (j.has("audio_apps")) audio_apps_from_json(j["audio_apps"], c.audio_apps);
  if (j.has("apps")) audio_apps_from_json(j["apps"], c.audio_apps);
  // Writing the list at all is a choice, including writing it empty. That is what lets the page tell a
  // first-ever selection from a list the person emptied on purpose. An explicit flag wins, so a stored
  // file keeps the answer it was saved with.
  const bool apps_written = j.has("audio_apps") || j.has("apps");
  if (j.has("audio_apps_chosen")) c.audio_apps_chosen = j["audio_apps_chosen"].as_bool(c.audio_apps_chosen);
  else if (apps_written) c.audio_apps_chosen = true;
  const bool sources_written = j.has("audio_sources") && j["audio_sources"].is_array();
  if (sources_written) mixer_sources_from_json(j["audio_sources"], c.audio_sources);
  c.audio_tracks = std::clamp(c.audio_tracks, 1, kMaxAudioTracks);
  c.desktop_volume = std::clamp(c.desktop_volume, 0.0, 1.0);
  c.mic_volume = std::clamp(c.mic_volume, 0.0, 1.0);
  c.mic_gain_db = std::clamp(c.mic_gain_db, -12, 20);
  c.audio_other_volume = auto_volume(c.audio_other_volume);
  if (c.mixer_enabled) {
    if (sources_written) {
      sync_legacy_from_sources(c);
    } else {
      // A hotkey, the tray or an older page patches desktop_*/mic_*; keep its first output/input in step.
      sync_legacy_to_sources(c, desktop_touched, mic_touched);
      sync_legacy_from_sources(c);
    }
  }
}

int quick_clip_for_buffer(int chosen_seconds, int buffer_seconds) {
  // 0 is not a length and not "off": a Quick clip is always on, so a value left behind by a buffer that was too short
  // is answered like any other invalid one - the closest listed length shorter than the buffer. That gives the row, the
  // tray and the hotkey a length again when the buffer grows, instead of leaving them with nothing.
  int best = 0;
  for (int choice : kQuickClipChoices) {
    if (choice >= buffer_seconds) break;  // sorted: a quick clip is shorter than the buffer, so a choice equal to it is out too
    best = choice;
    if (choice == chosen_seconds) return choice;  // the chosen length is listed and fits inside the buffer
  }
  return best;
}

void config_from_json(const Json& j, Config& c) {
  if (!j.is_object()) return;
  if (j.has("capture_mode")) {
    const std::string mode = j["capture_mode"].as_string(c.capture_mode);
    if (mode == "display" || mode == "window" || mode == "game") c.capture_mode = mode;
  }
  if (j.has("display_id")) c.display_id = static_cast<int>(j["display_id"].as_int(c.display_id));
  if (j.has("display_name")) c.display_name = j["display_name"].as_string(c.display_name);
  if (j.has("capture_all_displays")) c.capture_all_displays = j["capture_all_displays"].as_bool(c.capture_all_displays);
  if (j.has("window_id")) c.window_id = j["window_id"].as_string(c.window_id);
  if (j.has("window_name")) c.window_name = j["window_name"].as_string(c.window_name);
  if (j.has("game_title")) c.game_title = j["game_title"].as_string(c.game_title);
  if (j.has("capture_fps")) c.capture_fps = static_cast<int>(j["capture_fps"].as_int(c.capture_fps));
  if (j.has("output_width")) c.output_width = static_cast<int>(j["output_width"].as_int(c.output_width));
  if (j.has("output_height")) c.output_height = static_cast<int>(j["output_height"].as_int(c.output_height));
  if (j.has("capture_cursor")) c.capture_cursor = j["capture_cursor"].as_bool(c.capture_cursor);
  if (j.has("stretch_mode")) {
    const std::string mode = j["stretch_mode"].as_string(c.stretch_mode);
    if (mode == "auto" || mode == "stretch" || mode == "fit") c.stretch_mode = mode;
  }
  if (j.has("codec")) {
    const std::string codec = j["codec"].as_string(c.codec);
    if (codec == "h264" || codec == "hevc" || codec == "av1") c.codec = codec;
  }
  if (j.has("encoder")) {
    // The vendor names the engine can choose from. An older config's "x264" names the encoder, not the
    // vendor, and mean the software one; anything else is dropped instead of becoming a request no
    // candidate answers (which silently fell back to the automatic vendor).
    const std::string vendor = j["encoder"].as_string(c.encoder);
    if (vendor == "auto" || vendor == "nvenc" || vendor == "amf" || vendor == "qsv" || vendor == "vaapi" || vendor == "software") {
      c.encoder = vendor;
    } else if (vendor == "x264") {
      c.encoder = "software";
    }
  }
  // rate_control, save_accuracy and audio_codec were read here once and never consulted. They are
  // deliberately ignored rather than parsed: an older file carrying them loads without them.
  if (j.has("quality")) {
    const std::string level = j["quality"].as_string(c.quality);
    if (level == "low" || level == "standard" || level == "high" || level == "highest" || level == "custom") {
      c.quality = level;
    }
  } else if (j.has("quality_tier")) {
    // Version 3's tiers, wherever they still arrive from: a file, a saved profile, an older client.
    const std::string tier = j["quality_tier"].as_string();
    c.quality = tier == "performance" ? "standard" : tier == "quality" ? "highest" : "high";
  }
  if (j.has("custom_kbps")) c.custom_kbps = static_cast<int>(j["custom_kbps"].as_int(c.custom_kbps));
  // Version 3's explicit rate under "Fixed size" was the user's own choice, so it becomes custom. Under
  // constant quality the same field was only the ladder's cap, not a choice, and is left behind.
  if (!j.has("quality") && j["bitrate_kbps"].as_int(0) > 0 && j["duration_first"].as_bool(true)) {
    c.quality = "custom";
    c.custom_kbps = static_cast<int>(j["bitrate_kbps"].as_int(0));
  }
  if (j.has("peak_mode")) {
    const std::string mode = j["peak_mode"].as_string(c.peak_mode);
    if (mode == "auto" || mode == "fixed") c.peak_mode = mode;
  }
  // Version 4's Custom level: High, with the rate the user set as a fixed peak.
  if (c.quality == "custom") {
    c.quality = "high";
    if (c.custom_kbps > 0) c.peak_mode = "fixed";
  }
  // A file from before the presets has none: its rate and level decide (fixed or hand-built opens as Custom).
  c.video_preset = j.has("video_preset") ? j["video_preset"].as_string() : std::string();
  c.video_preset = video_preset_from_config(c);
  if (j.has("keyframe_seconds")) c.keyframe_seconds = static_cast<int>(j["keyframe_seconds"].as_int(c.keyframe_seconds));
  if (j.has("encoder_speed_step")) c.encoder_speed_step = static_cast<int>(j["encoder_speed_step"].as_int(c.encoder_speed_step));
  if (j.has("encoder_mode")) {
    const std::string mode = j["encoder_mode"].as_string(c.encoder_mode);
    if (mode == "auto" || mode == "fast" || mode == "balanced" || mode == "quality" || mode == "custom") c.encoder_mode = mode;
  }
  if (j.has("display_method")) {
    const std::string method = j["display_method"].as_string(c.display_method);
    if (method == "auto" || method == "dxgi" || method == "wgc") c.display_method = method;
  }
  if (j.has("scale_filter")) {
    const std::string filter = j["scale_filter"].as_string(c.scale_filter);
    if (filter == "bilinear" || filter == "bicubic" || filter == "lanczos") c.scale_filter = filter;
  }
  if (j.has("dynamic_range")) {
    // Missing keeps the current value (partial patches). Stored invalid or wrong-typed input is
    // safe: it becomes SDR. Live patches are rejected before this call (valid_dynamic_range).
    const Json& range = j["dynamic_range"];
    const std::string mode = range.is_string() ? range.as_string() : std::string();
    c.dynamic_range = valid_dynamic_range(mode) ? mode : std::string("sdr");
  }
  if (j["encoder_options"].is_object()) {
    // A blank value is a key that never worked (an integer list written as text): it is dropped, not kept as
    // a "change" that did nothing.
    Json kept = Json::object();
    for (const auto& [name, value] : j["encoder_options"].fields()) {
      if (value.is_string() && value.as_string().empty()) continue;
      kept.set(name, value);
    }
    c.encoder_options = kept;
  }
  if (j.has("muxer_settings")) c.muxer_settings = j["muxer_settings"].as_string(c.muxer_settings);
  if (j.has("buffer_seconds")) c.buffer_seconds = static_cast<int>(j["buffer_seconds"].as_int(c.buffer_seconds));
  if (j.has("quick_clip_seconds")) c.quick_clip_seconds = static_cast<int>(j["quick_clip_seconds"].as_int(c.quick_clip_seconds));
  if (j.has("timeline_minutes")) {
    // A window is one of four lengths. Anything else - a hand-edited 45, a negative - is off, never the
    // nearest window: the disk work is sized from this.
    const int minutes = static_cast<int>(j["timeline_minutes"].as_int(0));
    c.timeline_minutes = timeline_minutes_allowed(minutes) ? minutes : 0;
  }
  if (j.has("timeline_keep_hours")) {
    // The choices Settings offers; anything else keeps the value already in force, never a guess.
    const int hours = static_cast<int>(j["timeline_keep_hours"].as_int(c.timeline_keep_hours));
    if (hours == 0 || hours == 1 || hours == 6 || hours == 24 || hours == 168) c.timeline_keep_hours = hours;
  }
  if (j.has("timeline_windowed_games")) c.timeline_windowed_games = j["timeline_windowed_games"].as_bool(c.timeline_windowed_games);
  if (j.has("timeline_everywhere")) c.timeline_everywhere = j["timeline_everywhere"].as_bool(c.timeline_everywhere);
  if (j.has("timeline_idle_minutes")) {
    const int idle = static_cast<int>(j["timeline_idle_minutes"].as_int(c.timeline_idle_minutes));
    if (timeline_idle_minutes_allowed(idle)) c.timeline_idle_minutes = idle;
  }
  if (j.has("start_buffering")) c.start_buffering = j["start_buffering"].as_bool(c.start_buffering);
  config_apply_audio(j, c);
  if (j.has("run_as_admin")) c.run_as_admin = j["run_as_admin"].as_bool(c.run_as_admin);
  if (j.has("hotkey_save")) c.hotkey_save = j["hotkey_save"].as_string(c.hotkey_save);
  if (j.has("hotkey_quick")) c.hotkey_quick = j["hotkey_quick"].as_string(c.hotkey_quick);
  if (j.has("hotkey_screenshot")) c.hotkey_screenshot = j["hotkey_screenshot"].as_string(c.hotkey_screenshot);
  if (j.has("hotkey_record")) c.hotkey_record = j["hotkey_record"].as_string(c.hotkey_record);
  if (j.has("hotkey_toggle_ui")) c.hotkey_toggle_ui = j["hotkey_toggle_ui"].as_string(c.hotkey_toggle_ui);
  if (j.has("hotkey_view_clip")) c.hotkey_view_clip = j["hotkey_view_clip"].as_string(c.hotkey_view_clip);
  if (j.has("hotkey_marker")) c.hotkey_marker = j["hotkey_marker"].as_string(c.hotkey_marker);
  c.hotkey_expand = j["hotkey_expand"].as_string(c.hotkey_expand);
  c.hotkey_expand_pad = j["hotkey_expand_pad"].as_string(c.hotkey_expand_pad);
  if (j.has("hotkey_save_pad")) c.hotkey_save_pad = j["hotkey_save_pad"].as_string(c.hotkey_save_pad);
  if (j.has("hotkey_quick_pad")) c.hotkey_quick_pad = j["hotkey_quick_pad"].as_string(c.hotkey_quick_pad);
  if (j.has("hotkey_screenshot_pad")) {
    c.hotkey_screenshot_pad = j["hotkey_screenshot_pad"].as_string(c.hotkey_screenshot_pad);
  }
  if (j.has("hotkey_record_pad")) c.hotkey_record_pad = j["hotkey_record_pad"].as_string(c.hotkey_record_pad);
  if (j.has("hotkey_toggle_ui_pad")) {
    c.hotkey_toggle_ui_pad = j["hotkey_toggle_ui_pad"].as_string(c.hotkey_toggle_ui_pad);
  }
  if (j.has("hotkey_view_clip_pad")) {
    c.hotkey_view_clip_pad = j["hotkey_view_clip_pad"].as_string(c.hotkey_view_clip_pad);
  }
  if (j.has("hotkey_marker_pad")) c.hotkey_marker_pad = j["hotkey_marker_pad"].as_string(c.hotkey_marker_pad);
  if (j.has("clips_dir")) c.clips_dir = j["clips_dir"].as_string(c.clips_dir);
  if (j.has("screenshots_dir")) c.screenshots_dir = j["screenshots_dir"].as_string(c.screenshots_dir);
  if (j.has("recordings_dir")) c.recordings_dir = j["recordings_dir"].as_string(c.recordings_dir);
  if (j.has("theme")) {
    const std::string theme = j["theme"].as_string(c.theme);
    const bool cockpit = theme == "auto" || theme == "green" || theme == "red" || theme == "blue";
    if (is_theme_id(theme) || cockpit) c.theme = theme;
  }
  if (j.has("language")) {
    // A language this build does not have is kept, and shown in the system's: the next version may bring it.
    const std::string language = j["language"].as_string("auto");
    const auto plain = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'; };
    if (!language.empty() && language.size() <= 16 && std::all_of(language.begin(), language.end(), plain)) c.language = language;
  }
  if (j.has("ui_scale_percent")) {
    c.ui_scale_percent = static_cast<int>(std::clamp<int64_t>(j["ui_scale_percent"].as_int(c.ui_scale_percent), 75, 150));
  }
  if (j.has("filename_format")) c.filename_format = j["filename_format"].as_string(c.filename_format);
  if (j.has("screenshot_format")) c.screenshot_format = j["screenshot_format"].as_string("png") == "jpg" ? "jpg" : "png";
  if (j.has("screenshot_clipboard")) c.screenshot_clipboard = j["screenshot_clipboard"].as_bool(c.screenshot_clipboard);
  if (j.has("container")) {
    const std::string container = j["container"].as_string(c.container);
    if (container == "mp4" || container == "mkv" || container == "mov") c.container = container;
  }
  if (j.has("share_limit_mib")) c.share_limit_mib = static_cast<int>(j["share_limit_mib"].as_int(c.share_limit_mib));
  if (j.has("share_link_page")) {
    const std::string page = j["share_link_page"].as_string(c.share_link_page);
    // An empty setting means "the default page", not "app-only links": an old config.json that stored
    // "" keeps producing clickable https links.
    if (!page.empty()) c.share_link_page = page;
  }
  if (j.has("share_sender_name")) c.share_sender_name = j["share_sender_name"].as_string(c.share_sender_name);
  if (j.has("share_upload_kbps")) c.share_upload_kbps = static_cast<int>(j["share_upload_kbps"].as_int(c.share_upload_kbps));
  if (j.has("notifications")) c.notifications = j["notifications"].as_bool(c.notifications);
  if (j.has("notification_sound")) c.notification_sound = j["notification_sound"].as_bool(c.notification_sound);
  if (j.has("notify_sound_while_recording")) c.notify_sound_while_recording = j["notify_sound_while_recording"].as_bool(c.notify_sound_while_recording);
  if (j.has("sound_set")) c.sound_set = sound_set_or_default(j["sound_set"].as_string(c.sound_set));
  if (j.has("sound_volume")) c.sound_volume = std::clamp(static_cast<int>(j["sound_volume"].as_int(c.sound_volume)), 0, 200);
  if (j.has("sound_event_set")) {
    c.sound_event_set.clear();
    if (j["sound_event_set"].is_object()) {
      for (const auto& [key, value] : j["sound_event_set"].fields()) {
        SoundEvent event = SoundEvent::saved;
        if (!sound_event_from_key(key, event)) continue;
        const std::string id = value.as_string();
        if (!sound_set_known(id)) continue;
        c.sound_event_set[key] = id;
      }
    }
  }
  if (j.has("sound_custom")) {
    c.sound_custom.clear();
    if (j["sound_custom"].is_object()) {
      for (const auto& [key, value] : j["sound_custom"].fields()) {
        SoundEvent event = SoundEvent::saved;
        if (!sound_event_from_key(key, event)) continue;
        const std::string leaf = value.as_string();
        if (!sound_leaf_valid(leaf)) continue;
        c.sound_custom[key] = leaf;
      }
    }
  }
  if (j.has("hide_notification_cards")) c.hide_notification_cards = j["hide_notification_cards"].as_bool(c.hide_notification_cards);
  c.notification_seconds = notice_seconds(j["notification_seconds"].as_int(c.notification_seconds));
  c.notify_game = j["notify_game"].as_bool(c.notify_game);
  c.notify_marker = j["notify_marker"].as_bool(c.notify_marker);
  c.notify_session = j["notify_session"].as_bool(c.notify_session);
  c.notify_saves = j["notify_saves"].as_bool(c.notify_saves);
  if (j.has("codec_auto_picked")) c.codec_auto_picked = j["codec_auto_picked"].as_bool(c.codec_auto_picked);
  if (j.has("codec_h264_default_migrated")) c.codec_h264_default_migrated = j["codec_h264_default_migrated"].as_bool(c.codec_h264_default_migrated);
  if (j.has("notify_over_fullscreen")) c.notify_over_fullscreen = j["notify_over_fullscreen"].as_bool(c.notify_over_fullscreen);
  if (j.has("performance_games")) {
    std::vector<std::string> listed;
    strings_from_json(j["performance_games"], listed);
    c.performance_games.clear();
    for (const std::string& name : listed) {
      const std::string normal = normalized_exe_name(name);
      if (normal.empty() || std::find(c.performance_games.begin(), c.performance_games.end(), normal) != c.performance_games.end()) continue;
      c.performance_games.push_back(normal);
    }
  }
  if (j.has("performance_when")) {
    c.performance_when = parse_performance_when(j["performance_when"].as_string());
  } else if (j.has("performance_mode")) {
    // Older files: the switch was always-on, or the game list implied the automatic choice.
    c.performance_when = j["performance_mode"].as_bool(false) ? PerformanceWhen::always
                        : (c.performance_games.empty() ? PerformanceWhen::off : PerformanceWhen::games);
  }
  if (j.has("launch_on_startup")) c.launch_on_startup = j["launch_on_startup"].as_bool(c.launch_on_startup);
  if (j.has("start_minimized")) c.start_minimized = j["start_minimized"].as_bool(c.start_minimized);
  if (j.has("pause_on_lock")) c.pause_on_lock = j["pause_on_lock"].as_bool(c.pause_on_lock);
  if (j.has("pause_on_battery")) c.pause_on_battery = j["pause_on_battery"].as_bool(c.pause_on_battery);
  if (j.has("crash_recovery")) c.crash_recovery = j["crash_recovery"].as_bool(c.crash_recovery);
  if (j.has("chunk_seconds")) c.chunk_seconds = static_cast<int>(j["chunk_seconds"].as_int(c.chunk_seconds));
  // `sessions.prune` hands whatever is stored straight to the pruner, and the pruner reads zero as
  // unlimited: a negative budget would otherwise delete every recording but the newest.
  if (j.has("recordings_budget_gb"))
    c.recordings_budget_gb = static_cast<int>(
        std::clamp<int64_t>(j["recordings_budget_gb"].as_int(c.recordings_budget_gb), 0, 10000));
  if (j.has("min_free_gb")) c.min_free_gb = static_cast<int>(j["min_free_gb"].as_int(c.min_free_gb));
  if (j.has("auto_game_capture")) c.auto_game_capture = j["auto_game_capture"].as_bool(c.auto_game_capture);
  if (j.has("game_layer")) c.game_layer = j["game_layer"].as_bool(c.game_layer);
  if (j.has("game_only")) c.game_only = j["game_only"].as_bool(c.game_only);
  if (j.has("game_exclusions")) strings_from_json(j["game_exclusions"], c.game_exclusions);
  if (j["game_inclusions"].is_array()) strings_from_json(j["game_inclusions"], c.game_inclusions);
  if (j["game_inclusion_labels"].is_object()) c.game_inclusion_labels = j["game_inclusion_labels"];
  if (j["game_auto_remember_ignored"].is_array()) strings_from_json(j["game_auto_remember_ignored"], c.game_auto_remember_ignored);
  if (j.has("hook_off_games")) strings_from_json(j["hook_off_games"], c.hook_off_games);
  if (j.has("hook_allowed_games")) strings_from_json(j["hook_allowed_games"], c.hook_allowed_games);
  if (j.has("active_profile")) c.active_profile = static_cast<int>(j["active_profile"].as_int(c.active_profile));
  if (j.has("config_version")) c.config_version = static_cast<int>(j["config_version"].as_int(c.config_version));
  // Kept inside what the engine can do, whoever wrote the value. A buffer of 99999 s or 0 fps is not a
  // setting, it is a file someone edited by hand, and the engine must still start.
  c.buffer_seconds = std::clamp(c.buffer_seconds, kBufferSecondsMin, kBufferSecondsMax);
  c.quick_clip_seconds = std::clamp(c.quick_clip_seconds, 0, 1800);
  // A quick clip is a save from the same ring, so it never exceeds the buffer and is always one of the lengths the row
  // offers. A buffer that shrinks (or a profile that applies one) moves the quick clip to the closest listed length at
  // or below it here, once, so the row, the tray menu and the hotkey all agree. 0 means the buffer is too short for any
  // of them; a buffer that grows again gets a listed length back from quick_clip_for_buffer.
  c.quick_clip_seconds = quick_clip_for_buffer(c.quick_clip_seconds, c.buffer_seconds);
  c.capture_fps = std::clamp(c.capture_fps, 1, 240);
  c.keyframe_seconds = std::clamp(c.keyframe_seconds, 1, 10);
  c.chunk_seconds = chunk_seconds_clamped(c.chunk_seconds, c.keyframe_seconds);
  c.min_free_gb = std::clamp(c.min_free_gb, 0, 1000);
  // An older version stored a step 1-5 here (the controller reads it once as the level to start at, and no longer writes it).
  c.encoder_speed_step = std::clamp(c.encoder_speed_step, 0, 5);
  if (c.custom_kbps != 0) c.custom_kbps = std::clamp(c.custom_kbps, 1000, 200000);
  // A size no device can make fails every video variant in turn, and the engine then cannot start -
  // which is also when there is no interface left to fix the file with. Zero still means the native
  // size; else the side is capped at 8K and made even, which every encoder needs.
  c.output_width = std::clamp(c.output_width, 0, 7680) & ~1;
  c.output_height = std::clamp(c.output_height, 0, 7680) & ~1;
  c.share_limit_mib = std::clamp(c.share_limit_mib, 5, 500);
  c.share_upload_kbps = std::clamp(c.share_upload_kbps, 0, 1000000);
}

void apply_first_run_audio(Config& config) {
  config.mixer_enabled = true;
  config.audio_sources = default_mixer_sources_impl();
  sync_legacy_from_sources(config);
}

bool load_config(const std::string& path, Config& config, std::string& error) {
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) {
    // First run: the universal mixer starts with the desktop output enabled, the default microphone
    // disabled, no automatic group and no selected app routes. A directly constructed Config keeps the
    // legacy default (mixer_enabled false) so callers and tests that mean "legacy desktop" still say so.
    apply_first_run_audio(config);
    return true;
  }  // first run: defaults stand
  std::string text;
  char buffer[4096];
  size_t read = 0;
  while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
  std::fclose(file);
  Json json;
  if (!Json::parse(text, json, error)) {
    // The engine carries on with defaults and writes them back on the next change, which would throw
    // the user's own file away for good. A copy is kept beside it first, so the settings can be put
    // back by hand and the reason looked at. A second unreadable file does not go on top of the first:
    // that copy is what the person had before, and the only record of it.
    std::string kept = path + ".unreadable";
    for (int n = 2; n < 100 && fs::exists(kept); ++n) {
      kept = path + ".unreadable-" + std::to_string(n);
    }
    if (fs::copy_file(path, kept, true)) error += "; the file was kept as " + kept;
    apply_first_run_audio(config);
    return false;
  }
  config.config_version = 1;  // a file with no version predates versioning
  config_from_json(json, config);
  // Keep valid saved history across a disk load without touching the active capture mode or
  // accepting this field from live patches.
  const std::string legacy_mode = json["audio_capture_legacy_mode"].as_string();
  if (legacy_mode == "desktop" || legacy_mode == "apps" || legacy_mode == "auto") {
    config.audio_capture_legacy_mode = legacy_mode;
  }
  // A file that already carries a valid recording mode already made that choice: hand-edited, written by a
  // newer build then downgraded, or saved by a client. Only an absent or unknown value lets the migration guess.
  const std::string stored_mode = json["audio_capture_mode"].as_string();
  migrate_config(config, stored_mode == "desktop" || stored_mode == "apps" || stored_mode == "auto");
  normalize_group_sources(config);
  return true;
}

void migrate_config(Config& config, bool mode_stored) {
  if (config.config_version < 2) {
    if (config.container == "mkv") config.container = "mp4";
    if (config.hotkey_save == "Alt+C") config.hotkey_save = "Alt+1";
    if (config.hotkey_quick == "Alt+Z") config.hotkey_quick = "Ctrl+Alt+1";
    if (config.hotkey_screenshot == "Alt+S") config.hotkey_screenshot = "Alt+2";
    if (config.hotkey_record == "Alt+R") config.hotkey_record = "Alt+3";
  }
  // Version 5: the encoder page keeps only the rows that matter and its presets are modes. A file that carries its
  // own speed rows keeps them, as Custom, so nothing the person chose changes underneath them.
  if (config.config_version < 5 && config.encoder_options.is_object()) {
    for (const char* key : {"preset", "multipass", "lookahead", "adaptive_quantization", "tune", "quality", "target_usage", "rate_control"}) {
      if (config.encoder_options.has(key)) {
        config.encoder_mode = "custom";
        break;
      }
    }
  }
  // Version 3 has nothing to carry over: rate_control, save_accuracy and audio_codec were never read,
  // so dropping them loses no choice the user could act on. The next save writes them no more.
  // Version 6 adds the Timeline's window, off by default, so a version 5 file has nothing to carry over
  // either: the default (0) and a stored invalid value (0, in config_from_json) are already off.
  // Version 7 adds the crash-recovery tail, on by default, which a file that never had the key already reads.
  // Version 8 moves the two old shipped pad bindings (Record unbound, panel View+Menu) to the intended pair.
  if (config.config_version < 8 && config.hotkey_record_pad.empty() && config.hotkey_toggle_ui_pad == "Pad:VIEW+MENU") {
    config.hotkey_record_pad = "Pad:VIEW+MENU";
    config.hotkey_toggle_ui_pad = "Pad:Y+VIEW";
  }
  // Version 10: what to record. A file that already carries application routes recorded them until now,
  // so it starts in "apps"; a file without them starts in "desktop". The routes themselves are untouched.
  // A file that already stores a valid mode made that choice, even under an older version (written by a
  // newer build, a profile or a hand edit), and that choice is never overwritten.
  if (config.config_version < 10 && !mode_stored) {
    config.audio_capture_mode = config.audio_apps.empty() ? "desktop" : "apps";
  }
  // Version 12: whether an application selection was ever made. Kept for compatibility with files that carry
  // it; a selection is never seeded from it, so this no longer changes what the page shows or records.
  if (config.config_version < 12) {
    config.audio_apps_chosen = config.audio_capture_mode == "apps" || !config.audio_apps.empty();
  }
  // Version 13 made automatic capture the normal mode, but a file from before version 13 upgrading
  // directly to 14 keeps the mode it actually recorded with: desktop or selected apps must not widen
  // into automatic capture on upgrade. Its mode is kept as history and its routes seed automatic
  // preferences; a file already written at version 13 or later keeps its stored mode, including Auto.
  if (config.config_version < 13) {
    if (config.audio_capture_legacy_mode.empty()) {
      config.audio_capture_legacy_mode = config.audio_capture_mode;
    }
    seed_audio_apps_prefs(config.audio_apps, config.audio_app_prefs);
  }
  // Version 14: the universal mixer. Only the sources the old mode actually captured start enabled;
  // saved app/game routes remain in the list disabled, and the legacy fields mirror the first
  // output/input and the enabled app/game routes. A file that already carries the new fields keeps them.
  if (config.config_version < 14) {
    if (!config.mixer_enabled && config.audio_sources.empty()) {
      config.audio_sources = migrated_mixer_sources(config);
      // The legacy noise gate now lives in the input source's threshold; keeping the old filter flag
      // would apply a second gate and leave it on after the new threshold is changed.
      config.mic_noise_gate = false;
    }
    config.mixer_enabled = true;
    sync_legacy_from_sources(config);
  }
  // Version 15: the default output (or Auto group) becomes Desktop, named endpoints remain devices,
  // and saved app routes become preferences.
  if (config.config_version < 15) {
    normalize_group_sources(config);
  }
  if (config.config_version < 16 && (!config.sound_event_set.empty() || !config.sound_custom.empty())) {
    // Picks and files used to lie over whichever set was chosen. They are the person's own mix now, and it sounds as it did.
    const std::string base = sound_set_or_default(config.sound_set);
    for (int i = 0; i < kSoundEventCount; ++i) config.sound_event_set.emplace(sound_event_key(static_cast<SoundEvent>(i)), base);
    config.sound_set = kSoundMix;
  }
  // Version 17 moves the initial notification shortcut closer to the panel shortcut. Older profiles
  // may already use Alt+C for another action, including the original replay binding.
  if (config.config_version < 17 && (config.hotkey_expand == "Alt+6" || config.hotkey_expand == "Alt+C")) {
    const auto taken = [&](uint32_t key) {
      for (const auto* chord : {&config.hotkey_save, &config.hotkey_quick, &config.hotkey_screenshot,
                                &config.hotkey_record, &config.hotkey_toggle_ui, &config.hotkey_view_clip,
                                &config.hotkey_marker}) {
        uint32_t mods = 0, vk = 0;
        std::string problem;
        if (parse_chord(*chord, mods, vk, problem) && (mods & ~mod::no_repeat) == mod::alt && vk == key) return true;
      }
      return false;
    };
    if (!taken('C')) config.hotkey_expand = default_hotkey("expand_notification", false);
    else config.hotkey_expand = taken('6') ? "" : "Alt+6";
  }
  // Version 18 moves the shipped controller defaults off gameplay chords (LB+RB ultimates, LS+RS
  // rage/super) to VIEW-prefixed chords and gives Timeline, Marker and Expand notification pad
  // defaults when unbound and conflict-free. Any custom binding the person chose is untouched.
  if (config.config_version < 18) {
    auto pad_conflicts_others = [&](const std::string& candidate, const std::string* skip) {
      std::string problem;
      const auto mask = parse_pad_chord(candidate, problem);
      if (!mask) return true;
      for (const std::string* field : {&config.hotkey_save_pad, &config.hotkey_quick_pad, &config.hotkey_screenshot_pad,
                                       &config.hotkey_record_pad, &config.hotkey_toggle_ui_pad, &config.hotkey_view_clip_pad,
                                       &config.hotkey_marker_pad, &config.hotkey_expand_pad}) {
        if (field == skip || field->empty()) continue;
        std::string other_problem;
        const auto other = parse_pad_chord(*field, other_problem);
        if (other && pad_chords_conflict(*mask, *other)) return true;
      }
      return false;
    };
    if (config.hotkey_save_pad == "Pad:LB+RB") {
      const std::string next = default_hotkey("save_replay", true);
      if (!pad_conflicts_others(next, &config.hotkey_save_pad)) config.hotkey_save_pad = next;
    }
    if (config.hotkey_screenshot_pad == "Pad:LS+RS") {
      const std::string next = default_hotkey("screenshot", true);
      if (!pad_conflicts_others(next, &config.hotkey_screenshot_pad)) config.hotkey_screenshot_pad = next;
    }
    const auto fill_new_pad = [&](std::string Config::*field, const char* action) {
      const std::string next = default_hotkey(action, true);
      // An old file without the key already has the default: check it for conflicts too, never keep a clash.
      if (!(config.*field).empty() && config.*field != next) return;
      if (!pad_conflicts_others(next, &(config.*field))) config.*field = next;
      else if (config.*field == next) (config.*field).clear();
    };
    fill_new_pad(&Config::hotkey_view_clip_pad, "view_clip");
    fill_new_pad(&Config::hotkey_marker_pad, "add_marker");
    fill_new_pad(&Config::hotkey_expand_pad, "expand_notification");
  }
  config.config_version = Config::kConfigVersion;
}

bool timeline_idle_minutes_allowed(int minutes) { return minutes == 0 || minutes == 5 || minutes == 15 || minutes == 30 || minutes == 60; }

bool timeline_minutes_allowed(int minutes) { return minutes == 0 || minutes == 30 || minutes == 60 || minutes == 120; }

bool valid_dynamic_range(const std::string& mode) { return mode == "sdr" || mode == "auto" || mode == "hdr"; }

int scale_type_for_filter(const std::string& filter) {
  // obs_scale_type: DISABLE 0, POINT 1, BICUBIC 2, BILINEAR 3, LANCZOS 4, AREA 5.
  if (filter == "lanczos") return 4;
  if (filter == "bilinear") return 3;
  return 2;
}

int capture_method_for(const std::string& method) {
  if (method == "dxgi") return 1;
  if (method == "wgc") return 2;
  return 0;
}

bool capture_rate_is_even(int capture_fps, int refresh_hz) {
  if (refresh_hz <= 0 || capture_fps <= 0) return true;
  if (capture_fps >= refresh_hz - 1) return true;
  for (int multiple = 1; multiple <= 16; ++multiple) {
    if (std::abs(refresh_hz - multiple * capture_fps) <= multiple) return true;
  }
  return false;
}

bool save_config(const std::string& path, const Config& config, std::string& error) {
  // A short write (a full disk) must never replace the good config with half a file: the next start
  // would fail to parse it and run on defaults, losing every setting. write_file_atomic checks the
  // write and deletes its temporary on any failure (src/shared/files.h).
  if (!write_file_atomic(path, config_to_json(config).dump(2))) {
    error = "cannot write config file";
    return false;
  }
  return true;
}

unsigned config_change_bits(const Config& before, const Config& after) {
  unsigned changed = 0;
  const auto note = [&changed](bool differs, unsigned bits) {
    if (differs) changed |= bits;
  };
  note(before.codec != after.codec, kConfigSpeedInput | kConfigRebuilds);
  note(before.encoder != after.encoder, kConfigSpeedInput | kConfigRebuilds);
  note(before.capture_fps != after.capture_fps, kConfigSpeedInput | kConfigRebuilds);
  note(before.output_width != after.output_width, kConfigSpeedInput | kConfigRebuilds);
  note(before.output_height != after.output_height, kConfigSpeedInput | kConfigRebuilds);
  // Dynamic range changes the pixel format and color contract of the whole video pipeline.
  note(before.dynamic_range != after.dynamic_range, kConfigSpeedInput | kConfigRebuilds | kConfigVideoReplan);
  note(before.quality != after.quality, kConfigSpeedInput | kConfigRebuilds);
  note(before.keyframe_seconds != after.keyframe_seconds, kConfigSpeedInput | kConfigRebuilds);
  note(before.encoder_mode != after.encoder_mode, kConfigSpeedInput | kConfigRebuilds);
  note(before.encoder_options.dump() != after.encoder_options.dump(), kConfigSpeedInput | kConfigRebuilds);
  note(before.scale_filter != after.scale_filter, kConfigRebuilds);
  note(before.custom_kbps != after.custom_kbps, kConfigRebuilds);
  note(before.peak_mode != after.peak_mode, kConfigRebuilds);
  note(before.buffer_seconds != after.buffer_seconds, kConfigRebuilds);
  note(before.separate_tracks != after.separate_tracks, kConfigRebuilds);
  note(before.muxer_settings != after.muxer_settings, kConfigRebuilds);
  // The container, the keyframe and the audio encoder settings are part of what the outputs are built
  // from (ObsHost::apply's encoder_changed and audio_changed): leaving them out of this table is what
  // let a settings change rebuild the encoder under a manual recording.
  note(before.container != after.container, kConfigRebuilds);
  note(before.audio_tracks != after.audio_tracks, kConfigRebuilds);
  note(audio_track_count(before) != audio_track_count(after), kConfigRebuilds);
  note(before.audio_bitrate_kbps != after.audio_bitrate_kbps, kConfigRebuilds);
  // A mode change re-bits which source feeds the mix. A route change counts only while the mode records it:
  // an app kept for later must not restart the buffer (or be refused) while desktop audio is what records.
  note(before.audio_capture_mode != after.audio_capture_mode, kConfigRebuilds);
  note(!audio_apps_equal(effective_audio_apps(before), effective_audio_apps(after)), kConfigRebuilds);
  // The universal mixer follows the same split: faders, mutes, gate thresholds, labels and a live device
  // swap are controls applied in place; the source set, identities, enablement and track layout are
  // topology and need new encoders. While mixer_enabled is false the saved list is ignored like saved apps.
  note(before.mixer_enabled != after.mixer_enabled, kConfigRebuilds);
  if (before.mixer_enabled || after.mixer_enabled) {
    note(!mixer_topology_equal(before.audio_sources, after.audio_sources), kConfigRebuilds);
  }
  return changed;
}

Json profile_patch(const Json& patch) {
  // A profile is how a game is captured and encoded (Rewind's: buffer length, frame rate, quality),
  // nothing else: applying one must never change hotkeys, devices, folders, notifications or the
  // game switching that applies it. An allow-list, so a new setting stays out unless it belongs here.
  static const char* const kProfileKeys[] = {
      "buffer_seconds", "quick_clip_seconds", "capture_fps",   "output_width",  "output_height",
      "stretch_mode",   "codec",              "encoder",       "quality",       "custom_kbps",
      "peak_mode",      "video_preset",      "dynamic_range",
      "keyframe_seconds", "encoder_mode", "scale_filter",
      // Version 3's names, kept so a profile saved before quality levels still applies (config_from_json
      // translates them).
      "quality_tier",   "bitrate_kbps",       "duration_first", "encoder_options"};
  Json filtered = Json::object();
  for (const auto& [key, value] : patch.fields()) {
    for (const char* name : kProfileKeys) {
      if (key == name) {
        filtered.set(key, value);
        break;
      }
    }
  }
  return filtered;
}

}  // namespace bx
