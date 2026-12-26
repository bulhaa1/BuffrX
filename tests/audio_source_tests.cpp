// Per-application live gain and mute (audio_routing.h, config.h): a selected program carries its own
// volume and mute, saved with the route and sent on the pipe, and changing either is a live control
// change - never a routing change, so it does not rebuild the encoders, empty the ring or replace the
// application's capture source.
// Built into buffrx-tests: one line in tests/engine_tests.cpp's main() and this file in BUFFRX_TEST_SOURCES.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "../src/engine/audio_mixer.h"
#include "../src/engine/audio_routing.h"
#include "../src/engine/config.h"
#include "../src/engine/stream_mixer.h"
#include "../src/shared/json.h"

namespace {

void expect(int& failures, bool ok, const char* what) {
  if (ok) return;
  std::printf("  FAIL %s\n", what);
  ++failures;
}

bx::Json stored_app(const char* exe, const char* window, const bx::Json& volume, const bx::Json& muted) {
  bx::Json entry = bx::Json::object();
  entry.set("window", bx::Json(window));
  entry.set("exe", bx::Json(exe));
  entry.set("title", bx::Json(exe));
  if (!volume.is_null()) entry.set("volume", volume);
  if (!muted.is_null()) entry.set("muted", muted);
  return entry;
}

bx::Config apps_config(std::vector<bx::AudioApp> apps) {
  bx::Config config;
  config.audio_capture_mode = "apps";
  config.audio_apps = std::move(apps);
  return config;
}

bx::AudioApp named_app(const char* exe, double volume, bool muted) {
  bx::AudioApp app;
  app.window = exe;
  app.exe = exe;
  app.title = exe;
  app.volume = volume;
  app.muted = muted;
  return app;
}

}  // namespace

