// The unified audio source list (config.audio_sources and status.audio.source_states): defaults, stable
// opaque IDs, copy-through array edits, source limits, the add-source menu, device pickers, routing,
// live state/warning wording and the compact mixer's grid. Included after check() in tests/engine_tests.cpp;
// call test_mixer_ui() from main().
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "../src/engine/app_paths.h"
#include "../src/engine/audio_router.h"
#include "../src/engine/config.h"
#include "../src/engine/ui/ui_audio_math.h"
#include "../src/shared/json.h"

namespace mixer_ui_test {

bx::Json source(const char* id, const char* kind, const char* name, bool enabled = true) {
  bx::Json out = bx::Json::object();
  out.set("id", bx::Json(id));
  out.set("kind", bx::Json(kind));
  out.set("name", bx::Json(name));
  out.set("enabled", bx::Json(enabled));
  out.set("unknown_hand_edited", bx::Json("kept"));
  return out;
}

bx::Json list_of(std::vector<bx::Json> items) {
  bx::Json out = bx::Json::array();
  for (bx::Json& item : items) out.push(std::move(item));
  return out;
}

bx::Json state_entry(const char* id, double level_db, const char* state, const char* warning, int track,
                     const char* problem = "") {
  bx::Json entry = bx::Json::object();
  entry.set("id", bx::Json(id));
  entry.set("level_db", bx::Json(level_db));
  entry.set("state", bx::Json(state));
  entry.set("warning", bx::Json(warning));
  entry.set("problem", bx::Json(problem));
  entry.set("track", bx::Json(track));
  return entry;
}

bx::Json audio_status_with(const bx::Json& states) {
  bx::Json audio = bx::Json::object();
  audio.set("source_states", states);
  return audio;
}

bx::Json endpoint(const char* id, const char* name, bool is_default = false) {
  bx::Json device = bx::Json::object();
  device.set("id", bx::Json(id));
  device.set("name", bx::Json(name));
  device.set("default", bx::Json(is_default));
  return device;
}

}  // namespace mixer_ui_test

