// Pure policy for config/profile patches and manual audio routes in commands.cpp.
// No Windows, libobs or Protocol state, so the rules are unit-tested with check().
#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "../shared/json.h"
#include "audio_router.h"
#include "audio_routing.h"
#include "command_policy.h"
#include "config.h"

namespace bx {

// Live config patches accept only the exact three dynamic range modes. Persisted files stay tolerant
// (config_from_json reads an invalid value as SDR), but a live request must be rejected before any
// stored value mutates.
inline std::string dynamic_range_patch_error(const Json& patch) {
  if (!patch.is_object() || !patch.has("dynamic_range")) return std::string();
  const Json& value = patch["dynamic_range"];
  if (!value.is_string() || !valid_dynamic_range(value.as_string())) {
    return "dynamic_range must be one of sdr, auto or hdr.";
  }
  return std::string();
}

// The existing recording guard runs first; a dynamic range change is an ordinary video rebuild and is
// allowed while the replay buffer is active.
inline std::string capture_patch_guard_error(bool rebuilds, bool performance_changed, bool recording_busy) {
  if (config_change_waits_for_recording(rebuilds, performance_changed, recording_busy)) {
    return "Stop the recording first: these settings rebuild the encoder.";
  }
  return std::string();
}

// A newly added manual app may not be a blocked process target (Windows audio host, virtual mixer or
// BuffrX's own playback). Saved blocked routes stay selectable for display, control edits and removal.
inline std::string newly_added_blocked_audio_app_error(const std::vector<AudioApp>& before,
                                                       const std::vector<AudioApp>& after) {
  const std::vector<AudioApp> stored = normalize_audio_apps(before);
  const std::vector<AudioApp> patched = normalize_audio_apps(after);
  std::vector<std::string> known;
  for (const AudioApp& app : stored) {
    if (!audio_app_is_game(app)) known.push_back(audio_app_key(app));
  }
  for (const AudioApp& app : patched) {
    if (audio_app_is_game(app)) continue;
    if (audio_target_allowed(app.exe)) continue;
    const std::string key = audio_app_key(app);
    if (std::find(known.begin(), known.end(), key) != known.end()) continue;
    const std::string reason = audio_target_inactive_reason(app.exe);
    return reason.empty() ? "This application cannot be recorded as an app."
                          : "This application cannot be added: " + reason;
  }
  return std::string();
}

// Why a saved manual slot is inactive; empty while it is an eligible route. A game slot uses the
// resolved captured program when the host knows one.
inline std::string manual_audio_app_inactive_reason(const AudioApp& app,
                                                    const std::string& resolved_exe = std::string()) {
  if (audio_app_is_game(app)) return audio_target_inactive_reason(resolved_exe);
  return audio_target_inactive_reason(app.exe);
}

inline bool manual_audio_app_inactive(const AudioApp& app,
                                      const std::string& resolved_exe = std::string()) {
  return !manual_audio_app_inactive_reason(app, resolved_exe).empty();
}

// Process-target eligibility for audio.sessions and the native manual app pickers (which filter
// their candidate programs with this same rule). Never use this on an output device's name or id:
// virtual outputs may share a mixer's name.
inline bool audio_process_choice_allowed(const std::string& exe) { return audio_target_allowed(exe); }

}  // namespace bx
