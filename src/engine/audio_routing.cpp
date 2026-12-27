#include "audio_routing.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>

#include "../shared/files.h"

#include "audio_layout.h"
#include "audio_mixer.h"
#include "audio_router.h"

namespace bx {
namespace {

std::string lower_ascii(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

// "Discord.exe" -> "Discord", "cs2.exe" -> "cs2". The title a route was picked with is only the
// fallback: a window title changes with the channel or the level, an image name does not.
std::string app_display_name(const AudioApp& app) {
  if (audio_app_is_game(app)) return "Game";
  std::string name = app.exe;
  const size_t slash = name.find_last_of("\\/");
  if (slash != std::string::npos) name = name.substr(slash + 1);
  const std::string lower = lower_ascii(name);
  if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".exe") == 0) name.resize(name.size() - 4);
  if (name.empty() || lower == "unknown") name = app.title;
  if (name.empty()) name = "Application";
  return name;
}

std::string join(const std::vector<std::string>& parts) {
  std::string out;
  for (const std::string& part : parts) {
    if (!out.empty()) out += " + ";
    out += part;
  }
  return out;
}

}  // namespace

bool audio_app_is_game(const AudioApp& app) { return app.kind == kAudioGameKind; }

std::string audio_app_key(const AudioApp& app) {
  return audio_app_is_game(app) ? std::string(kAudioGameKind) : lower_ascii(app.exe);
}

double audio_app_volume(double value) {
  if (!std::isfinite(value)) return 1.0;
  return std::clamp(value, 0.0, 1.0);
}

AudioApp current_game_app() {
  AudioApp app;
  app.kind = kAudioGameKind;
  app.title = "Current game";
  app.track = 0;  // assigned by slot position
  return app;
}

std::vector<AudioApp> normalize_audio_apps(const std::vector<AudioApp>& apps) {
  std::vector<AudioApp> out;
  std::vector<std::string> seen;
  bool game_seen = false;
  for (const AudioApp& app : apps) {
    if (out.size() >= static_cast<size_t>(kAudioAppStoredMax)) break;
    AudioApp normalized = app;
    if (audio_app_is_game(normalized)) {
      // One Current game slot: a second one would capture the same program twice.
      if (game_seen) continue;
      game_seen = true;
      normalized.window.clear();
      normalized.exe.clear();
      normalized.title.clear();
      normalized.track = 0;  // assigned by slot position
      out.push_back(std::move(normalized));
      continue;
    }
    if (normalized.exe.empty() || normalized.window.empty()) continue;
    normalized.kind.clear();  // anything but "game" is a named program
    const std::string key = lower_ascii(normalized.exe);
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
    seen.push_back(key);
    out.push_back(std::move(normalized));
  }
  return out;
}

bool audio_apps_equal(const std::vector<AudioApp>& left, const std::vector<AudioApp>& right) {
  const std::vector<AudioApp> a = normalize_audio_apps(left);
  const std::vector<AudioApp> b = normalize_audio_apps(right);
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (audio_app_key(a[i]) != audio_app_key(b[i]) || a[i].window != b[i].window) return false;
  }
  return true;
}

bool audio_app_controls_equal(const std::vector<AudioApp>& left, const std::vector<AudioApp>& right) {
  const std::vector<AudioApp> a = normalize_audio_apps(left);
  const std::vector<AudioApp> b = normalize_audio_apps(right);
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (audio_app_key(a[i]) != audio_app_key(b[i]) || a[i].window != b[i].window) return false;
    if (audio_app_volume(a[i].volume) != audio_app_volume(b[i].volume) || a[i].muted != b[i].muted) return false;
  }
  return true;
}

std::vector<AudioApp> effective_audio_apps(const Config& config) {
  if (config.mixer_enabled) {
    std::vector<AudioApp> selected;
    for (const MixerSource& source : config.audio_sources) {
      if (!source.enabled) continue;
      const std::string kind = lower_ascii(source.kind);
      if (kind != "app" && kind != "game") continue;
      if (selected.size() >= static_cast<size_t>(kAudioAppMax)) break;
      AudioApp app;
      app.window = source.window;
      app.exe = source.exe;
      app.title = source.name;
      app.kind = kind == "game" ? std::string(kAudioGameKind) : std::string();
      app.track = source.track;
      app.volume = audio_app_volume(source.volume);
      app.muted = source.muted;
      selected.push_back(std::move(app));
    }
    return selected;
  }
  if (config.audio_capture_mode != "apps") return {};
  std::vector<AudioApp> selected = normalize_audio_apps(config.audio_apps);
  if (selected.size() > static_cast<size_t>(kAudioAppMax)) selected.resize(kAudioAppMax);
  return selected;
}

std::vector<AudioApp> over_limit_audio_apps(const Config& config) {
  if (config.mixer_enabled) {
    std::vector<AudioApp> all;
    for (const MixerSource& source : config.audio_sources) {
      if (!source.enabled) continue;
      const std::string kind = lower_ascii(source.kind);
      if (kind != "app" && kind != "game") continue;
      AudioApp app;
      app.window = source.window;
      app.exe = source.exe;
      app.title = source.name;
      app.kind = kind == "game" ? std::string(kAudioGameKind) : std::string();
      app.track = source.track;
      app.volume = audio_app_volume(source.volume);
      app.muted = source.muted;
      all.push_back(std::move(app));
    }
    if (all.size() <= static_cast<size_t>(kAudioAppMax)) return {};
    return std::vector<AudioApp>(all.begin() + kAudioAppMax, all.end());
  }
  if (config.audio_capture_mode != "apps") return {};
  const std::vector<AudioApp> all = normalize_audio_apps(config.audio_apps);
  if (all.size() <= static_cast<size_t>(kAudioAppMax)) return {};
  return std::vector<AudioApp>(all.begin() + kAudioAppMax, all.end());
}