void test_mixer_ui() {
  using namespace bx;
  using namespace bx::ui;
  using namespace mixer_ui_test;

  // ---- fields, defaults, clamping and display names
  Json empty = Json::object();
  check(audio_source_enabled(empty) && !audio_source_muted(empty) && audio_source_volume(empty) == 1.0 &&
            audio_source_threshold_db(empty) == kAudioSourceThresholdOff && audio_source_track(empty) == -1,
        "a source entry without controls reads as enabled, unmuted, full volume, threshold off and automatic routing");
  Json odd = Json::object();
  odd.set("volume", Json(4.0));
  odd.set("threshold_db", Json(12));
  odd.set("track", Json(1));
  check(audio_source_volume(odd) == 1.0 && audio_source_threshold_db(odd) == kAudioSourceThresholdMax &&
            audio_source_track(odd) == -1,
        "an out-of-range source volume, threshold or reserved track falls back or clamps safely");
  odd.set("volume", Json(-0.5));
  odd.set("threshold_db", Json(-120));
  odd.set("track", Json(4));
  check(audio_source_volume(odd) == 0.0 && audio_source_threshold_db(odd) == kAudioSourceThresholdMin &&
            audio_source_track(odd) == 4,
        "source controls keep their exact contract ranges (-60..0 dB, 0..1 volume, -1/0/2..6 track)");
  check(audio_source_kind_valid("output") && audio_source_kind_valid("input") && audio_source_kind_valid("app") &&
            audio_source_kind_valid("game") && audio_source_kind_valid("auto") && !audio_source_kind_valid("desktop") &&
            audio_source_is_device("output") && audio_source_is_device("input") && !audio_source_is_device("app"),
        "the five source kinds are exact and only output and input are devices");

  Json anonymous = source("s1", "app", "");
  anonymous.set("exe", Json("C:\\Games\\Discord.EXE"));
  check(audio_source_display_name(anonymous) == "Discord" &&
            audio_source_display_name(source("s2", "auto", "")) == "Automatic applications" &&
            audio_source_display_name(source("s3", "game", "")) == "Current game" &&
            audio_source_display_name(source("s4", "output", "")) == "Output device" &&
            audio_source_display_name(source("s5", "input", "")) == "Microphone" &&
            source("s6", "input", "Desk mic").has("unknown_hand_edited"),
        "source names fall back by kind and executable while a saved custom name and extra keys stay");
  Json renamed = source("s1", "input", "Desk mic");
  check(audio_source_display_name(renamed) == "Desk mic", "a named source keeps its person-chosen label");

  // ---- builders produce complete entries and the source menu carries the five exact choices
  const Json out_entry = audio_source_make_output("src-1", "{speakers}", "Speakers");
  const Json in_entry = audio_source_make_input("src-2", "{mic}", "Desk mic");
  Json window = Json::object();
  window.set("id", Json("Discord:class:Discord.exe"));
  window.set("exe", Json("Discord.exe"));
  window.set("name", Json("Discord"));
  const Json app_entry = audio_source_make_app("src-3", window);
  const Json game_entry = audio_source_make_game("src-4");
  const Json auto_entry = audio_source_make_auto("src-5");
  const auto complete = [](const Json& entry) {
    return entry.is_object() && entry["id"].is_string() && entry["kind"].is_string() && entry["device_id"].is_string() &&
           entry["exe"].is_string() && entry["window"].is_string() && entry["name"].is_string() &&
           entry["enabled"].as_bool(false) && !entry["muted"].as_bool(true) &&
           entry["volume"].as_double(0.0) == 1.0 && entry["threshold_db"].as_int() == -60 &&
           entry["track"].as_int() == -1;
  };
  check(complete(out_entry) && out_entry["kind"].as_string() == "output" &&
            out_entry["device_id"].as_string() == "{speakers}" && out_entry["name"].as_string() == "Speakers" &&
            out_entry["exe"].as_string().empty() && out_entry["window"].as_string().empty(),
        "an output source entry carries every contract field with the defaults");
  check(complete(in_entry) && in_entry["kind"].as_string() == "input" && in_entry["device_id"].as_string() == "{mic}" &&
            in_entry["name"].as_string() == "Desk mic",
        "an input source entry starts enabled at automatic routing with threshold off");
  check(complete(app_entry) && app_entry["kind"].as_string() == "app" && app_entry["exe"].as_string() == "Discord.exe" &&
            app_entry["window"].as_string() == "Discord:class:Discord.exe" && app_entry["name"].as_string() == "Discord",
        "an application source carries the safe picked window, executable and title");
  check(complete(game_entry) && game_entry["kind"].as_string() == "game" &&
            game_entry["name"].as_string() == "Current game" && game_entry["device_id"].as_string().empty() &&
            complete(auto_entry) && auto_entry["kind"].as_string() == "auto" &&
            auto_entry["name"].as_string() == "Automatic applications",
        "Current game and Automatic applications sources carry complete defaults");
  check(audio_source_menu_kinds() ==
            std::vector<std::string>({"output", "input", "app", "game", "auto"}) &&
            audio_source_kind_label("output") == "Output device" && audio_source_kind_label("input") == "Input device" &&
            audio_source_kind_label("app") == "Application" && audio_source_kind_label("game") == "Current game" &&
            audio_source_kind_label("auto") == "Automatic applications",
        "the source menu offers Output device, Input device, Application, Current game and Automatic applications");
  window.set("name", Json(""));
  check(audio_source_make_app("src-6", window)["name"].as_string() == "Discord",
        "a picked app without a window title still gets its program name");

  // ---- stable unique opaque IDs, copy-through edits via the latest list
  Json existing = list_of({source("custom-id", "output", "Speakers"), source("src-7", "input", "Mic")});
  std::string minted = audio_source_mint_id(existing);
  check(minted == "src-8" && std::string("src-8").find("Speakers") == std::string::npos &&
            std::string("src-8").find("Mic") == std::string::npos,
        "a new source ID is unique, opaque and never carries a device, executable or name");
  existing = list_of({source("other", "output", "Speakers")});
  check(audio_source_mint_id(existing) == "src-1" && audio_source_mint_id(existing) != "other",
        "opaque source IDs start from the next free source number, independent of private labels");
  const Json with_new = audio_sources_with_entry(existing, out_entry);
  check(with_new.items().size() == 2 && with_new.items()[0]["id"].as_string() == "other" &&
            with_new.items()[0]["unknown_hand_edited"].as_string() == "kept" &&
            with_new.items()[1]["id"].as_string() == "src-1",
        "adding a source appends it and preserves every earlier entry and unknown key");

  Json list = list_of({source("src-2", "output", "Speakers"), source("src-1", "input", "Mic"),
                       source("src-3", "app", "Discord")});
  list.items()[0].set("device_id", Json("{speakers}"));
  list.items()[0].set("track", Json(3));
  list.items()[2].set("exe", Json("Discord.exe"));
  list.items()[2].set("window", Json("Discord:class:Discord.exe"));
  list.items()[2].set("volume", Json(0.35));
  const Json modified = audio_sources_with_field(list, "src-3", "volume", Json(0.5));
  check(modified.items().size() == 3 && modified.items()[2]["id"].as_string() == "src-3" &&
            modified.items()[2]["volume"].as_double(0.0) == 0.5 &&
            modified.items()[2]["exe"].as_string() == "Discord.exe" &&
            modified.items()[2]["window"].as_string() == "Discord:class:Discord.exe" &&
            modified.items()[2]["unknown_hand_edited"].as_string() == "kept" &&
            modified.items()[0]["device_id"].as_string() == "{speakers}" &&
            modified.items()[0]["track"].as_int() == 3,
        "editing one field finds the source by ID and preserves every other field and entry");
  Json fields = Json::object();
  fields.set("exe", Json("Firefox.exe"));
  fields.set("window", Json("Firefox:class:firefox.exe"));
  fields.set("name", Json("Firefox"));
  const Json changed_app = audio_sources_with_fields(list, "src-3", fields);
  check(changed_app.items()[2]["id"].as_string() == "src-3" && changed_app.items()[2]["exe"].as_string() == "Firefox.exe" &&
            changed_app.items()[2]["volume"].as_double(0.0) == 0.35 &&
            changed_app.items()[2]["unknown_hand_edited"].as_string() == "kept",
        "changing an application keeps its stable ID, gain, mute and extra keys");
  const Json removed = audio_sources_without(list, "src-1");
  check(removed.items().size() == 2 && removed.items()[0]["id"].as_string() == "src-2" &&
            removed.items()[1]["id"].as_string() == "src-3" &&
            removed.items()[1]["unknown_hand_edited"].as_string() == "kept",
        "removing a source by ID keeps the other entries, their order and every field");
  check(audio_sources_without(list, "missing").items().size() == 3 &&
            audio_sources_with_field(list, "missing", "muted", Json(true)).items().size() == 3,
        "an unknown source ID changes nothing");
  const Json patch = audio_sources_patch(modified);
  check(patch.fields().size() == 1 && patch.has("audio_sources") &&
            patch["audio_sources"].items().size() == 3 &&
            patch["audio_sources"].items()[2]["id"].as_string() == "src-3",
        "the camera-ready patch carries only the audio_sources array");

  // ---- limits follow the backend: 12 output/input devices, 4 enabled app/game, one game, one auto
  Json twelve_devices = Json::array();
  for (int i = 0; i < 12; ++i) {
    const std::string kind = i < 6 ? "output" : "input";
    const std::string device = i < 6 ? "{speaker-" + std::to_string(i) + "}" : "{mic-" + std::to_string(i) + "}";
    Json device_source = source(("src-" + std::to_string(i + 1)).c_str(), kind.c_str(), "Device");
    device_source.set("device_id", Json(device));
    twelve_devices.push(device_source);
  }
  check(audio_source_device_count(twelve_devices) == 12 && !audio_source_add_block_reason(twelve_devices, "input").empty() &&
            !audio_source_add_block_reason(twelve_devices, "output").empty() &&
            audio_source_add_block_reason(twelve_devices, "app").empty() &&
            audio_source_add_block_reason(twelve_devices, "game").empty() &&
            audio_source_add_block_reason(twelve_devices, "auto").empty() && audio_sources_any_addable(twelve_devices),
        "twelve output/input devices fill the device limit while other kinds still fit");
  check(audio_sources_with_entry(twelve_devices, audio_source_make_auto("src-99")).items().size() == 13,
        "there is no hard twelve-entry total cutoff for the source array");
  Json eleven_devices = twelve_devices;
  eleven_devices.items().pop_back();
  check(audio_source_add_block_reason(eleven_devices, "input").empty() &&
            !audio_source_add_block_reason(eleven_devices, "").empty(),
        "eleven devices still have room and an unknown kind never passes the menu limit");

  Json manual = Json::array();
#ifdef _WIN32
  const size_t manual_cap = 4;
#else
  const size_t manual_cap = 14;
#endif
  for (size_t i = 0; i < manual_cap; ++i) {
    Json entry = audio_source_make_app(("src-" + std::to_string(i + 1)).c_str(), window);
    entry.set("exe", Json("App" + std::to_string(i + 1) + ".exe"));
    manual.push(entry);
  }
  const auto capped = [](const std::string& reason) {
    return reason.find(std::string(bx::kAudioRouteLimitWord) + " app and game sources can be active") != std::string::npos;
  };
  check(audio_source_manual_active(manual) == manual_cap && capped(audio_source_add_block_reason(manual, "app")) &&
            capped(audio_source_add_block_reason(manual, "game")) &&
            audio_source_add_block_reason(manual, "output").empty(),
        "a full set of active manual app/game sources stops another app or game while devices still fit");
  manual.items()[0].set("enabled", Json(false));
  check(audio_source_manual_active(manual) == manual_cap - 1 && audio_source_add_block_reason(manual, "app").empty() &&
            audio_source_enable_block_reason(manual, "src-1").empty(),
        "disabling a manual app or game frees its active slot for another");
  Json manual_with_fifth = manual;
  manual_with_fifth.items()[0].set("enabled", Json(true));
  const std::string extra_id = "src-" + std::to_string(manual_cap + 1);
  Json fifth = audio_source_make_app(extra_id.c_str(), window);
  fifth.set("exe", Json("Extra.exe"));
  fifth.set("enabled", Json(false));
  manual_with_fifth.push(fifth);
  check(audio_source_manual_active(manual_with_fifth) == manual_cap &&
            audio_source_enable_block_reason(manual_with_fifth, "src-1").empty() &&
            capped(audio_source_enable_block_reason(manual_with_fifth, extra_id)),
        "enabling a disabled app/game source past the cap is refused while the cap is active");
  check(audio_source_add_block_reason(twelve_devices, "auto").empty() &&
            audio_source_add_block_reason(list_of({source("src-1", "output", "Speakers")}), "auto").empty(),
        "twelve devices still leave room for Automatic applications");
  const Json with_auto = list_of({source("src-1", "auto", "Automatic applications")});
  check(!audio_source_add_block_reason(with_auto, "auto").empty(),
        "only one Automatic applications source can be added");
  Json auto_off = with_auto;
  auto_off.items()[0].set("enabled", Json(false));
  check(!audio_source_add_block_reason(auto_off, "auto").empty(),
        "disabling Automatic applications does not let a second automatic source join the list");

  Json disabled_migrated = twelve_devices;
  for (int i = 0; i < 6; ++i) {
    Json old = audio_source_make_app(("old-" + std::to_string(i + 1)).c_str(), window);
    old.set("exe", Json(("Old" + std::to_string(i + 1) + ".exe").c_str()));
    old.set("enabled", Json(false));
    disabled_migrated.push(old);
  }
  check(disabled_migrated.items().size() == 18 && audio_source_device_count(disabled_migrated) == 12 &&
            !audio_source_add_block_reason(disabled_migrated, "output").empty() &&
            audio_source_add_block_reason(disabled_migrated, "app").empty(),
        "migrated disabled app/game entries stay beyond the active limit without hiding the device limit");
  Json device_off = twelve_devices;
  device_off.items()[0].set("enabled", Json(false));
  check(audio_source_device_count(device_off) == 12 && !audio_source_add_block_reason(device_off, "output").empty(),
        "disabled device entries still count toward the twelve output/input devices");
  const Json after_remove = audio_sources_without(twelve_devices, "src-1");
  check(audio_source_device_count(after_remove) == 11 && audio_source_add_block_reason(after_remove, "output").empty(),
        "removing a device frees its device slot for another or the same endpoint");

  Json game_off = list_of({source("src-g", "game", "Current game", false)});
  check(!audio_source_add_block_reason(game_off, "game").empty() &&
            audio_source_enable_block_reason(game_off, "src-g").empty(),
        "one current game blocks adding another even while disabled, and that saved game can still be enabled");
  Json two_games = game_off;
  two_games.push(source("src-g2", "game", "Current game", false));
  check(!audio_source_enable_block_reason(two_games, "src-g").empty() &&
            !audio_source_enable_block_reason(two_games, "src-g2").empty(),
        "enabling either of two saved game sources is refused");

  // ---- blocked legacy routes stay off and duplicate endpoints/programs cannot be added
  Json legacy_blocked = list_of({source("src-b", "app", "Blocked", false)});
  legacy_blocked.items()[0].set("legacy_blocked", Json(true));
  legacy_blocked.items()[0].set("exe", Json("voicemeeter.exe"));
  check(audio_source_legacy_blocked(legacy_blocked.items()[0]) &&
            !audio_source_enable_block_reason(legacy_blocked, "src-b").empty(),
        "a legacy_blocked source can never be enabled");
  const AudioSourceState blocked_state =
      audio_source_state_for(audio_status_with(Json::array()), legacy_blocked.items()[0]);
  check(blocked_state.state == "off" && blocked_state.warning.find("cannot be enabled") != std::string::npos,
        "a blocked legacy source reads Off with a warning that it cannot be enabled");
  check(audio_source_needs_attention(blocked_state) &&
            audio_source_state_line(blocked_state).find("cannot be enabled") != std::string::npos,
        "a blocked legacy source is a problem its own line names");

  Json endpoints = list_of({source("out-1", "output", "Speakers"), source("out-2", "output", "Headset"),
                            source("in-1", "input", "Mic")});
  endpoints.items()[0].set("device_id", Json(""));
  endpoints.items()[1].set("device_id", Json("{Headset}"));
  endpoints.items()[2].set("device_id", Json("Default"));
  check(!audio_source_add_block_reason(endpoints, "output", "").empty() &&
            !audio_source_add_block_reason(endpoints, "output", "default").empty() &&
            !audio_source_add_block_reason(endpoints, "output", " DEFAULT ").empty() &&
            !audio_source_add_block_reason(endpoints, "output", "{headset}").empty() &&
            !audio_source_add_block_reason(endpoints, "input", "").empty() &&
            audio_source_add_block_reason(endpoints, "output", "{other-output}").empty() &&
            audio_source_add_block_reason(endpoints, "input", "{other-mic}").empty(),
        "duplicate device endpoints are refused case-insensitively, empty counts as default per direction");

  Json apps = list_of({source("app-1", "app", "Discord")});
  apps.items()[0].set("exe", Json("C:\\Games\\Discord.EXE"));
  apps.items()[0].set("enabled", Json(false));
  check(!audio_source_add_block_reason(apps, "app", "discord.exe").empty() &&
            !audio_source_add_block_reason(apps, "app", "D:\\Other\\DISCORD.EXE").empty() &&
            audio_source_add_block_reason(apps, "app", "firefox.exe").empty(),
        "duplicate application programs are refused by executable name even while disabled");

  // ---- endpoint pickers: output unchanged, input follows the same exact-ID and availability rules
  Json devices = Json::object();
  Json outputs = Json::array();
  outputs.push(endpoint("default", "Speakers (Default)"));
  outputs.push(endpoint("Default", "Default", false));
  outputs.push(endpoint("{speakers}", "USB Headset"));
  outputs.push(endpoint("{speakers-b}", "USB Headset"));
  outputs.push(endpoint("{raw}", "{raw}"));
  devices.set("outputs", outputs);
  Json inputs = Json::array();
  inputs.push(endpoint("default", "Microphone (Default)"));
  inputs.push(endpoint("Default", "Default", false));
  inputs.push(endpoint("{mic}", "Desk Microphone"));
  inputs.push(endpoint("{mic-b}", "Desk Microphone"));
  inputs.push(endpoint("{raw-mic}", "{raw-mic}"));
  devices.set("inputs", inputs);
  const AudioOutputList out_choices = audio_output_choices(devices, "{speakers}", false);
  check(out_choices.ids.size() >= 4 && out_choices.labels[out_choices.selected] == "USB Headset (1)",
        "the existing output picker keeps duplicate labels, exact IDs and default normalization");
  const AudioOutputList in_choices = audio_input_choices(devices, "", false);
  check(in_choices.selected >= 0 && in_choices.ids[static_cast<size_t>(in_choices.selected)] == "default" &&
            in_choices.labels[static_cast<size_t>(in_choices.selected)] == kSystemDefaultDevice &&
            std::find(in_choices.ids.begin(), in_choices.ids.end(), std::string("{mic}")) != in_choices.ids.end() &&
            std::find(in_choices.labels.begin(), in_choices.labels.end(), std::string("Desk Microphone (1)")) !=
                in_choices.labels.end() &&
            std::find(in_choices.labels.begin(), in_choices.labels.end(), std::string("Input device")) !=
                in_choices.labels.end(),
        "the input picker mirrors the output picker: Windows default, exact IDs, duplicate ordinals and readable raw labels");
  const AudioOutputList choose_out = audio_output_choices(devices, "", true);
  const AudioOutputList choose_in = audio_input_choices(devices, "", true);
  check(choose_out.selected == 0 && choose_out.labels[0] == kAudioOutputChoose && choose_in.selected == 0 &&
            choose_in.labels[0] == kAudioInputChoose && choose_in.ids[0].empty(),
        "choosing an output or input endpoint starts on its explicit placeholder");
  const AudioOutputList stale_in = audio_input_choices(devices, "{gone}", false);
  check(stale_in.selected >= 0 && stale_in.ids[static_cast<size_t>(stale_in.selected)] == "{gone}" &&
            stale_in.labels[static_cast<size_t>(stale_in.selected)] == kAudioOutputDisconnected &&
            stale_in.unavailable[static_cast<size_t>(stale_in.selected)],
        "a saved disconnected input endpoint stays visible by exact ID but unavailable as a new target");

  // ---- structural lock and live source states/warnings
  Json idle_status = Json::object();
  idle_status.set("recording", Json(false));
  idle_status.set("recording_pending", Json(false));
  idle_status.set("rebuilding", Json(false));
  check(audio_sources_change_block_reason(idle_status, true).empty() &&
            !audio_sources_change_block_reason(idle_status, false).empty(),
        "an idle connected engine allows source structure edits and a disconnected one does not");
  Json recording_status = idle_status;
  recording_status.set("recording", Json(true));
  const std::string recording_reason = audio_sources_change_block_reason(recording_status, true);
  check(recording_reason.find("recording") != std::string::npos, "a running recording blocks source structure edits");

  Json state_list = Json::array();
  state_list.push(state_entry("src-1", -6.0, "recording", "", 3));
  state_list.push(state_entry("src-2", -60.0, "muted", "", 0));
  state_list.push(state_entry("src-3", -12.0, "failed", "Device busy", 2, "Device busy"));
  state_list.push(state_entry("src-5", -60.0, "waiting", "Not connected. Shares track 2.", 0, "Not connected."));
  state_list.push(state_entry("src-4", -3.0, "waiting", "Waiting for sound", 0));
  const Json audio_status = audio_status_with(state_list);
  const AudioSourceState rec = audio_source_state_for(audio_status, source("src-1", "output", "Speakers"));
  const AudioSourceState muted_state = audio_source_state_for(audio_status, source("src-2", "input", "Mic"));
  const AudioSourceState failed_state = audio_source_state_for(audio_status, source("src-3", "app", "Discord"));
  const AudioSourceState waiting_state = audio_source_state_for(audio_status, source("src-4", "auto", "Auto"));
  const AudioSourceState missing_state = audio_source_state_for(audio_status, source("src-9", "input", "Other"));
  check(rec.state == "recording" && rec.track == 3 && rec.warning.empty() &&
            muted_state.state == "muted" && muted_state.level_db == -60.0 &&
            failed_state.state == "failed" && failed_state.warning == "Device busy" && failed_state.track == 2 &&
            waiting_state.state == "waiting" && waiting_state.warning == "Waiting for sound" &&
            missing_state.state == "waiting" && missing_state.track == 0,
        "each source reads its own live state, level, warning and actual track by ID");
  Json disabled_source = source("src-1", "input", "Mic", false);
  const AudioSourceState derived = audio_source_state_for(audio_status_with(Json::array()), disabled_source);
  check(derived.state == "off", "a disabled source with no live report reads as Off instead of Waiting");
  check(audio_source_state_for(audio_status, source("src-3", "app", "Discord", false)).state == "off",
        "a source switched off reads Off even while the last report still says it failed");
  check(std::string(audio_source_state_label(audio_source_state_kind("off"))) == "Off" &&
            std::string(audio_source_state_label(audio_source_state_kind("muted"))) == "Muted" &&
            std::string(audio_source_state_label(audio_source_state_kind("waiting"))) == "Waiting" &&
            std::string(audio_source_state_label(audio_source_state_kind("failed"))) == "Failed" &&
            std::string(audio_source_state_label(audio_source_state_kind("recording"))) == "Recording" &&
            std::string(audio_source_state_label(audio_source_state_kind("ready"))) == "Ready" &&
            audio_source_state_kind("unexpected") == SourceState::waiting,
        "the six live state words match the contract and an unknown state reads calmly as Waiting");
  const AudioSourceState unplugged = audio_source_state_for(audio_status, source("src-5", "output", "Headset"));
  check(audio_source_state_line(rec) == "Recording" &&
            audio_source_state_line(failed_state).find("Device busy") != std::string::npos &&
            audio_source_state_line(muted_state) == "Muted" && audio_source_state_line(waiting_state) == "Waiting" &&
            audio_source_state_line(unplugged).find("Not connected") != std::string::npos &&
            audio_source_state_line(unplugged).find("Shares") == std::string::npos,
        "a source line is its state word plus a problem, never the track or a routing note");
  check(!audio_source_needs_attention(rec) && !audio_source_needs_attention(waiting_state) &&
            audio_source_needs_attention(failed_state) && audio_source_needs_attention(unplugged),
        "only a failed capture or a reported problem asks for attention; a routing note does not");
  check(audio_source_level_from_db(0.0) == 1.0f &&
            std::fabs(audio_source_level_from_db(-6.0) - 0.501187f) < 0.001f &&
            audio_source_level_from_db(-60.0) == 0.0f && audio_source_level_from_db(-120.0) == 0.0f &&
            audio_source_level_from_db(std::nan("")) == 0.0f && audio_source_level_from_db(9.0) == 1.0f,
        "live dBFS levels convert to 0..1 meter cells with a -60 dB floor and safe clamps");

  const Json warn_sources = list_of({source("src-1", "output", "Speakers"), source("src-2", "input", "Mic"),
                                     source("src-3", "app", "Discord"), source("src-4", "auto", "Auto")});

  // ---- routing choices, truthful track text and the two explanations
  const std::vector<std::string> route_labels = audio_source_routing_choices();
  const std::vector<int> route_values = audio_source_routing_values();
#ifdef _WIN32
  const size_t route_count = 7;
#else
  const size_t route_count = 17;
#endif
  for (size_t i = 2; i < route_values.size(); ++i) {
    check(route_labels[i] == "Track " + std::to_string(i) && route_values[i] == static_cast<int>(i),
          "every track choice names its own contract value");
  }
  check(route_labels.size() == route_count && route_values.size() == route_count &&
            route_labels[0] == "Automatic" && route_values[0] == -1 && route_labels[1] == "Mix only" &&
            route_values[1] == 0 && route_labels[2] == "Track 2" && route_values[2] == 2 &&
            route_labels[6] == "Track 6" && route_values[6] == 6,
        "the routing dropdown offers Automatic, Mix only and tracks 2 through the last with the exact contract values");
  for (size_t i = 0; i < route_values.size(); ++i) {
    check(audio_source_track_index(route_values[i]) == static_cast<int>(i) &&
              audio_source_track_value(static_cast<int>(i)) == route_values[i],
          "every routing choice round trips between its contract value and dropdown index");
  }
  check(audio_source_track_index(1) == 0 && audio_source_track_index(99) == 0 &&
            audio_source_track_value(-4) == -1 && audio_source_track_value(99) == -1,
        "an invalid routing value falls safely to Automatic");
  check(audio_source_track_status(0) == "Shared track" && audio_source_track_status(3) == "Track 3" &&
            audio_source_track_status(99) == "Shared track" && audio_source_track_status(-1) == "Shared track",
        "the actual track says Shared track for 0 and its exact isolated number for 2..6");
  check(audio_source_threshold_text(-60) == "Off" && audio_source_threshold_text(-24) == "-24 dB" &&
            audio_source_threshold_text(5) == "0 dB",
        "the microphone threshold reads Off at -60 dB and in dB otherwise");
  check(audio_gain_steps(0).size() == 7 && audio_gain_steps(10).size() == 8 && audio_gain_text(0) == "Off" &&
            audio_gain_text(6) == "Low" && audio_gain_text(12) == "High" && audio_gain_text(18) == "Max" &&
            audio_gain_text(-6) == "Custom" && audio_gain_text(10) == "Custom",
        "the boost slider offers Off to Max in 3 dB steps, in words, and keeps any other stored value as Custom");
  check(audio_noise_steps(-60).size() == 8 && audio_noise_steps(-60)[0] == -60 && audio_noise_steps(-24).size() == 9 &&
            audio_noise_text(-60) == "Off" && audio_noise_text(-48) == "Low" && audio_noise_text(-38) == "Medium" &&
            audio_noise_text(-28) == "High" && audio_noise_text(-22) == "Very high" && audio_noise_text(-24) == "Custom",
        "the noise cut reads Off to Very high in eight steps, and keeps any other stored value as Custom");
  Json auto_route = source("src-1", "app", "Discord");
  auto_route.set("track", Json(-1));
  const std::string auto_line = audio_source_routing_line(auto_route, rec);
  check(auto_line.find("Automatic") != std::string::npos && auto_line.find("Track 3") != std::string::npos,
        "automatic routing reports the actual isolated track the engine assigned");
  Json mix_route = source("src-2", "app", "Discord");
  mix_route.set("track", Json(0));
  const std::string mix_line = audio_source_routing_line(mix_route, muted_state);
  check(mix_line.find("Mix only") != std::string::npos && mix_line.find("main mix") != std::string::npos,
        "Mix only says the source is recorded only in the main mix");
  Json fixed_route = source("src-3", "input", "Mic");
  fixed_route.set("track", Json(4));
  const std::string fixed_line = audio_source_routing_line(fixed_route, rec);
  check(fixed_line.find("Track 4") != std::string::npos && fixed_line.find("Track 3") != std::string::npos &&
            fixed_line.find("Shared track") == std::string::npos,
        "an explicit routing line names both the requested track and the actual routed track");

  Json output_on = source("out", "output", "Speakers");
  output_on.set("device_id", Json("default"));
  const Json output_sources = list_of({output_on, auto_route});
  AudioSourceState isolated = rec;
  const std::string output_app_line = audio_source_routing_line(auto_route, isolated, output_sources);
  check(output_app_line.find("kept out of the combined track") != std::string::npos &&
            output_app_line.find("output may still play") != std::string::npos &&
            output_app_line.find("program mute or exclusion") != std::string::npos,
        "with an output enabled, an app route is kept out of the combined track and says the endpoint still plays it");

  Json auto_group = source("auto", "auto", "Automatic applications");
  auto_group.set("track", Json(4));
  check(!audio_source_routing_supported(auto_group) && audio_source_routing_supported(auto_route),
        "the Automatic applications group has no fixed-track routing choice");
  AudioSourceState auto_group_state = waiting_state;
  auto_group_state.track = 0;
  const std::string auto_group_line = audio_source_routing_line(auto_group, auto_group_state, output_sources);
  check(auto_group_line.find("4 dynamic lanes") != std::string::npos &&
            auto_group_line.find("tracks 3-6") != std::string::npos &&
            auto_group_line.find("kept out of the combined track") != std::string::npos &&
            auto_group_line.find("output may still play") != std::string::npos &&
            auto_group_line.find("program mute or exclusion") != std::string::npos,
        "the Automatic applications group describes its four dynamic lanes and the output-device exception");
  check(audio_source_state_line(auto_group_state) == "Waiting",
        "the Automatic applications state line is its state, with the lane detail left to Advanced");

  const std::string mix_block = audio_source_mix_only_block_reason(output_sources, mix_route);
  const std::vector<bool> route_unavailable = audio_source_routing_unavailable(output_sources, mix_route);
  check(!mix_block.empty() && route_unavailable[static_cast<size_t>(audio_source_track_index(0))] &&
            !route_unavailable[static_cast<size_t>(audio_source_track_index(-1))],
        "Mix only is unavailable for an app route while an output device is enabled");
  const std::string inactive_mix_line = audio_source_routing_line(mix_route, waiting_state, output_sources);
  check(inactive_mix_line.find("inactive") != std::string::npos &&
            inactive_mix_line.find("output device") != std::string::npos &&
            inactive_mix_line.find("output may still play") != std::string::npos,
        "a saved mix-only app route with an enabled output explains that it is inactive and still audible on the endpoint");
  Json output_off = output_on;
  output_off.set("enabled", Json(false));
  const Json output_off_sources = list_of({output_off, mix_route});
  check(audio_source_mix_only_block_reason(output_off_sources, mix_route).empty() &&
            !audio_source_routing_unavailable(output_off_sources, mix_route)[static_cast<size_t>(audio_source_track_index(0))],
        "Mix only is available again when the playback output is disabled");

  {
    const Json mixed = list_of({source("o", "output", "Desktop"), source("m1", "input", "Mic"),
                                source("a", "auto", "Auto"), source("m2", "input", "Interface")});
    const std::vector<const Json*> order = audio_sources_voice_first(mixed);
    check(order.size() == 4 && audio_source_id(*order[0]) == "m1" && audio_source_id(*order[1]) == "m2" &&
              audio_source_id(*order[2]) == "o" && audio_source_id(*order[3]) == "a",
          "microphones are drawn first, each group keeping its saved order");
    check(audio_source_is_legacy_mic(mixed, "m1") && !audio_source_is_legacy_mic(mixed, "m2") &&
              !audio_source_is_legacy_mic(mixed, "o") && !audio_source_is_legacy_mic(mixed, "unknown"),
          "only the first input source is the legacy microphone");
  }
  const std::string tracks_note = audio_tracks_note();
#ifdef _WIN32
  const char* const track_range = "2-6";
#else
  const char* const track_range = "2-16";
#endif
  check(tracks_note.find("Track 1") != std::string::npos && tracks_note.find(track_range) != std::string::npos &&
            tracks_note.size() < 120,
        "Advanced explains tracks in one short sentence");
  check(audio_sources_has_kind(warn_sources, "app") && audio_sources_has_kind(warn_sources, "auto") &&
            !audio_sources_has_kind(list_of({source("src-1", "output", "Speakers"), source("src-2", "input", "Mic")}),
                                     "app"),
        "kind lookup reports which sources need program activity sessions");

  // ---- compact mixer strip layout wraps at compact widths rather than squeezing or overflowing
  check(audio_mixer_columns(0, 5) == 1 && audio_mixer_columns(3, 5) == 3 && audio_mixer_columns(7, 5) == 5 &&
            audio_mixer_columns(12, 5) == 5 && audio_mixer_columns(7, 0) == 1,
        "the expanded mixer keeps its compact strip width and uses at most five columns");
  check(audio_mixer_rows(0, 5) == 0 && audio_mixer_rows(1, 5) == 1 && audio_mixer_rows(5, 5) == 1 &&
            audio_mixer_rows(6, 5) == 2 && audio_mixer_rows(12, 5) == 3,
        "six to twelve sources wrap into additional mixer rows instead of overflowing the popup");
  check(audio_sources_of(Json::object()).items().empty() && audio_sources_of(Json::object()).is_array(),
        "a config without audio_sources reads as an empty source list, never a crash");
  check(audio_source_enable_block_reason(list_of({source("desktop-1", "desktop", "Desktop", false)}), "desktop-1").empty(),
        "the Desktop group source can be turned back on, unlike an unknown source kind");

  // ---- group layout: preference patches are per key and keep every other key
  const auto group_pref = [](const char* place, bool excluded, double volume, bool muted, bool pinned) {
    Json entry = Json::object();
    entry.set("place", Json(place));
    entry.set("excluded", Json(excluded));
    entry.set("volume", Json(volume));
    entry.set("muted", Json(muted));
    entry.set("pinned", Json(pinned));
    return entry;
  };
  Json group_prefs = Json::object();
  group_prefs.set("firefox.exe", group_pref("own", false, 0.5, true, false));
  group_prefs.set("discord.exe", group_pref("desktop", false, 1.0, false, true));
  group_prefs.set("chrome.exe", group_pref("", true, 0.75, false, false));
  const Json move_out = audio_move_out_patch(group_prefs, "discord.exe", false);
#ifdef _WIN32
  check(audio_own_holder(group_prefs, "discord.exe") == "firefox" && audio_own_holder(group_prefs, "firefox.exe").empty(),
        "the own-track holder names the other app on track 5 and is empty for the holder itself");
  check(move_out.fields().size() == 1 && move_out.has("audio_app_prefs") &&
            move_out["audio_app_prefs"].fields().size() == 2 &&
            move_out["audio_app_prefs"]["discord.exe"]["place"].as_string() == "own" &&
            move_out["audio_app_prefs"]["firefox.exe"]["place"].as_string().empty() &&
            !move_out["audio_app_prefs"].has("chrome.exe") &&
            !move_out["audio_app_prefs"]["discord.exe"].has("pinned"),
        "moving an app to its own track sets its place and clears the other own-track app in the same patch");
#else
  check(audio_own_holder(group_prefs, "discord.exe").empty() && audio_own_holder(group_prefs, "firefox.exe").empty(),
        "Linux keeps several apps apart, so no app holds the own track against another");
  check(move_out.fields().size() == 1 && move_out.has("audio_app_prefs") &&
            move_out["audio_app_prefs"].fields().size() == 1 &&
            move_out["audio_app_prefs"]["discord.exe"]["place"].as_string() == "own" &&
            !move_out["audio_app_prefs"].has("firefox.exe") && !move_out["audio_app_prefs"].has("chrome.exe") &&
            !move_out["audio_app_prefs"]["discord.exe"].has("pinned"),
        "moving an app to its own track sets only its place and leaves the other own-track app where it is");
#endif
  Json merged = group_prefs;
  for (const auto& field : move_out["audio_app_prefs"].fields())
    merged = audio_prefs_merged(merged, field.first, field.second);
#ifdef _WIN32
  const char* const firefox_place = "";
#else
  const char* const firefox_place = "own";
#endif
  check(merged["discord.exe"]["place"].as_string() == "own" &&
            merged["discord.exe"]["pinned"].as_bool(false) &&
            merged["firefox.exe"]["place"].as_string() == firefox_place &&
            merged["firefox.exe"]["volume"].as_double(0.0) == 0.5 &&
            merged["firefox.exe"]["muted"].as_bool(false) &&
            merged["chrome.exe"]["excluded"].as_bool(false) &&
            merged["chrome.exe"]["volume"].as_double(0.0) == 0.75,
        "merging a move-out patch changes only the targeted keys and leaves every other key and field");
  const Json move_out_alone = audio_move_out_patch(group_prefs, "chrome.exe", false);
#ifdef _WIN32
  check(move_out_alone["audio_app_prefs"].fields().size() == 2 &&
            move_out_alone["audio_app_prefs"]["chrome.exe"]["place"].as_string() == "own" &&
            move_out_alone["audio_app_prefs"]["firefox.exe"]["place"].as_string().empty() &&
            !move_out_alone["audio_app_prefs"].has("discord.exe"),
        "moving an app out while another has place own carries the clear beside it");
#else
  check(move_out_alone["audio_app_prefs"].fields().size() == 1 &&
            move_out_alone["audio_app_prefs"]["chrome.exe"]["place"].as_string() == "own" &&
            !move_out_alone["audio_app_prefs"].has("firefox.exe") &&
            !move_out_alone["audio_app_prefs"].has("discord.exe"),
        "moving an app out while another has place own sends only its own key on Linux");
#endif
  const Json game_out = audio_move_out_patch(group_prefs, "game.exe", true);
  check(game_out.fields().size() == 1 && game_out["audio_app_prefs"].fields().size() == 1 &&
            game_out["audio_app_prefs"]["game.exe"]["place"].as_string().empty() &&
            !game_out["audio_app_prefs"]["game.exe"].has("pinned"),
        "moving the game out of Desktop only clears its place");
  const Json no_own = audio_move_out_patch(Json::object(), "notepad.exe", false);
  check(no_own["audio_app_prefs"].fields().size() == 1 &&
            no_own["audio_app_prefs"]["notepad.exe"]["place"].as_string() == "own",
        "moving an app out with no other own-track app sends one key");
  const Json back_game = audio_move_back_patch("game.exe", true);
  const Json back_app = audio_move_back_patch("firefox.exe", false);
  check(back_game["audio_app_prefs"]["game.exe"]["place"].as_string() == "desktop" &&
            back_app["audio_app_prefs"]["firefox.exe"]["place"].as_string().empty(),
        "moving the game back places it in Desktop and moving an app back clears its place");
  const Json pin_on = audio_pin_patch("firefox.exe", true);
  const Json pin_off = audio_pin_patch("firefox.exe", false);
  check(pin_on["audio_app_prefs"]["firefox.exe"]["pinned"].as_bool(false) &&
            !pin_off["audio_app_prefs"]["firefox.exe"]["pinned"].as_bool(true) &&
            !pin_on["audio_app_prefs"]["firefox.exe"].has("place"),
        "pin and unpin write only the pinned field of one key");
  const Json kept = audio_pin_many_patch({"C:\\Games\\Halo\\HaloInfinite.EXE", "Spotify.exe", "", "windows-sounds"});
  check(kept["audio_app_prefs"]["haloinfinite.exe"]["pinned"].as_bool(false) &&
            kept["audio_app_prefs"]["spotify.exe"]["pinned"].as_bool(false) &&
            kept["audio_app_prefs"].fields().size() == 2,
        "keeping apps listed pins each file name once, lower case, and skips blanks and Windows sounds");
  {
    // The panel's device chip and hover: the short label, and the whole account of what "default" is right now.
    Json devices = Json::object();
    Json inputs = Json::array(), outputs = Json::array();
    const auto device = [](const char* id, const char* name, bool is_default) {
      Json d = Json::object();
      d.set("id", Json(id));
      d.set("name", Json(name));
      d.set("default", Json(is_default));
      return d;
    };
    inputs.push(device("mic-sonar", "SteelSeries Sonar - Microphone (SteelSeries Sonar Virtual Audio Device)", true));
    inputs.push(device("mic-usb", "USB Microphone", false));
    inputs.push(device("mic-array", "Microphone (Audio Array AM-C47 Device)", false));
    outputs.push(device("spk-a", "Speakers", true));
    devices.set("inputs", inputs);
    devices.set("outputs", outputs);
    devices.set("default_input_id", Json("MIC-SONAR"));
    devices.set("default_output_id", Json("spk-a"));
    check(audio_device_chip_label(devices, true, "") == "Default" &&
              audio_device_chip_label(devices, true, "mic-usb") == "USB Microphone" &&
              audio_device_chip_label(devices, true, "mic-array") == "Audio Array AM-C47 Device" &&
              audio_device_chip_label(devices, true, "mic-gone") == "Not connected",
          "the strip's device chip says Default, the device's name, or Not connected");
    check(audio_device_line(devices, true, "default") == "Default: SteelSeries Sonar - Microphone" &&
              audio_device_line(devices, false, "") == "Default: Speakers" &&
              audio_device_line(devices, true, "mic-usb") == "USB Microphone" &&
              audio_device_line(devices, true, "mic-array") == "Audio Array AM-C47 Device" &&
              audio_device_line(Json(), true, "default") == kSystemDefaultDevice,
          "the strip's hover names the device, and what Windows default is now");
    check(audio_device_short("SteelSeries Sonar - Microphone (SteelSeries Sonar Virtual Audio Device)") == "SteelSeries Sonar - Microphone" &&
              audio_device_short("Speakers (High Definition Audio Device)") == "High Definition Audio Device" &&
              audio_device_short("USB Microphone") == "USB Microphone",
          "a device's driver in brackets is dropped from a small card, unless the front is only Microphone or Speakers");
  }
  {
    Json list = Json::array();
    list.push(source("mic-1", "input", "Microphone"));
    list.push(source("mic-2", "input", "Sonar Mic"));
    list.push(source("mic-3", "input", "USB Mic", false));
    list.push(source("desk", "desktop", "Desktop"));
    list.push(source("out-1", "output", "Headset", false));
    const auto mic_extras = audio_extra_sources(list, "mic-1", "input");
    const auto out_extras = audio_extra_sources(list, "desk", "output");
    check(mic_extras.size() == 2 && mic_extras[0].id == "mic-2" && mic_extras[0].enabled && !mic_extras[1].enabled &&
              audio_extra_badge(mic_extras) == "+1" && out_extras.size() == 1 && audio_extra_badge(out_extras) == "+0" &&
              audio_extra_badge(audio_extra_sources(list, "desk", "auto")).empty(),
          "the panel counts the other microphones and outputs: +N on, +0 when all are off, nothing when there are none");
  }
  {
    Json list = Json::array();
    list.push(source("mic-1", "input", "Microphone"));
    list.push(source("mic-2", "input", "Sonar (SteelSeries Sonar Virtual Audio Device)"));
    list.push(source("mic-3", "input", "USB Mic", false));
    const auto extras = audio_extra_sources(list, "mic-1", "input");
    check(audio_extra_hint(extras) == "Also recording\nSonar\nPress to manage" &&
              audio_extra_hint(audio_extra_sources(list, "mic-2", "auto")) == "Also recording\nNothing else\nPress to manage" &&
              audio_extra_hint(extras, "Many.") == "Also recording\nSonar\nMany.\nPress to manage",
          "the badge hover lists the others that record, by short name, and says when there are none");
    check(audio_many_note(list).empty(), "three devices on say nothing");
    for (int i = 0; i < 4; ++i) list.push(source(("o" + std::to_string(i)).c_str(), "output", "Out"));
    check(audio_many_note(list) == "6 devices are on at once. Turn off the ones you do not need.",
          "six devices on at once get the soft note; the one that is off does not count");
  }
  {
    // The icons: where a program lives is noted by its file name and survives a restart.
    const std::string file = (std::filesystem::temp_directory_path() / "buffrx-app-paths-test.json").string();
    std::remove(file.c_str());
    bx::app_paths_use_file(file);
    bx::app_path_remember("Halo.exe", "C:\\Games\\Halo\\Halo.exe");
    bx::app_path_remember("system", "system");  // no folder: ignored
    check(bx::app_path_of("halo.EXE") == "C:\\Games\\Halo\\Halo.exe" && bx::app_path_of("system").empty() &&
              bx::app_path_of("unknown.exe").empty() && bx::app_path_key("C:\\x\\Foo.EXE") == "foo.exe",
          "a program's path is found by its file name in any case, and a bare name is not noted");
    std::string saved;
    if (FILE* in = std::fopen(file.c_str(), "rb")) {
      char buffer[512];
      saved.assign(buffer, std::fread(buffer, 1, sizeof(buffer), in));
      std::fclose(in);
    }
    check(saved.find("halo.exe") != std::string::npos, "the noted paths are written to app_paths.json");
    std::remove(file.c_str());
  }
  {
    Json prefs = Json::object();
    prefs.set("halo.exe", audio_pin_patch("halo.exe", true)["audio_app_prefs"]["halo.exe"]);
    prefs.set("gone.exe", Json::object());
    const std::vector<GroupAppRow> idle = audio_group_rows(Json::object(), prefs);
    check(idle.size() == 1 && idle[0].key == "halo.exe" && idle[0].state == "closed" && idle[0].track == 3 && idle[0].pinned,
          "a kept app is listed as closed while nothing records, and an unkept preference is not");
  }
  const Json remove_app = audio_remove_patch("firefox.exe");
  const Json bring_back = audio_bring_back_patch("firefox.exe");
  check(remove_app["audio_app_prefs"]["firefox.exe"]["excluded"].as_bool(false) &&
            !remove_app["audio_app_prefs"]["firefox.exe"].has("pinned") &&
            !bring_back["audio_app_prefs"]["firefox.exe"]["excluded"].as_bool(true) &&
            !bring_back["audio_app_prefs"]["firefox.exe"].has("volume"),
        "remove and bring back write only the excluded field of one key");

  // ---- group layout: rows are game lane, own lane, Desktop by name, Windows sounds last; pinned from prefs
  const auto group_app = [](const char* key, const char* name, const char* exe, const char* state, double volume,
                            bool muted, bool capturable, const char* note, bool game) {
    Json app = Json::object();
    app.set("key", Json(key));
    app.set("name", Json(name));
    app.set("exe", Json(exe));
    app.set("state", Json(state));
    app.set("volume", Json(volume));
    app.set("muted", Json(muted));
    app.set("capturable", Json(capturable));
    app.set("note", Json(note));
    app.set("game", Json(game));
    return app;
  };
  const auto group_lane = [](int track, bool other, const std::vector<Json>& apps) {
    Json lane = Json::object();
    lane.set("track", Json(track));
    lane.set("other", Json(other));
    Json list = Json::array();
    for (const Json& app : apps) list.push(app);
    lane.set("apps", list);
    return lane;
  };
  Json desktop_apps = Json::array();
  desktop_apps.push(group_app("zeta.exe", "zeta", "zeta.exe", "waiting", 0.9, false, true, "", false));
  desktop_apps.push(group_app("windows-sounds", "Windows sounds", "", "connected", 1.0, false, false, "", false));
  desktop_apps.push(group_app("discord.exe", "Discord", "discord.exe", "failed", 1.0, true, true, "", false));
  desktop_apps.push(group_app("alpha.exe", "Alpha", "alpha.exe", "connected", 0.4, false, true, "", false));
  desktop_apps.push(group_app("bravo.exe", "Bravo", "bravo.exe", "closed", 1.0, false, true, "", false));
  Json lanes = Json::array();
  lanes.push(group_lane(3, true, {desktop_apps.items()[0], desktop_apps.items()[1], desktop_apps.items()[2],
                                  desktop_apps.items()[3], desktop_apps.items()[4]}));
  lanes.push(group_lane(5, false, {group_app("firefox.exe", "Firefox", "firefox.exe", "waiting", 0.5, true, true, "", false)}));
  lanes.push(group_lane(4, false, {group_app("game.exe", "Game", "game.exe", "connected", 0.8, false, true, "", true)}));
  Json auto_info = Json::object();
  auto_info.set("group", Json(true));
  auto_info.set("lanes", lanes);
  Json group_audio = Json::object();
  group_audio.set("auto", auto_info);
  Json row_prefs = Json::object();
  row_prefs.set("bravo.exe", group_pref("", false, 1.0, false, true));
  row_prefs.set("zeta.exe", group_pref("", false, 0.3, true, false));
  const std::vector<GroupAppRow> rows = audio_group_rows(group_audio, row_prefs);
  check(rows.size() == 7, "group rows carry the game lane, the own lane and every Desktop member");
  if (rows.size() == 7) {
    check(rows[0].key == "game.exe" && rows[0].name == "Game" && rows[0].track == 4 && rows[0].game &&
              rows[1].key == "firefox.exe" && rows[1].track == 5 && !rows[1].game &&
              rows[2].key == "alpha.exe" && rows[3].key == "bravo.exe" && rows[4].key == "discord.exe" &&
              rows[5].key == "zeta.exe" && rows[6].key == "windows-sounds" && rows[6].track == 3 &&
              !rows[6].capturable,
          "group rows order game, own track, Desktop members by case-insensitive name, Windows sounds last");
    check(rows[3].pinned && !rows[2].pinned && rows[5].volume == 0.3 && rows[5].muted &&
              !rows[1].pinned && rows[4].state == "failed" && rows[0].volume == 0.8,
          "group rows read pinned, volume and mute from one key's preferences and keep the app's own state");
  }
  {
    // Firefox is put on its own track while Goofcord held it: the lane list is not recording, or a moment behind.
    Json prefs = Json::object();
    prefs.set("firefox.exe", audio_place_field("own"));
    prefs.set("goofcord.exe", audio_place_field(""));
    const std::vector<GroupAppRow> idle = audio_group_rows(Json::object(), prefs);
    check(idle.size() == 1 && idle[0].key == "firefox.exe" && idle[0].track == 5 && idle[0].state == "closed",
          "the program on its own track is listed there even while no lane exists");
    Json shared = Json::array();
    shared.push(group_app("firefox.exe", "Firefox", "firefox.exe", "connected", 1.0, false, true, "", false));
    shared.push(group_app("goofcord.exe", "Goofcord", "goofcord.exe", "connected", 1.0, false, true, "", false));
    Json stale = Json::array();
    stale.push(group_lane(3, true, {shared.items()[0]}));
    stale.push(group_lane(5, false, {shared.items()[1]}));
    Json stale_info = Json::object();
    stale_info.set("lanes", stale);
    const std::vector<GroupAppRow> swapped = audio_group_rows(stale_info, prefs);
    int own = 0, together = 0;
    for (const GroupAppRow& row : swapped) {
      if (row.key == "firefox.exe" && row.track == 5) ++own;
      if (row.key == "goofcord.exe" && row.track == 3) ++together;
    }
    check(swapped.size() == 2 && own == 1 && together == 1,
          "a press that swaps the own-track program moves both rows at once, before the lanes catch up");
  }
  {
    // Remove and Merge show at once: the saved choice decides, the lane list catches up later.
    Json two = Json::array();
    two.push(group_app("discord.exe", "Discord", "discord.exe", "connected", 1.0, false, true, "", false));
    two.push(group_app("game.exe", "Game", "game.exe", "connected", 1.0, false, true, "", true));
    Json lane_list = Json::array();
    lane_list.push(group_lane(3, true, {two.items()[0]}));
    lane_list.push(group_lane(4, false, {two.items()[1]}));
    Json info = Json::object();
    info.set("lanes", lane_list);
    Json choices = Json::object();
    choices.set("discord.exe", audio_remove_patch("discord.exe")["audio_app_prefs"]["discord.exe"]);
    choices.set("game.exe", audio_place_field("desktop"));
    const std::vector<GroupAppRow> shown = audio_group_rows(info, choices);
    check(shown.size() == 1 && shown[0].key == "game.exe" && shown[0].track == 3,
          "a removed app leaves the list and a game merged into Desktop moves there before the lanes catch up");
  }
  const std::vector<GroupAppRow> rows_from_auto = audio_group_rows(auto_info, row_prefs);
  check(rows_from_auto.size() == 7 && rows_from_auto[0].key == "game.exe",
        "group rows also accept the auto status object on its own");

  {
    // ---- the track diagram: who is recorded where, and how full each track is
    Json mic = source("mic-1", "input", "Microphone");
    Json desk = source("desktop-1", "desktop", "Desktop");
    Json diagram_sources = Json::array();
    diagram_sources.push(mic);
    diagram_sources.push(desk);
    Json two_apps = Json::array();
    two_apps.push(group_app("firefox.exe", "Firefox", "firefox.exe", "connected", 1.0, false, true, "", false));
    two_apps.push(group_app("snip.exe", "Snipping", "snip.exe", "connected", 1.0, false, true, "", false));
    Json own_app = group_app("goofcord.exe", "GoofCord", "goofcord.exe", "connected", 1.0, false, true, "", false);
    Json diagram_lanes = Json::array();
    diagram_lanes.push(group_lane(3, true, {two_apps.items()[0], two_apps.items()[1]}));
    diagram_lanes.push(group_lane(5, false, {own_app}));
    Json diagram_info = Json::object();
    diagram_info.set("lanes", diagram_lanes);
    Json diagram_status = Json::object();
    diagram_status.set("auto", diagram_info);
    Json diagram_prefs = Json::object();
    diagram_prefs.set("goofcord.exe", audio_place_field("own"));
    AudioDiagram full = audio_diagram_model(diagram_status, diagram_prefs, diagram_sources);
    const AudioDiagramGroup* sound = full.group(3);
    const AudioDiagramGroup* own_group = full.group(5);
    check(sound != nullptr && sound->members.size() == 3 && sound->members[0].name == "Desktop sounds" &&
              sound->members[1].to_own && sound->members[2].to_own,
          "the diagram's Sound group holds the Desktop device and each app, and each app can take the own track");
    check(own_group != nullptr && own_group->members.size() == 1 && own_group->members[0].to_sound &&
              !own_group->members[0].to_own,
          "the own track holds one app, and pressing it puts it back into Sound");
    check(full.tracks[4].tone == 1 && full.tracks[4].tag == "Taken" && full.tracks[3].tone == 2 &&
              full.tracks[3].tag == "Free" && full.tracks[2].tag == "Desktop + apps" && full.used == 5,
          "a full own track reads amber, a free game track reads free, and five of six tracks are in use");
    Json empty_prefs = Json::object();
    AudioDiagram none = audio_diagram_model(Json::object(), empty_prefs, diagram_sources);
    check(none.tracks[4].tone == 2 && none.tracks[4].tag == "Free" && none.used == 4 &&
              none.group(5) != nullptr && none.group(5)->members.empty(),
          "with no app on its own track the diagram keeps an empty own-track group and reads it free");
    Json on_six = source("out-2", "output", "Headset");
    on_six.set("device_track", Json(6));
    Json with_device = diagram_sources;
    with_device.push(on_six);
    AudioDiagram device = audio_diagram_model(diagram_status, diagram_prefs, with_device);
    check(device.group(6) != nullptr && device.group(6)->members.size() == 1 && device.tracks[5].tone == 1 &&
              device.used == 5,
          "a device given track 6 fills it and replaces the backup copy in the count");
    Json off_mic = source("mic-2", "input", "Spare mic", false);
    Json with_off = diagram_sources;
    with_off.push(off_mic);
    check(audio_diagram_model(diagram_status, diagram_prefs, with_off).group(2)->members.size() == 1,
          "a device that is switched off is not drawn");
    const AudioWhy why = audio_why();
#ifdef _WIN32
    bool named_like_diagram = why.rows.size() == 6;
    for (size_t i = 0; named_like_diagram && i < 6; ++i) named_like_diagram = why.rows[i].name == full.tracks[i].title;
    check(why.heading == "Why only six tracks?" && why.reason.size() == 2 &&
              why.reason[0].find("same engine as OBS") != std::string::npos &&
              why.reason[1].find("Track 1 is the full mix") != std::string::npos &&
              why.callout.find("one app you pick") != std::string::npos && named_like_diagram,
          "the six-track explanation connects recording slots to tracks, lists every track, and states the one-app limit");
#else
    check(why.heading == "How tracks work" && why.reason.size() == 2 &&
              why.reason[0].find("Final Mix") != std::string::npos &&
              why.reason[1].find("Backup") != std::string::npos &&
              why.callout.find("up to eleven apps") != std::string::npos &&
              why.rows.size() == 6 && why.rows[0].name == "Final Mix" &&
              why.rows[4].name == "Separate apps" && why.rows[5].name == "Backup",
          "the Linux role-first explanation describes Final Mix, Separate apps and Backup without track numbers");
    const std::vector<AudioSeparateSlot> sep = audio_separate_slots(full);
    check(sep.size() == 1 && sep[0].track == 5 && audio_separate_free_slots(sep.size()) == 10 &&
              audio_separate_free_slots(0) == 11 && audio_separate_free_slots(11) == 0 &&
              audio_separate_free_slots(14) == 0,
          "Linux separate-slot helpers unify track 5 and 7..16 and bound free slots to eleven");
#endif
  }

  GroupAppRow word_row;
  word_row.track = 4;
  const std::string word_game = audio_group_place_word(word_row);
  word_row.track = 5;
  const std::string word_own = audio_group_place_word(word_row);
  word_row.track = 3;
  const std::string word_desktop = audio_group_place_word(word_row);
  word_row.track = 0;
  check(word_game == "Game track" && word_own == "Own track" && word_desktop == "Sound" &&
            audio_group_place_word(word_row).empty(),
        "a row's place word names the game track, own track or Desktop");

  Json spare = Json::object();
  spare.set("state", Json("ready"));
  const std::string spare_ready = audio_spare_word(spare);
  spare.set("state", Json("waiting"));
  const std::string spare_starting = audio_spare_word(spare);
  spare.set("state", Json("failed"));
  const std::string spare_unavailable = audio_spare_word(spare);
  spare.set("state", Json("off"));
  const std::string spare_off = audio_spare_word(spare);
  check(spare_ready == "Ready" && spare_starting == "Starting" && spare_unavailable == "Unavailable" &&
            spare_off.empty() && audio_spare_word(Json::object()).empty(),
        "the backup copy word is Ready, Starting or Unavailable and hidden otherwise");
}
