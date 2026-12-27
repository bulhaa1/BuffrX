// Pure protocol rules for the universal mixer: status.audio.slots, audio health facts and the
// legacy_blocked guard on live audio_sources patches. No libobs, COM, Windows or ObsHost state.
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../shared/json.h"
#include "audio_auto.h"
#include "audio_health.h"
#include "audio_mixer.h"
#include "audio_router.h"
#include "audio_routing.h"
#include "config.h"

namespace bx {

struct MixerSourceStateView {
  std::string id;
  std::string state;
  std::string warning;
  int track = 0;
};

struct MixerProtocolSlot {
  std::string id;
  bool game = false;
  bool covered = false;
  int track = 0;
  std::string exe;
  std::string title;
  double volume = 1.0;
  bool muted = false;
  bool inactive = false;
  std::string inactive_reason;
  bool recorded = false;
  std::string state;  // inactive | off | covered | failed | connected | waiting
  bool allocated = false;
  bool connected = false;
  std::string source_state;
};

inline std::map<std::string, MixerSourceStateView> mixer_source_states_by_id(const Json& states) {
  std::map<std::string, MixerSourceStateView> by_id;
  if (!states.is_array()) return by_id;
  for (const Json& item : states.items()) {
    if (!item.is_object()) continue;
    const std::string id = item["id"].as_string();
    if (id.empty()) continue;
    MixerSourceStateView view;
    view.id = id;
    view.state = item["state"].as_string();
    view.warning = item["warning"].as_string();
    const int track = static_cast<int>(item["track"].as_int(0));
    view.track = track >= 2 && track <= kMaxAudioTracks ? track : 0;
    by_id[id] = std::move(view);
  }
  return by_id;
}

inline bool mixer_source_state_connected(const std::string& state) {
  // Mixer states use recording/ready (available) and muted; legacy lane states use connected.
  return state == "recording" || state == "ready" || state == "muted" || state == "connected";
}

inline bool mixer_source_state_inactive(const std::string& state) {
  return state == "off" || state == "inactive";
}

inline bool mixer_output_carries_mix(const std::string& state) {
  // A muted output is not proof that it carries game or application sound; only a live unmuted output
  // covers the whole mix for the missed-audio facts.
  return state == "recording" || state == "ready" || state == "connected";
}

inline bool mixer_auto_source_enabled(const Config& c) {
  if (!c.mixer_enabled) return false;
  for (const MixerSource& source : c.audio_sources) {
    if (source.enabled && mixer_kind_of(source) == "auto") return true;
  }
  return false;
}

inline bool audio_slots_recorded(const Config& config, bool performance_active) {
  if (config.mixer_enabled) return true;  // universal selection records even with Auto and Performance
  return config.audio_capture_mode == "apps" && !performance_active;
}

inline std::vector<MixerProtocolSlot> universal_mixer_slots(const Config& config, const Json& source_states) {
  std::vector<MixerProtocolSlot> slots;
  if (!config.mixer_enabled) return slots;
  const std::map<std::string, MixerSourceStateView> by_id = mixer_source_states_by_id(source_states);
  const bool recorded = audio_slots_recorded(config, false);
  for (const MixerSource& source : config.audio_sources) {
    if (slots.size() >= static_cast<size_t>(kAudioAppMax)) break;
    if (!source.enabled) continue;
    const std::string kind = mixer_kind_of(source);
    if (kind != "app" && kind != "game") continue;
    MixerProtocolSlot slot;
    slot.id = source.id;
    slot.game = kind == "game";
    slot.exe = source.exe;
    slot.title = slot.game ? std::string("Current game") : source.name;
    slot.volume = mixer_volume(source.volume);
    slot.muted = source.muted;
    slot.recorded = recorded;
    std::string inactive_reason = audio_target_inactive_reason(source.exe);
    const auto found = by_id.find(source.id);
    if (found != by_id.end()) {
      slot.source_state = found->second.state;
      slot.track = found->second.track;
      if (mixer_source_state_inactive(found->second.state)) {
        if (inactive_reason.empty()) {
          inactive_reason = found->second.warning.empty() ? std::string("This audio source is inactive.")
                                                          : found->second.warning;
        }
      }
    }
    slot.inactive = !inactive_reason.empty();
    slot.inactive_reason = inactive_reason;
    if (slot.inactive) {
      slot.state = "inactive";
      slot.allocated = false;
      slot.connected = false;
    } else if (mixer_source_state_connected(slot.source_state)) {
      slot.state = "connected";
      slot.allocated = true;
      slot.connected = true;
    } else if (slot.source_state == "failed") {
      slot.state = "failed";
    } else {
      slot.state = "waiting";
    }
    slots.push_back(std::move(slot));
  }
  return slots;
}

// In the universal mixer automatic lanes and manual app/game routes can capture side by side. The facts
// the missed-audio card and status.audio use come from what those sources really are: inactive routes
// (by machine state) cannot raise a failure, a live unmuted output device already carries the whole mix,
// warnings never hide a failed route, and automatic lanes are added only while the Auto source is enabled.
inline void append_auto_lane_health_facts(AudioHealthFacts& facts, const std::vector<AutoAudioLane>& lanes) {
  for (const AutoAudioLane& lane : lanes) {
    if (lane.other) {
      for (const AutoAudioApp& app : lane.apps) {
        AudioHealthSlot slot;
        slot.exe = app.exe;
        slot.connected = app.state == "connected";
        facts.slots.push_back(std::move(slot));
      }
    } else {
      AudioHealthSlot slot;
      slot.exe = lane.exe;
      slot.connected = lane.state == "connected";
      facts.slots.push_back(std::move(slot));
    }
  }
}

inline AudioHealthFacts mixer_health_facts(const Config& c, const Json& states,
                                           const std::vector<AutoAudioLane>& auto_lanes, bool capture_active) {
  AudioHealthFacts facts;
  facts.capture_active = capture_active;
  const std::map<std::string, MixerSourceStateView> by_id = mixer_source_states_by_id(states);
  for (const MixerSource& source : c.audio_sources) {
    if (!source.enabled || mixer_kind_of(source) != "output") continue;
    const auto found = by_id.find(source.id);
    if (found != by_id.end() && mixer_output_carries_mix(found->second.state)) return facts;
  }
  for (const MixerSource& source : c.audio_sources) {
    const std::string kind = mixer_kind_of(source);
    if (!source.enabled || (kind != "app" && kind != "game")) continue;
    facts.apps_mode = true;
    const auto found = by_id.find(source.id);
    if (found != by_id.end() && mixer_source_state_inactive(found->second.state)) continue;
    AudioHealthSlot slot;
    slot.game = kind == "game";
    slot.exe = source.exe;
    slot.connected = found != by_id.end() && mixer_source_state_connected(found->second.state);
    facts.slots.push_back(std::move(slot));
  }
  if (mixer_auto_source_enabled(c)) {
    facts.apps_mode = true;
    append_auto_lane_health_facts(facts, auto_lanes);
  }
  return facts;
}

inline int mixer_connected_sources(const Config& c, const Json& states,
                                   const std::vector<AutoAudioLane>& auto_lanes) {
  int connected = 0;
  const std::map<std::string, MixerSourceStateView> by_id = mixer_source_states_by_id(states);
  for (const MixerSource& source : c.audio_sources) {
    const std::string kind = mixer_kind_of(source);
    if (!source.enabled || (kind != "app" && kind != "game")) continue;
    const auto found = by_id.find(source.id);
    if (found != by_id.end() && mixer_source_state_connected(found->second.state)) ++connected;
  }
  if (mixer_auto_source_enabled(c)) {
    for (const AutoAudioLane& lane : auto_lanes) {
      if (lane.state == "connected") ++connected;
    }
  }
  return connected;
}

// A live patch may keep or remove a saved blocked legacy route, and may edit its inert controls. It may
// never newly add a blocked process target or retarget an existing id by supplying legacy_blocked.
inline bool mixer_sources_keep_legacy_blocked(const Config& saved, const Json& sources, std::string& error) {
  error.clear();
  if (!sources.is_array()) return true;
  for (const Json& item : sources.items()) {
    if (!item.is_object()) continue;
    if (!item["legacy_blocked"].as_bool(false)) continue;
    const std::string id = item["id"].as_string();
    const std::string kind = mixer_trim_lower(item["kind"].as_string());
    const std::string exe = item["exe"].as_string();
    bool matched = false;
    for (const MixerSource& existing : saved.audio_sources) {
      if (existing.id != id || mixer_trim_lower(existing.kind) != kind) continue;
      if (audio_exe_key(existing.exe) != audio_exe_key(exe)) continue;
      if (existing.enabled || audio_target_allowed(existing.exe)) continue;
      matched = true;
      break;
    }
    if (!matched) {
      error = "legacy_blocked is only valid for a saved blocked audio source with the same id, kind and program.";
      return false;
    }
  }
  return true;
}

}  // namespace bx