AudioRoutingPlan plan_audio_routing(const Config& config, const GameAudioTarget& game) {
  if (config.mixer_enabled) return plan_mixer_audio(config, game, {});
  // Automatic mode has its own plan, built from the lanes the host is carrying. A caller that has only
  // the config gets the empty six-track shape: never the desktop fallback, which could record an
  // excluded program or BuffrX's own playback.
  if (config.audio_capture_mode == "auto") return plan_auto_audio_routing(config, {});
  AudioRoutingPlan plan;
  plan.apps = effective_audio_apps(config);
  plan.track_count = audio_track_count(config);
  // Windows process loopback captures an app, and nothing captures "the desktop except these apps".
  // Keeping the loopback on beside app tracks would record those apps twice, so it goes off while the
  // app mode records. In desktop mode the loopback is what records, even with routes kept for later.
  plan.desktop_captured = config.audio_capture_mode != "apps";
  const bool desktop_separate = plan.desktop_captured && config.separate_tracks;
  // With app routes the desktop's track is free, so the microphone takes track 2 and the apps start at 3.
  // Without them the old layout is kept exactly: desktop on 2, microphone on 3.
  const int mic_track = plan.desktop_captured ? 3 : 2;
  const bool mic_separate = (config.separate_tracks || !plan.desktop_captured) && plan.track_count >= mic_track;
  plan.desktop_mixers = (1u << 0) | (desktop_separate ? (1u << 1) : 0u);
  plan.mic_mixers = (1u << 0) | (mic_separate ? (1u << (mic_track - 1)) : 0u);
  const bool game_target_allowed = game.active && audio_target_allowed(game.exe);
  for (size_t i = 0; i < plan.apps.size(); ++i) {
    AudioApp& app = plan.apps[i];
    const int track = kAudioAppFirstTrack + static_cast<int>(i);
    app.track = track;  // the slot owns its track, never a stored number
    plan.app_mixers.push_back((1u << 0) | (1u << (track - 1)));
    if (audio_app_is_game(app)) {
      plan.game_slot = static_cast<int>(i);
      plan.game_track = track;
      if (game_target_allowed) {
        app.exe = game.exe;
        app.window = game.window;
        app.title = game.title;
      } else {
        // No game BuffrX is capturing, or its target is a blocked audio host/mixer: the slot has no
        // source. It is never filled with the desktop or an unrelated program, and the track stays silent
        // until a valid game is captured.
        app.exe.clear();
        app.window.clear();
        app.title.clear();
      }
    } else if (!audio_target_allowed(app.exe)) {
      // Preserve the saved route and its slot, but give the host no process identity to bind. The page and
      // status show the stale choice as inactive with its reason until the person replaces it.
      app.exe.clear();
      app.window.clear();
    }
  }
  // A game already selected by name is captured by that slot. The Current game slot then reserves its lane
  // but makes no source: one process tree is never recorded twice. Its label stays the generic Game lane.
  if (plan.game_slot >= 0 && game_target_allowed) {
    for (size_t i = 0; i < plan.apps.size(); ++i) {
      if (i == static_cast<size_t>(plan.game_slot) || audio_app_is_game(plan.apps[i])) continue;
      if (plan.apps[i].exe.empty()) continue;
      if (lower_ascii(plan.apps[i].exe) == lower_ascii(game.exe)) {
        plan.game_covered_slot = static_cast<int>(i);
        break;
      }
    }
    if (plan.game_covered_slot >= 0) {
      plan.apps[static_cast<size_t>(plan.game_slot)].exe.clear();
      plan.apps[static_cast<size_t>(plan.game_slot)].window.clear();
    }
  }

  std::vector<std::vector<std::string>> names(static_cast<size_t>(plan.track_count));
  std::vector<std::vector<std::string>> sources(static_cast<size_t>(plan.track_count));
  if (!names.empty()) {
    names[0].push_back("Mix");
    // Device switches apply live without rebuilding the encoders. Reserve their identity even while
    // disabled, so enabling one later cannot make the saved mix disagree with its track labels.
    if (plan.desktop_captured) sources[0].push_back("desktop");
    if (mic_separate || config.mic_enabled) sources[0].push_back("microphone");
  }
  if (desktop_separate) {
    names[1].push_back("Desktop");
    sources[1].push_back("desktop");
  }
  if (mic_separate) {
    names[static_cast<size_t>(mic_track - 1)].push_back("Microphone");
    sources[static_cast<size_t>(mic_track - 1)].push_back("microphone");
  }
  for (size_t i = 0; i < plan.apps.size(); ++i) {
    const AudioApp& app = plan.apps[i];
    const size_t index = static_cast<size_t>(app.track - 1);
    names[index].push_back(app_display_name(app));
    const bool game_slot = audio_app_is_game(app);
    if (game_slot || !app.exe.empty()) {
      const std::string source = game_slot ? std::string(kAudioGameSource) : "app:" + app.exe;
      sources[index].push_back(source);
      if (!names[0].empty()) sources[0].push_back(source);
    }
  }

  for (int track = 1; track <= plan.track_count; ++track) {
    AudioTrackInfo info;
    info.track = track;
    info.sources = sources[static_cast<size_t>(track - 1)];
    const std::vector<std::string>& named = names[static_cast<size_t>(track - 1)];
    if (track == 1) {
      info.role = "mix";
      info.title = "BuffrX Mix";
    } else if (named.empty()) {
      info.role = "empty";
      info.title = "BuffrX Track " + std::to_string(track);
    } else {
      info.role = named.size() == 1 ? (named[0] == "Desktop" ? "desktop" : named[0] == "Microphone" ? "microphone" : "application")
                                    : "combined";
      info.title = "BuffrX " + join(named);
    }
    plan.tracks.push_back(std::move(info));
  }
  return plan;
}

