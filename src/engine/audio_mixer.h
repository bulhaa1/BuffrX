// Pure rules for the mixer (config.h audio_sources): device binding and duplicate policy, automatic
// group preferences and controls, noise-gate thresholds, state words and recorded-time metadata.
// No libobs, COM or Windows here, so the rules are checked by the unit suite; ObsHost owns the sources.
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "audio_auto.h"
#include "audio_routing.h"
#include "config.h"
#include "../shared/system_words.h"

namespace bx {

// Extra input/output devices use the independent canvas channels 3..14; the first output and input
// are projected onto the legacy desktop/microphone helpers on channels 1 and 2. Twelve independent
// devices total are allowed, shared by inputs and outputs.
inline constexpr int kMixerIndependentDeviceMax = 12;
inline constexpr uint32_t kMixerDeviceFirstViewChannel = 3;
inline constexpr uint32_t kMixerDeviceLastViewChannel =
    kMixerDeviceFirstViewChannel + kMixerIndependentDeviceMax - 1;  // 14
inline constexpr int kMixerGateOffDb = -60;

inline std::string mixer_trim_lower(std::string text) {
  size_t first = 0;
  while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first]))) ++first;
  size_t last = text.size();
  while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) --last;
  std::string out = text.substr(first, last - first);
  for (char& c : out) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z') c = static_cast<char>(u - 'A' + 'a');
  }
  return out;
}

inline std::string mixer_kind_of(const MixerSource& source) { return mixer_trim_lower(source.kind); }

inline bool mixer_source_is_output(const MixerSource& source) { return mixer_kind_of(source) == "output"; }
inline bool mixer_source_is_input(const MixerSource& source) { return mixer_kind_of(source) == "input"; }
inline bool mixer_source_is_app(const MixerSource& source) { return mixer_kind_of(source) == "app"; }
inline bool mixer_source_is_game(const MixerSource& source) { return mixer_kind_of(source) == "game"; }
inline bool mixer_source_is_auto(const MixerSource& source) { return mixer_kind_of(source) == "auto"; }

// A disabled device keeps its setting without taking a bus away from the active mixer.
inline std::array<const MixerSource*, kMixerLastDeviceTrack + 1> group_device_track_owners(
    const std::vector<MixerSource>& sources) {
  std::array<const MixerSource*, kMixerLastDeviceTrack + 1> owners{};
  for (const MixerSource& source : sources) {
    const int track = source.device_track;
    if (!source.enabled || track < kMixerFirstDeviceTrack || track > kMixerLastDeviceTrack || owners[track]) continue;
    const std::string kind = mixer_kind_of(source);
    const std::string endpoint = mixer_trim_lower(source.device_id);
    if (kind == "input" || (kind == "output" && !endpoint.empty() && endpoint != "default")) owners[track] = &source;
  }
  return owners;
}

// At most one non-excluded program may be moved to its own track (eleven with Linux's sixteen tracks); the error
// names the first key to move back.
inline std::string group_place_error(const AutoAudioPrefs& prefs) {
  std::string first;
  int count = 0;
  for (const auto& [key, pref] : prefs) {
    if (pref.excluded || pref.place != "own") continue;
    if (first.empty()) first = key;
    ++count;
  }
  if (count <= kOwnTrackAppMax) return "";
  return kOwnTrackAppMax == 1
             ? "Only one app can have its own track. Move " + auto_display_name(first) + " back first."
             : "Only " + std::to_string(kOwnTrackAppMax) + " apps can each have their own track. Move " +
                   auto_display_name(first) + " back first.";
}

inline double mixer_volume(double value) {
  if (!std::isfinite(value)) return 1.0;
  return std::clamp(value, 0.0, 1.0);
}

// The first entry of a kind in source order, even when disabled; projections onto legacy fields use it.
inline int mixer_first_kind_index(const std::vector<MixerSource>& sources, const char* kind) {
  const std::string wanted = mixer_trim_lower(kind ? kind : "");
  for (size_t i = 0; i < sources.size(); ++i) {
    if (mixer_kind_of(sources[i]) == wanted) return static_cast<int>(i);
  }
  return -1;
}

