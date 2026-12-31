// Automatic app-audio routing (audio_auto.h): grouping, own-process exclusion, the sticky lane memory,
// the Other audio overflow, preference merging and the recorded lane journal.
// Built into buffrx-tests: one line in tests/engine_tests.cpp's main() and this file in BUFFRX_TEST_SOURCES.
#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "test_support.h"
#include "../src/engine/audio_auto.h"
#include "../src/engine/audio_layout.h"
#include "../src/engine/audio_leak.h"
#include "../src/engine/audio_mixer.h"
#include "../src/engine/audio_router.h"
#include "../src/engine/audio_routing.h"
#include "../src/engine/config.h"
#include "../src/shared/files.h"
#include "../src/shared/json.h"

namespace {

void expect(int& failures, bool ok, const char* what) {
  if (ok) return;
  std::printf("  FAIL %s\n", what);
  ++failures;
}

bx::AutoAudioSession session(uint32_t pid, const char* exe, bool active = true, uint64_t changed = 1000) {
  bx::AutoAudioSession one;
  one.key = std::string(exe) + ":" + std::to_string(pid);
  one.pid = pid;
  one.exe = exe;
  one.active = active;
  one.changed_ms = changed;
  return one;
}

bx::AutoProcessNode process(uint32_t pid, uint32_t parent, const char* exe) {
  bx::AutoProcessNode node;
  node.pid = pid;
  node.parent_pid = parent;
  node.exe = exe;
  return node;
}

const bx::AutoAudioLane* lane_at(const bx::AutoAudioPlan& plan, int track) {
  for (const bx::AutoAudioLane& lane : plan.lanes) {
    if (lane.track == track) return &lane;
  }
  return nullptr;
}

}  // namespace