AudioRoutingPlan plan_auto_audio_routing(const Config& config, const std::vector<AutoAudioLane>& lanes) {
  if (config.mixer_enabled) return plan_mixer_audio(config, GameAudioTarget{}, lanes);
  AudioRoutingPlan plan;
  plan.track_count = 6;
  plan.desktop_captured = false;  // no loopback fallback: it would record an excluded program
  const bool mic = config.mic_enabled;
  plan.mic_mixers = (1u << 0) | (mic ? (1u << 1) : 0u);

  std::vector<std::vector<std::string>> names(6);
  std::vector<std::vector<std::string>> sources(6);
  std::vector<std::string> roles(6, "empty");
  std::vector<bool> present(6, false);
  sources[0].push_back("microphone");
  names[0].push_back("Mix");
  if (mic) {
    names[1].push_back("Microphone");
    sources[1].push_back("microphone");
    roles[1] = "microphone";
    present[1] = true;
  }
  for (const AutoAudioLane& lane : lanes) {
    if (lane.track < 3 || lane.track > 6) continue;
    if (lane.other) {
      bool any_allowed = false;
      for (const AutoAudioApp& app : lane.apps) {
        if (!app.exe.empty() && audio_target_allowed(app.exe)) {
          any_allowed = true;
          break;
        }
      }
      if (!any_allowed) continue;
    } else if (lane.exe.empty() || !audio_target_allowed(lane.exe)) {
      continue;
    }
    const size_t index = static_cast<size_t>(lane.track - 1);
    const std::string bus = auto_bus_source(lane.track);
    names[index].push_back(lane.other ? std::string("Other audio") : lane.name);
    sources[index].push_back(bus);
    roles[index] = lane.other ? "combined" : "application";
    present[index] = true;
    sources[0].push_back(bus);
  }

  for (int track = 1; track <= 6; ++track) {
    AudioTrackInfo info;
    info.track = track;
    info.sources = sources[static_cast<size_t>(track - 1)];
    if (track == 1) {
      info.role = "mix";
      info.title = "BuffrX Mix";
    } else if (!present[static_cast<size_t>(track - 1)]) {
      info.role = "empty";
      info.title = "BuffrX Track " + std::to_string(track);
    } else {
      info.role = roles[static_cast<size_t>(track - 1)];
      info.title = "BuffrX " + join(names[static_cast<size_t>(track - 1)]);
    }
    plan.tracks.push_back(std::move(info));
  }
  return plan;
}

namespace {

std::string mixer_kind(const MixerSource& source) {
  std::string text = source.kind;
  size_t first = 0;
  while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first]))) ++first;
  size_t last = text.size();
  while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) --last;
  return lower_ascii(text.substr(first, last - first));
}

bool mixer_source_allowed_exe(const std::string& exe) {
  return !exe.empty() && audio_target_allowed(exe);
}

bool mixer_lane_allowed(const AutoAudioLane& lane) {
  if (lane.other) {
    for (const AutoAudioApp& app : lane.apps) {
      if (mixer_source_allowed_exe(app.exe)) return true;
    }
    return false;
  }
  return mixer_source_allowed_exe(lane.exe);
}

// Stable, non-private source ids for the recorded-time sidecar: the legacy bus names for automatic
// lanes, generic desktop/microphone for the first device, app:<file name> for a program, app:game
// for the followed game, and mixer:<id> for any extra device so no path or window title rides in it.
std::string mixer_sidecar_id(const MixerSource& source, const std::string& kind, bool first_output,
                             bool first_input) {
  if (kind == "output") return first_output ? std::string("desktop") : "mixer:" + source.id;
  if (kind == "input") return first_input ? std::string("microphone") : "mixer:" + source.id;
  if (kind == "game") return std::string(kAudioGameSource);
  if (kind == "app") {
    const std::string key = audio_exe_key(source.exe);
    if (!key.empty()) return "app:" + key;
  }
  return "mixer:" + source.id;
}

std::string mixer_empty_label(const MixerSource& source, const std::string& kind) {
  if (kind == "output") return "Desktop";
  if (kind == "input") return "Microphone";
  if (kind == "game") return "Game";
  if (kind == "auto") return "Auto";
  if (kind == "app") return auto_display_name(source.exe);
  return "Application";
}

std::string mixer_lane_label(const AutoAudioLane& lane) {
  if (lane.other) return "Other audio";
  std::string name = lane.name.empty() ? auto_display_name(lane.exe) : lane.name;
  if (name.empty()) name = "Application";
  return name;
}

struct MixerOccupant {
  std::string id;
  std::string label;
  std::string role;
  bool isolated_only = false;  // deliberately kept out of track 1 because a desktop output is enabled
};

}  // namespace

