// Config/profile patch validation, recording guards and manual audio route eligibility.
// Included by engine_tests.cpp after check(), like the other *_tests.h headers; call
// test_capture_patch_policy() from main().
#pragma once

#include <string>
#include <vector>

#include "../src/engine/audio_health.h"
#include "../src/engine/audio_router.h"
#include "../src/engine/audio_routing.h"
#include "../src/engine/capture_patch_policy.h"
#include "../src/engine/config.h"
#include "../src/shared/json.h"

void test_capture_patch_policy() {
  using namespace bx;

  // Live dynamic_range validation rejects unknown strings and non-string JSON before any config
  // mutation; a missing field stays a partial patch.
  const Json no_range = Json::object();
  check(dynamic_range_patch_error(no_range).empty(), "a patch without dynamic_range is valid");
  for (const char* mode : {"sdr", "auto", "hdr"}) {
    Json patch = Json::object();
    patch.set("dynamic_range", Json(mode));
    check(dynamic_range_patch_error(patch).empty(), "exact sdr, auto and hdr patches are valid");
  }
  for (const char* invalid : {"", "SDR", "Auto", "hdr ", " hdr", "hlg", "warm", "10bit"}) {
    Json patch = Json::object();
    patch.set("dynamic_range", Json(invalid));
    check(!dynamic_range_patch_error(patch).empty(), "an invalid dynamic_range string is rejected");
  }
  for (const Json& value : {Json(1), Json(0), Json(true), Json(nullptr), Json::object(), Json::array()}) {
    Json patch = Json::object();
    patch.set("dynamic_range", value);
    const std::string error = dynamic_range_patch_error(patch);
    check(!error.empty() && error.find("sdr, auto or hdr") != std::string::npos,
          "a non-string dynamic_range is rejected before config_from_json can coerce it");
  }

  // Profile filtering keeps dynamic_range, so the same validation applies to profile patches.
  Json raw_profile = Json::object();
  raw_profile.set("dynamic_range", Json("hdr"));
  raw_profile.set("capture_fps", Json(120));
  check(dynamic_range_patch_error(profile_patch(raw_profile)).empty(),
        "a valid profile dynamic_range passes validation");
  raw_profile.set("dynamic_range", Json(3));
  check(!dynamic_range_patch_error(profile_patch(raw_profile)).empty(),
        "a non-string profile dynamic_range is rejected before profile storage or apply");

  // The existing recording guard runs first; a dynamic range change is an ordinary rebuild and
  // is allowed while only the replay buffer is active.
  const std::string recording_error = "Stop the recording first: these settings rebuild the encoder.";
  check(capture_patch_guard_error(true, false, true) == recording_error,
        "the existing recording guard still refuses encoder rebuilds");
  check(capture_patch_guard_error(false, true, true) == recording_error,
        "the existing recording guard still refuses Performance mode changes");
  check(capture_patch_guard_error(true, false, false).empty(),
        "a dynamic range change (a rebuild) is allowed while only the buffer is active");
  check(capture_patch_guard_error(true, false, true) == recording_error,
        "a dynamic range change during a manual recording is refused by the recording guard");
  check(capture_patch_guard_error(false, false, false).empty(),
        "an idle engine accepts changes");

  // Newly added blocked app identities are refused, while saved ones stay editable and removable
  // and unrelated edits or eligible lookalikes pass.
  const AudioApp discord{"Discord:class:Discord.exe", "Discord.exe", "Discord", "", 0};
  const AudioApp host{"audiodg:class:C:\\Windows\\System32\\audiodg.exe",
                      "C:\\Windows\\System32\\audiodg.exe", "Windows audio host", "", 0};
  const AudioApp sonar{"Sonar:class:SteelSeriesSonar.exe", "SteelSeriesSonar.exe", "SteelSeries Sonar", "", 0};
  const AudioApp own{"BuffrX:class:buffrx-engine.exe", "buffrx-engine.exe", "BuffrX", "", 0};
  const AudioApp lookalike{"Lookalike:class:notaudiodg.exe", "notaudiodg.exe", "Not audiodg", "", 0};
  const AudioApp sonar_lookalike{"Sonar:class:Sonar.exe", "Sonar.exe", "Sonar", "", 0};
  check(newly_added_blocked_audio_app_error({}, {}).empty(), "an empty selection adds nothing blocked");
  check(newly_added_blocked_audio_app_error({}, {discord}).empty(),
        "an allowed app can be added");
  check(newly_added_blocked_audio_app_error({}, {lookalike}).empty() &&
            newly_added_blocked_audio_app_error({}, {sonar_lookalike}).empty(),
        "eligible lookalike names can be added");
  for (const AudioApp* blocked : {&host, &sonar, &own}) {
    const std::string error = newly_added_blocked_audio_app_error({discord}, {discord, *blocked});
    check(!error.empty() && error.find(audio_target_inactive_reason(blocked->exe)) != std::string::npos,
          "adding audiodg, a virtual mixer or BuffrX's own playback is refused with its reason");
  }
  check(newly_added_blocked_audio_app_error({host}, {host}).empty(),
        "a saved blocked route can stay in place");
  AudioApp edited_host = host;
  edited_host.volume = 0.25;
  edited_host.muted = true;
  edited_host.title = "Renamed";
  check(newly_added_blocked_audio_app_error({host}, {edited_host}).empty(),
        "a saved blocked route can still be muted, faded or retitled");
  check(newly_added_blocked_audio_app_error({discord, host}, {host}).empty(),
        "a saved blocked route can be removed while others remain");
  check(newly_added_blocked_audio_app_error({host}, {}).empty(), "a saved blocked route can be removed");
  check(!newly_added_blocked_audio_app_error({host}, {host, sonar}).empty(),
        "a second newly added blocked route is refused beside a saved one");

  // Inactive reasons come from the one shared audio_router rule, including a resolved game slot.
  check(manual_audio_app_inactive_reason(discord).empty() &&
            manual_audio_app_inactive_reason(lookalike).empty(),
        "ordinary apps and lookalikes are active slots");
  check(!manual_audio_app_inactive_reason(host).empty() &&
            manual_audio_app_inactive_reason(host).find("Windows audio component") != std::string::npos &&
            !manual_audio_app_inactive_reason(sonar).empty() &&
            manual_audio_app_inactive_reason(sonar).find("SteelSeries Sonar") != std::string::npos &&
            !manual_audio_app_inactive_reason(own).empty(),
        "audiodg, routers and BuffrX's own playback have inactive reasons");
  const AudioApp game = current_game_app();
  check(!manual_audio_app_inactive(game) && !manual_audio_app_inactive(game, "game.exe"),
        "a game slot without a blocked target is active");
  check(manual_audio_app_inactive(game, "C:\\Windows\\System32\\audiodg.exe") &&
            manual_audio_app_inactive(game, "SteelSeriesSonar.exe"),
        "a Current game target that is audiodg or a mixer is inactive");

  // Audio sessions and the native manual pickers use the same process-target rule; output device
  // names are never passed through it (they may be named after a mixer or audiodg.exe). sources.windows
  // stays the full window list for video capture.
  check(!audio_process_choice_allowed("C:\\Windows\\System32\\audiodg.exe") &&
            !audio_process_choice_allowed("SteelSeriesSonar.exe") &&
            !audio_process_choice_allowed("buffrx-engine.exe") &&
            !audio_process_choice_allowed("obs-ffmpeg-mux.exe"),
        "audio sessions and manual pickers filter audiodg, routers and BuffrX's own processes");
  check(audio_process_choice_allowed("notaudiodg.exe") &&
            audio_process_choice_allowed("Sonar.exe") &&
            audio_process_choice_allowed("Discord.exe") &&
            audio_process_choice_allowed("game.exe"),
        "lookalikes and ordinary programs remain eligible manual targets");

  // Inactive saved routes are omitted from health facts: a captured game still raises missing game
  // audio, an eligible connected app prevents all_unavailable, and an eligible failure still counts.
  AudioHealthFacts missing_game;
  missing_game.apps_mode = true;
  missing_game.capture_active = true;
  missing_game.captured_game_exe = "game.exe";
  check(audio_health_problem(missing_game) == AudioProblem::game_missing,
        "with only an omitted inactive route, a captured game still reports missing audio");
  AudioHealthFacts eligible_connected = missing_game;
  eligible_connected.slots.push_back(AudioHealthSlot{false, "Discord.exe", true});
  check(audio_health_problem(eligible_connected) == AudioProblem::game_missing,
        "an eligible app that is not the game does not hide the missing-game warning");
  AudioHealthFacts eligible_good;
  eligible_good.apps_mode = true;
  eligible_good.capture_active = true;
  eligible_good.slots.push_back(AudioHealthSlot{false, "Discord.exe", true});
  check(audio_health_problem(eligible_good) == AudioProblem::none,
        "an eligible connected app has no health problem");
  AudioHealthFacts eligible_failed;
  eligible_failed.apps_mode = true;
  eligible_failed.capture_active = true;
  eligible_failed.slots.push_back(AudioHealthSlot{false, "Discord.exe", false});
  check(audio_health_problem(eligible_failed) == AudioProblem::all_unavailable,
        "an eligible app that fails still raises the all-unavailable problem");
}