inline bool mixer_source_is_legacy_device(const Config& config, size_t index) {
  if (index >= config.audio_sources.size()) return false;
  const MixerSource& source = config.audio_sources[index];
  const std::string kind = mixer_kind_of(source);
  if (kind != "output" && kind != "input") return false;
  return mixer_first_kind_index(config.audio_sources, kind.c_str()) == static_cast<int>(index);
}

inline bool mixer_auto_group_controls(const Config& config, double& volume, bool& muted) {
  if (!config.mixer_enabled) return false;
  for (const MixerSource& source : config.audio_sources) {
    if (!mixer_source_is_auto(source) || !source.enabled) continue;
    volume = mixer_volume(source.volume);
    muted = source.muted;
    return true;
  }
  return false;
}

// The noise gate's two thresholds. -60 dB means off; otherwise open at threshold_db (clamped to the
// filter's -60..0 dB range) and close five dB lower.
inline bool mixer_gate_thresholds(int threshold_db, double& open_db, double& close_db) {
  if (threshold_db <= kMixerGateOffDb) return false;
  open_db = std::clamp(static_cast<double>(threshold_db), -60.0, 0.0);
  close_db = open_db - 5.0;
  return true;
}

// The legacy microphone gate flag applies only outside the universal mixer; there threshold_db owns the gate.
inline bool mixer_legacy_noise_gate(const Config& config) {
  return !config.mixer_enabled && config.mic_noise_gate;
}

inline bool mixer_sources_equal(const std::vector<MixerSource>& left, const std::vector<MixerSource>& right) {
  if (left.size() != right.size()) return false;
  for (size_t i = 0; i < left.size(); ++i) {
    const MixerSource& a = left[i];
    const MixerSource& b = right[i];
    if (a.id != b.id || a.kind != b.kind || a.device_id != b.device_id || a.exe != b.exe || a.window != b.window ||
        a.name != b.name || a.enabled != b.enabled || a.muted != b.muted || a.volume != b.volume ||
        a.threshold_db != b.threshold_db || a.track != b.track || a.device_track != b.device_track || a.gain_db != b.gain_db ||
        a.mono != b.mono) {
      return false;
    }
  }
  return true;
}

// One input or output source as the host binds it. source_index is the entry in config.audio_sources.
struct MixerDeviceBinding {
  size_t source_index = 0;
  bool device = false;       // output or input kind
  bool input = false;        // false = output loopback
  bool legacy = false;       // first output/input: the legacy WASAPI helper and canvas channel
  int view_channel = 0;      // independent source's canvas channel (3..14), 0 when legacy or refused
  std::string kind;
  std::string id;
  std::string requested;     // "default" or the exact pinned device id
  std::string device_id;     // the value handed to libobs: never substituted away from a pinned id
  std::string endpoint_key;  // lower-case resolved endpoint identity, dedupe only
  bool duplicate = false;    // another active source already captures this endpoint
  bool missing = false;      // a pinned device is not present in the known device list
  bool over_limit = false;   // beyond the twelve independent devices
  std::string warning;
};

// Endpoint loopback and the backup both hear the apps on this device. A device mute must keep those
// sessions out of the backup mix too, even if one of them has no separate app preference.
inline bool mixer_output_muted(const std::vector<MixerSource>& sources,
                               const std::vector<MixerDeviceBinding>& bindings, const std::string& endpoint) {
  const std::string key = mixer_trim_lower(endpoint);
  for (const MixerDeviceBinding& binding : bindings) {
    if (!binding.device || binding.input || binding.duplicate || binding.missing || binding.over_limit ||
        binding.endpoint_key != key || binding.source_index >= sources.size()) continue;
    const MixerSource& source = sources[binding.source_index];
    if (source.enabled && (source.muted || mixer_volume(source.volume) == 0.0)) return true;
  }
  return false;
}