int test_audio_auto() {
  std::printf("automatic audio\n");
  int failures = 0;

  // Membership reconciliation keeps the same capture unless the PID identity changes.
  expect(failures, bx::auto_root_retain({42, 100}, {42, 100}), "unchanged root retains its capture");
  expect(failures, bx::auto_root_retain({42, 0}, {42, 100}), "unknown creation time retains its capture");
  expect(failures, !bx::auto_root_retain({42, 100}, {42, 200}), "reused PID replaces its capture");
  expect(failures, !bx::auto_root_retain({42, 100}, {43, 100}), "different PID replaces its capture");

  expect(failures, !bx::auto_tree_refresh_due(5999, 1000), "the process tree refresh waits five seconds");
  expect(failures, bx::auto_tree_refresh_due(6000, 1000), "a stable session refreshes the process tree");

  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.sessions = {session(38, "parent.exe")};
    input.processes = {process(38, 0, "parent.exe")};
    input.prefs["excluded.exe"].excluded = true;
    bx::AutoLaneMemory memory;
    expect(failures, !bx::plan_auto_audio(input, memory).lanes.empty(), "parent starts safely captured");
    input.processes.push_back(process(39, 38, "excluded.exe"));
    const auto refreshed = bx::plan_auto_audio(input, memory);
    expect(failures, refreshed.lanes.empty() && refreshed.uncaptured.size() == 1,
           "refresh blocks a new excluded child even without a new session");
  }

  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(40, 0, "browser.exe"), process(41, 40, "browser.exe"),
                       process(42, 40, "excluded.exe")};
    input.processes[0].created_ms = 300;
    input.processes[1].created_ms = 100;
    input.processes[2].created_ms = 100;
    input.sessions = {session(40, "browser.exe"), session(41, "browser.exe")};
    input.prefs["excluded.exe"].excluded = true;
    bx::AutoLaneMemory memory;
    const auto plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].roots.size() == 2 && plan.uncaptured.empty(),
           "a reused parent PID neither combines old children nor blocks the new process");
  }

  // BuffrX's own players are never captured, including the WebView2 children below the editor. A game
  // session is captured; the engine and a webview child of the editor are not.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(10, 0, "buffrx-ui.exe"), process(11, 10, "buffrx-engine.exe"),
                       process(12, 10, "msedgewebview2.exe"), process(20, 0, "game.exe")};
    input.sessions = {session(11, "buffrx-engine.exe"), session(12, "msedgewebview2.exe"),
                      session(20, "game.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].exe == "game.exe",
           "BuffrX's own playback is excluded and a game is captured");
  }

  // Two sessions of one executable are one group and one capture: the same PCM is never recorded twice.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.sessions = {session(30, "browser.exe", true, 1000), session(31, "browser.exe", true, 1200)};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    int browser = 0;
    for (const bx::AutoAudioLane& lane : plan.lanes) {
      if (bx::auto_pref_key(lane.exe) == "browser.exe") ++browser;
    }
    expect(failures, browser == 1, "two sessions of one executable make one lane");
  }

  // Two independent process trees of one executable (two browser profiles) are one lane, one preference and
  // one bus, and both trees are captured: keeping only the lowest pid lost one of the two sounds.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(801, 0, "browser.exe"), process(802, 0, "browser.exe")};
    input.sessions = {session(801, "browser.exe", true, 1000), session(802, "browser.exe", true, 1100)};
    input.prefs["browser.exe"].volume = 0.5;
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* lane = lane_at(plan, 3);
    expect(failures, plan.lanes.size() == 1 && lane && lane->roots.size() == 2,
           "two disjoint trees of one executable are one lane with both trees");
    expect(failures, lane && lane->roots[0].pid == 801 && lane->roots[1].pid == 802,
           "both roots are kept, in a stable order");
    expect(failures, lane && lane->apps.size() == 1 && lane->apps[0].roots.size() == 2,
           "the lane's one row carries both trees, so both are captured");
    expect(failures, lane && lane->volume == 0.5 && lane->apps[0].volume == 0.5,
           "the executable's preference applies once to every tree");
  }

  // A tree that is already inside another tree of the same executable is the same PCM: one root, not two.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(810, 0, "browser.exe"), process(811, 810, "browser.exe")};
    input.sessions = {session(810, "browser.exe", true, 1000), session(811, "browser.exe", true, 1100)};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* lane = lane_at(plan, 3);
    expect(failures, lane && lane->roots.size() == 1 && lane->roots[0].pid == 810,
           "a session inside another tree of its own program is captured once");
  }

  // Coverage removes a covered root, not a program: a helper with one tree inside a captured parent and one
  // of its own keeps the tree that only it can capture.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(820, 0, "parent.exe"), process(821, 820, "helper.exe"),
                       process(822, 0, "helper.exe")};
    input.sessions = {session(820, "parent.exe", true, 1000), session(821, "helper.exe", true, 1100),
                      session(822, "helper.exe", true, 1200)};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* helper = nullptr;
    for (const bx::AutoAudioLane& lane : plan.lanes) {
      if (bx::auto_pref_key(lane.exe) == "helper.exe") helper = &lane;
    }
    expect(failures, helper && helper->roots.size() == 1 && helper->roots[0].pid == 822,
           "a program keeps the tree that is not inside another program's capture");
  }

  // Windows' process loopback takes the whole tree below its root and cannot subtract one descendant, so a
  // tree holding an explicitly excluded program is not captured at all, and says so.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(830, 0, "parent.exe"), process(831, 830, "discord.exe")};
    input.sessions = {session(830, "parent.exe", true, 1000), session(831, "discord.exe", true, 1100)};
    input.prefs["discord.exe"].excluded = true;
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.empty(), "a tree holding an excluded program is never captured through it");
    expect(failures, plan.uncaptured.size() == 1 && plan.uncaptured[0].exe == "parent.exe" &&
                         plan.uncaptured[0].state == "blocked",
           "the refused parent is reported as blocked, not silently dropped");
  }

  // An unsafe parent cannot suppress an otherwise safe sibling capture.
  for (bool own : {false, true}) {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(850, 0, "parent.exe"), process(851, 850, own ? "buffrx-ui.exe" : "excluded.exe"),
                       process(852, 850, "helper.exe"), process(853, 0, "helper.exe")};
    input.sessions = {session(852, "helper.exe"), session(850, "parent.exe"), session(853, "helper.exe")};
    input.prefs["excluded.exe"].excluded = true;
    bx::AutoLaneMemory memory;
    const auto plan = bx::plan_auto_audio(input, memory);
    const auto* lane = lane_at(plan, 3);
    expect(failures, lane && lane->roots.size() == 2 && lane->roots[0].pid == 852 && lane->roots[1].pid == 853,
           "safe sibling and independent root survive an unsafe parent");
  }

  // The same rule protects BuffrX's own playback: a player below a captured tree would be recorded by it.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(840, 0, "parent.exe"), process(841, 840, "buffrx-ui.exe")};
    input.sessions = {session(840, "parent.exe", true, 1000), session(841, "buffrx-ui.exe", true, 1100)};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.empty() && plan.uncaptured.size() == 1 &&
                         plan.uncaptured[0].state == "blocked",
           "a tree holding BuffrX's own playback is not captured either");
  }

  // The process table is walked only for a relevant event: a new, gone or relaunched program, or a
  // just-started one missing from the table. A pause and a fader are answered from the snapshot held.
  {
    const std::vector<bx::AutoAudioSession> sessions = {session(901, "a.exe", true, 1000)};
    const std::vector<bx::AutoProcessNode> processes = {process(901, 0, "a.exe")};
    const std::vector<std::string> identities = bx::auto_session_identities(sessions);
    expect(failures, !bx::auto_snapshot_due(sessions, identities, true, processes),
           "an unchanged session set needs no process walk");
    std::vector<bx::AutoAudioSession> paused = sessions;
    paused[0].active = false;
    expect(failures, !bx::auto_snapshot_due(paused, identities, true, processes),
           "a pause is answered from the snapshot already held");
    std::vector<bx::AutoAudioSession> relaunched = sessions;
    relaunched[0].key = "a.exe:902";
    relaunched[0].pid = 902;
    expect(failures, bx::auto_snapshot_due(relaunched, identities, true, processes),
           "a relaunch asks for a fresh process snapshot");
    expect(failures, bx::auto_snapshot_due(sessions, identities, true, {}),
           "an active session missing from the table asks again");
    expect(failures, bx::auto_snapshot_due(sessions, identities, false, processes),
           "the first pass always takes a snapshot");
  }

  // A 32-bit tick from a session index or a recording is placed on the journal's 64-bit clock, across the
  // wrap that happens after 49 days of uptime.
  {
    const uint64_t early = 5000;  // an engine started minutes ago: no wrap has happened
    expect(failures, bx::auto_tick64(4000u, early) == 4000ull, "before the first wrap a 32-bit tick is itself");
    const uint64_t now = 0x100000100ull;  // just past a 32-bit wrap
    expect(failures, bx::auto_tick64(0x100u, now) == now, "a tick on this side of the wrap is placed as is");
    expect(failures, bx::auto_tick64(0xFFFFFF00u, now) == 0xFFFFFF00ull,
           "a tick from before the wrap is placed before it");
  }

  // A child process of another captured program is already inside its parent's process tree: one
  // source, never two captures of the same PCM.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(21, 0, "parent.exe"), process(22, 21, "helper.exe")};
    input.sessions = {session(21, "parent.exe", true, 1000), session(22, "helper.exe", true, 1100)};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].exe == "parent.exe",
           "a program inside another's process tree is captured once");
  }

  // Three isolated lanes at most; every further program shares track 6, and none is dropped. With nine
  // programs all nine are in the plan (three isolated, six in Other audio).
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes.push_back(process(100, 0, "explorer.exe"));
    for (uint32_t index = 0; index < 9; ++index) {
      const std::string exe = "app" + std::to_string(index) + ".exe";
      input.processes.push_back(process(100 + index, 0, exe.c_str()));
      input.sessions.push_back(session(100 + index, exe.c_str(), true, 1000 + index));
    }
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* other = lane_at(plan, 6);
    int isolated = 0;
    for (const bx::AutoAudioLane& lane : plan.lanes) {
      if (!lane.other) ++isolated;
    }
    expect(failures, isolated == 3, "at most three programs are isolated");
    expect(failures, other && other->apps.size() == 6, "every remaining program is in Other audio, none dropped");
    expect(failures, other && other->name == "Other audio" && other->exe.empty(),
           "the overflow lane is named Other audio and carries one bus");
  }

  // Sticky memory: a program arriving does not move the ones already captured.
  {
    bx::AutoLaneMemory memory;
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    for (const char* exe : {"a.exe", "b.exe", "c.exe"}) {
      input.sessions.push_back(session(200 + static_cast<uint32_t>(memory.lane_of.size()), exe, true,
                                       static_cast<uint64_t>(1000 + memory.lane_of.size())));
    }
    input.sessions[0].pid = 201;
    input.sessions[1].pid = 202;
    input.sessions[2].pid = 203;
    const bx::AutoAudioPlan first = bx::plan_auto_audio(input, memory);
    const int a_track = memory.lane_of["a.exe"];
    const int b_track = memory.lane_of["b.exe"];
    const int c_track = memory.lane_of["c.exe"];
    expect(failures, a_track == 3 && b_track == 4 && c_track == 5, "three programs take tracks 3, 4 and 5");

    input.sessions.push_back(session(204, "d.exe", true, 4000));
    const bx::AutoAudioPlan second = bx::plan_auto_audio(input, memory);
    expect(failures, memory.lane_of["a.exe"] == a_track && memory.lane_of["b.exe"] == b_track &&
                         memory.lane_of["c.exe"] == c_track,
           "a fourth program does not move the captured ones");
    expect(failures, lane_at(second, 6) != nullptr && lane_at(second, 6)->apps.size() == 1,
           "the fourth program goes to Other audio");
  }

  // A freed lane goes to the captured game first.
  {
    bx::AutoLaneMemory memory;
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.sessions = {session(301, "a.exe", true, 1000), session(302, "b.exe", true, 1100),
                      session(303, "c.exe", true, 1200)};
    bx::plan_auto_audio(input, memory);
    input.sessions.erase(input.sessions.begin() + 2);  // c leaves, track 5 is free
    input.game_exe = "game.exe";
    input.sessions.push_back(session(304, "game.exe", true, 3000));
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, memory.lane_of["game.exe"] == 5, "the captured game takes a freed isolated lane");
    expect(failures, lane_at(plan, 5) && lane_at(plan, 5)->exe == "game.exe", "and the plan shows it there");
  }

  // Grace: a brief pause keeps the row; 1.5 s after it went inactive, it is gone. Excluded stays out and
  // never falls back to the desktop.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.sessions = {session(501, "quiet.exe", false, 4000)};
    bx::AutoLaneMemory memory;
    expect(failures, bx::plan_auto_audio(input, memory).lanes.size() == 1,
           "an inactive session is visible inside the grace");
    input.now_ms = 6000;
    expect(failures, bx::plan_auto_audio(input, memory).lanes.empty(),
           "an inactive session leaves after the grace");
    input.sessions = {session(502, "excluded.exe", true, 6000)};
    input.prefs["excluded.exe"].excluded = true;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.empty(), "an excluded program is never captured and never falls back to desktop");
  }

  // A relaunch of the same program keeps its lane; the process id is new but the identity is the executable.
  {
    bx::AutoLaneMemory memory;
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.sessions = {session(601, "discord.exe", true, 1000), session(602, "game.exe", true, 1100)};
    bx::plan_auto_audio(input, memory);
    const int track = memory.lane_of["discord.exe"];
    input.sessions[0] = session(699, "discord.exe", true, 4000);
    bx::plan_auto_audio(input, memory);
    expect(failures, memory.lane_of["discord.exe"] == track, "a relaunched program keeps its lane");
  }

  // The Other group's own gain and mute are applied on top of each member's saved values.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.other_volume = 0.5;
    input.other_muted = true;
    input.prefs["d.exe"].volume = 0.8;
    input.sessions = {session(701, "a.exe"), session(702, "b.exe"), session(703, "c.exe"),
                      session(704, "d.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* other = lane_at(plan, 6);
    expect(failures, other && other->volume == 0.5 && other->muted, "the group control is the lane's own level");
    expect(failures, other && !other->apps.empty() && other->apps[0].volume == 0.4 && other->apps[0].muted,
           "a member's effective level is its saved gain times the group's, and either mute silences it");
  }

  // Configuration: a pre-v13 file keeps the mode it actually recorded with through a direct upgrade to
  // the mixer, keeps that mode as history and seeds preferences from its routes without widening capture.
  {
    bx::Config config;
    config.config_version = 12;
    config.audio_capture_mode = "apps";
    bx::AudioApp app;
    app.window = "Discord:Chrome_WidgetWin_1:Discord.exe";
    app.exe = "Discord.exe";
    app.title = "Discord";
    app.volume = 0.35;
    app.muted = true;
    config.audio_apps = {app};
    bx::migrate_config(config, true);
    expect(failures, config.audio_capture_mode == "desktop" && config.audio_capture_legacy_mode == "apps" &&
                         config.config_version == bx::Config::kConfigVersion,
           "a pre-v13 selected-apps file keeps apps history and a disabled desktop derives desktop mode");
    bool old_kind_left = false;
    bool desktop_disabled = false;
    for (const bx::MixerSource& source : config.audio_sources) {
      if (source.kind == "desktop" && !source.enabled) desktop_disabled = true;
      if (source.kind == "app" || source.kind == "auto" || source.kind == "output" || source.kind == "game")
        old_kind_left = true;
    }
    expect(failures, config.mixer_enabled && desktop_disabled && !old_kind_left && config.audio_apps.empty(),
           "the saved apps route becomes a preference, old source kinds disappear and the desktop stays off");
    const auto pref = config.audio_app_prefs.find("discord.exe");
    expect(failures, pref != config.audio_app_prefs.end() && pref->second.volume == 0.35 && pref->second.muted &&
                         pref->second.place == "own" && pref->second.pinned,
           "a route's gain and mute seed its preference and the first route moves to its own track");
    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(config);
    expect(failures, !plan.desktop_captured && plan.track_count == 6 && plan.auto_mixers[0] == 0,
           "the disabled desktop records no Desktop bus and automatic lanes stay off");
  }

  // A pre-v13 desktop file keeps the desktop active and its saved routes survive inactive in the mixer
  // list, so a later switch restores them without widening capture during the upgrade.
  {
    bx::Config config;
    config.config_version = 11;
    config.audio_capture_mode = "desktop";
    bx::AudioApp saved;
    saved.window = "Saved:class:saved.exe";
    saved.exe = "saved.exe";
    saved.title = "Saved";
    saved.volume = 0.5;
    saved.muted = true;
    config.audio_apps = {saved};
    bx::migrate_config(config, true);
    bool saved_pref = false;
    bool output_left = false;
    bool any_auto = false;
    bool desktop_on = false;
    for (const bx::MixerSource& source : config.audio_sources) {
      if (source.kind == "desktop" && source.enabled) desktop_on = true;
      if (source.kind == "output" || source.kind == "app") output_left = true;
      if (source.kind == "auto") any_auto = true;
    }
    const auto saved_pref_it = config.audio_app_prefs.find("saved.exe");
    if (saved_pref_it != config.audio_app_prefs.end() && saved_pref_it->second.volume == 0.5 &&
        saved_pref_it->second.muted) {
      saved_pref = true;
    }
    expect(failures, config.audio_capture_mode == "auto" && config.audio_capture_legacy_mode == "desktop" &&
                         config.desktop_enabled && desktop_on && !any_auto && !output_left && saved_pref &&
                         config.audio_apps.empty(),
           "a pre-v13 desktop file keeps the desktop on, drops old app routes and seeds the saved preference");
    expect(failures, config.audio_app_prefs["saved.exe"].place.empty() && !config.audio_app_prefs["saved.exe"].pinned,
           "a disabled saved route seeds no placement and is not pinned");
    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(config);
    expect(failures, !plan.desktop_captured && plan.track_count == 6 && plan.auto_mixers[0] == 0x05u,
           "the enabled desktop group feeds the Desktop bus while the legacy captured flag stays off");
  }

  // Legacy unsafe routes (the Windows audio host, virtual mixers) migrate into the list disabled and
  // marked inert: they remain visible and removable, never fail an unrelated volume edit, and can
  // never be enabled or newly added by a normal patch.
  {
    bx::Config config;
    config.config_version = 12;
    config.audio_capture_mode = "apps";
    const auto route = [](const char* exe, const char* window, double volume, bool muted) {
      bx::AudioApp app;
      app.exe = exe;
      app.window = window;
      app.title = exe;
      app.volume = volume;
      app.muted = muted;
      return app;
    };
    config.audio_apps = {
        route("C:\\Windows\\System32\\audiodg.exe", "Host:class:audiodg.exe", 1.0, false),
        route("C:\\Program Files\\VB-Audio\\Voicemeeter\\VoicemeeterPro.exe", "VM:class:VoicemeeterPro.exe",
              0.7, true),
        route("Discord.exe", "Discord:class:Discord.exe", 0.5, false)};
    bx::migrate_config(config, true);
    bool desktop_disabled = false;
    bool input_present = false;
    bool old_kind_left = false;
    for (size_t i = 0; i < config.audio_sources.size(); ++i) {
      const bx::MixerSource& source = config.audio_sources[i];
      if (source.kind == "desktop" && !source.enabled) desktop_disabled = true;
      if (source.kind == "input") input_present = true;
      if (source.kind == "app" || source.kind == "game" || source.kind == "auto" || source.kind == "output")
        old_kind_left = true;
    }
    const auto safe_pref = config.audio_app_prefs.find("discord.exe");
    expect(failures, desktop_disabled && input_present && !old_kind_left && safe_pref != config.audio_app_prefs.end() &&
                         safe_pref->second.place == "own" && safe_pref->second.pinned &&
                         config.audio_capture_mode == "desktop" && config.audio_apps.empty(),
           "legacy unsafe and safe routes all leave audio_sources; the safe route owns a preference");

    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(config);
    expect(failures, plan.track_count == 6 && plan.auto_mixers[0] == 0 && plan.auto_mixers[1] == 0 &&
                         plan.auto_mixers[2] == 0 && plan.spare_mixers == 0u &&
                         plan.tracks.size() == 6 && plan.tracks[5].role == "empty",
           "the migrated group plan has no legacy source warnings, no spare bus and an empty track 6");

    bx::Json sources = bx::mixer_sources_json(config.audio_sources);
    bx::Json changed = sources;
    std::string error;
    expect(failures, bx::valid_mixer_sources(changed, error),
           "a migrated desktop and input array validates");

    bx::Json enabled = sources;
    for (bx::Json& item : enabled.items()) item.set("enabled", bx::Json(true));
    expect(failures, bx::valid_mixer_sources(enabled, error),
           "a removed blocked route leaves nothing to enable in the group source list");

    bx::Json raw_blocked = bx::Json::array();
    bx::Json raw_entry = bx::Json::object();
    raw_entry.set("id", bx::Json("app-raw"));
    raw_entry.set("kind", bx::Json("app"));
    raw_entry.set("exe", bx::Json("audiodg.exe"));
    raw_entry.set("window", bx::Json("Host:class:audiodg.exe"));
    raw_entry.set("enabled", bx::Json(false));
    raw_blocked.push(raw_entry);
    expect(failures, !bx::valid_mixer_sources(raw_blocked, error) && !error.empty(),
           "a normal patch cannot add a blocked executable even disabled");

    bx::Json removed = bx::Json::array();
    for (const bx::Json& item : sources.items()) {
      const std::string exe = item["exe"].as_string();
      if (bx::audio_windows_audio_host_exe(exe) || bx::audio_router_exe(exe)) continue;
      removed.push(item);
    }
    expect(failures, bx::valid_mixer_sources(removed, error), "legacy blocked routes can be removed");

    bx::Json forced = sources;
    for (bx::Json& item : forced.items()) item.set("enabled", bx::Json(true));
    bx::Json stored = bx::config_to_json(config);
    stored.set("audio_sources", forced);
    bx::Config reloaded;
    bx::config_from_json(stored, reloaded);
    bool still_inert = true;
    for (const bx::MixerSource& source : reloaded.audio_sources) {
      if (source.kind == "app" && !bx::audio_target_allowed(source.exe))
        still_inert = still_inert && !source.enabled && source.legacy_blocked;
    }
    expect(failures, still_inert, "a stored blocked route is sanitized inert on load");
  }

  // The legacy microphone noise gate migrates to the input source threshold; suppression and mono stay
  // whatever the file stored, never enabled implicitly.
  {
    bx::Config gated;
    gated.config_version = 12;
    gated.audio_capture_mode = "desktop";
    gated.mic_enabled = true;
    gated.mic_noise_gate = true;
    gated.mic_noise_suppress = false;
    gated.mic_mono = false;
    bx::migrate_config(gated, true);
    bool gate_on = false;
    for (const bx::MixerSource& source : gated.audio_sources) {
      if (source.kind == "input" && source.enabled && source.threshold_db == -26) gate_on = true;
    }
    expect(failures, gate_on && !gated.mic_noise_gate && !gated.mic_noise_suppress && !gated.mic_mono,
           "an enabled legacy mic noise gate migrates to threshold -26 without suppression or mono");

    bx::Config plain;
    plain.config_version = 13;
    plain.audio_capture_mode = "desktop";
    plain.mic_enabled = true;
    plain.mic_noise_gate = false;
    bx::migrate_config(plain);
    bool gate_off = false;
    for (const bx::MixerSource& source : plain.audio_sources) {
      if (source.kind == "input" && source.threshold_db == -60) gate_off = true;
    }
    expect(failures, gate_off, "a disabled legacy mic noise gate migrates to threshold -60");
  }

  // Strict audio_sources validation: empty device_id counts as the default endpoint, an app route needs
  // a real executable, and the same endpoint is still allowed once per direction.
  {
    const auto make = [](const char* id, const char* kind, const char* device, const char* exe) {
      bx::MixerSource source;
      source.id = id;
      source.kind = kind;
      source.device_id = device;
      source.exe = exe;
      source.name = id;
      return source;
    };
    std::string error;
    const bx::Json default_out = bx::mixer_sources_json(
        {make("out-empty", "output", "", ""), make("out-default", "output", "default", "")});
    expect(failures, !bx::valid_mixer_sources(default_out, error) && !error.empty(),
           "an empty output device_id collides with the explicit default endpoint");
    const bx::Json empty_inputs =
        bx::mixer_sources_json({make("in-a", "input", "", ""), make("in-b", "input", "", "")});
    expect(failures, !bx::valid_mixer_sources(empty_inputs, error) && !error.empty(),
           "two empty input device ids are the same default endpoint twice");
    const bx::Json one_default_each = bx::mixer_sources_json(
        {make("out-default", "output", "", ""), make("in-default", "input", "default", "")});
    expect(failures, bx::valid_mixer_sources(one_default_each, error),
           "the default endpoint is allowed once as output and once as input");
    const bx::Json empty_app = bx::mixer_sources_json({make("app-empty", "app", "", "")});
    expect(failures, !bx::valid_mixer_sources(empty_app, error) && !error.empty(),
           "an app source without an executable is refused");
    const bx::Json waiting_game = bx::mixer_sources_json({make("game", "game", "", "")});
    expect(failures, bx::valid_mixer_sources(waiting_game, error),
           "a waiting current-game source still validates without an executable");
  }

  // First run defaults and a full config save/load round trip keep the mixer state coherent.
  {
    const std::string root = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : ".") + fs::kSep + "buffrx-audio-auto";
    fs::make_dir(root);
    const std::string missing = root + fs::kSep + "missing-config.json";
    std::remove(missing.c_str());
    bx::Config fresh;
    std::string error;
    expect(failures, bx::load_config(missing, fresh, error), "a missing config starts from first-run defaults");
    bool default_desktop = false;
    bool default_input_off = false;
    for (const bx::MixerSource& source : fresh.audio_sources) {
      if (source.kind == "desktop" && source.name == "Desktop" && source.enabled &&
          source.device_id.empty() && source.threshold_db == -60)
        default_desktop = true;
      if (source.kind == "input" && !source.enabled && source.name == "Microphone" &&
          source.device_id == "default" && source.threshold_db == -60)
        default_input_off = true;
    }
    expect(failures, fresh.mixer_enabled && fresh.desktop_enabled && !fresh.mic_enabled &&
                         fresh.audio_capture_mode == "auto" && default_desktop && default_input_off &&
                         fresh.audio_sources.size() == 2 && fresh.audio_sources[0].kind == "desktop" &&
                         fresh.audio_sources[1].kind == "input",
           "first run starts with the Desktop source on and the default microphone off");

    bx::Config migrated;
    migrated.config_version = 11;
    migrated.audio_capture_mode = "apps";
    migrated.mic_enabled = true;
    migrated.mic_noise_gate = true;
    bx::AudioApp app;
    app.exe = "Discord.exe";
    app.window = "Discord:class:Discord.exe";
    app.title = "Discord";
    app.volume = 0.35;
    app.muted = true;
    migrated.audio_apps = {app};
    bx::migrate_config(migrated, true);
    const std::string saved_path = root + fs::kSep + "migrated-config.json";
    expect(failures, bx::save_config(saved_path, migrated, error), "a migrated config saves");
    bx::Config reloaded;
    expect(failures, bx::load_config(saved_path, reloaded, error), "the migrated config reloads");
    bool round_trip_input = false;
    bool desktop_off = false;
    bool app_left = false;
    for (const bx::MixerSource& source : reloaded.audio_sources) {
      if (source.kind == "input" && source.enabled && source.threshold_db == -26) round_trip_input = true;
      if (source.kind == "desktop" && !source.enabled) desktop_off = true;
      if (source.kind == "app" || source.kind == "game" || source.kind == "auto" || source.kind == "output")
        app_left = true;
    }
    const auto migrated_pref = reloaded.audio_app_prefs.find("discord.exe");
    expect(failures, reloaded.mixer_enabled && reloaded.audio_capture_mode == "desktop" &&
                         reloaded.audio_capture_legacy_mode == "apps" && round_trip_input && desktop_off &&
                         !app_left && migrated_pref != reloaded.audio_app_prefs.end() &&
                         migrated_pref->second.volume == 0.35 && migrated_pref->second.muted &&
                         migrated_pref->second.place == "own" && migrated_pref->second.pinned,
           "the migrated history, gate threshold, disabled desktop and route preference survive a save and load");
  }

  // A preference patch merges fields and keys: changing one fader never writes over another program, or
  // over the same program's mute.
  {
    bx::Config config;
    config.audio_app_prefs["discord.exe"].volume = 0.5;
    config.audio_app_prefs["discord.exe"].muted = true;
    config.audio_app_prefs["game.exe"].excluded = true;
    bx::Json patch = bx::Json::object();
    bx::Json prefs = bx::Json::object();
    bx::Json one = bx::Json::object();
    one.set("volume", bx::Json(0.25));
    one.set("pinned", bx::Json(true));
    prefs.set("discord.exe", one);
    patch.set("audio_app_prefs", prefs);
    bx::config_apply_audio(patch, config);
    expect(failures, config.audio_app_prefs["discord.exe"].volume == 0.25 &&
                         config.audio_app_prefs["discord.exe"].muted &&
                         config.audio_app_prefs["discord.exe"].pinned &&
                         config.audio_app_prefs["game.exe"].excluded,
           "a partial preference patch keeps every other field and key");

    expect(failures, bx::auto_audio_prefs_json(config.audio_app_prefs)["discord.exe"]["pinned"].as_bool(false) &&
                         bx::auto_audio_prefs_json(config.audio_app_prefs)["discord.exe"].has("place"),
           "pinned and place are written beside the other preferences");

    // A gain change is live: it must not rebuild the encoders or clear the ring.
    bx::Config before = config;
    config.audio_app_prefs["discord.exe"].volume = 0.9;
    expect(failures, bx::config_change_bits(before, config) == 0,
           "a gain change is not a pipeline rebuild");
    before = config;
    config.audio_app_prefs["discord.exe"].place = "own";
    config.audio_app_prefs["discord.exe"].pinned = true;
    expect(failures, bx::config_change_bits(before, config) == 0,
           "a place or pinned change is a live control too");
  }

  // Switching from together restores the encoders needed for separate audio.
  {
    bx::Config config;
    config.audio_capture_mode = "desktop";
    config.audio_tracks = 1;
    config.separate_tracks = false;
    config.mic_enabled = true;
    config.audio_app_prefs["saved.exe"].muted = true;
    expect(failures, bx::audio_track_count(config) == 1, "all sound together builds one track");
    config.audio_capture_mode = "apps";
    config.audio_tracks = 3;
    config.separate_tracks = true;
    expect(failures, bx::audio_track_count(config) == 3, "manual restores separate tracks after together");
    config.audio_capture_mode = "auto";
    expect(failures, bx::audio_track_count(config) == 6 && config.audio_app_prefs["saved.exe"].muted,
           "automatic restores six tracks without losing app preferences");
  }

  // The routing: six fixed tracks, stable bus ids, Other audio on track 6, and the mix decomposes exactly
  // into the lanes after it - so the editor sees a complete, editable file even when a lane carried A then B.
  {
    bx::Config config;
    config.audio_capture_mode = "auto";
    config.mic_enabled = true;
    bx::AutoAudioLane discord;
    discord.track = 3;
    discord.exe = "Discord.exe";
    discord.name = "Discord";
    discord.state = "connected";
    discord.pid = 10;
    bx::AutoAudioLane other;
    other.track = 6;
    other.name = "Other audio";
    other.other = true;
    other.state = "connected";
    other.apps.push_back(bx::AutoAudioApp{"game.exe", "Game", "connected", 20, 1.0, false, {}, "game.exe", true, std::string()});
    const bx::AudioRoutingPlan routing = bx::plan_auto_audio_routing(config, {discord, other});
    expect(failures, routing.track_count == 6 && routing.tracks.size() == 6 && !routing.desktop_captured,
           "automatic mode builds six tracks with no desktop loopback");
    expect(failures, routing.tracks[0].sources.size() == 3 &&
                         routing.tracks[0].sources[0] == "microphone" &&
                         routing.tracks[0].sources[1] == "auto:bus:3" &&
                         routing.tracks[0].sources[2] == "auto:bus:6",
           "the mix names the microphone and both buses");
    expect(failures, routing.tracks[2].role == "application" && routing.tracks[2].sources[0] == "auto:bus:3",
           "an isolated lane carries its stable bus id");
    expect(failures, routing.tracks[5].role == "combined" && routing.tracks[5].title == "BuffrX Other audio",
           "Other audio is one combined lane with one title");

    // A final file with these labels reads back complete: the editor may level any lane and the export
    // rebuilds the mix from the same buses.
    const std::string root = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : ".") + fs::kSep + "buffrx-audio-auto";
    fs::make_dir(root);
    const std::string clip = root + fs::kSep + "auto.mp4";
    bx::write_file_atomic(clip, "automatic six-track bytes");
    expect(failures, bx::write_audio_sidecar(clip, routing), "an automatic clip writes its sidecar");
    const bx::AudioLayout layout = bx::read_audio_layout(clip, 6);
    expect(failures, layout.buffrx && layout.aggregate && layout.complete,
           "the automatic layout is a complete aggregate the editor can recompute");
    const bx::AudioGains gains = bx::audio_gains({1.0, 0.5}, {false, false}, {}, 6);
    std::string error;
    expect(failures, bx::audio_mix_plan(layout, gains, error) == bx::AudioMixPlan::recompute,
           "a changed lane level is accepted, not locked out");
  }

  // The journal names a lane by everyone who occupied it, in the window a clip covers, and a manual
  // recording keeps its own summary after the rolling window has been pruned.
  {
    bx::AutoJournal journal;
    bx::AutoAudioPlan first;
    first.on = true;
    bx::AutoAudioLane a;
    a.track = 3;
    a.exe = "a.exe";
    a.name = "A";
    a.state = "connected";
    first.lanes.push_back(a);
    bx::AutoAudioPlan second;
    second.on = true;
    bx::AutoAudioLane b;
    b.track = 3;
    b.exe = "b.exe";
    b.name = "B";
    b.state = "connected";
    second.lanes.push_back(b);
    journal.start_output(1000);
    journal.observe(first, 1000);
    journal.observe(second, 2000);
    const std::vector<std::string> span = journal.names_in_span(3, 500, 2500);
    expect(failures, span.size() == 2 && span[0] == "A" && span[1] == "B",
           "a lane that carried A then B names both");
    journal.end_output(3000);
    journal.prune(60000, 100);
    const std::vector<std::string> kept = journal.output_names(3);
    expect(failures, kept.size() == 2, "a manual recording keeps both names after the rolling journal is pruned");
    expect(failures, journal.names_in_span(3, 500, 2500).empty(),
           "the rolling journal itself was pruned, so a ring save does not claim old footage");

    bx::AutoAudioPlan closed;
    closed.on = true;
    bx::AutoAudioLane gone;
    gone.track = 5;
    gone.name = "Discord";
    gone.state = "closed";
    closed.lanes.push_back(gone);
    bx::AutoJournal idle;
    idle.observe(closed, 1000);
    expect(failures, idle.names_in_span(5, 0, 2000).empty(),
           "a track held for an app that is not running names nothing in a clip");
  }

  expect(failures, bx::auto_error_is_unsupported("process audio activation failed (0x8000000E)"),
         "an unsupported activation is recognised");
  expect(failures, !bx::auto_error_is_unsupported("the process exited"),
         "a program that exited is not called unsupported");

  // A lane's capture that failed on a passing fault (a device switch, a wake, the audio service restarting) is made
  // again; one the capture called permanent is not. Without this a lane stayed silent for the rest of the session after
  // three quick failures.
  expect(failures, bx::auto_capture_retry_due(true, false, 0, 10000, 0), "a lane that failed on a passing fault is made again");
  expect(failures, !bx::auto_capture_retry_due(false, false, 0, 10000, 0), "a working lane is left alone");
  expect(failures, !bx::auto_capture_retry_due(true, true, 0, 10000, 0),
         "a permanent failure (unsupported, refused, the program gone, cannot be opened) is never retried");
  expect(failures, !bx::auto_capture_retry_due(true, false, 0, 10000, 9000), "the next try waits out its delay");
  expect(failures, bx::auto_capture_retry_due(true, false, 0, 9000 + bx::auto_capture_retry_delay_ms(0), 9000),
         "and goes when the delay is over");
  expect(failures, bx::auto_capture_retry_delay_ms(1) > bx::auto_capture_retry_delay_ms(0),
         "each failed try waits longer than the one before");
  expect(failures, bx::auto_capture_retry_delay_ms(50) == bx::auto_capture_retry_delay_ms(3),
         "the wait stops growing, so a lane that comes back late still comes back");
  expect(failures, bx::auto_capture_retry_due(true, false, 50, 1000000, 1), "it never gives up for good");
  expect(failures, bx::auto_capture_retry_due(true, false, 0, 5, 9000), "a clock that moved back does not hold a retry for ever");

  // Audio routers (B1): the exe is matched by case-insensitive prefix on the file name, ignoring paths,
  // the ".exe" suffix and spaces. A program that merely contains a router word is not one.
  {
    struct RouterCase {
      const char* exe;
      const char* name;
    };
    const RouterCase routers[] = {
        {"VoicemeeterPro.exe", "Voicemeeter"},
        {"voicemeeter8x64.exe", "Voicemeeter"},
        {"C:\\Program Files\\VB-Audio\\Voicemeeter\\Voicemeeter.exe", "Voicemeeter"},
        {"SteelSeriesSonar.exe", "SteelSeries Sonar"},
        {"SteelSeries Sonar.exe", "SteelSeries Sonar"},
        {"WaveLink.exe", "Wave Link"},
        {"wavelink64.exe", "Wave Link"},
        {"MIXLINE.exe", "Logitech MIXLINE"},
        {"MIXLINE64.exe", "Logitech MIXLINE"},
        {"NVIDIA Broadcast.exe", "NVIDIA Broadcast"},
        {"nvidiabroadcast.exe", "NVIDIA Broadcast"},
        {"FxSound.exe", "FxSound"},
    };
    for (const RouterCase& one : routers) {
      expect(failures, bx::audio_router_exe(one.exe), one.exe);
      expect(failures, bx::audio_router_name(one.exe) == one.name, one.exe);
    }
    for (const char* other : {"Discord.exe", "chrome.exe", "obs64.exe", "notwavelink.exe", "rodecaster.exe"}) {
      expect(failures, !bx::audio_router_exe(other), other);
      expect(failures, bx::audio_router_name(other).empty(), other);
    }
    // A hardware mixer's utility and an APO enhancer change the sound on its own device; neither replays
    // every other app, so neither is a router and neither is left out of auto capture (review B).
    for (const char* enhancer : {"GoXLR.exe", "GoXLR Utility.exe", "NahimicSvc64.exe", "Nahimic3.exe",
                                 "DolbyAccess.exe", "Dolby Access.exe"}) {
      expect(failures, !bx::audio_router_exe(enhancer), enhancer);
      expect(failures, bx::audio_router_name(enhancer).empty(), enhancer);
    }
  }

  // Verify filtering against complete process trees as well as individual names.

  // A router with a session is left out of every lane and reported by display name; a game playing beside
  // it still gets its own lane.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(70, 0, "VoicemeeterPro.exe"), process(71, 0, "game.exe")};
    input.sessions = {session(70, "VoicemeeterPro.exe"), session(71, "game.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].exe == "game.exe",
           "a router session never gets a lane, but a game beside it does");
    expect(failures, plan.left_out_routers.size() == 1 && plan.left_out_routers[0] == "Voicemeeter",
           "the router is reported by display name");
    expect(failures, plan.uncaptured.empty(), "a left-out router is a decision, not a capture failure");
  }

  // A router in someone else's process tree blocks that root: loopback would record the router's replay of
  // every app. The router itself is reported, not silently dropped.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(80, 0, "parent.exe"), process(81, 80, "WaveLink.exe")};
    input.sessions = {session(80, "parent.exe"), session(81, "WaveLink.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.empty() && plan.uncaptured.size() == 1 &&
                         plan.uncaptured[0].state == "blocked",
           "a tree holding a router is blocked like a tree holding BuffrX's own playback");
    expect(failures, plan.left_out_routers.size() == 1 && plan.left_out_routers[0] == "Wave Link",
           "the router inside the tree is reported too");
  }

  // A router above a game is an ancestor, not a descendant: the game's own tree holds no router, so it is
  // still captured.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(90, 0, "SteelSeriesSonar.exe"), process(91, 90, "game.exe")};
    input.sessions = {session(90, "SteelSeriesSonar.exe"), session(91, "game.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].exe == "game.exe",
           "a router ancestor does not suppress a game below it");
    expect(failures, plan.left_out_routers.size() == 1 && plan.left_out_routers[0] == "SteelSeries Sonar",
           "the router ancestor is still named as left out");
  }

  // S1-B: the Windows audio host is blocked by exact basename, not by a broad name match. A mixer keeps
  // the existing prefix rule; a child below a mixer, an unrelated lookalike and a normal game stay valid.
  {
    for (const char* host : {"audiodg.exe", "AUDIODG.EXE", "C:\\Windows\\System32\\audiodg.exe",
                             "C:/Windows/System32/AudioDg.exe"}) {
      expect(failures, bx::audio_windows_audio_host_exe(host), "the Windows audio host is matched by basename");
      expect(failures, !bx::audio_router_exe(host), "audiodg is not reported as a virtual mixer");
      expect(failures, !bx::audio_target_allowed(host), "audiodg is never a capturable application target");
    }
    for (const char* other : {"notaudiodg.exe", "audiodg2.exe", "audiodg.exe.bak", "myaudiodg.exe",
                              "C:\\Windows\\audiodg.exe\\game.exe"}) {
      expect(failures, !bx::audio_windows_audio_host_exe(other), "a lookalike is not the Windows audio host");
      expect(failures, bx::audio_target_allowed(other), "an unrelated lookalike remains a valid target");
    }
    for (const char* mixer : {"SteelSeriesSonar.exe", "steelseriessonar64.exe",
                              "C:\\Program Files\\SteelSeries\\SteelSeries Sonar.exe",
                              "C:/Program Files/SteelSeries/STEELSERIESSONAR.EXE"}) {
      expect(failures, !bx::audio_target_allowed(mixer), "a Sonar variant is not a capturable target");
    }
    for (const char* ordinary : {"Sonar.exe", "notSteelSeriesSonar.exe", "STEELSERIESONAR.EXE",
                                 "C:/Program Files/SteelSeries/STEELSERIESONAR.EXE",
                                 "SteelSeriesOnar.exe", "browser.exe", "game.exe"}) {
      expect(failures, bx::audio_target_allowed(ordinary), "an unrelated program or game remains capturable");
    }
    for (const char* own : {"buffrx-engine.exe", "C:\\BuffrX\\BUFFRX-UI.EXE", "obs-ffmpeg-mux.exe",
                            "ffmpeg-mux.exe", "buffrx-engine", "/opt/BuffrX/bin/buffrx-ui", "obs-ffmpeg-mux"}) {
      expect(failures, !bx::audio_target_allowed(own), "BuffrX's own players are not capturable targets");
    }
  }

  // The Windows audio host never gets a lane or a warning, in any spelling, a system-sounds session, a
  // zero-pid session, a session whose name comes from the snapshot, or a PID the snapshot shows was reused.
  {
    for (const char* host : {"audiodg.exe", "AUDIODG.EXE", "C:\\Windows\\System32\\audiodg.exe"}) {
      bx::AutoAudioInputs input;
      input.now_ms = 5000;
      input.sessions = {session(1100, host)};
      input.processes = {process(1100, 0, host)};
      bx::AutoLaneMemory memory;
      const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
      expect(failures, plan.lanes.empty() && plan.uncaptured.empty() && plan.left_out_routers.empty(),
             "an audiodg session is skipped without occupying a lane or raising a warning");
    }
    bx::AutoAudioInputs silent;
    silent.now_ms = 5000;
    bx::AutoAudioSession system_sounds = session(1101, "audiodg.exe");
    system_sounds.system_sounds = true;
    bx::AutoAudioSession zero_pid = session(0, "audiodg.exe");
    silent.sessions = {system_sounds, zero_pid};
    silent.processes = {process(1101, 0, "audiodg.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan quiet = bx::plan_auto_audio(silent, memory);
    expect(failures, quiet.lanes.empty() && quiet.uncaptured.empty() && quiet.left_out_routers.empty(),
           "system-sounds and zero-pid sessions never capture audiodg");

    bx::AutoAudioInputs missing;
    missing.now_ms = 5000;
    missing.sessions = {session(1102, "")};
    missing.processes = {process(1102, 0, "C:\\Windows\\System32\\AUDIODG.EXE")};
    bx::AutoAudioPlan resolved = bx::plan_auto_audio(missing, memory);
    expect(failures, resolved.lanes.empty() && resolved.uncaptured.empty(),
           "a missing session name resolved to audiodg from the snapshot is skipped");

    bx::AutoAudioInputs reused;
    reused.now_ms = 5000;
    reused.sessions = {session(1103, "game.exe"), session(1104, "browser.exe")};
    reused.processes = {process(1103, 0, "audiodg.exe"), process(1104, 0, "browser.exe")};
    reused.sessions[1].pid = 1104;
    bx::AutoLaneMemory reused_memory;
    const bx::AutoAudioPlan reused_plan = bx::plan_auto_audio(reused, reused_memory);
    expect(failures, reused_plan.lanes.size() == 1 && reused_plan.lanes[0].exe == "browser.exe" &&
                         reused_plan.uncaptured.empty(),
           "a PID reused by audiodg is not attached to the old program's session");
  }

  // A host process below another program blocks that tree; a valid sibling and independent child of
  // the blocked program keep their own captures. A game below a mixer or the host stays independent.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(1110, 0, "parent.exe"), process(1111, 1110, "AUDIODG.EXE")};
    input.sessions = {session(1110, "parent.exe"), session(1111, "AUDIODG.EXE")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.empty() && plan.uncaptured.size() == 1 &&
                         plan.uncaptured[0].exe == "parent.exe" && plan.uncaptured[0].state == "blocked" &&
                         plan.uncaptured[0].error.find("Windows audio") != std::string::npos,
           "a tree holding audiodg is blocked and says why, without a warning for audiodg itself");
    expect(failures, plan.left_out_routers.empty(), "audiodg is not reported as a virtual mixer");
  }
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.processes = {process(1120, 0, "parent.exe"), process(1121, 1120, "audiodg.exe"),
                       process(1122, 1120, "helper.exe"), process(1123, 0, "helper.exe")};
    input.sessions = {session(1120, "parent.exe"), session(1121, "audiodg.exe"),
                      session(1122, "helper.exe"), session(1123, "helper.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].exe == "helper.exe" &&
                         plan.lanes[0].roots.size() == 2,
           "a safe sibling and independent child survive a parent tree holding audiodg");
  }
  {
    bx::AutoAudioInputs mixer;
    mixer.now_ms = 5000;
    mixer.processes = {process(1130, 0, "SteelSeriesSonar.exe"), process(1131, 1130, "game.exe")};
    mixer.sessions = {session(1130, "SteelSeriesSonar.exe"), session(1131, "game.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(mixer, memory);
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].exe == "game.exe" &&
                         plan.left_out_routers.size() == 1 && plan.uncaptured.empty(),
           "a valid child of a mixer process remains capturable");

    bx::AutoAudioInputs host;
    host.now_ms = 5000;
    host.processes = {process(1132, 0, "audiodg.exe"), process(1133, 1132, "game.exe")};
    host.sessions = {session(1132, "audiodg.exe"), session(1133, "game.exe")};
    const bx::AutoAudioPlan host_plan = bx::plan_auto_audio(host, memory);
    expect(failures, host_plan.lanes.size() == 1 && host_plan.lanes[0].exe == "game.exe" &&
                         host_plan.left_out_routers.empty() && host_plan.uncaptured.empty(),
           "a valid child of the Windows audio host remains capturable");
  }

  {
    bx::AutoAudioInputs input;
    input.group_layout = true;
    input.game_exe = "game.exe";
    input.now_ms = 5000;
    input.sessions = {session(1190, "game.exe"), session(1191, "player.exe")};
    input.prefs["player.exe"].place = "own";
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan defaults = bx::plan_auto_audio(input, memory);
    expect(failures, lane_at(defaults, 4) && lane_at(defaults, 5),
           "the group planner reserves Game and Separate app by default");
    input.group_game_track = false;
    input.group_app_track = false;
    const bx::AutoAudioPlan occupied = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* desktop = lane_at(occupied, 3);
    expect(failures, !lane_at(occupied, 4) && !lane_at(occupied, 5) && desktop &&
                         desktop->apps.size() == 2 && !desktop->apps[0].roots.empty() && !desktop->apps[1].roots.empty() &&
                         input.prefs["player.exe"].place == "own",
           "device stems temporarily move game and the separate app into Desktop without changing their preferences");
  }

  // Other audio never absorbs the host or a mixer. Four valid programs still fill three lanes and Other.
  {
    bx::AutoAudioInputs input;
    input.now_ms = 5000;
    input.sessions = {session(1200, "a.exe"), session(1201, "b.exe"), session(1202, "c.exe"),
                      session(1203, "d.exe"), session(1204, "audiodg.exe"),
                      session(1205, "SteelSeriesSonar.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* other = lane_at(plan, 6);
    expect(failures, other && other->apps.size() == 1 && other->apps[0].exe == "d.exe",
           "Other audio keeps the fourth valid program and never audiodg or Sonar");
    expect(failures, plan.left_out_routers.size() == 1 && plan.left_out_routers[0] == "SteelSeries Sonar",
           "the mixer is still reported as left out, while audiodg is not");
  }

  // Automatic routing itself refuses a blocked lane or a blocked Other member passed by an older caller.
  {
    bx::Config config;
    config.audio_capture_mode = "auto";
    bx::AutoAudioLane host;
    host.track = 3;
    host.exe = "C:\\Windows\\System32\\audiodg.exe";
    host.name = "Windows audio host";
    bx::AutoAudioLane game;
    game.track = 4;
    game.exe = "game.exe";
    game.name = "Game";
    bx::AutoAudioLane other;
    other.track = 6;
    other.name = "Other audio";
    other.other = true;
    other.apps.push_back(bx::AutoAudioApp{"audiodg.exe", "Windows audio host", "connected", 9, 1.0, false, {}, "audiodg.exe", true, std::string()});
    other.apps.push_back(bx::AutoAudioApp{"helper.exe", "Helper", "connected", 10, 1.0, false, {}, "helper.exe", true, std::string()});
    const bx::AudioRoutingPlan routing = bx::plan_auto_audio_routing(config, {host, game, other});
    const std::vector<std::string>& mix = routing.tracks[0].sources;
    const bool host_bus = std::find(mix.begin(), mix.end(), "auto:bus:3") != mix.end();
    const bool game_bus = std::find(mix.begin(), mix.end(), "auto:bus:4") != mix.end();
    const bool other_bus = std::find(mix.begin(), mix.end(), "auto:bus:6") != mix.end();
    expect(failures, !host_bus && game_bus && other_bus && routing.tracks[2].role == "empty",
           "automatic routing leaves a blocked lane out and keeps valid ones");
  }

  // Version 13 -> 15 migration: the default output (or Auto group) becomes Desktop, named outputs keep
  // their endpoints, and saved app routes become preference placements.
  {
    const auto saved_app = [](const char* exe, const char* window, double volume, bool muted) {
      bx::AudioApp app;
      app.exe = exe;
      app.window = window;
      app.title = exe;
      app.volume = volume;
      app.muted = muted;
      return app;
    };
    bx::Config apps;
    apps.config_version = 13;
    apps.audio_capture_mode = "apps";
    apps.desktop_enabled = true;
    apps.desktop_device = "speaker-x";
    apps.desktop_volume = 0.4;
    apps.desktop_muted = true;
    apps.mic_enabled = true;
    apps.mic_device = "mic-y";
    apps.mic_volume = 0.7;
    apps.mic_muted = true;
    apps.mic_gain_db = 6;
    apps.audio_apps = {saved_app("a.exe", "A:class:a.exe", 1.0, false),
                       saved_app("b.exe", "B:class:b.exe", 0.8, true),
                       saved_app("c.exe", "C:class:c.exe", 0.6, false),
                       saved_app("d.exe", "D:class:d.exe", 0.4, false),
                       saved_app("e.exe", "E:class:e.exe", 0.2, true)};
    bx::migrate_config(apps);
    const bx::MixerSource* desktop = nullptr;
    const bx::MixerSource* input = nullptr;
    bool parked_output = false;
    bool old_kind = false;
    for (const bx::MixerSource& source : apps.audio_sources) {
      if (source.kind == "desktop") desktop = &source;
      if (source.kind == "input") input = &source;
      if (source.kind == "output" && source.device_id == "speaker-x" && !source.enabled) parked_output = true;
      if (source.kind == "app" || source.kind == "auto" || source.kind == "game")
        old_kind = true;
    }
    expect(failures, apps.mixer_enabled && apps.config_version == bx::Config::kConfigVersion &&
                         apps.audio_capture_mode == "desktop" && !old_kind && parked_output && apps.audio_apps.empty() &&
                         desktop && !desktop->enabled && desktop->volume == 0.4 && desktop->muted &&
                         desktop->device_id.empty() && input && input->enabled && input->device_id == "mic-y" &&
                         input->volume == 0.7 && input->muted && apps.mic_gain_db == 6,
           "a saved apps selection migrates to a disabled Desktop carrying its gain, with the microphone kept");
    const auto a_pref = apps.audio_app_prefs.find("a.exe");
    const auto b_pref = apps.audio_app_prefs.find("b.exe");
    const auto c_pref = apps.audio_app_prefs.find("c.exe");
    const auto d_pref = apps.audio_app_prefs.find("d.exe");
    const auto e_pref = apps.audio_app_prefs.find("e.exe");
#ifdef _WIN32
    const bool fifth_as_expected = e_pref == apps.audio_app_prefs.end();  // four slots: the fifth was never enabled
#else
    const bool fifth_as_expected = e_pref != apps.audio_app_prefs.end() && e_pref->second.volume == 0.2 &&
                                   e_pref->second.muted && e_pref->second.place == "selected" &&
                                   e_pref->second.pinned && !e_pref->second.excluded;
#endif
    expect(failures, a_pref != apps.audio_app_prefs.end() && a_pref->second.place == "own" &&
                         a_pref->second.pinned && !a_pref->second.excluded && a_pref->second.volume == 1.0 &&
                         !a_pref->second.muted &&
                         b_pref != apps.audio_app_prefs.end() && b_pref->second.volume == 0.8 &&
                         b_pref->second.muted && b_pref->second.place == "selected" &&
                         b_pref->second.pinned && !b_pref->second.excluded &&
                         c_pref != apps.audio_app_prefs.end() && c_pref->second.volume == 0.6 &&
                         !c_pref->second.muted && c_pref->second.place == "selected" &&
                         c_pref->second.pinned && !c_pref->second.excluded &&
                         d_pref != apps.audio_app_prefs.end() && d_pref->second.volume == 0.4 &&
                         !d_pref->second.muted && d_pref->second.place == "selected" &&
                         d_pref->second.pinned && !d_pref->second.excluded &&
                         fifth_as_expected,
           "the first enabled app gets its own track, the rest become selected apps with their own gain/mute, and apps past the slot cap are ignored");
    bx::Json stored_apps = bx::config_to_json(apps);
    bx::Config reloaded_apps;
    bx::config_from_json(stored_apps, reloaded_apps);
    expect(failures, reloaded_apps.audio_app_prefs["a.exe"].place == "own" &&
                         reloaded_apps.audio_app_prefs["b.exe"].place == "selected" &&
                         reloaded_apps.audio_app_prefs["c.exe"].place == "selected" &&
                         reloaded_apps.audio_app_prefs["d.exe"].place == "selected",
           "a migrated version 13 apps config keeps place selected through config_to_json and config_from_json");
#ifndef _WIN32
    expect(failures, reloaded_apps.audio_app_prefs["e.exe"].place == "selected",
           "Linux also keeps the fifth app through a reload");
#endif

    bx::Config desktop_config;
    desktop_config.config_version = 13;
    desktop_config.audio_capture_mode = "desktop";
    desktop_config.desktop_enabled = true;
    desktop_config.desktop_device = "speaker-d";
    desktop_config.desktop_volume = 0.6;
    desktop_config.desktop_muted = false;
    desktop_config.mic_enabled = false;
    desktop_config.mic_device = "mic-d";
    desktop_config.mic_volume = 0.3;
    desktop_config.mic_muted = true;
    desktop_config.audio_apps = {saved_app("saved.exe", "Saved:class:saved.exe", 0.5, true)};
    bx::migrate_config(desktop_config);
    bool desktop_off = false;
    bool output_kept = false;
    bool saved_ignored = desktop_config.audio_app_prefs.find("saved.exe") == desktop_config.audio_app_prefs.end();
    for (const bx::MixerSource& source : desktop_config.audio_sources) {
      if (source.kind == "desktop" && !source.enabled) desktop_off = true;
      if (source.kind == "output" && source.device_id == "speaker-d" && source.enabled &&
          source.volume == 0.6 && !source.muted) output_kept = true;
    }
    expect(failures, desktop_config.audio_capture_mode == "desktop" && desktop_config.audio_capture_legacy_mode.empty() &&
                         desktop_off && output_kept && desktop_config.audio_apps.empty() && saved_ignored &&
                         !desktop_config.desktop_enabled && !desktop_config.mic_enabled &&
                         desktop_config.desktop_device == "default" && desktop_config.mic_device == "mic-d",
           "a version 13 endpoint selection keeps device capture and does not enable Desktop app capture");

    bx::Config automatic;
    automatic.config_version = 13;
    automatic.audio_capture_mode = "auto";
    automatic.desktop_enabled = true;
    automatic.desktop_device = "speaker-a";
    automatic.desktop_volume = 0.4;
    automatic.desktop_muted = true;
    automatic.mic_enabled = false;
    automatic.mic_device = "mic-a";
    automatic.audio_apps = {saved_app("saved.exe", "Saved:class:saved.exe", 0.5, true)};
    automatic.audio_app_prefs["discord.exe"].volume = 0.3;
    automatic.audio_app_prefs["discord.exe"].muted = true;
    automatic.audio_other_volume = 0.5;
    automatic.audio_other_muted = true;
    bx::migrate_config(automatic);
    bool auto_desktop = false;
    bool auto_old_kind = false;
    bool auto_parked_output = false;
    for (const bx::MixerSource& source : automatic.audio_sources) {
      if (source.kind == "desktop" && source.enabled && source.volume == 0.4 && source.muted) auto_desktop = true;
      if (source.kind == "output" && source.device_id == "speaker-a" && !source.enabled) auto_parked_output = true;
      if (source.kind == "auto" || source.kind == "app" || source.kind == "game")
        auto_old_kind = true;
    }
    expect(failures, automatic.audio_capture_mode == "auto" && auto_desktop && !auto_old_kind && auto_parked_output &&
                         automatic.audio_apps.empty() && automatic.desktop_enabled &&
                         automatic.desktop_device == "default" && automatic.audio_app_prefs["discord.exe"].volume == 0.3 &&
                         automatic.audio_app_prefs["discord.exe"].muted && automatic.audio_other_volume == 0.5 &&
                         automatic.audio_other_muted,
           "a saved automatic selection migrates Auto to an enabled Desktop and keeps preferences intact");
  }

  // A legacy (mixer_enabled false) config keeps its old plan shape and leaves the new fields empty.
  {
    bx::Config legacy;
    legacy.audio_capture_mode = "desktop";
    legacy.audio_tracks = 1;
    bx::MixerSource output;
    output.id = "saved-output";
    output.kind = "output";
    output.device_id = "default";
    legacy.audio_sources = {output};
    const bx::AudioRoutingPlan plan = bx::plan_audio_routing(legacy);
    expect(failures, !legacy.mixer_enabled && plan.track_count == 1 && plan.desktop_captured &&
                         plan.source_mixers.empty() && plan.source_warnings.empty() && plan.auto_mixers[0] == 0 &&
                         plan.auto_mixers[3] == 0,
           "mixer_enabled false keeps the legacy plan and ignores the saved universal source list");
  }

  // Desktop off keeps the apps a saved selection carried: selected placements record on track 3.
  {
    bx::MixerSource desktop;
    desktop.id = "desktop-1";
    desktop.kind = "desktop";
    desktop.name = "Desktop";
    desktop.enabled = false;
    bx::Config config;
    config.mixer_enabled = true;
    config.audio_sources = {desktop};
    config.audio_app_prefs["a.exe"].place = "own";
    config.audio_app_prefs["b.exe"].place = "selected";
    const bx::AudioRoutingPlan plan = bx::plan_group_mixer_audio(config, {});
    bool selected_in_mix = false;
    for (const std::string& source : plan.tracks[0].sources)
      selected_in_mix = selected_in_mix || source == "app:b.exe";
    expect(failures, plan.auto_mixers[0] == 0x05u && plan.track_count == 6 && plan.tracks.size() == 6 &&
                         plan.tracks[2].role == "application" && plan.tracks[2].title == "BuffrX Apps" &&
                         plan.tracks[2].sources == std::vector<std::string>{"app:b.exe"} && selected_in_mix &&
                         plan.spare_mixers == 0u && plan.tracks[5].role == "empty",
           "with Desktop off, selected apps record on track 3 and the mix without a spare bus");
  }

  // Desktop off with no selected placement records no application track and no spare bus.
  {
    bx::MixerSource desktop;
    desktop.id = "desktop-1";
    desktop.kind = "desktop";
    desktop.name = "Desktop";
    desktop.enabled = false;
    bx::Config config;
    config.mixer_enabled = true;
    config.audio_sources = {desktop};
    config.audio_app_prefs["a.exe"].place = "own";
    const bx::AudioRoutingPlan plan = bx::plan_group_mixer_audio(config, {});
    expect(failures, plan.auto_mixers[0] == 0u && plan.track_count == 6 && plan.tracks.size() == 6 &&
                         plan.tracks[2].role == "empty" && plan.spare_mixers == 0u &&
                         plan.tracks[5].role == "empty",
           "with Desktop off and no selected app, track 3 and track 6 stay empty");
  }

  // Sidecar layout: isolated stems sit beside the mix (never in it), a mix-only source leaves the
  // metadata honestly incomplete, and titles/ids carry no path or window title.
  {
    const std::string root = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : ".") + fs::kSep + "buffrx-mixer-sidecar";
    fs::make_dir(root);
    bx::Config isolated;
    isolated.mixer_enabled = true;
    bx::MixerSource output;
    output.id = "out";
    output.kind = "output";
    output.device_id = "speaker-secret";
    output.name = "Secret Speaker";
    bx::MixerSource app;
    app.id = "app";
    app.kind = "app";
    app.exe = "C:\\Users\\Private\\Discord.exe";
    app.window = "Secret - Discord:class:Discord.exe";
    app.name = "Secret Window";
    isolated.audio_sources = {output, app};
    bx::config_apply_audio(bx::Json::object(), isolated);
    const bx::AudioRoutingPlan isolated_plan = bx::plan_mixer_audio(isolated);
    const std::string isolated_clip = root + fs::kSep + "isolated.mp4";
    bx::write_file_atomic(isolated_clip, "isolated bytes");
    expect(failures, bx::write_audio_sidecar(isolated_clip, isolated_plan),
           "an isolated mixer recording writes its sidecar");
    const bx::AudioLayout isolated_layout = bx::read_audio_layout(isolated_clip, isolated_plan.track_count);
    expect(failures, isolated_layout.buffrx && isolated_layout.aggregate && isolated_layout.complete &&
                         isolated_layout.tracks.size() == 3 && isolated_layout.tracks[2].role == "isolated" &&
                         isolated_layout.tracks[2].sources == std::vector<std::string>{"app:discord.exe"} &&
                         isolated_layout.tracks[2].title == "BuffrX Discord" &&
                         isolated_layout.tracks[0].sources == std::vector<std::string>{"desktop"},
           "the sidecar records the isolated app beside the mix, outside track 1");
    const std::string isolated_metadata = bx::audio_track_metadata(isolated_plan).dump();
    expect(failures, isolated_metadata.find("Private") == std::string::npos &&
                         isolated_metadata.find("Secret") == std::string::npos &&
                         isolated_metadata.find("speaker-secret") == std::string::npos,
           "sidecar metadata carries no program path, window title or device endpoint id");

    bx::Config mix_only;
    mix_only.mixer_enabled = true;
    bx::MixerSource only_app;
    only_app.id = "app-only";
    only_app.kind = "app";
    only_app.exe = "Discord.exe";
    only_app.window = "Discord:class:Discord.exe";
    only_app.track = 0;  // mix only, no separate stem
    bx::MixerSource input;
    input.id = "in";
    input.kind = "input";
    input.device_id = "mic";
    mix_only.audio_sources = {only_app, input};
    bx::config_apply_audio(bx::Json::object(), mix_only);
    const bx::AudioRoutingPlan mix_only_plan = bx::plan_mixer_audio(mix_only);
    const std::string mix_only_clip = root + fs::kSep + "mix-only.mp4";
    bx::write_file_atomic(mix_only_clip, "mix-only bytes");
    expect(failures, bx::write_audio_sidecar(mix_only_clip, mix_only_plan),
           "a mix-only universal source writes a sidecar");
    const bx::AudioLayout mix_only_layout = bx::read_audio_layout(mix_only_clip, mix_only_plan.track_count);
    expect(failures, mix_only_layout.buffrx && mix_only_layout.aggregate && !mix_only_layout.complete &&
                         mix_only_layout.tracks[0].sources.size() == 2,
           "the mix-only source stays out of the stems so the metadata is honestly incomplete");
  }

  // Universal automatic lanes with an output enabled keep their stable bus ids and isolated roles.
  {
    bx::Config mixer;
    mixer.mixer_enabled = true;
    bx::MixerSource automatic;
    automatic.id = "auto";
    automatic.kind = "auto";
    automatic.name = "Auto";
    bx::MixerSource output;
    output.id = "out";
    output.kind = "output";
    output.device_id = "speaker";
    mixer.audio_sources = {output, automatic};
    bx::config_apply_audio(bx::Json::object(), mixer);
    bx::AutoAudioLane lane;
    lane.track = 3;
    lane.exe = "Discord.exe";
    lane.name = "Discord";
    bx::AutoAudioLane other;
    other.track = 6;
    other.name = "Other audio";
    other.other = true;
    other.apps.push_back(bx::AutoAudioApp{"Spotify.exe", "Spotify", "connected", 30, 1.0, false, {}, "spotify.exe", true, std::string()});
    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(mixer, bx::GameAudioTarget{}, {lane, other});
    expect(failures, plan.auto_mixers[0] == (1u << 2) && plan.auto_mixers[3] == (1u << 5) &&
                         plan.tracks[2].sources == std::vector<std::string>{"auto:bus:3"} &&
                         plan.tracks[2].role == "isolated" && plan.tracks[5].sources ==
                             std::vector<std::string>{"auto:bus:6"} &&
                         plan.tracks[5].role == "isolated" && plan.tracks[5].title == "BuffrX Other audio",
           "automatic lanes keep auto:bus:3..6 identities and isolated-only roles beside an output");
    bool lane_in_mix = false;
    for (const std::string& source : plan.tracks[0].sources)
      lane_in_mix = lane_in_mix || source.rfind("auto:bus:", 0) == 0;
    expect(failures, !lane_in_mix && plan.tracks[0].sources == std::vector<std::string>{"desktop"},
           "track 1 lists only the desktop source while automatic lanes are isolated");
  }

  // Group layout: Desktop on 3, the captured game on 4, one moved app on 5, preference-driven states.
  {
    bx::AutoAudioInputs input;
    input.group_layout = true;
    input.now_ms = 5000;
    input.game_exe = "game.exe";
    input.other_volume = 0.5;
    input.processes = {process(2001, 0, "game.exe"), process(2002, 0, "discord.exe"),
                       process(2003, 0, "chrome.exe")};
    input.sessions = {session(2001, "game.exe"), session(2002, "discord.exe"), session(2003, "chrome.exe")};
    input.prefs["discord.exe"].place = "own";
    input.prefs["discord.exe"].volume = 0.6;
    input.prefs["chrome.exe"].volume = 0.8;
    bx::AutoLaneMemory memory;
    memory.lane_of["discord.exe"] = 4;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.lanes.size() == 3 && plan.lanes[0].track == 3 && plan.lanes[0].name == "Desktop" &&
                         plan.lanes[0].other && plan.lanes[1].track == 4 && plan.lanes[1].exe == "game.exe" &&
                         plan.lanes[2].track == 5 && plan.lanes[2].exe == "discord.exe",
           "group layout puts Desktop on 3, the captured game on 4 and the moved app on 5");
    const bx::AutoAudioLane* desktop = lane_at(plan, 3);
    expect(failures, desktop && desktop->state == "connected" && desktop->volume == 0.5 &&
                         desktop->apps.size() == 1 && desktop->apps[0].key == "chrome.exe" &&
                         desktop->apps[0].volume == 0.8 && !desktop->apps[0].muted,
           "Desktop holds the remaining apps and their gain is not multiplied by the group volume");
    const bx::AutoAudioLane* moved = lane_at(plan, 5);
    expect(failures, moved && moved->state == "connected" && moved->volume == 0.6 && moved->apps.size() == 1 &&
                         moved->apps[0].key == "discord.exe" && moved->apps[0].volume == 0.6,
           "the moved app keeps its preference gain on track 5");
    expect(failures, memory.lane_of.size() == 1 && memory.lane_of["discord.exe"] == 4,
           "group layout never reads or writes the lane memory");
    input.prefs["game.exe"].place = "desktop";
    const bx::AutoAudioPlan game_in_desktop = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* desktop_with_game = lane_at(game_in_desktop, 3);
    bool game_member = false;
    if (desktop_with_game) {
      for (const bx::AutoAudioApp& app : desktop_with_game->apps) {
        if (app.key == "game.exe" && app.state == "connected") game_member = true;
      }
    }
    expect(failures, lane_at(game_in_desktop, 4) == nullptr && desktop_with_game &&
                         desktop_with_game->apps.size() == 2 && game_member,
           "place desktop keeps the game in Desktop even when it is the captured game");

    input.prefs["game.exe"].place.clear();
    input.prefs.clear();
    input.prefs["a.exe"].place = "own";
    input.prefs["b.exe"].place = "own";
    input.processes = {process(2101, 0, "a.exe"), process(2102, 0, "b.exe"), process(2103, 0, "c.exe")};
    input.sessions = {session(2101, "a.exe"), session(2102, "b.exe"), session(2103, "c.exe")};
    const bx::AutoAudioPlan own_two = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* own_desktop = lane_at(own_two, 3);
    bool noted_b = false;
    bool plain_c = false;
    if (own_desktop) {
      for (const bx::AutoAudioApp& app : own_desktop->apps) {
        if (app.key == "b.exe" && app.note == "Only one app can have its own track") noted_b = true;
        if (app.key == "c.exe" && app.note.empty()) plain_c = true;
      }
    }
    expect(failures, lane_at(own_two, 5) && lane_at(own_two, 5)->exe == "a.exe" && own_desktop &&
                         own_desktop->apps.size() == 2 && noted_b && plain_c,
           "the smallest own app gets track 5 and the other stays in Desktop with the note");
  }

  // Desktop off records selected apps and leaves the rest of Desktop uncaptured; Desktop on keeps both.
  {
    bx::AutoAudioInputs input;
    input.group_layout = true;
    input.now_ms = 5000;
    input.desktop_on = false;
    input.processes = {process(2601, 0, "b.exe"), process(2602, 0, "z.exe")};
    input.sessions = {session(2601, "b.exe"), session(2602, "z.exe")};
    input.prefs["b.exe"].place = "selected";
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* desktop = lane_at(plan, 3);
    bool selected_captured = false;
    bool other_silenced = false;
    if (desktop) {
      for (const bx::AutoAudioApp& app : desktop->apps) {
        if (app.key == "b.exe" && app.roots.size() == 1 && app.roots[0].pid == 2601 &&
            app.pid == 2601 && app.capturable && app.note.empty()) {
          selected_captured = true;
        }
        if (app.key == "z.exe" && app.roots.empty() && app.pid == 0 && !app.capturable &&
            app.note == "Sound is off" && app.state == "off") {
          other_silenced = true;
        }
      }
    }
    expect(failures, desktop && desktop->apps.size() == 2 && selected_captured && other_silenced,
           "with Desktop off, a selected app keeps its roots and another app is marked not captured");

    input.desktop_on = true;
    const bx::AutoAudioPlan on_plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* on_desktop = lane_at(on_plan, 3);
    bool selected_on = false;
    bool other_on = false;
    if (on_desktop) {
      for (const bx::AutoAudioApp& app : on_desktop->apps) {
        if (app.key == "b.exe" && app.roots.size() == 1 && app.pid == 2601 && app.capturable && app.note.empty())
          selected_on = true;
        if (app.key == "z.exe" && app.roots.size() == 1 && app.pid == 2602 && app.capturable && app.note.empty())
          other_on = true;
      }
    }
    expect(failures, on_desktop && selected_on && other_on,
           "with Desktop on, the same selected and unselected apps both keep their roots");
  }

  // System sounds, exclusions, pins and closed preferences in the group layout.
  {
    bx::AutoAudioInputs input;
    input.group_layout = true;
    input.now_ms = 5000;
    input.sessions = {session(2201, "live.exe", true, 1000), session(2202, "quiet.exe", false, 4000)};
    input.prefs["live.exe"].excluded = true;
    input.prefs["quiet.exe"].excluded = true;
    input.prefs["gone.exe"].excluded = true;
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    expect(failures, plan.removed.size() == 3 && plan.removed[0].key == "gone.exe" &&
                         plan.removed[0].state == "closed" && plan.removed[0].exe == "gone.exe" &&
                         plan.removed[1].key == "live.exe" && plan.removed[1].state == "connected" &&
                         plan.removed[1].name == "live" && plan.removed[2].key == "quiet.exe" &&
                         plan.removed[2].state == "waiting",
           "excluded preferences report closed, connected and waiting states in key order");
    expect(failures, plan.lanes.size() == 1 && plan.lanes[0].track == 3 && plan.lanes[0].apps.empty() &&
                         plan.lanes[0].state == "closed",
           "Desktop still exists with no sessions and no members");

    bx::AutoAudioInputs sounds_input;
    sounds_input.group_layout = true;
    sounds_input.now_ms = 5000;
    bx::AutoAudioSession sounds = session(2300, "", true, 1000);
    sounds.system_sounds = true;
    sounds_input.sessions = {sounds};
    bx::AutoLaneMemory sounds_memory;
    const bx::AutoAudioPlan sounds_plan = bx::plan_auto_audio(sounds_input, sounds_memory);
    const bx::AutoAudioLane* sounds_desktop = lane_at(sounds_plan, 3);
#ifdef _WIN32
    const char* sounds_name = "Windows sounds";
#else
    const char* sounds_name = "System sounds";
#endif
    expect(failures, sounds_plan.lanes.size() == 1 && sounds_desktop && sounds_desktop->apps.size() == 1 &&
                         sounds_desktop->apps[0].key == bx::kWindowsSoundsKey &&
                         sounds_desktop->apps[0].name == sounds_name && sounds_desktop->apps[0].exe.empty() &&
                         !sounds_desktop->apps[0].capturable && sounds_desktop->apps[0].state == "connected" &&
                         sounds_desktop->apps[0].roots.empty(),
           "a visible system-sounds session is a non-capturable system sounds app in Desktop");
    sounds_input.prefs[bx::kWindowsSoundsKey].excluded = true;
    const bx::AutoAudioPlan excluded_sounds = bx::plan_auto_audio(sounds_input, sounds_memory);
    expect(failures, excluded_sounds.removed.size() == 1 &&
                         excluded_sounds.removed[0].key == bx::kWindowsSoundsKey &&
                         excluded_sounds.removed[0].name == sounds_name &&
                         excluded_sounds.removed[0].exe.empty() &&
                         excluded_sounds.removed[0].state == "connected" &&
                         lane_at(excluded_sounds, 3) && lane_at(excluded_sounds, 3)->apps.empty(),
           "excluding Windows sounds moves it to removed instead of Desktop");

    bx::AutoAudioInputs empty_input;
    empty_input.group_layout = true;
    empty_input.now_ms = 5000;
    empty_input.other_volume = 0.4;
    empty_input.other_muted = true;
    bx::AutoLaneMemory empty_memory;
    const bx::AutoAudioPlan empty_plan = bx::plan_auto_audio(empty_input, empty_memory);
    expect(failures, empty_plan.lanes.size() == 1 && empty_plan.lanes[0].track == 3 &&
                         empty_plan.lanes[0].state == "closed" && empty_plan.lanes[0].volume == 0.4 &&
                         empty_plan.lanes[0].muted && empty_plan.lanes[0].apps.empty(),
           "Desktop is always emitted with its group controls even with no sessions at all");
    empty_input.prefs["spotify.exe"].pinned = true;
    empty_input.prefs["spotify.exe"].volume = 0.3;
    const bx::AutoAudioPlan pinned_plan = bx::plan_auto_audio(empty_input, empty_memory);
    const bx::AutoAudioLane* pinned_desktop = lane_at(pinned_plan, 3);
    expect(failures, pinned_desktop && pinned_desktop->apps.size() == 1 &&
                         pinned_desktop->apps[0].key == "spotify.exe" &&
                         pinned_desktop->apps[0].state == "closed" &&
                         pinned_desktop->apps[0].roots.empty() && pinned_desktop->apps[0].capturable &&
                         pinned_desktop->apps[0].volume == 0.3,
           "a pinned preference with no session is a closed Desktop member");
    empty_input.prefs["moved.exe"].place = "own";
    empty_input.prefs["moved.exe"].volume = 0.7;
    const bx::AutoAudioPlan closed_moved = bx::plan_auto_audio(empty_input, empty_memory);
    expect(failures, closed_moved.lanes.size() == 2 && lane_at(closed_moved, 3) &&
                         lane_at(closed_moved, 3)->apps.size() == 1 &&
                         lane_at(closed_moved, 5) && lane_at(closed_moved, 5)->exe == "moved.exe" &&
                         lane_at(closed_moved, 5)->state == "closed" &&
                         lane_at(closed_moved, 5)->roots.empty() &&
                         lane_at(closed_moved, 5)->apps.size() == 1 &&
                         lane_at(closed_moved, 5)->apps[0].state == "closed" &&
                         lane_at(closed_moved, 5)->apps[0].key == "moved.exe",
           "an own preference with no session gives a closed lane 5 with no roots");
  }

  // BuffrX's own executables stay out of every group-layout lane too.
  {
    bx::AutoAudioInputs input;
    input.group_layout = true;
    input.now_ms = 5000;
    input.game_exe = "game.exe";
    input.processes = {process(2400, 0, "buffrx-ui.exe"), process(2401, 2400, "msedgewebview2.exe"),
                       process(2402, 0, "game.exe")};
    input.sessions = {session(2400, "buffrx-ui.exe"), session(2401, "msedgewebview2.exe"),
                      session(2402, "game.exe")};
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    bool own_captured = false;
    for (const bx::AutoAudioLane& lane : plan.lanes) {
      if (lane.exe == "buffrx-ui.exe" || lane.exe == "msedgewebview2.exe") own_captured = true;
      for (const bx::AutoAudioApp& app : lane.apps) {
        if (app.exe == "buffrx-ui.exe" || app.exe == "msedgewebview2.exe") own_captured = true;
      }
    }
    expect(failures, !own_captured && lane_at(plan, 4) && lane_at(plan, 4)->exe == "game.exe" &&
                         lane_at(plan, 3) && lane_at(plan, 3)->apps.empty(),
           "BuffrX's own players are never in a group-layout lane while the game is captured");
  }

  // Version 14 and 15 migration into the group source model.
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
    config.config_version = 14;
    config.mixer_enabled = true;
    bx::MixerSource output = source("output-1", "output", true);
    output.device_id = "default";
    output.name = "Desktop";
    output.volume = 0.8;
    bx::MixerSource input1 = source("input-1", "input", true);
    input1.device_id = "default";
    input1.name = "Microphone";
    input1.volume = 0.5;
    bx::MixerSource input2 = source("input-2", "input", false);
    input2.device_id = "mic-2";
    bx::MixerSource automatic = source("auto-1", "auto", true);
    config.audio_sources = {output, input1, input2, automatic};
    bx::migrate_config(config, true);
    expect(failures, config.config_version == bx::Config::kConfigVersion && config.audio_sources.size() == 3 &&
                         config.audio_sources[0].id == "desktop-1" &&
                         config.audio_sources[0].kind == "desktop" &&
                         config.audio_sources[0].name == "Desktop" && config.audio_sources[0].enabled &&
                         config.audio_sources[0].volume == 0.8 && config.audio_sources[0].device_id.empty() &&
                         config.audio_sources[1].id == "input-1" && config.audio_sources[2].id == "input-2" &&
                         !config.audio_sources[2].enabled && config.audio_capture_mode == "auto" &&
                         config.desktop_enabled && config.desktop_volume == 0.8 &&
                         config.desktop_device == "default" && config.mic_enabled,
           "a version 14 config turns its first output into the Desktop source beside input sources");

    bx::Config explicit_device;
    explicit_device.config_version = 14;
    explicit_device.mixer_enabled = true;
    bx::MixerSource first_output = source("out-a", "output", true);
    first_output.device_id = "dev-a";
    first_output.name = "Desktop";
    first_output.volume = 0.3;
    first_output.muted = true;
    bx::MixerSource second_output = source("out-b", "output", true);
    second_output.device_id = "dev-b";
    second_output.volume = 0.5;
    bx::MixerSource input = source("in-1", "input", false);
    input.device_id = "mic";
    explicit_device.audio_sources = {first_output, second_output, input};
    bx::normalize_group_sources(explicit_device);
    expect(failures, explicit_device.audio_sources.size() == 4 &&
                         explicit_device.audio_sources[0].kind == "desktop" &&
                         !explicit_device.audio_sources[0].enabled &&
                         explicit_device.audio_sources[0].device_id.empty() &&
                         explicit_device.audio_sources[1].id == "out-a" &&
                         explicit_device.audio_sources[1].kind == "output" &&
                         explicit_device.audio_sources[1].device_id == "dev-a" &&
                         explicit_device.audio_sources[1].enabled &&
                         explicit_device.audio_sources[1].volume == 0.3 && explicit_device.audio_sources[1].muted &&
                         explicit_device.audio_sources[2].id == "out-b" &&
                         explicit_device.audio_sources[2].device_id == "dev-b" &&
                         explicit_device.audio_sources[3].kind == "input" &&
                         explicit_device.desktop_device == "default",
           "both selected endpoints and their controls survive version 14 migration without enabling Desktop");

    bx::Config no_device;
    no_device.config_version = 14;
    no_device.mixer_enabled = true;
    no_device.audio_sources = {source("in-only", "input", true)};
    bx::normalize_group_sources(no_device);
    expect(failures, no_device.audio_sources.size() == 2 &&
                         no_device.audio_sources[0].kind == "desktop" &&
                         !no_device.audio_sources[0].enabled &&
                         no_device.audio_sources[0].volume == 1.0 &&
                         !no_device.audio_sources[0].muted && !no_device.desktop_enabled &&
                         no_device.audio_capture_mode == "desktop",
           "a config with neither an output nor an Auto source gets a disabled Desktop");

    bx::Config apps;
    apps.config_version = 14;
    apps.mixer_enabled = true;
    bx::AutoAudioPref existing_pref;
    existing_pref.volume = 0.2;
    apps.audio_app_prefs["discord.exe"] = existing_pref;
    bx::MixerSource output_on = source("out-main", "output", true);
    output_on.device_id = "default";
    bx::MixerSource discord = source("app-1", "app", true);
    discord.exe = "Discord.exe";
    discord.volume = 0.9;
    discord.muted = true;
    bx::MixerSource firefox = source("app-2", "app", true);
    firefox.exe = "Firefox.exe";
    firefox.volume = 0.6;
    firefox.muted = true;
    bx::MixerSource disabled_app = source("app-3", "app", false);
    disabled_app.exe = "Chrome.exe";
    disabled_app.volume = 0.7;
    bx::MixerSource blocked_app = source("app-4", "app", true);
    blocked_app.exe = "Blocked.exe";
    blocked_app.volume = 0.5;
    blocked_app.legacy_blocked = true;
    bx::MixerSource game = source("game-1", "game", true);
    bx::MixerSource input_source = source("in-main", "input", false);
    input_source.device_id = "mic";
    apps.audio_sources = {output_on, discord, firefox, disabled_app, blocked_app, game, input_source};
    bx::normalize_group_sources(apps);
    expect(failures, apps.audio_app_prefs["discord.exe"].volume == 0.2 &&
                         !apps.audio_app_prefs["discord.exe"].muted &&
                         apps.audio_app_prefs["discord.exe"].place == "own" &&
                         apps.audio_app_prefs["discord.exe"].pinned &&
                         apps.audio_app_prefs["firefox.exe"].volume == 0.6 &&
                         apps.audio_app_prefs["firefox.exe"].muted &&
                         apps.audio_app_prefs["firefox.exe"].place.empty() &&
                         !apps.audio_app_prefs["firefox.exe"].pinned &&
                         apps.audio_app_prefs.find("chrome.exe") == apps.audio_app_prefs.end() &&
                         apps.audio_app_prefs.find("blocked.exe") == apps.audio_app_prefs.end(),
           "app sources seed place and gain once: existing prefs keep values, later and disabled apps follow the rules");
    bool old_kind_left = false;
    for (const bx::MixerSource& entry : apps.audio_sources) {
      if (entry.kind == "app" || entry.kind == "game" || entry.kind == "auto" || entry.kind == "output" ||
          entry.legacy_blocked)
        old_kind_left = true;
    }
    expect(failures, !old_kind_left && apps.audio_sources.size() == 2 &&
                         apps.audio_sources[0].kind == "desktop" && apps.audio_sources[1].kind == "input",
           "all app, game and legacy_blocked sources are removed by normalization");

    bx::Config solo;
    solo.config_version = 14;
    solo.mixer_enabled = true;
    bx::MixerSource solo_app = source("app-1", "app", true);
    solo_app.exe = "Solo.exe";
    solo_app.volume = 0.75;
    solo_app.muted = true;
    solo.audio_sources = {solo_app};
    bx::normalize_group_sources(solo);
    expect(failures, solo.audio_app_prefs["solo.exe"].volume == 0.75 && solo.audio_app_prefs["solo.exe"].muted &&
                         solo.audio_app_prefs["solo.exe"].place == "own" &&
                         solo.audio_app_prefs["solo.exe"].pinned && solo.audio_sources.size() == 1 &&
                         solo.audio_sources[0].kind == "desktop" && !solo.audio_sources[0].enabled,
           "a first owned app without a pref copies its gain and mute beside a disabled Desktop");

    bx::Config once = apps;
    bx::normalize_group_sources(once);
    bx::Config twice = once;
    bx::normalize_group_sources(twice);
    expect(failures, bx::config_to_json(once).dump() == bx::config_to_json(twice).dump() &&
                         once.audio_app_prefs == twice.audio_app_prefs,
           "running normalize_group_sources twice gives the same config");

    const std::string root = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : ".") + fs::kSep + "buffrx-audio-auto";
    fs::make_dir(root);
    std::string error;
    const std::string v13_path = root + fs::kSep + "v13-config.json";
    std::remove(v13_path.c_str());
    bx::Config v13;
    v13.config_version = 13;
    v13.mixer_enabled = false;
    v13.audio_capture_mode = "desktop";
    v13.desktop_enabled = true;
    v13.desktop_volume = 0.4;
    expect(failures, bx::write_file_atomic(v13_path, bx::config_to_json(v13).dump()),
           "a version 13 config file is written");
    bx::Config loaded13;
    expect(failures, bx::load_config(v13_path, loaded13, error) && loaded13.config_version == bx::Config::kConfigVersion &&
                         loaded13.mixer_enabled && loaded13.audio_sources.size() == 2 &&
                         loaded13.audio_sources[0].kind == "desktop" &&
                         loaded13.audio_sources[0].enabled && loaded13.audio_sources[0].volume == 0.4 &&
                         loaded13.audio_capture_mode == "auto",
           "a version 13 file loads through the migration to a Desktop source");

    const std::string v15_path = root + fs::kSep + "v15-auto.json";
    std::remove(v15_path.c_str());
    bx::Config raw15;
    raw15.config_version = 15;
    raw15.mixer_enabled = true;
    raw15.audio_capture_mode = "desktop";
    bx::MixerSource legacy_auto = source("auto-1", "auto", true);
    legacy_auto.volume = 0.25;
    raw15.audio_sources = {legacy_auto};
    expect(failures, bx::write_file_atomic(v15_path, bx::config_to_json(raw15).dump()),
           "a version 15 file with an Auto source is written");
    bx::Config loaded15;
    expect(failures, bx::load_config(v15_path, loaded15, error) && loaded15.config_version == bx::Config::kConfigVersion &&
                         loaded15.audio_sources.size() == 1 &&
                         loaded15.audio_sources[0].kind == "desktop" &&
                         loaded15.audio_sources[0].enabled && loaded15.audio_sources[0].volume == 0.25 &&
                         loaded15.desktop_enabled && loaded15.audio_capture_mode == "auto",
           "a version 15 file carrying an Auto source converts it on load");
  }

  // Group layout validation: one own-track app and exactly one Desktop source in group configs.
  {
    bx::AutoAudioPrefs prefs;
    prefs["a.exe"].place = "own";
    expect(failures, bx::group_place_error(prefs).empty(), "one own-track app passes validation");
    prefs["b.exe"].place = "own";
#ifdef _WIN32
    expect(failures, bx::group_place_error(prefs) ==
                         "Only one app can have its own track. Move a back first.",
           "two own-track apps name the first key to move back");
#else
    expect(failures, bx::group_place_error(prefs).empty(), "two own-track apps pass validation on Linux");
    bx::AutoAudioPrefs crowded = prefs;
    for (int i = 3; i <= 11; ++i) crowded["app" + std::to_string(i) + ".exe"].place = "own";
    expect(failures, crowded.size() == 11 && bx::group_place_error(crowded).empty(),
           "eleven own-track apps pass validation");
    crowded["app12.exe"].place = "own";
    expect(failures, bx::group_place_error(crowded) ==
                         "Only 11 apps can each have their own track. Move a back first.",
           "twelve own-track apps name the first key to move back");
    crowded["a.exe"].excluded = true;
    expect(failures, bx::group_place_error(crowded).empty(), "an excluded app does not count toward the eleven");
#endif
    prefs["a.exe"].excluded = true;
    expect(failures, bx::group_place_error(prefs).empty(), "an excluded app is ignored by the own-track rule");

    const auto make = [](const char* id, const char* kind, const char* exe) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.exe = exe;
      entry.name = id;
      return entry;
    };
    std::string error;
    const bx::Json valid_group = bx::mixer_sources_json(
        {make("desktop-1", "desktop", ""), make("in-1", "input", "")});
    expect(failures, bx::valid_mixer_sources(valid_group, error, true) && error.empty(),
           "a Desktop and input array validates for a group config");
    const bx::Json app_in_group = bx::mixer_sources_json(
        {make("desktop-1", "desktop", ""), make("app-1", "app", "Discord.exe")});
    expect(failures, !bx::valid_mixer_sources(app_in_group, error, true) &&
                         error == "audio_sources: kind app is no longer supported.",
           "an app source kind is refused for a group config");
    const bx::Json game_in_group = bx::mixer_sources_json(
        {make("desktop-1", "desktop", ""), make("game-1", "game", "")});
    expect(failures, !bx::valid_mixer_sources(game_in_group, error, true) &&
                         error == "audio_sources: kind game is no longer supported.",
           "a game source kind is refused for a group config");
    const bx::Json no_desktop = bx::mixer_sources_json({make("in-1", "input", "")});
    expect(failures, !bx::valid_mixer_sources(no_desktop, error, true) &&
                         error == "audio_sources must keep exactly one desktop source.",
           "a group config needs exactly one Desktop source");
    const bx::Json two_desktops = bx::mixer_sources_json(
        {make("desktop-1", "desktop", ""), make("desktop-2", "desktop", ""), make("in-1", "input", "")});
    expect(failures, !bx::valid_mixer_sources(two_desktops, error, true) &&
                         error == "audio_sources must keep exactly one desktop source.",
           "two Desktop sources are refused");
    expect(failures, !bx::valid_mixer_sources(two_desktops, error) &&
                         error == "audio_sources must keep exactly one desktop source.",
           "two Desktop sources are refused for a legacy array too");
    const bx::Json desktop_and_output = bx::mixer_sources_json(
        {make("desktop-1", "desktop", ""), make("out-1", "output", "")});
    expect(failures, bx::valid_mixer_sources(desktop_and_output, error, true) && error.empty(),
           "a Desktop and an extra output array validates for a group config");
  }

  // Mic boost and mono: a source's own fields, carried to the first microphone's legacy fields and back.
  {
    bx::MixerSource desktop, mic, extra;
    desktop.id = "desktop-1";
    desktop.kind = "desktop";
    mic.id = "input-1";
    mic.kind = "input";
    mic.gain_db = 12;
    mic.mono = true;
    extra.id = "input-2";
    extra.kind = "input";
    extra.device_id = "other-mic";
    extra.gain_db = -6;
    const bx::Json wire = bx::mixer_sources_json({desktop, mic, extra});
    expect(failures, !wire.items()[0].has("gain_db") && !wire.items()[0].has("mono") &&
                         wire.items()[1]["gain_db"].as_int() == 12 && wire.items()[1]["mono"].as_bool() &&
                         !wire.items()[2].has("mono"),
           "boost and mono are written only where they are set");
    std::string error;
    expect(failures, bx::valid_mixer_sources(wire, error, true) && error.empty(), "boost and mono validate");
    bx::Config config;
    config.mixer_enabled = true;
    bx::Json patch = bx::Json::object();
    patch.set("audio_sources", wire);
    bx::config_apply_audio(patch, config);
    expect(failures, config.audio_sources.size() == 3 && config.audio_sources[1].gain_db == 12 &&
                         config.audio_sources[1].mono && config.audio_sources[2].gain_db == -6 &&
                         config.mic_gain_db == 12 && config.mic_mono,
           "boost and mono load, and the first microphone's reach the legacy fields");
    bx::Json legacy = bx::Json::object();
    legacy.set("mic_gain_db", bx::Json(6));
    legacy.set("mic_mono", bx::Json(false));
    bx::config_apply_audio(legacy, config);
    expect(failures, config.audio_sources[1].gain_db == 6 && !config.audio_sources[1].mono &&
                         config.audio_sources[2].gain_db == -6,
           "a legacy boost patch moves only the first microphone's source");
    for (const char* bad : {R"({"gain_db":21})", R"({"gain_db":-13})", R"({"gain_db":5.5})", R"({"gain_db":"6"})",
                            R"({"mono":"yes"})"}) {
      bx::Json entry;
      std::string parse_error;
      bx::Json::parse(bad, entry, parse_error);
      entry.set("id", bx::Json("input-1"));
      entry.set("kind", bx::Json("input"));
      bx::Json list = bx::Json::array();
      list.push(wire.items()[0]);
      list.push(entry);
      expect(failures, !bx::valid_mixer_sources(list, error, true) && !error.empty(),
             "a bad boost or mono is refused");
    }
  }

  // A group heard on an extra output device is recorded by that device, not per app: it stays a
  // non-capturable Desktop member even when it is the game or has its own place preference.
  {
    bx::AutoAudioInputs input;
    input.group_layout = true;
    input.now_ms = 5000;
    input.game_exe = "game.exe";
    input.device_endpoints = {"dev-1"};
    input.processes = {process(2501, 0, "game.exe"), process(2502, 0, "discord.exe"),
                       process(2503, 0, "browser.exe"), process(2504, 0, "other.exe")};
    input.sessions = {session(2501, "game.exe"), session(2502, "discord.exe"),
                      session(2503, "browser.exe"), session(2504, "other.exe")};
    input.sessions[0].endpoint_id = "dev-1";
    input.sessions[1].endpoint_id = "dev-1";
    input.sessions[2].endpoint_id = "dev-1";
    input.sessions[3].endpoint_id = "dev-2";
    input.prefs["discord.exe"].place = "own";
    bx::AutoLaneMemory memory;
    const bx::AutoAudioPlan plan = bx::plan_auto_audio(input, memory);
    const bx::AutoAudioLane* desktop = lane_at(plan, 3);
    expect(failures, plan.lanes.size() == 1 && desktop && desktop->apps.size() == 4 && lane_at(plan, 4) == nullptr &&
                         lane_at(plan, 5) == nullptr,
           "groups on an extra output device stay in Desktop and never get track 4 or 5");
    bool game_device = false;
    bool own_device = false;
    bool browser_device = false;
    bool other_captured = false;
    if (desktop) {
      for (const bx::AutoAudioApp& app : desktop->apps) {
        if (app.key == "game.exe" && app.roots.empty() && !app.capturable &&
            app.note == "Recorded with its output device")
          game_device = true;
        if (app.key == "discord.exe" && app.roots.empty() && !app.capturable &&
            app.note == "Recorded with its output device")
          own_device = true;
        if (app.key == "browser.exe" && app.roots.empty() && !app.capturable &&
            app.note == "Recorded with its output device")
          browser_device = true;
        if (app.key == "other.exe" && app.capturable && app.note.empty() && app.roots.size() == 1 &&
            app.roots[0].pid == 2504)
          other_captured = true;
      }
    }
    expect(failures, game_device && own_device && browser_device && other_captured,
           "device-recorded groups are non-capturable Desktop members with the note; other groups stay capturable");
  }

  // Leak journal: merge within 1000 ms, never across kinds or names, edges count as overlap, sorted unique
  // blocked names, pruning, and the full classify_audible table.
  {
    bx::LeakJournal journal;
    journal.add(bx::LeakKind::leak, "A", 1000, 2000);
    journal.add(bx::LeakKind::leak, "A", 3000, 3500);
    expect(failures, journal.intervals().size() == 1 && journal.intervals()[0].start_ms == 1000 &&
                         journal.intervals()[0].end_ms == 3500,
           "leak intervals within 1000 ms merge");
    journal.add(bx::LeakKind::leak, "A", 4501, 5000);
    expect(failures, journal.intervals().size() == 2 && journal.intervals()[1].start_ms == 4501,
           "leak intervals 1001 ms apart do not merge");
    journal.add(bx::LeakKind::leak, "A", 5100, 5200);
    expect(failures, journal.intervals().size() == 2 && journal.intervals()[1].start_ms == 4501 &&
                         journal.intervals()[1].end_ms == 5200,
           "overlapping same-name leak intervals merge");

    bx::LeakJournal bridge;
    bridge.add(bx::LeakKind::leak, "B", 0, 100);
    bridge.add(bx::LeakKind::leak, "B", 2000, 2100);
    expect(failures, bridge.intervals().size() == 2, "widely separated intervals stay apart");
    bridge.add(bx::LeakKind::leak, "B", 1000, 1000);
    expect(failures, bridge.intervals().size() == 1 && bridge.intervals()[0].start_ms == 0 &&
                         bridge.intervals()[0].end_ms == 2100,
           "a bridging interval merges both neighbors into one");

    bx::LeakJournal separate;
    separate.add(bx::LeakKind::leak, "A", 1000, 2000);
    separate.add(bx::LeakKind::blocked, "A", 1000, 2000);
    separate.add(bx::LeakKind::leak, "B", 1000, 2000);
    expect(failures, separate.intervals().size() == 3, "intervals never merge across kinds or names");

    bx::LeakJournal edges;
    edges.add(bx::LeakKind::blocked, "X", 0, 500);
    edges.add(bx::LeakKind::leak, "A", 1000, 2000);
    expect(failures, !edges.leak_in(0, 500), "a blocked interval is not a leak");
    expect(failures, edges.leak_in(2000, 2500), "touching at the interval end counts as overlap");
    expect(failures, edges.leak_in(500, 1000), "touching at the interval start counts as overlap");
    expect(failures, !edges.leak_in(2001, 2500), "one millisecond past the end does not overlap");
    expect(failures, !edges.leak_in(0, 999), "one millisecond before the start does not overlap");
    expect(failures, edges.leak_in(2500, 2000), "reversed leak_in bounds are swapped");

    bx::LeakJournal blocked;
    blocked.add(bx::LeakKind::blocked, "Zed", 1000, 2000);
    blocked.add(bx::LeakKind::blocked, "Alpha", 1500, 2500);
    blocked.add(bx::LeakKind::blocked, "Alpha", 4000, 4500);
    blocked.add(bx::LeakKind::blocked, "Beta", 3000, 3500);
    const std::vector<std::string> all = blocked.blocked_in(0, 5000);
    expect(failures, all == std::vector<std::string>{"Alpha", "Beta", "Zed"},
           "blocked_in returns sorted unique names");
    const std::vector<std::string> touching = blocked.blocked_in(2500, 3000);
    expect(failures, touching == std::vector<std::string>{"Alpha", "Beta"},
           "blocked_in counts touching endpoints");
    expect(failures, blocked.blocked_in(5000, 0) == all, "reversed blocked_in bounds are swapped");

    bx::LeakJournal pruned;
    pruned.add(bx::LeakKind::leak, "old", 1000, 2000);
    pruned.add(bx::LeakKind::leak, "edge", 3000, 4000);
    pruned.prune(5000, 2000);
    expect(failures, pruned.intervals().size() == 1 && pruned.intervals()[0].name == "edge",
           "prune drops intervals that ended before now - keep");
    pruned.prune(6000, 2000);
    expect(failures, pruned.intervals().size() == 1, "an interval ending exactly at now - keep is kept");
    pruned.prune(6001, 2000);
    expect(failures, pruned.intervals().empty(), "an interval ending one millisecond before now - keep is dropped");
    blocked.clear();
    expect(failures, blocked.intervals().empty(), "clear empties the journal");

    bx::LeakJournal unavailable;
    unavailable.add(bx::LeakKind::unavailable, "", 1000, 2000);
    unavailable.add(bx::LeakKind::leak, "Spotify", 3000, 3500);
    unavailable.add(bx::LeakKind::leak, "Browser", 3200, 3300);
    unavailable.add(bx::LeakKind::leak, "Spotify", 4000, 4500);
    unavailable.add(bx::LeakKind::blocked, "Game", 3000, 4000);
    expect(failures, unavailable.unavailable_in(1000, 2000) && unavailable.unavailable_in(2000, 2500) &&
                         unavailable.unavailable_in(0, 1000) && !unavailable.unavailable_in(2001, 2999) &&
                         !unavailable.unavailable_in(5000, 6000) && unavailable.unavailable_in(2500, 1000),
           "unavailable_in matches overlapping unavailable intervals with touching edges and swapped bounds");
    expect(failures, unavailable.leak_names_in(3000, 4500) == std::vector<std::string>{"Browser", "Spotify"},
           "leak_names_in is sorted and unique and ignores blocked and unavailable intervals");
    expect(failures, unavailable.leak_names_in(1000, 2000).empty() &&
                         unavailable.leak_names_in(2500, 2900).empty(),
           "leak_names_in ignores intervals that do not overlap");
    expect(failures, unavailable.blocked_in(1000, 2000).empty() &&
                         unavailable.blocked_in(3000, 4000) == std::vector<std::string>{"Game"},
           "blocked_in ignores unavailable and leak intervals");

    const std::vector<std::string> blocked_names = {"Discord"};
    const std::vector<std::string> leak_names = {"Spotify", "Browser"};
    const bx::SpareDecision no_spare = bx::decide_spare(6, -1, true, false, {}, leak_names);
    const bx::SpareDecision zero_spare = bx::decide_spare(6, 0, true, false, {}, leak_names);
    const bx::SpareDecision one_track = bx::decide_spare(1, 0, true, false, {}, leak_names);
    expect(failures, no_spare.map.empty() && !no_spare.used && no_spare.missed.empty() &&
                         zero_spare.map.empty() && !zero_spare.used && zero_spare.missed.empty() &&
                         one_track.map.empty() && !one_track.used && one_track.missed.empty(),
           "no usable spare returns an empty decision");
    const bx::SpareDecision quiet = bx::decide_spare(6, 5, false, false, {}, {});
    expect(failures, quiet.map == std::vector<int>{0, 1, 2, 3, 4} && !quiet.used && quiet.missed.empty(),
           "without a leak the spare is dropped and every other track is written");
    const bx::SpareDecision clean = bx::decide_spare(6, 5, true, false, {}, {"Spotify"});
    expect(failures, clean.map == std::vector<int>{5, 1, 2, 3, 4} && clean.used && clean.missed.empty(),
           "a leak with a ready spare puts the spare in track 1's place");
    const bx::SpareDecision forbidden = bx::decide_spare(6, 5, true, false, blocked_names, leak_names);
    expect(failures, forbidden.map == std::vector<int>{0, 1, 2, 3, 4} && !forbidden.used &&
                         forbidden.missed == leak_names,
           "a blocked name forbids the spare and reports the missed leak names");
    const bx::SpareDecision not_ready = bx::decide_spare(6, 5, true, true, {}, leak_names);
    expect(failures, not_ready.map == std::vector<int>{0, 1, 2, 3, 4} && !not_ready.used &&
                         not_ready.missed == leak_names,
           "an unavailable spare is not used and reports the missed leak names");
    const bx::SpareDecision blocked_no_leak = bx::decide_spare(6, 5, false, false, blocked_names, {});
    expect(failures, blocked_no_leak.map == std::vector<int>{0, 1, 2, 3, 4} && !blocked_no_leak.used &&
                         blocked_no_leak.missed.empty(),
           "blocked names without a leak drop only the spare");

    expect(failures, bx::audio_track_remap({5, 1, 2, 3, 4}, 6) == std::vector<int>{-1, 1, 2, 3, 4, 0},
           "the spare map remaps the spare source to output track 0 and drops source 0");
    expect(failures, bx::audio_track_remap({0, 1, 2, 3, 4}, 6) == std::vector<int>{0, 1, 2, 3, 4, -1},
           "the dropped-spare map leaves sources 0..4 in place and marks source 5 dropped");
    expect(failures, bx::audio_track_remap({5, 1}, 3) == std::vector<int>{-1, 0, -1},
           "out-of-range map entries are ignored and output indices stay compacted");

    std::vector<int> parsed_map;
    expect(failures, bx::parse_audio_map("5,1,2,3,4", parsed_map) &&
                         parsed_map == std::vector<int>{5, 1, 2, 3, 4},
           "an audio map parses comma-separated track indices");
    expect(failures, bx::parse_audio_map("", parsed_map) && parsed_map.empty(),
           "empty audio map text means no map");
    expect(failures, !bx::parse_audio_map("a,1", parsed_map) && parsed_map.empty() &&
                         !bx::parse_audio_map("-1", parsed_map) && parsed_map.empty() &&
                         !bx::parse_audio_map("1,,2", parsed_map) && parsed_map.empty(),
           "malformed audio map text is refused");

    bx::LeakJournal sliced;
    sliced.add(bx::LeakKind::leak, "Spotify", 1000, 2000);
    sliced.add(bx::LeakKind::blocked, "Discord", 1500, 2500);
    sliced.add(bx::LeakKind::leak, "Browser", 4000, 4500);
    const std::vector<bx::LeakInterval> piece = sliced.slice(1200, 1800);
    expect(failures, piece.size() == 2 && piece[0].kind == bx::LeakKind::leak && piece[0].name == "Spotify" &&
                         piece[0].start_ms == 0 && piece[0].end_ms == 600 &&
                         piece[1].kind == bx::LeakKind::blocked && piece[1].name == "Discord" &&
                         piece[1].start_ms == 300 && piece[1].end_ms == 600,
           "slice clips overlapping intervals and shifts them to start at zero");
    expect(failures, sliced.slice(2100, 2500).size() == 1 && sliced.slice(4000, 4000).size() == 1 &&
                         sliced.slice(3000, 3999).empty(),
           "slice keeps touching endpoints and drops intervals outside the span");
  }
  for (int mask = 0; mask < 64; ++mask) {
    bx::AudibleFacts facts;
    facts.own = (mask & 1) != 0;
    facts.router = (mask & 2) != 0;
    facts.removed = (mask & 4) != 0;
    facts.muted = (mask & 8) != 0;
    facts.captured = (mask & 16) != 0;
    facts.self = (mask & 32) != 0;
    const bool blocked = facts.own || facts.router || facts.removed || facts.muted;
    const std::optional<bx::LeakKind> want =
        facts.self ? std::nullopt
        : blocked     ? std::optional<bx::LeakKind>(bx::LeakKind::blocked)
                : (facts.captured ? std::nullopt : std::optional<bx::LeakKind>(bx::LeakKind::leak));
    expect(failures, bx::classify_audible(facts) == want, "classify_audible covers every fact row");
  }

  return failures;
}