AudioRoutingPlan plan_group_mixer_audio(const Config& config, const std::vector<AutoAudioLane>& lanes) {
  AudioRoutingPlan plan;
  plan.track_count = group_track_count(config);
  plan.desktop_captured = false;
  const std::vector<MixerSource>& sources = config.audio_sources;
  const size_t count = sources.size();
  const auto device_tracks = group_device_track_owners(sources);
  plan.source_mixers.assign(count, 0u);
  plan.source_warnings.assign(count, std::string());

  int first_input = -1;
  int first_output = -1;
  int desktop_index = -1;
  for (size_t i = 0; i < count; ++i) {
    const std::string kind = mixer_kind(sources[i]);
    if (kind == "input" && first_input < 0) first_input = static_cast<int>(i);
    if (kind == "output" && first_output < 0) first_output = static_cast<int>(i);
    if (kind == "desktop" && desktop_index < 0) desktop_index = static_cast<int>(i);
  }
  const bool desktop_enabled =
      desktop_index >= 0 && sources[static_cast<size_t>(desktop_index)].enabled;
  std::vector<std::string> selected;
  for (const auto& [key, pref] : config.audio_app_prefs) {
    if (!pref.excluded && pref.place == "selected") selected.push_back(key);
  }
  plan.auto_mixers[0] = (desktop_enabled || !selected.empty()) ? 0x05u : 0u;

  const AutoAudioLane* track4 = nullptr;
  const AutoAudioLane* track5 = nullptr;
  for (const AutoAudioLane& lane : lanes) {
    if (lane.track == 4 && !device_tracks[4] && !lane.other && track4 == nullptr) track4 = &lane;
    // A moved-out app that is not running (a closed lane) carries nothing: no stem is labelled for it.
    if (lane.track == 5 && !device_tracks[5] && !lane.other && !lane.roots.empty() && track5 == nullptr) track5 = &lane;
  }
  plan.auto_mixers[1] = track4 != nullptr ? 0x09u : 0u;
  plan.auto_mixers[2] = track5 != nullptr ? 0x11u : 0u;
  plan.auto_mixers[3] = 0u;
  // Linux: more apps kept apart, on tracks 7 and up.
  std::array<const AutoAudioLane*, kMaxAudioTracks + 1> more{};
  for (const AutoAudioLane& lane : lanes) {
    if (lane.track < 7 || lane.track > plan.track_count || lane.other || lane.roots.empty()) continue;
    if (device_tracks[static_cast<size_t>(lane.track)] || more[static_cast<size_t>(lane.track)]) continue;
    more[static_cast<size_t>(lane.track)] = &lane;
    plan.auto_mixers[lane.track - 3] = 1u | (1u << (lane.track - 1));
  }
  plan.spare_mixers = (device_tracks[6] || !desktop_enabled) ? 0u : 0x20u;

  std::vector<std::string> input_ids;
  std::vector<std::string> output_ids;
  std::array<std::string, kMixerLastDeviceTrack + 1> device_ids;
  for (size_t i = 0; i < count; ++i) {
    const MixerSource& source = sources[i];
    const std::string kind = mixer_kind(source);
    const int track = source.device_track;
    if (track >= kMixerFirstDeviceTrack && track <= kMixerLastDeviceTrack && device_tracks[track] == &source) {
      const bool input = kind == "input";
      plan.source_mixers[i] = 1u | (1u << (track - 1)) | (input ? plan.spare_mixers : 0u);
      device_ids[track] = mixer_sidecar_id(source, kind, static_cast<int>(i) == first_output, static_cast<int>(i) == first_input);
      continue;
    }
    if (kind == "input") {
      if (source.enabled) {
        plan.source_mixers[i] = 0x03u | plan.spare_mixers;
        input_ids.push_back(mixer_sidecar_id(source, kind, false, static_cast<int>(i) == first_input));
      }
    } else if (kind == "desktop") {
      if (source.enabled) plan.source_mixers[i] = 0x05u;
    } else if (kind == "output") {
      if (source.enabled) {
        const std::string device = lower_ascii(source.device_id);
        if (device.empty() || device == "default") {
          plan.source_mixers[i] = 0u;
          plan.source_warnings[i] = "Sound already records the default output.";
        } else {
          plan.source_mixers[i] = 0x05u;
          output_ids.push_back(mixer_sidecar_id(source, kind, static_cast<int>(i) == first_output, false));
        }
      }
    } else {
      plan.source_mixers[i] = 0u;
      plan.source_warnings[i] = "This audio source kind is no longer supported.";
    }
  }

  std::vector<std::string> desktop_sources;
  bool apps_track = false;
  if (desktop_enabled) {
    desktop_sources.push_back("desktop:group");
  } else if (!selected.empty()) {
    apps_track = true;
    for (const std::string& key : selected) desktop_sources.push_back("app:" + key);
  }
  for (const std::string& id : output_ids) desktop_sources.push_back(id);

  const auto lane_key = [](const AutoAudioLane& lane) {
    if (!lane.apps.empty() && !lane.apps[0].key.empty()) return lane.apps[0].key;
    return audio_exe_key(lane.exe);
  };
  std::vector<std::string> track5_sources;
  std::string track5_key;
  if (track5 != nullptr) {
    track5_key = lane_key(*track5);
    track5_sources.push_back("app:" + track5_key);
  }

  std::vector<std::string> mix;
  const auto append_mix = [&mix](const std::string& id) {
    if (std::find(mix.begin(), mix.end(), id) == mix.end()) mix.push_back(id);
  };
  for (const std::string& id : input_ids) append_mix(id);
  for (const std::string& id : desktop_sources) append_mix(id);
  if (device_tracks[4]) append_mix(device_ids[4]);
  else if (track4 != nullptr) append_mix(kAudioGameSource);
  if (device_tracks[5]) append_mix(device_ids[5]);
  else for (const std::string& id : track5_sources) append_mix(id);
  if (device_tracks[6]) append_mix(device_ids[6]);
  for (int track = 7; track <= plan.track_count; ++track) {
    if (device_tracks[static_cast<size_t>(track)]) append_mix(device_ids[static_cast<size_t>(track)]);
    else if (more[static_cast<size_t>(track)]) append_mix("app:" + lane_key(*more[static_cast<size_t>(track)]));
  }

  const auto push_track = [&plan](int track, const char* role, const std::string& title,
                                  const std::vector<std::string>& track_sources) {
    AudioTrackInfo info;
    info.track = track;
    info.role = role;
    info.title = title;
    info.sources = track_sources;
    plan.tracks.push_back(std::move(info));
  };
  const auto push_empty = [&plan](int track) {
    AudioTrackInfo info;
    info.track = track;
    info.role = "empty";
    info.title = "BuffrX Track " + std::to_string(track);
    plan.tracks.push_back(std::move(info));
  };

  push_track(1, "mix", "BuffrX Mix", mix);
  if (!input_ids.empty()) push_track(2, "microphone", "BuffrX Microphone", input_ids);
  else push_empty(2);
  if (apps_track) push_track(3, "application", "BuffrX Apps", desktop_sources);
  else if (!desktop_sources.empty()) push_track(3, "desktop", "BuffrX Desktop", desktop_sources);
  else push_empty(3);
  const auto push_device = [&](int track) {
    const MixerSource& source = *device_tracks[track];
    const bool input = mixer_source_is_input(source);
    const std::string name = source.name.empty() ? (input ? "Microphone" : "Output device") : source.name;
    push_track(track, input ? "microphone" : "desktop", "BuffrX " + name, {device_ids[track]});
  };
  if (device_tracks[4]) {
    push_device(4);
  } else if (track4 != nullptr) {
    const std::string name = track4->name.empty() ? std::string("Game") : track4->name;
    push_track(4, "application", "BuffrX " + name, {std::string(kAudioGameSource)});
  } else {
    push_empty(4);
  }
  if (device_tracks[5]) {
    push_device(5);
  } else if (track5 != nullptr) {
    const std::string name = track5->name.empty()
                                 ? (track5_key.empty() ? std::string("Application") : auto_display_name(track5_key))
                                 : track5->name;
    push_track(5, "application", "BuffrX " + name, track5_sources);
  } else {
    push_empty(5);
  }
  if (device_tracks[6]) push_device(6);
  else if (!desktop_enabled) push_empty(6);
  else push_track(6, "isolated", "BuffrX Spare", {"spare"});
  for (int track = 7; track <= plan.track_count; ++track) {
    const AutoAudioLane* lane = more[static_cast<size_t>(track)];
    if (device_tracks[static_cast<size_t>(track)]) {
      push_device(track);
    } else if (lane) {
      const std::string key = lane_key(*lane);
      const std::string name = !lane->name.empty() ? lane->name : auto_display_name(key);
      push_track(track, "application", "BuffrX " + name, {"app:" + key});
    } else {
      push_empty(track);
    }
  }
  return plan;
}