// The bindings are aligned with config.audio_sources so the host can address each entry by index.
// Only active (enabled and given a non-zero mixer mask) devices claim an endpoint or a channel.
inline std::vector<MixerDeviceBinding> plan_mixer_devices(
    const Config& config, const std::string& default_output_endpoint_id,
    const std::string& default_input_endpoint_id,
    const std::vector<std::string>* known_outputs = nullptr,
    const std::vector<std::string>* known_inputs = nullptr,
    const std::vector<uint32_t>* source_mixers = nullptr) {
  const std::vector<MixerSource>& sources = config.audio_sources;
  const int first_output = mixer_first_kind_index(sources, "output");
  const int first_input = mixer_first_kind_index(sources, "input");
  std::vector<MixerDeviceBinding> out;
  out.reserve(sources.size());
  std::map<std::string, size_t> seen_outputs;  // endpoint -> the source that claimed it
  std::map<std::string, size_t> seen_inputs;
  int independent = 0;

  for (size_t i = 0; i < sources.size(); ++i) {
    const MixerSource& source = sources[i];
    MixerDeviceBinding binding;
    binding.source_index = i;
    binding.kind = mixer_kind_of(source);
    binding.id = source.id;
    if (binding.kind != "output" && binding.kind != "input") {
      out.push_back(std::move(binding));
      continue;
    }
    binding.device = true;
    binding.input = binding.kind == "input";
    binding.legacy = binding.input ? (static_cast<int>(i) == first_input)
                                   : (static_cast<int>(i) == first_output);
    std::string requested = source.device_id;
    // Trim surrounding whitespace only; a pinned endpoint id keeps its exact spelling and case.
    size_t first = 0;
    while (first < requested.size() && std::isspace(static_cast<unsigned char>(requested[first]))) ++first;
    size_t last = requested.size();
    while (last > first && std::isspace(static_cast<unsigned char>(requested[last - 1]))) --last;
    requested = requested.substr(first, last - first);
    const std::string lower_requested = mixer_trim_lower(requested);
    if (requested.empty() || lower_requested == "default") {
      requested = "default";
    }
    binding.requested = requested;
    binding.device_id = requested;
    const std::string default_endpoint =
        binding.input ? default_input_endpoint_id : default_output_endpoint_id;
    if (requested == "default") {
      binding.endpoint_key = mixer_trim_lower(default_endpoint.empty() ? std::string("default") : default_endpoint);
    } else {
      binding.endpoint_key = mixer_trim_lower(requested);
    }

    const bool active =
        source.enabled && i < sources.size() &&
        (source_mixers == nullptr || (i < source_mixers->size() && (*source_mixers)[i] != 0));
    if (!active) {
      out.push_back(std::move(binding));
      continue;
    }

    std::map<std::string, size_t>& seen = binding.input ? seen_inputs : seen_outputs;
    const auto holder = seen.find(binding.endpoint_key);
    if (holder != seen.end()) {
      binding.duplicate = true;
      // Name the source that already records it: a pinned device can be the Windows default under another name.
      const MixerSource& first = sources[holder->second];
      const bool via_default = mixer_trim_lower(first.device_id).empty() || mixer_trim_lower(first.device_id) == "default";
      const std::string name = first.name.empty() ? std::string("another source") : first.name;
      binding.warning = via_default ? "Already recorded by " + name + ", your " + kSystemDefaultDevice + " device. Remove this one, or pick another device there."
                                    : "Already recorded by " + name + ". Remove one of them.";
      out.push_back(std::move(binding));
      continue;
    }
    const std::vector<std::string>* known = nullptr;
    if (requested != "default") known = binding.input ? known_inputs : known_outputs;
    if (known) {
      bool found = false;
      for (const std::string& id : *known) {
        if (mixer_trim_lower(id) == mixer_trim_lower(requested)) {
          found = true;
          break;
        }
      }
      if (!found) {
        binding.missing = true;
        binding.warning = "Not connected. Plug it in or pick another device.";
        out.push_back(std::move(binding));
        continue;
      }
    }
    if (!binding.legacy) {
      if (independent >= kMixerIndependentDeviceMax) {
        binding.over_limit = true;
        binding.warning = "Only 12 extra audio devices can be captured; this one is not recorded.";
        out.push_back(std::move(binding));
        continue;
      }
      binding.view_channel = static_cast<int>(kMixerDeviceFirstViewChannel) + independent;
      ++independent;
    }
    seen.emplace(binding.endpoint_key, i);
    out.push_back(std::move(binding));
  }
  return out;
}