int test_audio_source_controls() {
  std::printf("application source controls\n");
  int failures = 0;

  // A route with no controls set records the program at full volume, unmuted.
  const bx::AudioApp fresh;
  expect(failures, fresh.volume == 1.0 && !fresh.muted, "a new route starts at full volume and unmuted");

  // A named program's gain and mute survive the config file, and come back on the pipe.
  const bx::Config saved = apps_config({named_app("Discord.exe", 0.35, true)});
  bx::Config reloaded;
  bx::config_from_json(bx::config_to_json(saved), reloaded);
  expect(failures,
         reloaded.audio_apps.size() == 1 && reloaded.audio_apps[0].volume == 0.35 && reloaded.audio_apps[0].muted,
         "a named app's gain and mute survive a restart");
  const bx::Json wire = bx::audio_apps_json(reloaded.audio_apps);
  expect(failures,
         wire.items().size() == 1 && wire.items()[0]["volume"].as_double(0.0) == 0.35 &&
             wire.items()[0]["muted"].as_bool(false),
         "the pipe carries each route's gain and mute");

  // A file written before these keys existed records exactly as it did: full volume, unmuted.
  bx::Json legacy = bx::Json::object();
  bx::Json legacy_list = bx::Json::array();
  legacy_list.push(stored_app("Discord.exe", "Discord", bx::Json(), bx::Json()));
  legacy.set("audio_apps", legacy_list);
  bx::Config old;
  bx::config_from_json(legacy, old);
  expect(failures,
         old.audio_apps.size() == 1 && old.audio_apps[0].volume == 1.0 && !old.audio_apps[0].muted,
         "a stored route without gain keys still records at full volume, unmuted");

  // An out-of-range gain is clamped, and a value that is not a number is never stored as one.
  const auto stored_volume = [](const bx::Json& volume) {
    bx::Json patch = bx::Json::object();
    bx::Json list = bx::Json::array();
    list.push(stored_app("Discord.exe", "Discord", volume, bx::Json()));
    patch.set("apps", list);
    bx::Config config;
    bx::config_apply_audio(patch, config);
    return config.audio_apps.empty() ? -1.0 : config.audio_apps[0].volume;
  };
  expect(failures, stored_volume(bx::Json(-0.5)) == 0.0, "a gain below zero is clamped to silence");
  expect(failures, stored_volume(bx::Json(2.5)) == 1.0, "a gain above one is clamped to full volume");
  const double nan_gain = stored_volume(bx::Json(std::numeric_limits<double>::quiet_NaN()));
  expect(failures, std::isfinite(nan_gain) && nan_gain == 1.0, "a gain that is not a number falls back to full volume");

  // Changing only gain or mute keeps routing identity: the application stays on its track and its
  // source is never replaced, so the plan's encoders are not rebuilt and a buffer or a recording
  // already running is not cut.
  const std::vector<bx::AudioApp> quiet = {named_app("Discord.exe", 1.0, false), named_app("Game.exe", 1.0, false)};
  const std::vector<bx::AudioApp> changed = {named_app("Discord.exe", 0.5, true), named_app("Game.exe", 1.0, false)};
  expect(failures, bx::audio_apps_equal(quiet, changed), "a gain change is not a routing change");
  expect(failures, !bx::audio_app_controls_equal(quiet, changed), "a gain change is seen as a live control change");
  expect(failures, bx::audio_app_controls_equal(quiet, quiet), "the same routes have the same controls");
  const bx::Config quiet_config = apps_config(quiet);
  const bx::Config changed_config = apps_config(changed);
  expect(failures, bx::config_change_bits(quiet_config, changed_config) == 0,
         "a gain or mute change never rebuilds the outputs");
  const bx::AudioRoutingPlan plan = bx::plan_audio_routing(changed_config);
  expect(failures, plan.apps.size() == 2 && plan.apps[0].volume == 0.5 && plan.apps[0].muted &&
                       plan.apps[0].track == bx::kAudioAppFirstTrack,
         "the running plan carries the new gain on the slot's own track");

  // A different program is a routing change and does rebuild; the rules stay separate.
  const std::vector<bx::AudioApp> other = {named_app("Other.exe", 0.5, true), named_app("Game.exe", 1.0, false)};
  expect(failures, !bx::audio_apps_equal(quiet, other), "another program is a different route");
  expect(failures, (bx::config_change_bits(quiet_config, apps_config(other)) & bx::kConfigRebuilds) != 0,
         "another program still rebuilds the outputs");

  // --- unified mixer helpers ---
  const auto mixer_source = [](const char* id, const char* kind, const char* device, const char* exe) {
    bx::MixerSource source;
    source.id = id;
    source.kind = kind;
    source.device_id = device;
    source.exe = exe;
    source.name = id;
    return source;
  };

  // First output and input stay on the legacy WASAPI helpers; extra devices get one view channel each
  // starting at 3, at most twelve independent devices total.
  {
    bx::Config mixer;
    mixer.mixer_enabled = true;
    mixer.audio_sources = {
        mixer_source("out-default", "output", "default", ""),
        mixer_source("in-default", "input", "default", ""),
        mixer_source("out-a", "output", "{0.0.0.00000000}.{a}", ""),
        mixer_source("in-a", "input", "{0.0.0.00000000}.{mic}", ""),
    };
    const std::vector<bx::MixerDeviceBinding> bindings =
        bx::plan_mixer_devices(mixer, "{0.0.0.00000000}.{a}", "{0.0.0.00000000}.{mic}");
    expect(failures, bindings.size() == 4, "one device binding per configured source");
    expect(failures, bindings[0].legacy && !bindings[0].input && bindings[0].device_id == "default" &&
                          bindings[0].view_channel == 0,
           "the first output keeps the legacy helper and its default id");
    expect(failures, bindings[1].legacy && bindings[1].input && bindings[1].device_id == "default",
           "the first input keeps the legacy helper and its default id");
    expect(failures, bindings[2].duplicate && !bindings[2].warning.empty() && bindings[2].view_channel == 0,
           "default resolving to the same endpoint as an explicit output skips the duplicate with no channel");
    expect(failures, bindings[3].duplicate && !bindings[3].warning.empty() && bindings[3].view_channel == 0,
           "default resolving to the same endpoint as an explicit input skips the duplicate with no channel");
    expect(failures, !bindings[0].duplicate && !bindings[1].duplicate,
           "the first entries of each direction are not duplicates of themselves");
    {
      bx::Config named = mixer;
      named.audio_sources[1].name = "Microphone";
      const std::vector<bx::MixerDeviceBinding> why =
          bx::plan_mixer_devices(named, "{0.0.0.00000000}.{a}", "{0.0.0.00000000}.{mic}");
      expect(failures, why[3].warning.find("Microphone") != std::string::npos &&
                            why[3].warning.find(bx::kSystemDefaultDevice) != std::string::npos,
             "a duplicate names the source that already records it and says when that is the Windows default");
    }
    const std::vector<bx::MixerDeviceBinding> distinct =
        bx::plan_mixer_devices(mixer, "{0.0.0.00000000}.{other}", "{0.0.0.00000000}.{other-mic}");
    expect(failures, distinct.size() == 4 && !distinct[2].duplicate && !distinct[2].legacy &&
                          distinct[2].view_channel == 3,
           "the second output is an independent source on channel 3");
    expect(failures, !distinct[3].duplicate && !distinct[3].legacy && distinct[3].view_channel == 4,
           "the second input is an independent source on channel 4");
    mixer.audio_sources[2].muted = true;
    expect(failures, bx::mixer_output_muted(mixer.audio_sources, distinct, "{0.0.0.00000000}.{a}") &&
                         !bx::mixer_output_muted(mixer.audio_sources, distinct, "{0.0.0.00000000}.{other}"),
           "a muted endpoint blocks the backup for its own sessions only");
    mixer.audio_sources[2].muted = false;
    mixer.audio_sources[2].volume = 0;
    expect(failures, bx::mixer_output_muted(mixer.audio_sources, distinct, "{0.0.0.00000000}.{a}"),
           "a device fader at zero also blocks the backup");

    // A pinned device is never substituted: a missing explicit id stays exact and is reported.
    bx::Config pinned;
    pinned.mixer_enabled = true;
    pinned.audio_sources = {mixer_source("out-pinned", "output", "{0.0.0.00000000}.{missing}", "")};
    const std::vector<std::string> known = {"default", "{0.0.0.00000000}.{present}"};
    const std::vector<bx::MixerDeviceBinding> missing =
        bx::plan_mixer_devices(pinned, "{0.0.0.00000000}.{present}", std::string(), &known, nullptr);
    expect(failures, missing[0].missing && !missing[0].warning.empty() &&
                          missing[0].device_id == "{0.0.0.00000000}.{missing}",
           "a pinned missing device is reported and never replaced by the default");

    // A disabled first output does not hold the legacy slot's endpoint; the next enabled output still
    // gets an independent source.
    bx::Config skipped;
    skipped.mixer_enabled = true;
    bx::MixerSource off = mixer_source("out-off", "output", "default", "");
    off.enabled = false;
    skipped.audio_sources = {off, mixer_source("out-b", "output", "{0.0.0.00000000}.{b}", "")};
    const std::vector<bx::MixerDeviceBinding> next =
        bx::plan_mixer_devices(skipped, "{0.0.0.00000000}.{c}", std::string());
    expect(failures, next[0].legacy && !next[0].duplicate && next[1].view_channel == 3 && !next[1].duplicate,
           "a disabled legacy device does not block the next enabled output");

    // Twelve extra devices fill channels 3..14; the thirteenth is refused without a zero channel.
    bx::Config many;
    many.mixer_enabled = true;
    many.audio_sources.push_back(mixer_source("legacy", "output", "default", ""));
    for (int i = 0; i < 13; ++i) {
      const std::string id = "out-" + std::to_string(i);
      const std::string device = "{0.0.0.00000000}.{dev" + std::to_string(i) + "}";
      many.audio_sources.push_back(mixer_source(id.c_str(), "output", device.c_str(), ""));
    }
    const std::vector<bx::MixerDeviceBinding> capped = bx::plan_mixer_devices(many, std::string(), std::string());
    expect(failures, capped.size() == 14 && capped[1].view_channel == 3 && capped[12].view_channel == 14,
           "twelve independent devices use channels 3 through 14");
    expect(failures, capped[13].over_limit && !capped[13].duplicate && capped[13].view_channel == 0 &&
                          !capped[13].warning.empty(),
           "a thirteenth independent device is refused with a warning, not a zero mask");
  }

  // Noise gate threshold: -60 is off; otherwise open is the threshold and close is five dB lower.
  // The legacy config flag applies only outside the universal mixer, where the input threshold owns it.
  {
    double open = 0.0, close = 0.0;
    expect(failures, !bx::mixer_gate_thresholds(-60, open, close), "-60 disables the noise gate");
    expect(failures, bx::mixer_gate_thresholds(-26, open, close) && open == -26.0 && close == -31.0,
           "the gate opens at the chosen threshold and closes five dB below it");
    expect(failures, bx::mixer_gate_thresholds(8, open, close) && open == 0.0 && close == -5.0,
           "a threshold above full scale clamps to zero dB");
    bx::Config legacy_gate;
    legacy_gate.mic_noise_gate = true;
    expect(failures, bx::mixer_legacy_noise_gate(legacy_gate),
           "legacy mode keeps the config mic noise gate");
    legacy_gate.mixer_enabled = true;
    expect(failures, !bx::mixer_legacy_noise_gate(legacy_gate),
           "universal mixer leaves the gate to the input source threshold");
  }

  // Binding refresh compares fresh keys/missing/duplicate: an unchanged plan needs no reconfigure,
  // while a default and pinned endpoint converging or a pinned device disappearing and returning do.
  {
    bx::Config pair;
    pair.mixer_enabled = true;
    pair.audio_sources = {
        mixer_source("out-default", "output", "default", ""),
        mixer_source("out-pinned", "output", "{0.0.0.00000000}.{b}", ""),
    };
    const std::vector<std::string> known = {"default", "{0.0.0.00000000}.{a}", "{0.0.0.00000000}.{b}"};
    const std::vector<bx::MixerDeviceBinding> apart =
        bx::plan_mixer_devices(pair, "{0.0.0.00000000}.{a}", std::string(), &known, nullptr);
    const std::vector<bx::MixerDeviceBinding> again =
        bx::plan_mixer_devices(pair, "{0.0.0.00000000}.{a}", std::string(), &known, nullptr);
    const std::vector<bx::MixerDeviceBinding> converged =
        bx::plan_mixer_devices(pair, "{0.0.0.00000000}.{b}", std::string(), &known, nullptr);
    const std::vector<bx::MixerDeviceBinding> resolved =
        bx::plan_mixer_devices(pair, "{0.0.0.00000000}.{a}", std::string(), &known, nullptr);
    expect(failures, apart.size() == 2 && !apart[0].duplicate && !apart[1].duplicate &&
                          apart[0].endpoint_key == "{0.0.0.00000000}.{a}" &&
                          apart[1].endpoint_key == "{0.0.0.00000000}.{b}",
           "default and pinned outputs name separate endpoints while the default is elsewhere");
    expect(failures, !bx::mixer_bindings_need_refresh(apart, again),
           "unchanged fresh bindings never ask for a reconfigure");
    expect(failures, converged[1].duplicate && bx::mixer_bindings_need_refresh(apart, converged),
           "default converging on the pinned endpoint raises a duplicate and asks for a refresh");
    expect(failures, !resolved[1].duplicate && bx::mixer_bindings_need_refresh(converged, resolved),
           "default moving away clears the duplicate and asks for a refresh");

    bx::Config solo;
    solo.mixer_enabled = true;
    solo.audio_sources = {
        mixer_source("in-other", "input", "{0.0.0.00000000}.{other}", ""),
        mixer_source("in-pinned", "input", "{0.0.0.00000000}.{mic}", ""),
    };
    const std::vector<std::string> present = {"default", "{0.0.0.00000000}.{other}", "{0.0.0.00000000}.{mic}"};
    const std::vector<std::string> absent = {"default", "{0.0.0.00000000}.{other}"};
    const std::vector<bx::MixerDeviceBinding> here =
        bx::plan_mixer_devices(solo, std::string(), "{0.0.0.00000000}.{mic}", nullptr, &present);
    const std::vector<bx::MixerDeviceBinding> gone =
        bx::plan_mixer_devices(solo, std::string(), std::string(), nullptr, &absent);
    const std::vector<bx::MixerDeviceBinding> back =
        bx::plan_mixer_devices(solo, std::string(), "{0.0.0.00000000}.{mic}", nullptr, &present);
    expect(failures, !here[1].missing && here[1].view_channel == 3 && gone[1].missing &&
                          gone[1].view_channel == 0 && bx::mixer_bindings_need_refresh(here, gone),
           "a pinned device disappearing marks the binding missing and asks for a refresh");
    expect(failures, !back[1].missing && back[1].view_channel == 3 &&
                          bx::mixer_bindings_need_refresh(gone, back) &&
                          !bx::mixer_bindings_need_refresh(here, back),
           "a pinned device reappearing rebinds once and settles unchanged");
  }

  // Automatic mode excludes enabled manual apps and the captured game by preference, preserving their
  // own gain and mute, while a disabled manual route does not exclude the program.
  {
    bx::Config mixer;
    mixer.mixer_enabled = true;
    bx::AutoAudioPref saved;
    saved.volume = 0.4;
    saved.muted = true;
    mixer.audio_app_prefs["discord.exe"] = saved;
    mixer.audio_sources = {
        mixer_source("app-discord", "app", "", "Discord.exe"),
        mixer_source("app-off", "app", "", "Firefox.exe"),
        mixer_source("game", "game", "", ""),
    };
    mixer.audio_sources[1].enabled = false;
    const bx::AutoAudioPrefs prefs = bx::mixer_auto_prefs(mixer, "Game.exe", mixer.audio_app_prefs);
    const auto discord = prefs.find("discord.exe");
    const auto firefox = prefs.find("firefox.exe");
    const auto game = prefs.find("game.exe");
    expect(failures, discord != prefs.end() && discord->second.excluded && discord->second.volume == 0.4 &&
                          discord->second.muted,
           "an enabled manual app is excluded from automatic audio and keeps its gain and mute");
    expect(failures, firefox == prefs.end(), "a disabled manual app is not excluded from automatic audio");
    expect(failures, game != prefs.end() && game->second.excluded,
           "an enabled game source excludes the captured game from automatic audio");
    expect(failures, mixer.audio_app_prefs.find("discord.exe")->second.excluded == false &&
                          mixer.audio_app_prefs.find("firefox.exe") == mixer.audio_app_prefs.end(),
           "building the exclusion preferences never mutates the saved preferences");

    bx::Config off = mixer;
    off.mixer_enabled = false;
    const bx::AutoAudioPrefs untouched = bx::mixer_auto_prefs(off, "Game.exe", mixer.audio_app_prefs);
    expect(failures, untouched.size() == mixer.audio_app_prefs.size() &&
                          untouched.find("discord.exe")->second.excluded == false,
           "mixer preferences are ignored while the mixer is off");
  }

  // The automatic group's own controls are read once from its first enabled source.
  {
    bx::Config mixer;
    mixer.mixer_enabled = true;
    bx::MixerSource auto_off = mixer_source("auto-off", "auto", "", "");
    auto_off.enabled = false;
    auto_off.volume = 0.2;
    auto_off.muted = true;
    bx::MixerSource auto_on = mixer_source("auto", "auto", "", "");
    auto_on.volume = 0.5;
    auto_on.muted = false;
    mixer.audio_sources = {auto_off, auto_on};
    double volume = 0.0;
    bool muted = true;
    expect(failures, bx::mixer_auto_group_controls(mixer, volume, muted) && volume == 0.5 && !muted,
           "the automatic group controls come from its enabled source once");
    mixer.audio_sources[1].enabled = false;
    expect(failures, !bx::mixer_auto_group_controls(mixer, volume, muted),
           "a disabled automatic group contributes no controls");
  }

  // Isolated track and one-word state mapping for the protocol's mixer states.
  {
    expect(failures, bx::mixer_isolated_track(1u) == 0, "mix-only is reported as track zero");
    expect(failures, bx::mixer_isolated_track((1u << 0) | (1u << 2)) == 3,
           "one isolated track bit is reported as its 1-based track number");
    expect(failures, bx::mixer_isolated_track(0u) == 0,
           "an empty mask has no isolated track");
    bx::MixerStateFacts facts;
    expect(failures, bx::mixer_state_name(facts) == "waiting", "an available-less source waits");
    facts.available = true;
    expect(failures, bx::mixer_state_name(facts) == "ready", "an available idle source is ready");
    facts.capturing = true;
    expect(failures, bx::mixer_state_name(facts) == "recording", "an available capturing source records");
    facts.muted = true;
    expect(failures, bx::mixer_state_name(facts) == "muted", "mute is reported before capture state");
    facts.enabled = false;
    expect(failures, bx::mixer_state_name(facts) == "off", "a disabled source is off");
    facts.enabled = true;
    facts.muted = false;
    facts.failed = true;
    expect(failures, bx::mixer_state_name(facts) == "failed", "a failed source reports failed");

    // The Desktop group: armed while the pipeline runs, failed only with no connected lane.
    bool available = false, failed = false;
    bx::desktop_group_facts(true, false, false, available, failed);
    expect(failures, available && !failed, "an idle Desktop group with its pipeline on is available");
    bx::desktop_group_facts(false, false, false, available, failed);
    expect(failures, !available && !failed, "a Desktop group with its pipeline off waits");
    bx::desktop_group_facts(true, false, true, available, failed);
    expect(failures, failed, "a Desktop group whose only lane failed is failed");
    bx::desktop_group_facts(true, true, true, available, failed);
    expect(failures, available && !failed, "a connected lane outweighs a failed one");
  }

  // Universal-mixer span metadata: only a dedicated bus whose auto_mixers mask is live is renamed by
  // the journal. Track 1 keeps the planner's exact membership, standalone app/device tracks and their
  // source ids are untouched, and an isolated-only role survives the span label.
  {
    bx::AudioRoutingPlan span;
    span.track_count = 6;
    span.auto_mixers[0] = 1u << 2;            // track 3, isolated only
    span.auto_mixers[1] = 0;                 // no lane on track 4
    span.auto_mixers[2] = (1u << 0) | (1u << 4);  // track 5, in the mix
    span.auto_mixers[3] = 1u << 5;           // track 6, reserved isolated other bus
    const auto add_track = [&span](int track, const char* role, const char* title,
                                   std::vector<std::string> sources) {
      bx::AudioTrackInfo info;
      info.track = track;
      info.role = role;
      info.title = title;
      info.sources = std::move(sources);
      span.tracks.push_back(std::move(info));
    };
    add_track(1, "mix", "BuffrX Mix", {"desktop", "mixer:out-b"});
    add_track(2, "desktop", "BuffrX Desktop", {"desktop"});
    add_track(3, "isolated", "BuffrX Track 3", {"auto:bus:3"});
    add_track(4, "application", "BuffrX Discord", {"app:discord.exe"});
    add_track(5, "application", "BuffrX Old", {"auto:bus:5"});
    add_track(6, "empty", "BuffrX Track 6", {});
    std::vector<std::vector<std::string>> names(4);
    names[0] = {"Spotify"};
    names[1] = {"Should not overwrite"};
    names[2] = {"Chrome", "Firefox"};
    names[3] = {"Other audio"};
    bx::mixer_apply_auto_span_names(span, names);
    const auto span_has = [&span](int track, const char* source) {
      const std::vector<std::string>& sources = span.tracks[static_cast<size_t>(track - 1)].sources;
      return std::find(sources.begin(), sources.end(), source) != sources.end();
    };
    expect(failures,
           span.tracks[0].sources == std::vector<std::string>{"desktop", "mixer:out-b"} &&
               span.tracks[0].title == "BuffrX Mix" && span.tracks[0].role == "mix",
           "universal span metadata preserves the planner's mix membership and title");
    expect(failures,
           span.tracks[2].role == "isolated" && span.tracks[2].sources == std::vector<std::string>{"auto:bus:3"} &&
               span.tracks[2].title == "BuffrX Spotify",
           "a dedicated isolated automatic lane is renamed without losing its role or bus id");
    expect(failures,
           span.tracks[3].sources == std::vector<std::string>{"app:discord.exe"} &&
               span.tracks[3].title == "BuffrX Discord",
           "a standalone app track is never overwritten by automatic journal names");
    expect(failures,
           span.tracks[4].role == "application" &&
               span.tracks[4].sources == std::vector<std::string>{"auto:bus:5"} &&
               span.tracks[4].title == "BuffrX Chrome + Firefox",
           "a live bus in the mix gets its journal names and keeps its own source id");
    expect(failures,
           span.tracks[5].role == "isolated" && span_has(6, "auto:bus:6") &&
               span.tracks[5].title == "BuffrX Other audio",
           "a reserved empty other-lane track becomes its bus without joining the mix");
  }

  // A game or an own-track app that closed before the save: its sound is still in the ring, so its track keeps a name
  // and stays in the mix's list.
  {
    bx::AudioRoutingPlan closed;
    closed.track_count = 5;
    const auto add_track = [&closed](int track, const char* role, std::vector<std::string> sources) {
      bx::AudioTrackInfo info;
      info.track = track;
      info.role = role;
      info.title = "BuffrX Track " + std::to_string(track);
      info.sources = std::move(sources);
      closed.tracks.push_back(std::move(info));
    };
    add_track(1, "mix", {"desktop:group"});
    add_track(2, "microphone", {"mic"});
    add_track(3, "desktop", {"desktop:group"});
    add_track(4, "empty", {});
    add_track(5, "empty", {});
    bx::mixer_apply_group_span_names(closed, {"Marvel-Win64-Shipping"}, {});
    expect(failures,
           closed.tracks[3].role == "application" && closed.tracks[3].title == "BuffrX Marvel-Win64-Shipping" &&
               closed.tracks[3].sources == std::vector<std::string>{bx::kAudioGameSource},
           "a game that closed before the save keeps its track");
    expect(failures,
           closed.tracks[0].sources == std::vector<std::string>{"desktop:group", bx::kAudioGameSource},
           "the closed game's sound is listed in the mix");
    expect(failures, closed.tracks[4].role == "empty" && closed.tracks[2].role == "desktop",
           "a track with no history in the clip stays as planned");
    bx::mixer_apply_group_span_names(closed, {"Another"}, {"Discord"});
    expect(failures,
           closed.tracks[3].title == "BuffrX Marvel-Win64-Shipping" && closed.tracks[4].title == "BuffrX Discord" &&
               closed.tracks[0].sources.size() == 3,
           "a labelled track is left alone and a closed own-track app is named too");
  }

  // Universal mixer planner fallback and automatic masks.
  {
    bx::Config legacy;
    legacy.mixer_enabled = false;
    legacy.audio_capture_mode = "apps";
    legacy.audio_tracks = 4;
    legacy.audio_apps = {named_app("Discord.exe", 0.5, false)};
    legacy.audio_sources = {mixer_source("out", "output", "default", ""),
                            mixer_source("auto", "auto", "", "")};
    const bx::AudioRoutingPlan direct = bx::plan_audio_routing(legacy);
    const bx::AudioRoutingPlan fallback = bx::plan_mixer_audio(legacy);
    expect(failures,
           bx::audio_track_metadata(fallback).dump() == bx::audio_track_metadata(direct).dump() &&
               fallback.track_count == direct.track_count && fallback.desktop_mixers == direct.desktop_mixers &&
               fallback.mic_mixers == direct.mic_mixers && fallback.apps.size() == direct.apps.size(),
           "with mixer_enabled false plan_mixer_audio falls back to the legacy planner and ignores audio_sources");
    legacy.audio_capture_mode = "auto";
    bx::AutoAudioLane lane;
    lane.track = 3;
    lane.exe = "Discord.exe";
    lane.name = "Discord";
    lane.state = "connected";
    const bx::AudioRoutingPlan direct_auto = bx::plan_auto_audio_routing(legacy, {lane});
    const bx::AudioRoutingPlan fallback_auto = bx::plan_mixer_audio(legacy, {}, {lane});
    expect(failures,
           bx::audio_track_metadata(fallback_auto).dump() == bx::audio_track_metadata(direct_auto).dump() &&
               fallback_auto.track_count == 6 && fallback_auto.mic_mixers == direct_auto.mic_mixers,
           "legacy automatic planning with lanes also falls back unchanged");

    bx::Config mixer;
    mixer.mixer_enabled = true;
    mixer.audio_sources = {mixer_source("out", "output", "default", ""),
                           mixer_source("auto", "auto", "", "")};
    bx::AutoAudioLane discord;
    discord.track = 3;
    discord.exe = "Discord.exe";
    discord.name = "Discord";
    discord.state = "connected";
    bx::AutoAudioLane other;
    other.track = 6;
    other.name = "Other audio";
    other.other = true;
    bx::AutoAudioApp member;
    member.exe = "Chrome.exe";
    member.name = "Chrome";
    member.state = "connected";
    other.apps = {member};
    const bx::AudioRoutingPlan with_output = bx::plan_mixer_audio(mixer, {}, {discord, other});
    const uint32_t lane3 = 1u << 2;
    const uint32_t lane4 = 1u << 3;
    const uint32_t lane5 = 1u << 4;
    const uint32_t lane6 = 1u << 5;
    const auto plan_has = [](const bx::AudioRoutingPlan& route, int track, const char* source) {
      const std::vector<std::string>& sources = route.tracks[static_cast<size_t>(track - 1)].sources;
      return std::find(sources.begin(), sources.end(), source) != sources.end();
    };
    expect(failures,
           with_output.auto_mixers[0] == lane3 && with_output.auto_mixers[1] == lane4 &&
               with_output.auto_mixers[2] == lane5 && with_output.auto_mixers[3] == lane6,
           "auto_mixers keeps the stable lane masks independent of which bus currently has an app");
    expect(failures,
           with_output.source_mixers[1] == 0x3cu && (with_output.source_mixers[1] & 1u) == 0 &&
               with_output.tracks[2].role == "isolated" && with_output.tracks[5].role == "isolated" &&
               plan_has(with_output, 4, "auto:bus:4") && plan_has(with_output, 5, "auto:bus:5") &&
               !plan_has(with_output, 1, "auto:bus:3") && !plan_has(with_output, 1, "auto:bus:4") &&
               !plan_has(with_output, 1, "auto:bus:5") && !plan_has(with_output, 1, "auto:bus:6") &&
               plan_has(with_output, 1, "desktop"),
           "an enabled output isolates automatic lanes from the mix and leaves the desktop on track 1");
    bx::Config auto_only;
    auto_only.mixer_enabled = true;
    auto_only.audio_sources = {mixer_source("auto", "auto", "", "")};
    const bx::AudioRoutingPlan without_output = bx::plan_mixer_audio(auto_only, {}, {discord, other});
    expect(failures,
           without_output.auto_mixers[0] == (lane3 | 1u) && without_output.auto_mixers[1] == (lane4 | 1u) &&
               without_output.auto_mixers[2] == (lane5 | 1u) && without_output.auto_mixers[3] == (lane6 | 1u) &&
               without_output.source_mixers[0] == 0x3du &&
               plan_has(without_output, 1, "auto:bus:3") && plan_has(without_output, 1, "auto:bus:4") &&
               plan_has(without_output, 1, "auto:bus:5") && plan_has(without_output, 1, "auto:bus:6") &&
               without_output.tracks[2].role == "application" && without_output.tracks[5].role != "isolated",
           "without an output enabled automatic lanes carry the mix bit and appear on track 1");
  }

  // Group mixer plan: six fixed tracks, Desktop on 3, game on 4, moved app on 5 and the hidden spare on 6.
  {
    const auto source = [](const char* id, const char* kind, bool enabled) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.name = id;
      entry.enabled = enabled;
      return entry;
    };
    bx::Config config;
    config.mixer_enabled = true;
    bx::MixerSource desktop = source("desktop-1", "desktop", true);
    bx::MixerSource mic = source("in-1", "input", true);
    mic.device_id = "default";
    bx::MixerSource off_mic = source("in-2", "input", false);
    off_mic.device_id = "mic-2";
    bx::MixerSource output = source("out-1", "output", true);
    output.device_id = "speaker";
    config.audio_sources = {desktop, mic, off_mic, output};

    bx::AutoAudioLane lane4;
    lane4.track = 4;
    lane4.exe = "game.exe";
    lane4.name = "Game";
    lane4.state = "connected";
    bx::AutoAudioLane lane5;
    lane5.track = 5;
    lane5.exe = "Discord.exe";
    lane5.name = "Discord";
    lane5.state = "connected";
    bx::AutoAudioApp lane5_app;
    lane5_app.key = "discord.exe";
    lane5.apps = {lane5_app};
    lane5.roots.push_back({42, 0});

    const bx::AudioRoutingPlan plan = bx::plan_group_mixer_audio(config, {lane4, lane5});
    expect(failures, plan.track_count == 6 && plan.tracks.size() == 6 && !plan.desktop_captured &&
                         plan.spare_mixers == 0x20u && bx::audio_track_count(config) == 6,
           "the group plan has six tracks, the spare bus and track_count 6");
    expect(failures, plan.source_mixers == std::vector<uint32_t>{0x05u, 0x23u, 0u, 0x05u} &&
                         plan.source_warnings.size() == 4 && plan.source_warnings[0].empty() &&
                         plan.source_warnings[1].empty() && plan.source_warnings[2].empty() &&
                         plan.source_warnings[3].empty(),
           "desktop/output feed tracks 1+3, enabled input feeds 1+2+6 and disabled sources stay 0");
    {
      bx::Config assigned = config;
      assigned.audio_sources[1].device_track = 4;
      assigned.audio_sources[3].device_track = 6;
      const bx::AudioRoutingPlan routed = bx::plan_group_mixer_audio(assigned, {lane4, lane5});
      expect(failures, routed.source_mixers == std::vector<uint32_t>{0x05u, 0x09u, 0u, 0x21u} &&
                           routed.auto_mixers[1] == 0u && routed.auto_mixers[2] == 0x11u &&
                           routed.spare_mixers == 0u && bx::spare_track_index(routed) == -1,
             "device stems replace the chosen buses, feed the mix and never enter the old shared stem");
      expect(failures, routed.tracks[3].role == "microphone" && routed.tracks[3].sources == std::vector<std::string>{"microphone"} &&
                           routed.tracks[5].role == "desktop" && routed.tracks[5].sources == std::vector<std::string>{"desktop"} &&
                           routed.tracks[0].sources == std::vector<std::string>{"desktop:group", "microphone", "app:discord.exe", "desktop"},
             "device stems have device labels, appear exactly once in the mix and keep track six visible");
      assigned.audio_sources[3].enabled = false;
      const bx::AudioRoutingPlan disabled = bx::plan_group_mixer_audio(assigned, {lane4, lane5});
      expect(failures, disabled.spare_mixers == 0x20u && bx::spare_track_index(disabled) == 5 &&
                           disabled.source_mixers[1] == 0x29u,
             "a disabled device gives its stem back to the backup and isolated mics still feed the backup");
      std::string error;
      expect(failures, bx::valid_mixer_sources(bx::mixer_sources_json(assigned.audio_sources), error, true),
             "group device tracks can be saved");
      assigned.audio_sources[3].device_track = 4;
      expect(failures, !bx::valid_mixer_sources(bx::mixer_sources_json(assigned.audio_sources), error, true),
             "two device settings cannot claim the same stem");
      assigned.audio_sources[3].device_track = 6;
      expect(failures, (bx::config_change_bits(config, assigned) & bx::kConfigRebuilds) != 0,
             "changing a device stem is a recording topology change");
    }
    expect(failures, plan.auto_mixers[0] == 0x05u && plan.auto_mixers[1] == 0x09u &&
                         plan.auto_mixers[2] == 0x11u && plan.auto_mixers[3] == 0u,
           "the auto lane masks follow Desktop, track 4 and track 5");
    expect(failures, plan.tracks[0].track == 1 && plan.tracks[0].role == "mix" &&
                         plan.tracks[0].title == "BuffrX Mix" &&
                         plan.tracks[0].sources ==
                             std::vector<std::string>{"microphone", "desktop:group", "desktop", "app:game",
                                                      "app:discord.exe"},
           "the mix is the ordered union of tracks 2 through 5");
    expect(failures, plan.tracks[1].track == 2 && plan.tracks[1].role == "microphone" &&
                         plan.tracks[1].title == "BuffrX Microphone" &&
                         plan.tracks[1].sources == std::vector<std::string>{"microphone"},
           "track 2 is the enabled microphone track");
    expect(failures, plan.tracks[2].track == 3 && plan.tracks[2].role == "desktop" &&
                         plan.tracks[2].title == "BuffrX Desktop" &&
                         plan.tracks[2].sources == std::vector<std::string>{"desktop:group", "desktop"},
           "track 3 holds the Desktop group bus and enabled output devices");
    expect(failures, plan.tracks[3].track == 4 && plan.tracks[3].role == "application" &&
                         plan.tracks[3].title == "BuffrX Game" &&
                         plan.tracks[3].sources == std::vector<std::string>{"app:game"} &&
                         plan.tracks[4].track == 5 && plan.tracks[4].role == "application" &&
                         plan.tracks[4].title == "BuffrX Discord" &&
                         plan.tracks[4].sources == std::vector<std::string>{"app:discord.exe"} &&
                         plan.tracks[5].track == 6 && plan.tracks[5].role == "isolated" &&
                         plan.tracks[5].title == "BuffrX Spare" &&
                         plan.tracks[5].sources == std::vector<std::string>{"spare"},
           "tracks 4, 5 and 6 carry the game lane, moved app and spare identities");
    expect(failures, bx::spare_track_index(plan) == 5, "the hidden spare is found by its source id");
    {
      bx::SpareDecision dropped;
      dropped.map = {0, 1, 2, 3, 4};
      const bx::AudioRoutingPlan after = bx::plan_after_spare(plan, dropped);
      expect(failures, after.track_count == 5 && after.tracks.size() == 5 &&
                           after.tracks[4].track == 5 && after.tracks[4].title == "BuffrX Discord" &&
                           bx::spare_track_index(after) == -1,
             "dropping the spare keeps five tracks renumbered 1..5 without the spare identity");
      bx::SpareDecision used;
      used.used = true;
      used.map = {5, 1, 2, 3, 4};
      const bx::AudioRoutingPlan with_spare = bx::plan_after_spare(plan, used);
      expect(failures, with_spare.track_count == 5 && with_spare.tracks.size() == 5 &&
                           with_spare.tracks[0].track == 1 && with_spare.tracks[0].role == "mix" &&
                           with_spare.tracks[0].title == "BuffrX Mix" &&
                           with_spare.tracks[0].sources ==
                               std::vector<std::string>{"microphone", "desktop:group", "desktop",
                                                        "app:game", "app:discord.exe", "spare"} &&
                           with_spare.tracks[1].track == 2 && with_spare.tracks[1].role == "microphone",
             "the spare as track 1 becomes the mix with its source appended and the old mix dropped");
      const bx::AudioRoutingPlan unchanged = bx::plan_after_spare(plan, bx::SpareDecision{});
      expect(failures, unchanged.track_count == plan.track_count &&
                           unchanged.tracks.size() == plan.tracks.size() &&
                           unchanged.tracks[5].role == "isolated",
             "an empty map leaves the plan unchanged");
    }

    const bx::AudioRoutingPlan routed = bx::plan_mixer_audio(config, {}, {lane4, lane5});
    expect(failures, routed.track_count == 6 && routed.spare_mixers == 0x20u &&
                         routed.tracks[2].sources == plan.tracks[2].sources &&
                         routed.auto_mixers[1] == 0x09u,
           "plan_mixer_audio routes a desktop-group config through the group plan");

    bx::Config off = config;
    off.audio_sources[0].enabled = false;
    off.audio_sources[3].enabled = false;
    const bx::AudioRoutingPlan off_plan = bx::plan_group_mixer_audio(off, {});
    expect(failures, off_plan.source_mixers[0] == 0 && off_plan.source_mixers[3] == 0 &&
                         off_plan.auto_mixers[0] == 0 && off_plan.tracks[2].role == "empty" &&
                         off_plan.tracks[2].title == "BuffrX Track 3" && off_plan.tracks[2].sources.empty(),
           "a disabled desktop source gives no Desktop lane mask and an empty track 3");

    const bx::AudioRoutingPlan no_lanes = bx::plan_group_mixer_audio(config, {});
    expect(failures, no_lanes.auto_mixers[1] == 0 && no_lanes.auto_mixers[2] == 0 &&
                         no_lanes.tracks[3].role == "empty" && no_lanes.tracks[3].title == "BuffrX Track 4" &&
                         no_lanes.tracks[3].sources.empty() && no_lanes.tracks[4].role == "empty" &&
                         no_lanes.tracks[4].title == "BuffrX Track 5" && no_lanes.tracks[4].sources.empty() &&
                         no_lanes.tracks[0].sources ==
                             std::vector<std::string>{"microphone", "desktop:group", "desktop"},
           "no track 4 or 5 lane leaves those tracks empty and their masks off");

    bx::Config unsupported = config;
    unsupported.audio_sources.push_back(source("app-1", "app", true));
    const bx::AudioRoutingPlan unsupported_plan = bx::plan_group_mixer_audio(unsupported, {});
    expect(failures, unsupported_plan.source_mixers[4] == 0 &&
                         unsupported_plan.source_warnings[4] == "This audio source kind is no longer supported.",
           "an old source kind is warned unsupported in a group plan");
  }

  // An extra output on the default endpoint is redundant: the Desktop source already records it.
  {
    const auto source = [](const char* id, const char* kind, const char* device) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.name = id;
      entry.enabled = true;
      if (device) entry.device_id = device;
      return entry;
    };
    bx::Config config;
    config.mixer_enabled = true;
    config.audio_sources = {source("desktop-1", "desktop", ""), source("out-case", "output", "DeFaUlT"),
                            source("out-empty", "output", ""), source("out-extra", "output", "speaker-2")};
    const bx::AudioRoutingPlan plan = bx::plan_group_mixer_audio(config, {});
    expect(failures, plan.source_mixers.size() == 4 && plan.source_mixers[0] == 0x05u &&
                         plan.source_mixers[1] == 0u && plan.source_mixers[2] == 0u &&
                         plan.source_mixers[3] == 0x05u,
           "enabled outputs on the default endpoint get mask 0 while an extra device stays active");
    expect(failures, plan.source_warnings.size() == 4 &&
                         plan.source_warnings[1] == "Sound already records the default output." &&
                         plan.source_warnings[2] == "Sound already records the default output." &&
                         plan.source_warnings[3].empty(),
           "a default or empty output device warns that Sound already records it");
    expect(failures, plan.tracks[2].role == "desktop" &&
                         plan.tracks[2].sources == std::vector<std::string>{"desktop:group", "mixer:out-extra"},
           "the default-endpoint output is not in track 3's sources");
  }

  // Several streams of one program put together (stream_mixer.h): 1000 frames a second, so a frame is a millisecond.
  {
    constexpr uint64_t kMs = 1000000;
    constexpr uint64_t kStart = 90ull * 24 * 3600 * 1000 * kMs;  // a machine that is up for ninety days
    const std::vector<float> ones(20 * 2, 1.0f), twos(20 * 2, 2.0f);
    std::vector<float> out;
    uint64_t at = 0;

    bx::StreamMixer one(1000, 2);
    one.feed(1, ones.data(), 20, kStart);
    expect(failures, one.take(kStart + 100 * kMs, out, at) && out == ones && at == kStart, "one stream comes out as it went in");
    expect(failures, !one.take(kStart + 100 * kMs, out, at), "and only once");
    one.feed(1, ones.data(), 20, kStart + 27 * kMs);
    expect(failures, one.take(kStart + 200 * kMs, out, at) && at == kStart + 20 * kMs, "a clock that is 7 ms off makes no gap");
    one.feed(1, ones.data(), 20, kStart + 140 * kMs);
    expect(failures, one.take(kStart + 200 * kMs, out, at) && at == kStart + 140 * kMs, "a real pause stays a pause");

    bx::StreamMixer two(1000, 2);
    two.feed(1, ones.data(), 20, kStart);
    two.feed(2, twos.data(), 20, kStart + 10 * kMs);
    expect(failures, two.take(kStart + 100 * kMs, out, at) && out.size() == 60 && out[0] == 1.0f && out[2 * 10] == 3.0f && out[2 * 29] == 2.0f,
           "two streams are added where they play together");
    two.feed(3, twos.data(), 20, kStart + 20 * kMs);
    expect(failures, two.take(kStart + 100 * kMs, out, at) && out.size() == 20 && at == kStart + 30 * kMs,
           "the part of a stream that comes too late is left out, not played twice");

    bx::StreamMixer early(1000, 2);
    early.feed(1, ones.data(), 20, kStart + 10 * kMs);
    early.feed(2, twos.data(), 20, kStart);
    expect(failures, early.take(kStart + 15 * kMs, out, at) && out.size() == 30 && at == kStart && out[0] == 2.0f && out[2 * 12] == 3.0f,
           "a stream that starts before the others is put before them, and only what is due is given out");

    bx::StreamMixer gap(1000, 2);
    gap.feed(1, ones.data(), 20, kStart);
    gap.feed(2, twos.data(), 20, kStart + 60 * kMs);
    expect(failures, gap.take(kStart + 100 * kMs, out, at) && out == ones && gap.take(kStart + 100 * kMs, out, at) && out == twos &&
                         at == kStart + 60 * kMs && !gap.take(kStart + 100 * kMs, out, at),
           "a time with no sound is left out between two pieces");
  }

  return failures;
}