int spare_track_index(const AudioRoutingPlan& plan) {
  for (size_t i = 0; i < plan.tracks.size(); ++i) {
    if (plan.tracks[i].sources.size() == 1 && plan.tracks[i].sources[0] == "spare") return static_cast<int>(i);
  }
  return -1;
}

AudioRoutingPlan plan_after_spare(const AudioRoutingPlan& plan, const SpareDecision& decision) {
  if (decision.map.empty()) return plan;
  AudioRoutingPlan out = plan;
  out.tracks.clear();
  for (int index : decision.map) {
    if (index < 0 || static_cast<size_t>(index) >= plan.tracks.size()) continue;
    out.tracks.push_back(plan.tracks[static_cast<size_t>(index)]);
  }
  out.track_count = static_cast<int>(out.tracks.size());
  for (size_t i = 0; i < out.tracks.size(); ++i) out.tracks[i].track = static_cast<int>(i) + 1;
  if (decision.used && !out.tracks.empty()) {
    out.tracks[0].role = "mix";
    out.tracks[0].title = "BuffrX Mix";
    out.tracks[0].sources = plan.tracks.empty() ? std::vector<std::string>() : plan.tracks[0].sources;
    out.tracks[0].sources.push_back("spare");
  }
  return out;
}

AudioRoutingPlan plan_mixer_audio(const Config& config, const GameAudioTarget& game,
                                  const std::vector<AutoAudioLane>& lanes) {
  // Legacy configuration keeps its old plan through the ordinary entry points.
  if (!config.mixer_enabled) {
    if (!lanes.empty() || config.audio_capture_mode == "auto") return plan_auto_audio_routing(config, lanes);
    return plan_audio_routing(config, game);
  }
  if (mixer_has_desktop_group(config)) return plan_group_mixer_audio(config, lanes);

  AudioRoutingPlan plan;
  const std::vector<MixerSource>& sources = config.audio_sources;
  const size_t count = sources.size();
  plan.track_count = audio_track_count(config);
  plan.source_mixers.assign(count, 0u);
  plan.source_warnings.assign(count, std::string());
  const auto warn = [&plan, count](size_t index, const std::string& message) {
    if (index >= count || message.empty()) return;
    std::string& warning = plan.source_warnings[index];
    if (!warning.empty()) warning += " ";
    warning += message;
  };

  int first_output = -1;
  int first_input = -1;
  int auto_index = -1;
  bool any_output_enabled = false;
  bool any_manual_enabled = false;
  bool any_auto_enabled = false;
  for (size_t i = 0; i < count; ++i) {
    const MixerSource& source = sources[i];
    const std::string kind = mixer_kind(source);
    if (kind == "output" && first_output < 0) first_output = static_cast<int>(i);
    if (kind == "input" && first_input < 0) first_input = static_cast<int>(i);
    if (!source.enabled) continue;
    if (kind == "output") any_output_enabled = true;
    if (kind == "app" || kind == "game") any_manual_enabled = true;
    if (kind == "auto") {
      any_auto_enabled = true;
      if (auto_index < 0)
        auto_index = static_cast<int>(i);
      else
        warn(i, "Only one automatic audio source can be active.");
    }
  }

  // Eligible enabled sources: at most four active app/game routes; the rest warn and stay inactive.
  std::vector<bool> eligible(count, false);
  int manual_seen = 0;
  for (size_t i = 0; i < count; ++i) {
    const MixerSource& source = sources[i];
    if (!source.enabled) continue;
    const std::string kind = mixer_kind(source);
    if (kind == "auto") {
      if (static_cast<int>(i) == auto_index) eligible[i] = true;
      continue;
    }
    if (kind != "output" && kind != "input" && kind != "app" && kind != "game") {
      warn(i, "Unknown audio source kind; this route is not active.");
      continue;
    }
    if (kind == "app" || kind == "game") {
      if (manual_seen >= kMixerActiveManualMax) {
        warn(i, std::string(kAudioRouteLimitWord) + " active app and game routes at most; this route is not active.");
        continue;
      }
      ++manual_seen;
    }
    eligible[i] = true;
  }

  // Generic, non-private device labels in source order: two outputs are Desktop and Desktop 2,
  // two inputs Microphone and Microphone 2, so a shared stem title distinguishes them without
  // ever exposing a source id, endpoint id, device name or path.
  std::vector<std::string> device_labels(count);
  int output_ordinal = 0;
  int input_ordinal = 0;
  for (size_t i = 0; i < count; ++i) {
    const std::string kind = mixer_kind(sources[i]);
    if (kind == "output") {
      ++output_ordinal;
      device_labels[i] = output_ordinal == 1 ? "Desktop" : "Desktop " + std::to_string(output_ordinal);
    } else if (kind == "input") {
      ++input_ordinal;
      device_labels[i] = input_ordinal == 1 ? "Microphone" : "Microphone " + std::to_string(input_ordinal);
    }
  }

  // Membership categories: 1 = in the track 1 mix, 2 = isolated-only. With an enabled output,
  // apps, games and Auto lanes are separate-only while devices are in the mix; without an enabled
  // output every route is in the mix. Stems never share across categories.
  const int kMixCategory = 1;
  const int kIsolatedCategory = 2;
  const auto route_category = [&sources, any_output_enabled](size_t i) -> int {
    if (!any_output_enabled) return 1;
    const std::string kind = mixer_kind(sources[i]);
    return kind == "output" || kind == "input" ? 1 : 2;
  };

  // Track slots 2..kMaxAudioTracks: explicit reservations first, then each fixed auto lane 3..6, then automatic
  // routes with category fairness and compatible grouping for overflow.
  bool track_allocated[kMaxAudioTracks + 1] = {};
  int track_category[kMaxAudioTracks + 1] = {};
  std::vector<int> assigned(count, 0);
  std::vector<bool> slot_ok(count, false);
  for (size_t i = 0; i < count; ++i) {
    if (!eligible[i]) continue;
    const MixerSource& source = sources[i];
    const std::string kind = mixer_kind(source);
    if (kind == "auto") continue;
    if (source.track >= 2 && source.track <= kMaxAudioTracks) {
      const int track = source.track;
      if (track > plan.track_count) {
        warn(i, "Track " + std::to_string(track) + " is outside the planned layout; this route is not active.");
        continue;
      }
      const int category = route_category(i);
      if (!track_allocated[track]) {
        track_allocated[track] = true;
        track_category[track] = category;
        assigned[i] = track;
        slot_ok[i] = true;
      } else if (track_category[track] == category) {
        assigned[i] = track;
        slot_ok[i] = true;
        warn(i, "Track " + std::to_string(track) + " is shared with another route.");
      } else {
        warn(i, "Track " + std::to_string(track) +
                    " is already used by an incompatible route; this route is not active.");
      }
    }
  }

  const int auto_category = any_output_enabled ? kIsolatedCategory : kMixCategory;
  int auto_dest[4] = {};
  if (auto_index >= 0) {
    // Every automatic lane keeps its stable bus id auto:bus:3..6 even while temporarily vacant.
    // A compatible explicit route may share its fixed stem; an incompatible route displaces the
    // lane onto the highest compatible stem (never across categories), with a warning on Auto.
    const auto compatible_track = [&](int track) {
      return !track_allocated[track] || track_category[track] == auto_category;
    };
    for (int lane = 0; lane < 4; ++lane) {
      const int wanted = lane + 3;
      int dest = 0;
      bool conflicted = false;
      if (wanted >= 2 && wanted <= plan.track_count && compatible_track(wanted)) {
        dest = wanted;
        conflicted = track_allocated[wanted];
      } else {
        conflicted = true;
        for (int track = plan.track_count; track >= 2; --track) {
          if (compatible_track(track)) {
            dest = track;
            break;
          }
        }
      }
      if (dest < 2) {
        warn(static_cast<size_t>(auto_index),
             "Automatic lane on track " + std::to_string(wanted) +
                 " has no compatible track; this lane is not active.");
        continue;
      }
      if (conflicted) {
        if (dest == wanted) {
          warn(static_cast<size_t>(auto_index),
               "Automatic lane on track " + std::to_string(wanted) + " is shared with another route.");
        } else {
          warn(static_cast<size_t>(auto_index),
               "Automatic lane on track " + std::to_string(wanted) +
                   " conflicts with another route; grouped on track " + std::to_string(dest) + ".");
        }
      }
      track_allocated[dest] = true;
      if (track_category[dest] == 0) track_category[dest] = auto_category;
      auto_dest[lane] = dest;
    }
  }

  // Automatic sources take the lowest free track. When there are more automatic sources than free
  // stems, reserve one compatible stem for each membership category first, then fill the rest.
  // Overflow groups on the highest already-allocated compatible stem (explicit, auto bus or
  // automatic route); a route with no compatible stem at all is warned and stays inactive.
  std::vector<size_t> automatic_sources;
  for (size_t i = 0; i < count; ++i) {
    if (!eligible[i]) continue;
    const std::string kind = mixer_kind(sources[i]);
    if (kind == "auto" || sources[i].track != -1) continue;
    automatic_sources.push_back(i);
  }
  std::vector<int> free_tracks;
  for (int track = 2; track <= plan.track_count; ++track) {
    if (!track_allocated[track]) free_tracks.push_back(track);
  }
  const auto take_free_track = [&free_tracks, &track_allocated]() -> int {
    if (free_tracks.empty()) return 0;
    const int track = free_tracks.front();
    free_tracks.erase(free_tracks.begin());
    track_allocated[track] = true;
    return track;
  };
  const auto category_has_stem = [&](int category) {
    for (int track = 2; track <= plan.track_count; ++track) {
      if (track_allocated[track] && track_category[track] == category) return true;
    }
    return false;
  };
  if (automatic_sources.size() <= free_tracks.size()) {
    for (size_t i : automatic_sources) {
      const int track = take_free_track();
      if (track < 2) continue;
      track_category[track] = route_category(i);
      assigned[i] = track;
      slot_ok[i] = true;
    }
  } else {
    bool has_stem[3] = {false, category_has_stem(kMixCategory), category_has_stem(kIsolatedCategory)};
    std::vector<size_t> deferred;
    for (size_t i : automatic_sources) {
      const int category = route_category(i);
      if (!has_stem[category] && !free_tracks.empty()) {
        const int track = take_free_track();
        track_category[track] = category;
        has_stem[category] = true;
        assigned[i] = track;
        slot_ok[i] = true;
      } else {
        deferred.push_back(i);
      }
    }
    for (size_t i : deferred) {
      const int category = route_category(i);
      if (!free_tracks.empty()) {
        const int track = take_free_track();
        track_category[track] = category;
        has_stem[category] = true;
        assigned[i] = track;
        slot_ok[i] = true;
        continue;
      }
      int dest = 0;
      for (int track = plan.track_count; track >= 2; --track) {
        if (track_allocated[track] && track_category[track] == category) {
          dest = track;
          break;
        }
      }
      if (dest >= 2) {
        assigned[i] = dest;
        slot_ok[i] = true;
        warn(i, "No free track left; grouped on track " + std::to_string(dest) +
                    " with the other sources there.");
      } else {
        warn(i, "No free track is available; this route is not active.");
      }
    }
  }

  const bool game_target_allowed =
      game.active && !game.exe.empty() && audio_target_allowed(game.exe);
  int covered_app_source = -1;
  if (game_target_allowed) {
    const std::string game_key = audio_exe_key(game.exe);
    for (size_t i = 0; i < count; ++i) {
      if (!eligible[i] || mixer_kind(sources[i]) != "app") continue;
      const std::string& exe = sources[i].exe;
      if (!mixer_source_allowed_exe(exe)) continue;
      if (audio_exe_key(exe) == game_key) {
        covered_app_source = static_cast<int>(i);
        break;
      }
    }
  }

  std::vector<std::vector<MixerOccupant>> occupants(static_cast<size_t>(plan.track_count));
  std::vector<MixerOccupant> mix_occupants;
  const auto add_occupant = [&occupants, &mix_occupants, &plan](int track, const MixerOccupant& occupant,
                                                                bool in_mix) {
    if (track >= 2 && track <= plan.track_count) occupants[static_cast<size_t>(track - 1)].push_back(occupant);
    if (in_mix) mix_occupants.push_back(occupant);
  };
  const auto make_occupant = [&](size_t i, const std::string& kind) {
    const MixerSource& source = sources[i];
    MixerOccupant occupant;
    occupant.id = mixer_sidecar_id(source, kind, static_cast<int>(i) == first_output,
                                   static_cast<int>(i) == first_input);
    // Sidecar titles are non-private: numbered generic device roles and program executable names,
    // never a window title, endpoint id, source id or full path.
    occupant.label = mixer_empty_label(source, kind);
    if (kind == "output")
      occupant.label = device_labels[i].empty() ? "Desktop" : device_labels[i];
    else if (kind == "input")
      occupant.label = device_labels[i].empty() ? "Microphone" : device_labels[i];
    else if (kind == "app")
      occupant.label = auto_display_name(source.exe);
    else if (kind == "game")
      occupant.label = "Game";
    occupant.role = kind == "output" ? "desktop" : kind == "input" ? "microphone" : "application";
    return occupant;
  };

  for (size_t i = 0; i < count; ++i) {
    if (!eligible[i]) continue;
    const MixerSource& source = sources[i];
    const std::string kind = mixer_kind(source);
    if (kind == "auto") continue;
    bool actual = false;
    if (kind == "output" || kind == "input") {
      actual = true;
    } else if (kind == "app") {
      if (source.exe.empty()) {
        warn(i, "No program is selected for this route.");
      } else if (!audio_target_allowed(source.exe)) {
        const std::string reason = audio_target_inactive_reason(source.exe);
        warn(i, reason.empty() ? "This process cannot be captured safely." : reason);
      } else {
        actual = true;
      }
    } else if (kind == "game") {
      if (!game_target_allowed) {
        if (game.active && !game.exe.empty() && !audio_target_allowed(game.exe)) {
          const std::string reason = audio_target_inactive_reason(game.exe);
          warn(i, reason.empty() ? "The captured game cannot be captured safely." : reason);
        } else {
          warn(i, "Waiting for a captured game.");
        }
      } else if (covered_app_source >= 0) {
        warn(i, "Covered by the enabled app route for the same program; no second capture.");
      } else {
        actual = true;
      }
    }
    if (!actual) continue;

    const bool isolated_kind = kind == "app" || kind == "game";
    if (source.track == 0) {
      if (isolated_kind && any_output_enabled) {
        warn(i, "Desktop output is enabled, so this route must have its own track instead of track 1 only.");
        continue;
      }
      plan.source_mixers[i] = 1u << 0;
      MixerOccupant occupant = make_occupant(i, kind);
      occupant.isolated_only = false;
      mix_occupants.push_back(occupant);
      continue;
    }
    if (!slot_ok[i] || assigned[i] < 2 || assigned[i] > plan.track_count) continue;
    const int track = assigned[i];
    const int category = route_category(i);
    if (track_category[track] != category) {
      // Safety net: allocation never shares a stem across membership categories.
      warn(i, "Track " + std::to_string(track) +
                  " is already used by an incompatible route; this route is not active.");
      continue;
    }
    const bool in_mix = category == kMixCategory;
    uint32_t mixers = 1u << (track - 1);
    if (in_mix) mixers |= 1u << 0;
    plan.source_mixers[i] = mixers;
    MixerOccupant occupant = make_occupant(i, kind);
    occupant.isolated_only = !in_mix;
    add_occupant(track, occupant, in_mix);
    if (isolated_kind && any_output_enabled) {
      warn(i, "Also heard through an output device, so this app records on its own track only, not in the main mix.");
    }
  }

  if (auto_index >= 0) {
    std::vector<const AutoAudioLane*> lane_by_track(7, nullptr);
    for (const AutoAudioLane& lane : lanes) {
      if (lane.track < 3 || lane.track > 6) continue;
      if (!mixer_lane_allowed(lane)) continue;
      if (lane_by_track[static_cast<size_t>(lane.track)] == nullptr)
        lane_by_track[static_cast<size_t>(lane.track)] = &lane;
    }
    const bool auto_in_mix = !any_output_enabled;
    for (int lane = 0; lane < 4; ++lane) {
      const int base = lane + 3;
      const int dest = auto_dest[lane];
      if (dest < 2 || dest > plan.track_count) {
        plan.auto_mixers[lane] = 0;
        continue;
      }
      uint32_t mixers = 1u << (dest - 1);
      if (auto_in_mix) mixers |= 1u << 0;
      plan.auto_mixers[lane] = mixers;
      plan.source_mixers[static_cast<size_t>(auto_index)] |= mixers;
      MixerOccupant occupant;
      occupant.id = auto_bus_source(base);
      const AutoAudioLane* active = lane_by_track[static_cast<size_t>(base)];
      if (active) {
        occupant.label = mixer_lane_label(*active);
        occupant.role = active->other ? "combined" : "application";
      } else {
        // A temporarily vacant bus still keeps its stable id and a generic non-private label.
        occupant.label = "Application";
        occupant.role = "application";
      }
      occupant.isolated_only = !auto_in_mix;
      add_occupant(dest, occupant, auto_in_mix);
    }
    if (any_output_enabled) {
      warn(static_cast<size_t>(auto_index),
           "Also heard through an output device, so automatic apps record on their own tracks only. Excluding an "
           "app cannot remove it from the device's sound.");
    }
  }

  if (any_output_enabled && (any_manual_enabled || any_auto_enabled)) {
    for (size_t i = 0; i < count; ++i) {
      if (!sources[i].enabled || mixer_kind(sources[i]) != "output") continue;
      warn(i, any_auto_enabled ? "This device's sound includes every app; excluding one in Automatic applications "
                                 "cannot remove it here."
                               : "This device's sound also includes the apps you added separately.");
    }
  }

  // The legacy mirror fields stay aligned with the universal plan.
  plan.desktop_mixers =
      first_output >= 0 && static_cast<size_t>(first_output) < count ? plan.source_mixers[static_cast<size_t>(first_output)] : 0u;
  plan.mic_mixers =
      first_input >= 0 && static_cast<size_t>(first_input) < count ? plan.source_mixers[static_cast<size_t>(first_input)] : 0u;
  plan.desktop_captured = plan.desktop_mixers != 0;

  std::vector<int> source_to_app(count, -1);
  for (size_t i = 0; i < count; ++i) {
    if (!eligible[i]) continue;
    const MixerSource& source = sources[i];
    const std::string kind = mixer_kind(source);
    if (kind != "app" && kind != "game") continue;
    AudioApp app;
    app.window = source.window;
    app.exe = source.exe;
    app.title = source.name.empty() ? mixer_empty_label(source, kind) : source.name;
    app.volume = audio_app_volume(source.volume);
    app.muted = source.muted;
    app.track = slot_ok[i] && assigned[i] >= 2 ? assigned[i] : 0;
    source_to_app[i] = static_cast<int>(plan.apps.size());
    if (kind == "game") {
      app.kind = kAudioGameKind;
      plan.game_slot = static_cast<int>(plan.apps.size());
      plan.game_track = app.track;
      if (game_target_allowed) {
        app.exe = game.exe;
        app.window = game.window;
        app.title = game.title.empty() ? (source.name.empty() ? "Game" : source.name) : game.title;
      } else {
        app.exe.clear();
        app.window.clear();
        app.title.clear();
      }
    } else {
      app.kind.clear();
      if (!mixer_source_allowed_exe(source.exe)) {
        app.exe.clear();
        app.window.clear();
      }
    }
    plan.apps.push_back(std::move(app));
    plan.app_mixers.push_back(plan.source_mixers[i]);
  }
  if (plan.game_slot >= 0 && game_target_allowed && covered_app_source >= 0 &&
      static_cast<size_t>(covered_app_source) < count && source_to_app[static_cast<size_t>(covered_app_source)] >= 0) {
    plan.game_covered_slot = source_to_app[static_cast<size_t>(covered_app_source)];
    plan.apps[static_cast<size_t>(plan.game_slot)].exe.clear();
    plan.apps[static_cast<size_t>(plan.game_slot)].window.clear();
  }

  for (int track = 1; track <= plan.track_count; ++track) {
    AudioTrackInfo info;
    info.track = track;
    if (track == 1) {
      info.role = "mix";
      info.title = "BuffrX Mix";
      for (const MixerOccupant& occupant : mix_occupants) info.sources.push_back(occupant.id);
      plan.tracks.push_back(std::move(info));
      continue;
    }
    const std::vector<MixerOccupant>& list = occupants[static_cast<size_t>(track - 1)];
    for (const MixerOccupant& occupant : list) info.sources.push_back(occupant.id);
    if (list.empty()) {
      info.role = "empty";
      info.title = "BuffrX Track " + std::to_string(track);
    } else if (list.size() == 1) {
      info.role = list[0].isolated_only ? "isolated" : list[0].role;
      info.title = "BuffrX " + list[0].label;
    } else {
      std::vector<std::string> labels;
      bool all_isolated = true;
      for (const MixerOccupant& occupant : list) {
        labels.push_back(occupant.label);
        if (!occupant.isolated_only) all_isolated = false;
      }
      info.role = all_isolated ? "isolated" : "combined";
      info.title = "BuffrX " + join(labels);
    }
    plan.tracks.push_back(std::move(info));
  }
  return plan;
}