// Whether a fresh binding plan differs from the running one in resolved endpoint keys, missing/duplicate
// flags or channel assignment. Unchanged plans need no reconfigure and healthy sources are kept.
inline bool mixer_bindings_need_refresh(const std::vector<MixerDeviceBinding>& current,
                                        const std::vector<MixerDeviceBinding>& fresh) {
  if (current.size() != fresh.size()) return true;
  for (size_t i = 0; i < current.size(); ++i) {
    const MixerDeviceBinding& a = current[i];
    const MixerDeviceBinding& b = fresh[i];
    if (a.source_index != b.source_index || a.device != b.device || a.input != b.input ||
        a.legacy != b.legacy || a.view_channel != b.view_channel || a.kind != b.kind ||
        a.id != b.id || a.requested != b.requested || a.device_id != b.device_id ||
        a.endpoint_key != b.endpoint_key || a.duplicate != b.duplicate || a.missing != b.missing ||
        a.over_limit != b.over_limit) {
      return true;
    }
  }
  return false;
}

// Automatic audio preferences with enabled manual apps/game marked excluded, so automatic capture
// never records them a second time. The saved map is copied and never changed.
inline AutoAudioPrefs mixer_auto_prefs(const Config& config, const std::string& captured_game_exe,
                                       const AutoAudioPrefs& saved) {
  AutoAudioPrefs prefs = saved;
  if (!config.mixer_enabled) return prefs;
  const auto exclude = [&prefs](const std::string& exe) {
    const std::string key = auto_pref_key(exe);
    if (key.empty()) return;
    auto found = prefs.find(key);
    if (found == prefs.end()) {
      AutoAudioPref found_new;
      found_new.excluded = true;
      prefs.emplace(key, found_new);
    } else {
      found->second.excluded = true;
    }
  };
  for (const MixerSource& source : config.audio_sources) {
    if (!source.enabled) continue;
    if (mixer_source_is_app(source)) {
      if (!source.exe.empty()) exclude(source.exe);
    } else if (mixer_source_is_game(source)) {
      if (!captured_game_exe.empty()) exclude(captured_game_exe);
      if (!source.exe.empty()) exclude(source.exe);
    }
  }
  return prefs;
}

// The 1-based isolated track (2..kMaxAudioTracks) a mixer mask puts a source on, or 0 for mix-only/ambiguous masks.
inline int mixer_isolated_track(uint32_t mixers) {
  const uint32_t isolated = mixers & ((1u << kMaxAudioTracks) - 1u) & ~1u;  // every track but the mix
  if (isolated == 0 || (isolated & (isolated - 1)) != 0) return 0;
  for (int bit = 1; bit < kMaxAudioTracks; ++bit) {
    if ((isolated & (1u << bit)) != 0) return bit + 1;
  }
  return 0;
}

struct MixerStateFacts {
  bool enabled = true;
  bool muted = false;
  bool failed = false;
  bool available = false;  // source exists / device or program connected
  bool capturing = false;  // the buffer, recording or Timeline is running
};

