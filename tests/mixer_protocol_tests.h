// Universal mixer protocol: audio_sources wire shape, validation limits, legacy fallback
// preservation in Performance mode and the commands/protocol wiring.
// Included by engine_tests.cpp after check(); call test_mixer_protocol() from main().
#pragma once

#include <string>
#include <vector>

#include "../src/engine/audio_health.h"
#include "../src/engine/audio_routing.h"
#include "../src/engine/config.h"
#include "../src/engine/mixer_status.h"
#include "../src/engine/performance.h"
#include "../src/shared/json.h"

namespace mixer_protocol_test {

bx::Json state_entry(const char* id, const char* state, int track, const char* warning = "") {
  bx::Json entry = bx::Json::object();
  entry.set("id", bx::Json(id));
  entry.set("state", bx::Json(state));
  entry.set("track", bx::Json(track));
  entry.set("warning", bx::Json(warning));
  return entry;
}

bx::MixerSource source(const char* id, const char* kind) {
  bx::MixerSource entry;
  entry.id = id;
  entry.kind = kind;
  entry.name = id;
  return entry;
}

bx::Json source_json(const char* id, const char* kind, bool enabled = true) {
  const std::string text_kind = kind;
  const std::string text_id = id;
  bx::Json entry = bx::Json::object();
  entry.set("id", bx::Json(text_id));
  entry.set("kind", bx::Json(text_kind));
  entry.set("device_id",
            bx::Json(text_kind == "output" || text_kind == "input" ? "device-" + text_id : std::string()));
  const bool app_like = text_kind == "app" || text_kind == "game";
  const std::string exe = app_like ? text_id + ".exe" : std::string();
  entry.set("exe", bx::Json(exe));
  entry.set("window", bx::Json(app_like ? "Window:class:" + exe : std::string()));
  entry.set("name", bx::Json(text_id));
  entry.set("enabled", bx::Json(enabled));
  entry.set("muted", bx::Json(false));
  entry.set("volume", bx::Json(1.0));
  entry.set("threshold_db", bx::Json(-60));
  entry.set("track", bx::Json(-1));
  return entry;
}

bool valid_sources(const bx::Json& array, std::string& error) {
  error.clear();
  return bx::valid_mixer_sources(array, error);
}

}  // namespace mixer_protocol_test