Json audio_apps_json(const std::vector<AudioApp>& apps) {
  Json array = Json::array();
  for (const AudioApp& app : apps) {
    Json entry = Json::object();
    if (audio_app_is_game(app)) {
      entry.set("kind", Json(std::string(kAudioGameKind)));
    } else {
      entry.set("window", Json(app.window));
      entry.set("exe", Json(app.exe));
    }
    entry.set("title", Json(app.title));
    entry.set("volume", Json(audio_app_volume(app.volume)));
    entry.set("muted", Json(app.muted));
    entry.set("track", Json(app.track));
    array.push(entry);
  }
  return array;
}

Json audio_track_metadata(const AudioRoutingPlan& plan) {
  Json json = Json::object();
  json.set("version", Json(2));
  json.set("generator", Json(std::string("BuffrX")));
  Json tracks = Json::array();
  for (const AudioTrackInfo& track : plan.tracks) {
    Json entry = Json::object();
    entry.set("index", Json(track.track));  // 1-based, as the product and OBS count tracks
    entry.set("role", Json(track.role));
    entry.set("title", Json(track.title));
    Json list = Json::array();
    for (const std::string& source : track.sources) list.push(Json(source));
    entry.set("sources", list);
    tracks.push(entry);
  }
  json.set("tracks", tracks);
  return json;
}

std::string audio_sidecar_path(const std::string& media_path) {
  return media_path + kAudioSidecarSuffix;
}

namespace {
AudioLayout layout_from_plan(const AudioRoutingPlan& plan) {
  AudioLayout layout;
  layout.buffrx = true;
  for (const AudioTrackInfo& track : plan.tracks) {
    AudioTrackLabel label;
    label.index = track.track;
    label.role = track.role;
    label.title = track.title;
    label.sources = track.sources;
    layout.tracks.push_back(std::move(label));
  }
  return layout;
}
}  // namespace

bool write_audio_sidecar(const std::string& media_path, const AudioRoutingPlan& plan) {
  if (media_path.empty() || plan.track_count <= 1) return true;
  return write_audio_layout(media_path, layout_from_plan(plan));
}

bool write_audio_sidecar_pending(const std::string& media_path, const AudioRoutingPlan& plan,
                                 const std::vector<LeakInterval>* leaks) {
  if (media_path.empty() || plan.track_count <= 1) return true;
  AudioLayout layout = layout_from_plan(plan);
  if (leaks && !leaks->empty()) layout.leaks = *leaks;
  return write_audio_layout_pending(media_path, layout);
}

}  // namespace bx
