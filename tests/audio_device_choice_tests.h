// Settings > Audio's explicit output selection, lock rules, manual device refresh and shared app picker.
// Included after check() and test helpers in tests/engine_tests.cpp; call test_audio_device_choice() from main().
#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "../src/engine/audio_router.h"
#include "../src/engine/config.h"
#include "../src/engine/ui/ui_audio_math.h"
#include "../src/shared/json.h"

namespace audio_device_choice_test {

bx::Json output_device(const char* id, const char* name, bool is_default = false) {
  bx::Json device = bx::Json::object();
  device.set("id", bx::Json(id));
  device.set("name", bx::Json(name));
  device.set("default", bx::Json(is_default));
  return device;
}

bx::Json program_window(const char* exe, const char* name) {
  bx::Json window = bx::Json::object();
  window.set("id", bx::Json(exe));
  window.set("exe", bx::Json(exe));
  window.set("name", bx::Json(name));
  return window;
}

size_t index_of_id(const bx::ui::AudioOutputList& list, const std::string& id) {
  const auto found = std::find(list.ids.begin(), list.ids.end(), id);
  return found == list.ids.end() ? list.ids.size() : static_cast<size_t>(found - list.ids.begin());
}

}  // namespace audio_device_choice_test

void test_audio_device_choice() {
  using namespace bx;
  using namespace bx::ui;
  using namespace audio_device_choice_test;

  const std::string sonar_id = "{0.0.0.00000000}.{media-sonar}";
  const std::string stale_id = "{0.0.0.00000000}.{removed-media}";
  const std::string headset_a = "{0.0.0.00000000}.{headset-a}";
  const std::string headset_b = "{0.0.0.00000000}.{headset-b}";
  const std::string process_name_id = "{0.0.0.00000000}.{process-name}";
  const std::string audio_host_id = "{0.0.0.00000000}.{audio-host}";
  const std::string raw_id = "{0.0.0.00000000}.{raw-endpoint-id}";
  const std::string unnamed_id = "{0.0.0.00000000}.{unnamed}";
  const std::string flagged_default_id = "{0.0.0.00000000}.{flagged-default}";

  Json devices = Json::object();
  Json outputs = Json::array();
  outputs.push(output_device("default", "Speakers (Default)"));
  outputs.push(output_device("Default", "Default", false));
  outputs.push(output_device(flagged_default_id.c_str(), "Default Flag Speaker", true));
  outputs.push(output_device(sonar_id.c_str(), "SteelSeries Sonar - Media"));
  outputs.push(output_device(headset_a.c_str(), "USB Headset"));
  outputs.push(output_device(headset_b.c_str(), "USB Headset"));
  outputs.push(output_device(process_name_id.c_str(), "SteelSeriesSonar.exe"));
  outputs.push(output_device(audio_host_id.c_str(), "audiodg.exe"));
  outputs.push(output_device(raw_id.c_str(), raw_id.c_str()));
  outputs.push(output_device(unnamed_id.c_str(), ""));
  devices.set("outputs", outputs);
  Json inputs = Json::array();
  inputs.push(output_device("{0.0.0.00000000}.{microphone}", "Microphone"));
  devices.set("inputs", inputs);

  // The picker lists Windows default then every named output by its exact endpoint ID, including
  // duplicate display labels with stable ordinals, outputs named like blocked processes and unnamed/raw
  // labels without showing the endpoint ID. Default IDs/flag normalize to the one Windows default row.
  const AudioOutputList picker = audio_output_choices(devices, sonar_id, true);
  check(picker.selected == 0 && picker.ids.size() == picker.labels.size() &&
            picker.unavailable.size() == picker.ids.size() && !picker.ids.empty() && picker.ids[0].empty() &&
            picker.labels[0] == "Choose output device",
        "the explicit output picker starts on its placeholder");
  check(picker.ids.size() == 9 && picker.ids[1] == "default" && picker.labels[1] == kSystemDefaultDevice,
        "the output list offers Windows default first and keeps its exact default ID");
  check(index_of_id(picker, "Default") == picker.ids.size() &&
            index_of_id(picker, flagged_default_id) == picker.ids.size() &&
            std::find(picker.labels.begin(), picker.labels.end(), std::string("Default Flag Speaker")) ==
                picker.labels.end(),
        "Default string IDs and device.default entries normalize to the one Windows default row");
  check(index_of_id(picker, sonar_id) < picker.ids.size() &&
            picker.labels[index_of_id(picker, sonar_id)] == "SteelSeries Sonar - Media",
        "a named Sonar Media output is offered by its exact endpoint ID");
  check(index_of_id(picker, headset_a) < picker.ids.size() && index_of_id(picker, headset_b) < picker.ids.size() &&
            picker.labels[index_of_id(picker, headset_a)] == "USB Headset (1)" &&
            picker.labels[index_of_id(picker, headset_b)] == "USB Headset (2)" && headset_a != headset_b,
        "duplicate output names keep distinct IDs and get stable ordinal suffixes");
  const AudioOutputList picker_again = audio_output_choices(devices, sonar_id, true);
  check(picker_again.ids == picker.ids && picker_again.labels == picker.labels,
        "duplicate-name suffixes stay stable for the same device order");
  check(index_of_id(picker, process_name_id) < picker.ids.size() &&
            picker.labels[index_of_id(picker, process_name_id)] == "SteelSeriesSonar.exe" &&
            index_of_id(picker, audio_host_id) < picker.ids.size() &&
            picker.labels[index_of_id(picker, audio_host_id)] == "audiodg.exe",
        "process-target rules are never applied to output devices");
  const size_t raw_at = index_of_id(picker, raw_id);
  const size_t unnamed_at = index_of_id(picker, unnamed_id);
  check(raw_at < picker.ids.size() && unnamed_at < picker.ids.size() &&
            picker.labels[raw_at].find(raw_id) == std::string::npos && picker.labels[raw_at] == "Output device (1)" &&
            picker.labels[unnamed_at] == "Output device (2)" && picker.labels[unnamed_at].find(unnamed_id) == std::string::npos,
        "unnamed or raw-ID devices get readable labels and never show raw endpoint IDs");
  check(std::find(picker.ids.begin(), picker.ids.end(), std::string("{0.0.0.00000000}.{microphone}")) == picker.ids.end(),
        "record inputs are not offered as output devices");

  const AudioOutputList current = audio_output_choices(devices, sonar_id, false);
  check(current.selected >= 0 && static_cast<size_t>(current.selected) < current.ids.size() &&
            current.ids[static_cast<size_t>(current.selected)] == sonar_id &&
            current.labels[static_cast<size_t>(current.selected)] == "SteelSeries Sonar - Media" &&
            current.ids[0] == "default" && current.labels[0] == kSystemDefaultDevice &&
            std::none_of(current.unavailable.begin(), current.unavailable.end(), [](bool off) { return off; }),
        "the desktop output row shows the saved named device and Windows default as selectable");

  const AudioOutputList defaulted = audio_output_choices(devices, "", false);
  check(defaulted.selected >= 0 && static_cast<size_t>(defaulted.selected) < defaulted.ids.size() &&
            defaulted.ids[static_cast<size_t>(defaulted.selected)] == "default" &&
            defaulted.labels[static_cast<size_t>(defaulted.selected)] == kSystemDefaultDevice,
        "an empty saved output reads as Windows default");

  // A saved ID that is not connected stays in the list at its exact ID with a disconnected label, but is
  // unavailable as a new target in both desktop mode and the Automatic/Manual picker.
  const AudioOutputList stale = audio_output_choices(devices, stale_id, false);
  const size_t stale_selected = static_cast<size_t>(stale.selected);
  check(stale.selected >= 0 && stale_selected < stale.ids.size() && stale.ids[stale_selected] == stale_id &&
            stale.labels[stale_selected] == "Selected device (not connected)" && stale.unavailable[stale_selected] &&
            stale.ids[stale_selected] != sonar_id && stale.labels[stale_selected] != "SteelSeries Sonar - Media",
        "a disconnected saved output keeps its exact ID without fallback and is unavailable as a new target");
  const AudioOutputList stale_picker = audio_output_choices(devices, stale_id, true);
  const size_t stale_at = index_of_id(stale_picker, stale_id);
  check(stale_picker.selected == 0 && stale_at < stale_picker.ids.size() &&
            stale_picker.labels[stale_at] == "Selected device (not connected)" && stale_picker.unavailable[stale_at] &&
            !stale_picker.unavailable[0],
        "the explicit picker retains a disconnected saved output but cannot select it");

  // Intentional selection writes exactly desktop_device and audio_capture_mode=desktop, atomically.
  Json idle = Json::object();
  idle.set("recording", Json(false));
  idle.set("recording_pending", Json(false));
  idle.set("rebuilding", Json(false));
  const Json switch_patch = audio_output_choice_patch(idle, true, sonar_id);
  check(!switch_patch.is_null() && switch_patch.fields().size() == 2 && switch_patch.has("desktop_device") &&
            switch_patch.has("audio_capture_mode") && switch_patch["desktop_device"].as_string() == sonar_id &&
            switch_patch["audio_capture_mode"].as_string() == "desktop",
        "selecting an output sets its exact ID and desktop mode in one two-field patch");
  check(!switch_patch.has("desktop_enabled") && !switch_patch.has("desktop_muted") && !switch_patch.has("mic_enabled") &&
            !switch_patch.has("mic_muted") && !switch_patch.has("mic_volume") && !switch_patch.has("mic_gain_db") &&
            !switch_patch.has("desktop_volume") && !switch_patch.has("audio_tracks") && !switch_patch.has("separate_tracks") &&
            !switch_patch.has("audio_apps") && !switch_patch.has("audio_app_prefs"),
        "output selection does not patch mic, gains, mutes, tracks or app selections");

  // Actual engine config semantics: applying the patch to a real Config preserves a switched-off/muted
  // desktop, microphone, gains, retained track preferences and a saved app window with its own mute/gain.
  for (const bool desktop_enabled : {false, true}) {
    for (const bool desktop_muted : {false, true}) {
      Json stored = Json::object();
      stored.set("audio_capture_mode", Json("apps"));
      stored.set("desktop_device", Json(stale_id));
      stored.set("desktop_enabled", Json(desktop_enabled));
      stored.set("desktop_muted", Json(desktop_muted));
      stored.set("desktop_volume", Json(0.35));
      stored.set("mic_enabled", Json(true));
      stored.set("mic_muted", Json(true));
      stored.set("mic_volume", Json(0.65));
      stored.set("mic_gain_db", Json(9));
      stored.set("audio_tracks", Json(4));
      stored.set("separate_tracks", Json(true));
      Json apps = Json::array();
      Json discord = Json::object();
      discord.set("window", Json("Discord:Chrome_WidgetWin_1:Discord.exe"));
      discord.set("exe", Json("Discord.exe"));
      discord.set("title", Json("Discord"));
      discord.set("track", Json(3));
      discord.set("volume", Json(0.3));
      discord.set("muted", Json(true));
      apps.push(discord);
      stored.set("audio_apps", apps);
      Json prefs = Json::object();
      Json pref = Json::object();
      pref.set("volume", Json(0.4));
      pref.set("muted", Json(true));
      prefs.set("discord.exe", pref);
      stored.set("audio_app_prefs", prefs);

      Config before;
      config_from_json(stored, before);
      check(before.audio_capture_mode == "apps" && before.audio_apps.size() == 1 &&
                before.audio_apps[0].window == "Discord:Chrome_WidgetWin_1:Discord.exe" &&
                before.audio_apps[0].exe == "Discord.exe" && before.audio_apps[0].volume == 0.3 &&
                before.audio_apps[0].muted && before.desktop_enabled == desktop_enabled &&
                before.desktop_muted == desktop_muted,
            "setup: the saved route, mute and gain load through the engine config parser");
      Config after = before;
      config_from_json(switch_patch, after);
      check(after.audio_capture_mode == "desktop" && after.desktop_device == sonar_id &&
                after.desktop_enabled == desktop_enabled && after.desktop_muted == desktop_muted &&
                after.desktop_volume == before.desktop_volume && after.mic_enabled && after.mic_muted &&
                after.mic_volume == before.mic_volume && after.mic_gain_db == before.mic_gain_db &&
                after.audio_tracks == before.audio_tracks && after.separate_tracks == before.separate_tracks &&
                after.audio_apps.size() == 1 && after.audio_apps[0].window == before.audio_apps[0].window &&
                after.audio_apps[0].exe == before.audio_apps[0].exe &&
                after.audio_apps[0].volume == before.audio_apps[0].volume && after.audio_apps[0].muted &&
                after.audio_app_prefs.at("discord.exe").volume == 0.4 &&
                after.audio_app_prefs.at("discord.exe").muted == true,
            "engine config parsing preserves the muted switch, microphone, gains, tracks and saved app");
    }
  }

  // Segmented mode changes never silently enable desktop audio; the desktop switch is the only way to
  // turn it on. A desktop mode note does not claim one track when retained settings allow separate tracks.
  const Json auto_mode_patch = audio_mode_choice_patch(0);
  const Json apps_mode_patch = audio_mode_choice_patch(1);
  const Json desktop_mode_patch = audio_mode_choice_patch(2);
  check(auto_mode_patch["audio_capture_mode"].as_string() == "auto" && !auto_mode_patch.has("desktop_enabled") &&
            apps_mode_patch["audio_capture_mode"].as_string() == "apps" &&
            apps_mode_patch["audio_tracks"].as_int() == 3 && apps_mode_patch["separate_tracks"].as_bool(false) &&
            !apps_mode_patch.has("desktop_enabled") && desktop_mode_patch["audio_capture_mode"].as_string() == "desktop" &&
            !desktop_mode_patch.has("desktop_enabled") && !desktop_mode_patch.has("desktop_muted"),
        "switching to All sound together never silently enables or unmutes desktop audio");
  Config off_before;
  off_before.desktop_enabled = false;
  off_before.desktop_muted = true;
  Config off_after = off_before;
  config_from_json(desktop_mode_patch, off_after);
  check(off_after.audio_capture_mode == "desktop" && !off_after.desktop_enabled && off_after.desktop_muted,
        "All sound together keeps an off or muted desktop switch unchanged");
  check(audio_desktop_state_note(false, false).find("off") != std::string::npos &&
            audio_desktop_state_note(false, false).find("Record desktop sound") != std::string::npos &&
            audio_desktop_state_note(true, true).find("muted") != std::string::npos &&
            audio_desktop_state_note(false, true).find("off") != std::string::npos &&
            audio_desktop_state_note(false, true).find("muted") != std::string::npos &&
            audio_desktop_state_note(true, false).empty(),
        "the desktop switch explains disabled and muted states clearly");
  Json multi_tracks = Json::object();
  multi_tracks.set("audio_tracks", Json(4));
  multi_tracks.set("separate_tracks", Json(true));
  Json separate_alias = Json::object();
  separate_alias.set("audio_tracks", Json(1));
  separate_alias.set("separate_tracks", Json(true));
#ifdef _WIN32
  const char* const apps_note = "four apps";
#else
  const char* const apps_note = "fourteen apps";
#endif
  check(audio_mode_description(Json::object(), false, false).find("one track") != std::string::npos &&
            audio_mode_description(multi_tracks, false, false).find("one track") == std::string::npos &&
            audio_mode_description(separate_alias, false, false).find("one track") == std::string::npos &&
            audio_mode_description(Json::object(), true, false).find("discovered automatically") != std::string::npos &&
            audio_mode_description(Json::object(), false, true).find(apps_note) != std::string::npos,
        "a desktop mode note never claims one track when retained settings allow separate tracks");

  const Json stale_patch = audio_output_choice_patch(idle, true, stale_id);
  check(!stale_patch.is_null() && stale_patch["desktop_device"].as_string() == stale_id &&
            stale_patch["audio_capture_mode"].as_string() == "desktop",
        "selecting the disconnected saved output keeps its exact ID and switches mode");
  check(audio_output_choice_patch(idle, true, "").is_null(),
        "the placeholder or a cancelled picker writes no patch");

  // Recording, a pending recording start and a rebuild lock both mode changes and output pickers; a
  // disconnected engine cannot apply them either.
  Json recording = idle;
  recording.set("recording", Json(true));
  const std::string recording_reason = audio_output_choice_block_reason(recording, true);
  check(audio_output_choice_locked(recording, true) && audio_output_choice_patch(recording, true, sonar_id).is_null() &&
            recording_reason.find("recording") != std::string::npos,
        "a running recording locks mode and output selection");
  Json pending = idle;
  pending.set("recording_pending", Json(true));
  const std::string pending_reason = audio_output_choice_block_reason(pending, true);
  check(audio_output_choice_locked(pending, true) && audio_output_choice_patch(pending, true, sonar_id).is_null() &&
            pending_reason.find("recording") != std::string::npos,
        "a pending recording start locks mode and output selection");
  Json rebuilding = idle;
  rebuilding.set("rebuilding", Json(true));
  const std::string rebuilding_reason = audio_output_choice_block_reason(rebuilding, true);
  check(audio_output_choice_locked(rebuilding, true) && audio_output_choice_patch(rebuilding, true, sonar_id).is_null() &&
            rebuilding_reason.find("rebuild") != std::string::npos,
        "an encoder rebuild locks mode and output selection");
  const std::string offline_reason = audio_output_choice_block_reason(idle, false);
  check(audio_output_choice_locked(idle, false) && audio_output_choice_patch(idle, false, sonar_id).is_null() &&
            offline_reason.find("Connect") != std::string::npos,
        "a disconnected engine cannot write the mode or output choice");
  check(!audio_output_choice_locked(idle, true) && audio_output_choice_block_reason(idle, true).empty(),
        "an idle connected engine allows the mode and output choice");

  // Manual device refresh asks for a fresh list only when pressed; polling arguments stay empty.
  const Json initial_devices_args = audio_devices_request(false);
  const Json refresh_devices_args = audio_devices_request(true);
  check(initial_devices_args.fields().empty() && refresh_devices_args.fields().size() == 1 &&
            refresh_devices_args["refresh"].as_bool(false),
        "manual device refresh sends devices.list with refresh=true only when requested");

  // The shared picker helper excludes blocked process targets and BuffrX's own processes, keeps allowed
  // lookalikes, and deduplicates case-insensitively. Saved blocked choices explain why they are inactive.
  Json windows = Json::array();
  windows.push(program_window("Discord.exe", "Discord"));
  windows.push(program_window("discord.exe", "Discord duplicate"));
  windows.push(program_window("C:\\Windows\\System32\\audiodg.exe", "Windows audio host"));
  windows.push(program_window("AUDIODG.EXE", "Windows audio host"));
  windows.push(program_window("SteelSeriesSonar.exe", "SteelSeries Sonar"));
  windows.push(program_window("C:\\Program Files\\SteelSeries\\SteelSeries Sonar.exe", "SteelSeries Sonar"));
  windows.push(program_window("notaudiodg.exe", "Not audiodg"));
  windows.push(program_window("Sonar.exe", "Sonar"));
  windows.push(program_window("buffrx-engine.exe", "BuffrX"));
  windows.push(program_window("buffrx-ui.exe", "BuffrX UI"));
  windows.push(program_window("BuffrX.exe", "BuffrX launcher"));
  windows.push(program_window("notbuffrx.exe", "Not BuffrX"));
  windows.push(program_window("unknown", "Unknown"));
  windows.push(program_window("", "Empty"));
  windows.push(program_window("game.exe", "Game"));
  const std::vector<Json> choices = audio_manual_picker_choices(windows);
  std::vector<std::string> exes;
  for (const Json& choice : choices) exes.push_back(choice["exe"].as_string());
  check(exes == std::vector<std::string>({"Discord.exe", "notaudiodg.exe", "Sonar.exe", "notbuffrx.exe", "game.exe"}),
        "the shared picker filters blocked targets and own-process prefixes and deduplicates programs");

  const std::string host_reason = audio_saved_app_inactive_reason("C:\\Windows\\System32\\audiodg.exe");
  const std::string mixer_reason = audio_saved_app_inactive_reason("SteelSeriesSonar.exe");
  check(host_reason.find("Windows audio component") != std::string::npos &&
            host_reason.find("output device") != std::string::npos &&
            mixer_reason.find("SteelSeries Sonar") != std::string::npos &&
            mixer_reason.find("output device") != std::string::npos,
        "saved blocked choices have a reason naming the host or mixer and the output device alternative");
  check(audio_saved_app_inactive_reason("Discord.exe").empty() &&
            audio_saved_app_inactive_reason("notaudiodg.exe").empty() &&
            audio_target_allowed("Sonar.exe") && audio_target_allowed("game.exe") &&
            audio_target_allowed("notbuffrx.exe") && !audio_target_allowed("audiodg.exe") &&
            !audio_target_allowed("SteelSeriesSonar.exe"),
        "ordinary apps and lookalikes remain active manual targets");
}