// The Desktop group (track 3) records silence until one of its apps plays, so while the app pipeline is on it is
// available: an idle Desktop is ready, not waiting. A failed lane is a fault only while no lane is connected.
inline void desktop_group_facts(bool pipeline_on, bool any_connected, bool any_failed, bool& available, bool& failed) {
  available = any_connected || pipeline_on;
  failed = any_failed && !any_connected;
}

inline std::string mixer_state_name(const MixerStateFacts& facts) {
  if (!facts.enabled) return "off";
  if (facts.muted) return "muted";
  if (facts.failed) return "failed";
  if (!facts.available) return "waiting";
  return facts.capturing ? "recording" : "ready";
}

namespace audio_mixer_detail {

inline std::string join_names(const std::vector<std::string>& names) {
  std::string out;
  for (const std::string& name : names) {
    if (name.empty()) continue;
    if (!out.empty()) out += " + ";
    out += name;
  }
  return out;
}

}  // namespace audio_mixer_detail

// Applies journal names to a universal mixer plan's automatic buses. Only a lane whose auto_mixers mask
// is non-zero and whose track is dedicated to that lane's stable bus changes its title: track identities,
// source ids, mix membership and every role (including "isolated") stay as planned, and no other track
// is rewritten. lane_names is indexed by lane (track - 3).
inline void mixer_apply_auto_span_names(AudioRoutingPlan& plan,
                                        const std::vector<std::vector<std::string>>& lane_names) {
  for (size_t lane = 0; lane < lane_names.size() && lane < static_cast<size_t>(kMaxAudioTracks - 2); ++lane) {
    if (plan.auto_mixers[lane] == 0) continue;
    const int track_number = static_cast<int>(lane) + 3;
    if (track_number > plan.track_count || static_cast<size_t>(track_number) > plan.tracks.size()) continue;
    AudioTrackInfo& track = plan.tracks[static_cast<size_t>(track_number - 1)];
    const std::string bus = auto_bus_source(track_number);
    const bool occupied_by_bus = track.sources.size() == 1 && track.sources[0] == bus;
    if (!track.sources.empty() && !occupied_by_bus) continue;
    const std::vector<std::string>& names = lane_names[lane];
    if (names.empty()) continue;
    if (!occupied_by_bus) {
      track.sources = {bus};
      if (track.role.empty() || track.role == "empty") {
        const bool in_mix = (plan.auto_mixers[lane] & 1u) != 0;
        if (!in_mix) track.role = "isolated";
        else track.role = track_number == 6 ? "combined" : "application";
      }
    }
    track.title = track_number == 6 ? "BuffrX Other audio"
                                    : "BuffrX " + audio_mixer_detail::join_names(names);
  }
}

// The Desktop group layout labels tracks 4 and 5 from the apps open at the save. One that closed first still has its
// sound in the ring: name it from the lane journal and put it back in the mix's list, or the editor hides the track and
// plays and exports the clip without it.
// `extra[i]` names the app kept apart on track 7 + i (Linux).
inline void mixer_apply_group_span_names(AudioRoutingPlan& plan, const std::vector<std::string>& game,
                                         const std::vector<std::string>& app,
                                         const std::vector<std::vector<std::string>>& extra = {}) {
  for (int number = 4; number <= kMaxAudioTracks; ++number) {
    if (number == 6 || (number > 6 && static_cast<size_t>(number - 7) >= extra.size())) continue;
    const std::vector<std::string>& names = number == 4 ? game : number == 5 ? app : extra[static_cast<size_t>(number - 7)];
    if (names.empty() || static_cast<size_t>(number) > plan.tracks.size()) continue;
    AudioTrackInfo& track = plan.tracks[static_cast<size_t>(number - 1)];
    if (track.role != "empty") continue;
    const std::string source = number == 4 ? std::string(kAudioGameSource) : auto_bus_source(number);
    track.role = "application";
    track.title = "BuffrX " + audio_mixer_detail::join_names(names);
    track.sources = {source};
    plan.tracks[0].sources.push_back(source);
  }
}

}  // namespace bx