void test_mixer_protocol() {
  using namespace bx;
  using namespace mixer_protocol_test;
  using std::string;

  // Mixed automatic and manual selection is one config array, and every documented field and
  // default survives the wire and config round trip.
  Config chosen;
  chosen.mixer_enabled = true;
  MixerSource output = source("device:out", "output");
  output.device_id = "render-id";
  output.track = 2;
  MixerSource input = source("device:in", "input");
  input.device_id = "capture-id";
  input.track = 3;
  MixerSource app = source("app:discord", "app");
  app.exe = "Discord.exe";
  app.window = "Discord:class:Discord.exe";
  app.enabled = false;
  app.muted = true;
  app.volume = 0.25;
  app.threshold_db = -42;
  app.track = 0;
  MixerSource game = source("game", "game");
  game.exe = "game.exe";
  game.track = 6;
  MixerSource automatic = source("auto", "auto");
  automatic.track = -1;
  chosen.audio_sources = {output, input, app, game, automatic};
  chosen.audio_tracks = 6;

  const Json wire = config_to_json(chosen);
  check(wire.has("mixer_enabled") && wire["mixer_enabled"].as_bool(false),
        "config_to_json writes mixer_enabled");
  check(wire.has("audio_sources") && wire["audio_sources"].is_array() &&
            wire["audio_sources"].items().size() == 5,
        "config_to_json writes every audio_sources entry");
  const Json wire_sources = mixer_sources_json(chosen.audio_sources);
  check(wire.has("audio_sources") && wire["audio_sources"].dump() == wire_sources.dump(),
        "config_to_json and mixer_sources_json use the same audio_sources shape");
  bool all_keys = wire_sources.is_array() && wire_sources.items().size() == 5;
  for (const Json& item : wire_sources.items()) {
    all_keys = all_keys && item.is_object() && item.has("id") && item.has("kind") && item.has("device_id") &&
               item.has("exe") && item.has("window") && item.has("name") && item.has("enabled") &&
               item.has("muted") && item.has("volume") && item.has("threshold_db") && item.has("track");
  }
  check(all_keys, "every audio_sources item carries the documented keys");
  if (wire_sources.items().size() == 5) {
    const Json& app_wire = wire_sources.items()[2];
    check(app_wire["id"].as_string() == "app:discord" && app_wire["kind"].as_string() == "app" &&
              app_wire["exe"].as_string() == "Discord.exe" &&
              app_wire["window"].as_string() == "Discord:class:Discord.exe" &&
              !app_wire["enabled"].as_bool(true) && app_wire["muted"].as_bool(false) &&
              app_wire["volume"].as_double(0.0) == 0.25 &&
              app_wire["threshold_db"].as_int(0) == -42 && app_wire["track"].as_int(0) == 0,
          "mixer_sources_json keeps the exact app route values");
    const Json& output_wire = wire_sources.items()[0];
    check(output_wire["device_id"].as_string() == "render-id" && output_wire["track"].as_int(0) == 2,
          "mixer_sources_json keeps the exact device route values");
  }

  MixerSource defaults;
  defaults.id = "app:defaults";
  defaults.kind = "app";
  const Json default_wire = mixer_sources_json({defaults});
  if (default_wire.is_array() && default_wire.items().size() == 1) {
    const Json& item = default_wire.items()[0];
    check(item["enabled"].as_bool(false) && !item["muted"].as_bool(true) &&
              item["volume"].as_double(0.0) == 1.0 && item["threshold_db"].as_int(0) == -60 &&
              item["track"].as_int(0) == -1,
          "MixerSource defaults are enabled, unmuted, unity, threshold off and automatic track");
  } else {
    check(false, "mixer_sources_json serializes a default MixerSource");
  }

  Config back;
  config_from_json(wire, back);
  check(back.mixer_enabled && back.audio_sources.size() == 5,
        "config_from_json restores mixer_enabled and audio_sources");
  check(mixer_sources_json(back.audio_sources).dump() == wire_sources.dump(),
        "audio_sources survive a config JSON round trip");

  // Validation accepts the documented kinds and limits before mutation.
  string error;
  Json kinds = Json::array();
  kinds.push(source_json("device:out", "output"));
  kinds.push(source_json("device:in", "input"));
  kinds.push(source_json("app:discord", "app"));
  kinds.push(source_json("game", "game"));
  kinds.push(source_json("auto", "auto"));
  check(valid_sources(kinds, error), "all five source kinds validate together");
  check(valid_sources(Json::array(), error), "an empty audio_sources array is valid");
  check(!valid_sources(Json::object(), error) && !error.empty(),
        "a non-array audio_sources patch is refused");
  Json bad_kind = Json::array();
  bad_kind.push(source_json("bogus", "bogus"));
  check(!valid_sources(bad_kind, error) && !error.empty(), "an unknown source kind is refused");

  Json twelve_devices = Json::array();
  for (int i = 0; i < 12; ++i) {
    const string id = "device:" + std::to_string(i);
    twelve_devices.push(source_json(id.c_str(), i % 2 == 0 ? "output" : "input"));
  }
  check(valid_sources(twelve_devices, error), "twelve device sources validate");
  twelve_devices.push(source_json("device:13", "output"));
  check(!valid_sources(twelve_devices, error) && !error.empty(),
        "a thirteenth device source is refused");

  Json full_apps = Json::array();
  for (int i = 0; i < bx::kMixerActiveManualMax; ++i) {
    const string id = "app:" + std::to_string(i);
    full_apps.push(source_json(id.c_str(), i == 0 ? "game" : "app"));
  }
#ifdef _WIN32
  const char* const limit_words = "Four active";
#else
  const char* const limit_words = "Fourteen active";
#endif
  check(valid_sources(full_apps, error), "the cap of active app/game routes validates");
  const std::string extra_app = "app:" + std::to_string(bx::kMixerActiveManualMax + 1);
  Json extra_active = full_apps;
  extra_active.push(source_json(extra_app.c_str(), "app"));
  check(!valid_sources(extra_active, error) && error.find(limit_words) != std::string::npos,
        "an active app/game route past the cap is refused");
  Json extra_inactive = full_apps;
  extra_inactive.push(source_json(extra_app.c_str(), "app", false));
  check(valid_sources(extra_inactive, error),
        "an inactive app route past the cap stays saved without becoming active capture");

  Json two_auto = Json::array();
  two_auto.push(source_json("auto", "auto"));
  two_auto.push(source_json("auto:2", "auto"));
  check(!valid_sources(two_auto, error) && !error.empty(), "a second Auto source is refused");

  for (int track : {-1, 0, 2, 3, 4, 5, 6}) {
    Json one = Json::array();
    Json entry = source_json("app:track", "app");
    entry.set("track", Json(track));
    one.push(entry);
    check(valid_sources(one, error), "automatic, mix-only and 2..6 tracks are valid");
  }
  for (int track = 7; track <= bx::kMaxAudioTracks; ++track) {  // Linux only: Windows stops at six
    Json one = Json::array();
    Json entry = source_json("app:track", "app");
    entry.set("track", Json(track));
    one.push(entry);
    check(valid_sources(one, error), "a track past six is valid where the build has it");
  }
  for (int track : {-2, 1, bx::kMaxAudioTracks + 1}) {
    Json one = Json::array();
    Json entry = source_json("app:track", "app");
    entry.set("track", Json(track));
    one.push(entry);
    check(!valid_sources(one, error) && !error.empty(),
          "an invalid explicit track number is refused");
  }

  // Performance mode keeps the universal source list, its track count and its capture mode:
  // an app-only selection is never widened to the whole desktop while the plan is active.
  Config user;
  user.mixer_enabled = true;
  user.audio_sources = {output, app, automatic};
  user.audio_tracks = 6;
  user.audio_capture_mode = "apps";
  AudioApp legacy_app;
  legacy_app.window = "Discord:class:Discord.exe";
  legacy_app.exe = "Discord.exe";
  legacy_app.title = "Discord";
  user.audio_apps = {legacy_app};
  user.separate_tracks = true;
  const PerformancePlan plan = performance_plan();
  const Config performed = apply_performance_plan(user, plan);
  check(performed.mixer_enabled, "Performance mode preserves mixer_enabled");
  check(mixer_sources_json(performed.audio_sources).dump() ==
            mixer_sources_json(user.audio_sources).dump(),
        "Performance mode preserves the universal selected sources");
  check(performed.audio_tracks == user.audio_tracks,
        "Performance mode preserves the universal audio track count");
  check(performed.audio_capture_mode == "apps",
        "Performance mode never widens a universal app capture to the desktop");
  check(audio_apps_json(performed.audio_apps).dump() == audio_apps_json(user.audio_apps).dump(),
        "Performance mode preserves legacy routes as a fallback");
  check(performed.separate_tracks, "Performance mode preserves the legacy track alias in mixer mode");
  check(performed.output_width == plan.width && performed.output_height == plan.height &&
            performed.capture_fps == plan.fps && performed.codec == plan.codec,
        "Performance mode still applies its video plan over the universal mixer");

  Config auto_user;
  auto_user.mixer_enabled = true;
  auto_user.audio_sources = {automatic};
  auto_user.audio_tracks = 4;
  auto_user.audio_capture_mode = "auto";
  const Config auto_performed = apply_performance_plan(auto_user, plan);
  check(auto_performed.audio_capture_mode == "auto" && auto_performed.audio_tracks == 4 &&
            mixer_sources_json(auto_performed.audio_sources).dump() ==
                mixer_sources_json(auto_user.audio_sources).dump(),
        "Performance mode preserves a universal automatic selection and its track count");

  // Universal status.audio.slots map effective manual app/game entries by their stable source id to
  // host source_states, keeping track 0 valid and truthful states with Auto and Performance present.
  {
    Config universal;
    universal.mixer_enabled = true;
    universal.audio_capture_mode = "auto";
    MixerSource output = source("out-1", "output");
    MixerSource automatic = source("auto-1", "auto");
    MixerSource discord = source("app-discord", "app");
    discord.exe = "Discord.exe";
    discord.name = "Discord";
    MixerSource mix_only = source("app-mix", "app");
    mix_only.exe = "Music.exe";
    mix_only.name = "Music";
    mix_only.track = 0;
    MixerSource game = source("game-1", "game");
    game.name = "Game";
    universal.audio_sources = {output, automatic, discord, mix_only, game};

    Json states = Json::array();
    states.push(state_entry("game-1", "failed", 5,
                            "Desktop output already includes this sound; this route is isolated only and not mixed into track 1."));
    states.push(state_entry("app-mix", "ready", 0));
    states.push(state_entry("out-1", "muted", 0));
    states.push(state_entry("app-discord", "recording", 4));
    states.push(state_entry("auto-1", "recording", 0));
    const std::vector<MixerProtocolSlot> slots = universal_mixer_slots(universal, states);
    check(slots.size() == 3 && slots[0].id == "app-discord" && slots[1].id == "app-mix" &&
              slots[2].id == "game-1",
          "universal slots list effective manual app and game sources in source order");
    check(slots.size() == 3 && slots[0].track == 4 && slots[1].track == 0 && slots[2].track == 5,
          "universal slots take the host's actual track by stable id and accept track 0");
    check(slots.size() == 3 && slots[0].state == "connected" && slots[0].recorded && !slots[0].inactive &&
              slots[1].state == "connected" && slots[1].track == 0 && slots[2].state == "failed" &&
              !slots[2].inactive && slots[2].recorded,
          "universal slot states stay truthful with Auto present and an informational warning on a failed route");
    check(audio_slots_recorded(universal, true),
          "universal slots keep recording with Auto and Performance mode active");

    Config legacy = universal;
    legacy.mixer_enabled = false;
    legacy.audio_capture_mode = "apps";
    check(audio_slots_recorded(legacy, false) && !audio_slots_recorded(legacy, true) &&
              universal_mixer_slots(legacy, states).empty(),
          "legacy slots keep the Performance mode off state and never use the universal projection");
    Config desktop = legacy;
    desktop.audio_capture_mode = "desktop";
    check(!audio_slots_recorded(desktop, false), "legacy desktop slots stay off");

    Config inactive_config;
    inactive_config.mixer_enabled = true;
    MixerSource first = source("app-a", "app");
    first.exe = "A.exe";
    MixerSource second = source("app-b", "app");
    second.exe = "B.exe";
    inactive_config.audio_sources = {first, second};
    Json inactive_states = Json::array();
    inactive_states.push(state_entry("app-a", "off", 0, "Off route carries text the engine must not match"));
    inactive_states.push(state_entry("app-b", "muted", 3, "Shared track informational warning"));
    const std::vector<MixerProtocolSlot> inactive_slots = universal_mixer_slots(inactive_config, inactive_states);
    check(inactive_slots.size() == 2 && inactive_slots[0].inactive && inactive_slots[0].state == "inactive" &&
              !inactive_slots[0].inactive_reason.empty() && inactive_slots[1].state == "connected" &&
              !inactive_slots[1].inactive && inactive_slots[1].track == 3,
          "universal slots distinguish inactive routes by machine state, not warning text");
  }

  // Audio health facts: a real failed route stays a failure even with an overlap or shared-track warning,
  // inactive routes are skipped by machine state, and a muted output does not cover the whole mix.
  {
    Config config;
    config.mixer_enabled = true;
    MixerSource output = source("out", "output");
    MixerSource app = source("app", "app");
    app.exe = "Discord.exe";
    config.audio_sources = {output, app};
    Json muted_output = Json::array();
    muted_output.push(state_entry("out", "muted", 0));
    muted_output.push(state_entry("app", "failed", 4,
                                  "No free track left; grouped on track 5 with the other sources there. "
                                  "Desktop output already includes this sound; this route is isolated only and not mixed into track 1."));
    const AudioHealthFacts failed = mixer_health_facts(config, muted_output, {}, true);
    check(failed.apps_mode && failed.slots.size() == 1 && failed.slots[0].exe == "Discord.exe" &&
              !failed.slots[0].connected,
          "mixer health facts never skip a failed route just because a warning is present");
    check(audio_health_problem(failed) == AudioProblem::all_unavailable,
          "a failed route beside a muted output still reports unavailable audio");

    Json live_output = Json::array();
    live_output.push(state_entry("out", "ready", 0));
    live_output.push(state_entry("app", "failed", 4, "Desktop output already includes this sound; this route is isolated only and not mixed into track 1."));
    const AudioHealthFacts live = mixer_health_facts(config, live_output, {}, true);
    check(!live.apps_mode && live.slots.empty(),
          "only an unmuted live output covers the whole mix in audio health facts");

    Config routes;
    routes.mixer_enabled = true;
    MixerSource off_route = source("route-off", "app");
    off_route.exe = "Off.exe";
    MixerSource inactive_route = source("route-inactive", "app");
    inactive_route.exe = "Inactive.exe";
    MixerSource waiting_route = source("route-waiting", "app");
    waiting_route.exe = "Waiting.exe";
    routes.audio_sources = {off_route, inactive_route, waiting_route};
    Json route_states = Json::array();
    route_states.push(state_entry("route-off", "off", 0, "Warning text cannot make an off route active"));
    route_states.push(state_entry("route-inactive", "inactive", 0));
    route_states.push(state_entry("route-waiting", "waiting", 0, "Shared track warning"));
    const AudioHealthFacts route_facts = mixer_health_facts(routes, route_states, {}, true);
    check(route_facts.slots.size() == 1 && route_facts.slots[0].exe == "Waiting.exe" &&
              !route_facts.slots[0].connected,
          "mixer health facts skip inactive routes by machine state and keep waiting routes despite warnings");

    Config auto_config;
    auto_config.mixer_enabled = true;
    auto_config.audio_sources = {source("auto", "auto")};
    AutoAudioLane lane;
    lane.track = 3;
    lane.exe = "Game.exe";
    lane.state = "connected";
    const std::vector<AutoAudioLane> lanes = {lane};
    Json auto_states = Json::array();
    auto_states.push(state_entry("auto", "recording", 0));
    const AudioHealthFacts with_auto = mixer_health_facts(auto_config, auto_states, lanes, true);
    check(with_auto.apps_mode && with_auto.slots.size() == 1 && with_auto.slots[0].exe == "Game.exe" &&
              with_auto.slots[0].connected && mixer_connected_sources(auto_config, auto_states, lanes) == 1,
          "mixer health facts and connected count include automatic lanes while Auto is enabled");
  }

  // A live patch may keep or remove a saved blocked legacy entry, but cannot create one or retarget an
  // existing id to another blocked program with legacy_blocked.
  {
    Config saved;
    saved.mixer_enabled = true;
    MixerSource blocked = source("legacy-1", "app");
    blocked.exe = "audiodg.exe";
    blocked.enabled = false;
    blocked.legacy_blocked = true;
    saved.audio_sources = {blocked};

    const auto blocked_patch = [](const std::string& id, const std::string& kind, const std::string& exe,
                                  bool legacy_blocked) {
      Json array = Json::array();
      Json item = Json::object();
      item.set("id", Json(id));
      item.set("kind", Json(kind));
      item.set("device_id", Json(std::string()));
      item.set("exe", Json(exe));
      item.set("window", Json(std::string()));
      item.set("name", Json("Saved blocked"));
      item.set("enabled", Json(false));
      item.set("muted", Json(false));
      item.set("volume", Json(1.0));
      item.set("threshold_db", Json(-60));
      item.set("track", Json(-1));
      if (legacy_blocked) item.set("legacy_blocked", Json(true));
      array.push(item);
      return array;
    };

    string blocked_error;
    const Json kept = blocked_patch("legacy-1", "app", "audiodg.exe", true);
    check(valid_sources(kept, blocked_error) &&
              mixer_sources_keep_legacy_blocked(saved, kept, blocked_error),
          "a saved blocked legacy source can be kept inert with its original identity");
    Json edited = blocked_patch("legacy-1", "app", "audiodg.exe", true);
    edited.items()[0].set("name", Json("Renamed"));
    edited.items()[0].set("volume", Json(0.5));
    check(mixer_sources_keep_legacy_blocked(saved, edited, blocked_error),
          "editing an inert saved blocked source keeps it valid");
    const Json normalized = blocked_patch("legacy-1", "app", "AUDIODG.EXE", true);
    check(mixer_sources_keep_legacy_blocked(saved, normalized, blocked_error),
          "the saved blocked identity matches its normalized executable");
    check(mixer_sources_keep_legacy_blocked(saved, Json::array(), blocked_error),
          "removing a saved blocked legacy source is allowed");
    const Json added = blocked_patch("new-1", "app", "audiodg.exe", true);
    check(!mixer_sources_keep_legacy_blocked(saved, added, blocked_error) && !blocked_error.empty(),
          "a new blocked target cannot be added by supplying legacy_blocked");
    const Json retargeted = blocked_patch("legacy-1", "app", "voicemeeter8x64.exe", true);
    check(!mixer_sources_keep_legacy_blocked(saved, retargeted, blocked_error) && !blocked_error.empty(),
          "an existing blocked id cannot be retargeted to another blocked program");
    const Json changed_kind = blocked_patch("legacy-1", "game", "audiodg.exe", true);
    check(!mixer_sources_keep_legacy_blocked(saved, changed_kind, blocked_error) && !blocked_error.empty(),
          "an existing blocked id cannot change kind to carry legacy_blocked");
  }

#ifdef BUFFRX_SOURCE_DIR
  // commands.cpp validates both top-level and nested audio_sources before config_from_json can
  // mutate stored settings, and exposes the host's per-source states on status.audio.
  const string commands = read_engine_source("/src/engine/commands.cpp");
  const size_t validate_call = commands.find("valid_mixer_sources(");
  const size_t mutate_call = commands.find("config_from_json(patch, config_)");
  const size_t nested_check = commands.find("patch[\"audio\"].has(\"audio_sources\")");
  check(validate_call != string::npos && nested_check != string::npos &&
            mutate_call != string::npos && validate_call < mutate_call,
        "commands validates top-level and nested audio_sources before mutating config");
  check(commands.find("host_.mixer_source_states()") != string::npos &&
            commands.find("audio.set(\"source_states\"") != string::npos,
        "status.audio carries the host's exact source states array");
  check(commands.find("mixer_enabled") != string::npos &&
            commands.find("audio_sources") != string::npos,
        "audio.get and audio.set expose the universal mixer fields");
  check(commands.find("universal_mixer_slots(") != string::npos &&
            commands.find("audio_slots_recorded(") != string::npos &&
            commands.find("mixer_sources_keep_legacy_blocked(") != string::npos &&
            commands.find("mixer_sources_keep_legacy_blocked(current,") != string::npos,
        "commands projects universal slots from stable source ids and guards legacy_blocked");

  const string protocol = read_engine_source("/docs/protocol.md");
  check(protocol.find("audio_sources") != string::npos &&
            protocol.find("source_states") != string::npos &&
            protocol.find("threshold_db") != string::npos &&
            protocol.find("device_id") != string::npos,
        "docs/protocol.md documents the universal mixer fields and source states");
  check(protocol.find("legacy") != string::npos && protocol.find("universal") != string::npos &&
            protocol.find("share") != string::npos && protocol.find("isolated") != string::npos &&
            protocol.find("legacy_blocked") != string::npos && protocol.find("track 0") != string::npos,
        "docs/protocol.md distinguishes legacy and universal slots, shared tracks and isolated stems");
  check(protocol.find("volumes") != string::npos && protocol.find("solo") != string::npos &&
            protocol.find("preview") != string::npos,
        "docs/protocol.md documents editor export volumes and that solo is preview-only");
#else
  check(false, "BUFFRX_SOURCE_DIR is defined, so the universal mixer wiring can be checked");
#endif
}
