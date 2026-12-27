// Settings > Audio's selection file (audio_routing.h): a named app is what a new selection holds, and it
// survives a restart. A legacy Current game route is read back as it was saved so an older selection keeps
// its capture; nothing seeds a list and nothing follows a new game on the person's behalf.
// Built into buffrx-tests: one line in tests/engine_tests.cpp's main() and this file in BUFFRX_TEST_SOURCES.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "../src/engine/audio_router.h"
#include "../src/engine/audio_routing.h"
#include "../src/engine/config.h"
#include "../src/engine/ui/audio_speaker.h"
#include "../src/engine/ui/ui_audio_math.h"
#include "../src/shared/json.h"

namespace {

void expect(int& failures, bool ok, const char* what) {
  if (ok) return;
  std::printf("  FAIL %s\n", what);
  ++failures;
}

}  // namespace

int test_audio_settings() {
  std::printf("audio settings\n");
  int failures = 0;

  // A new selection starts empty; the app the person adds is the route, and its window and title are kept.
  bx::Config config;
  config.audio_capture_mode = "apps";
  expect(failures, bx::effective_audio_apps(config).empty(), "a new Selected apps list starts empty");

  config.audio_apps = {bx::AudioApp{"Discord", "Discord.exe", "Discord", "", 0}};
  bx::Config reloaded;
  bx::config_from_json(bx::config_to_json(config), reloaded);
  const std::vector<bx::AudioApp> saved = bx::effective_audio_apps(reloaded);
  expect(failures, saved.size() == 1 && saved[0].exe == "Discord.exe" && saved[0].window == "Discord" &&
                       !bx::audio_app_is_game(saved[0]),
         "a named app selection survives a restart as the same program");

  // An empty list is a choice and stays empty across a restart; no first-use route is written for it.
  bx::Config emptied;
  emptied.audio_capture_mode = "apps";
  emptied.audio_apps_chosen = true;
  bx::Config emptied_back;
  bx::config_from_json(bx::config_to_json(emptied), emptied_back);
  expect(failures, bx::effective_audio_apps(emptied_back).empty(),
         "an app list the person emptied is still empty after a restart");

  // A legacy Current game route is still readable: it keeps following the captured game instead of losing
  // its audio when this build opens an older file. It is the file that made it, not a new selection.
  bx::Config legacy;
  legacy.audio_capture_mode = "apps";
  legacy.audio_apps = {bx::current_game_app()};
  const std::vector<bx::AudioApp> legacy_routes = bx::normalize_audio_apps(legacy.audio_apps);
  expect(failures, legacy_routes.size() == 1 && bx::audio_app_is_game(legacy_routes[0]),
         "a saved Current game route stays readable after the update");
  const bx::Json wire = bx::audio_apps_json(legacy_routes);
  expect(failures, wire.items().size() == 1 && wire.items()[0]["kind"].as_string() == bx::kAudioGameKind,
         "the legacy route is still the game slot on the pipe");

  // The compatibility answer is still read and written, but it no longer changes a list: a file that never
  // answered keeps the fact, and clearing through the pipe still records that a selection was written.
  bx::Config chosen;
  chosen.audio_apps_chosen = true;
  bx::Config chosen_back;
  bx::config_from_json(bx::config_to_json(chosen), chosen_back);
  expect(failures, chosen_back.audio_apps_chosen, "a stored first-use answer survives the config file");
  bx::Config piped;
  bx::Json clear = bx::Json::object();
  clear.set("apps", bx::Json::array());
  bx::config_apply_audio(clear, piped);
  expect(failures, piped.audio_apps_chosen && bx::effective_audio_apps(piped).empty(),
         "clearing the list through the pipe stays an empty, recorded selection");

  // The speaker on a selected row and in the picker: a loud sample holds through a silent one so the
  // 250-500 ms poll cannot blink the waves off, an unknown meter is neither sound nor silence, and the
  // two wave frames alternate on one beat.
  uint32_t hold = 0;
  bx::ui::AudioSpeakerState loud = bx::ui::audio_speaker_sample(0.2f, hold, 1000);
  expect(failures, loud.sounding && hold == 1000 + bx::ui::kAudioHoldMs, "a loud sample arms the hold");
  expect(failures, bx::ui::audio_speaker_sample(0.0f, hold, 1400).sounding,
         "a silent sample inside the hold keeps the waves on");
  expect(failures, !bx::ui::audio_speaker_sample(0.0f, hold, 1000 + bx::ui::kAudioHoldMs).sounding,
         "the hold ends after its moment");
  uint32_t unknown_hold = 0;
  const bx::ui::AudioSpeakerState unknown = bx::ui::audio_speaker_sample(-1.0f, unknown_hold, 5000);
  expect(failures, !unknown.sounding && unknown.peak < 0.0f, "an unknown meter is not called silence or sound");
  expect(failures, bx::ui::audio_speaker_frame(0) != bx::ui::audio_speaker_frame(bx::ui::kAudioWaveMs) &&
                       bx::ui::audio_speaker_frame(0) == bx::ui::audio_speaker_frame(2 * bx::ui::kAudioWaveMs),
         "the speaker has two wave frames on one 8 Hz beat");

  // A speaker that scrolled out of its list (or sits under a sheet) is not asked for the next frame: the panel
  // must not keep drawing for an animation nobody can see. A glyph straddling the clip's edge is partly seen.
  expect(failures, bx::ui::audio_speaker_visible(100, 100, 14, 0, 0, 400, 300), "a glyph inside the clip animates");
  expect(failures, !bx::ui::audio_speaker_visible(100, 420, 14, 0, 0, 400, 300), "a glyph below the clip is left still");
  expect(failures, !bx::ui::audio_speaker_visible(100, -40, 14, 0, 0, 400, 300), "a glyph above the clip is left still");
  expect(failures, bx::ui::audio_speaker_visible(395, 100, 14, 0, 0, 400, 300),
         "a glyph crossing the clip's edge is still seen");

  // The deck mixer edits the same selection: its fader and mute change one entry and carry the rest through,
  // including a legacy entry beyond the four slots and a key this build does not know. An entry written by
  // the picker starts at full volume and unmuted, and a replace keeps the slot's position.
  bx::Json mix_apps = bx::Json::array();
  mix_apps.push(bx::Json::object());
  mix_apps.items()[0].set("window", bx::Json("Discord"));
  mix_apps.items()[0].set("exe", bx::Json("Discord.exe"));
  mix_apps.items()[0].set("title", bx::Json("Discord"));
  mix_apps.items()[0].set("track", bx::Json(3));
  mix_apps.items()[0].set("note", bx::Json("hand-edited"));
  bx::Json second = bx::Json::object();
  second.set("window", bx::Json("cs2"));
  second.set("exe", bx::Json("cs2.exe"));
  second.set("track", bx::Json(4));
  mix_apps.push(second);
  expect(failures, bx::ui::audio_app_volume(mix_apps.items()[0]) == 1.0 &&
                       !bx::ui::audio_app_muted(mix_apps.items()[0]),
         "an app entry without mixer fields reads as full volume and unmuted");

  const bx::Json louder = bx::ui::audio_apps_with_field(mix_apps, 0, "volume", bx::Json(0.25));
  const bx::Json muted = bx::ui::audio_apps_with_field(louder, 0, "muted", bx::Json(true));
  expect(failures, louder.items().size() == 2 && muted.items().size() == 2 &&
                       bx::ui::audio_app_volume(muted.items()[0]) == 0.25 && bx::ui::audio_app_muted(muted.items()[0]) &&
                       muted.items()[0]["note"].as_string() == "hand-edited" &&
                       muted.items()[0]["track"].as_int() == 3 && !bx::ui::audio_app_muted(muted.items()[1]),
         "a fader or mute changes one app and keeps every other key and entry");
  expect(failures, bx::ui::audio_app_volume(bx::Json()) == 1.0 && bx::ui::audio_app_volume(bx::Json(4.0)) == 1.0,
         "a missing or out-of-range volume falls back to full");

  const bx::Json third = bx::ui::audio_apps_without(muted, 0);
  expect(failures, third.items().size() == 1 && third.items()[0]["exe"].as_string() == "cs2.exe",
         "removing an app keeps the entries after it");
  const bx::Json removed = bx::ui::audio_apps_without(mix_apps, 0);
  bx::Json window = bx::Json::object();
  window.set("id", bx::Json("firefox"));
  window.set("exe", bx::Json("firefox.exe"));
  window.set("name", bx::Json("Firefox"));
  const bx::Json picked = bx::ui::audio_app_entry(window);
  expect(failures, picked["volume"].as_double() == 1.0 && !picked["muted"].as_bool(true) &&
                       picked["window"].as_string() == "firefox",
         "a picked app starts at full volume and unmuted");
  const bx::Json replaced = bx::ui::audio_apps_with_entry(mix_apps, picked, 1, 4);
  expect(failures, replaced.items().size() == 2 && replaced.items()[1]["exe"].as_string() == "firefox.exe" &&
                       replaced.items()[0]["exe"].as_string() == "Discord.exe",
         "replacing an app keeps the slot position and the other entries");
  const bx::Json appended = bx::ui::audio_apps_with_entry(removed, picked, -1, 4);
  expect(failures, appended.items().size() == 2 && appended.items()[1]["exe"].as_string() == "firefox.exe",
         "a new app is appended after the selection");

  // The slot limit holds at the fifth add, and a legacy fifth entry is not cut off by an edit of the first four.
  bx::Json four = bx::Json::array();
  for (int i = 0; i < 4; ++i) four.push(bx::Json::object());
  expect(failures, bx::ui::audio_apps_with_entry(four, picked, -1, 4).items().size() == 4,
         "a fifth app does not pass the four-slot limit");
  expect(failures, bx::ui::audio_apps_with_entry(mix_apps, picked, -1, 1).items().size() == 2,
         "a list already over the limit keeps every saved entry");

  // A strip's one-line state is short enough for a 76-unit channel and never says more than the engine
  // reported: a connected capture is "Recording" only while something records, and a muted or off channel
  // says that first. The full sentence stays in the hover card.
  const auto strip = [](bool enabled, bool muted, bool recorded, const char* state, bool now) {
    return bx::ui::audio_strip_state(enabled, muted, recorded, state, now);
  };
  expect(failures, bx::ui::audio_strip_state(true, false, true, "off", true) == bx::ui::StripState::off,
         "an app whose sound is off is not shown as recording");
  expect(failures, bx::ui::audio_strip_state(true, false, true, "connected", true) == bx::ui::StripState::recording,
         "a connected app records while the buffer or a recording runs");
  expect(failures, bx::ui::audio_strip_state(true, false, true, "connected", false) == bx::ui::StripState::ready,
         "a connected app that is not recording is ready, not recording");
  expect(failures, strip(true, true, true, "connected", true) == bx::ui::StripState::muted,
         "a muted channel says muted before anything about capture");
  expect(failures, strip(false, false, true, "connected", true) == bx::ui::StripState::off,
         "a channel switched off says off");
  expect(failures, strip(true, false, false, "connected", true) == bx::ui::StripState::saved,
         "an app kept while Desktop audio records is saved, not recorded");
  expect(failures, strip(true, false, true, "failed", true) == bx::ui::StripState::failed,
         "a real capture failure says failed");
  expect(failures, strip(true, false, true, "waiting", true) == bx::ui::StripState::waiting,
         "a program that is not running says waiting");
  expect(failures, strip(true, false, true, "covered", true) == bx::ui::StripState::shared,
         "an app carried by another slot's capture says shared");
  expect(failures, std::string(bx::ui::audio_strip_label(bx::ui::StripState::recording)) == "Recording" &&
                       std::string(bx::ui::audio_strip_label(bx::ui::StripState::muted)) == "Muted",
         "the strip's labels are the short words the mixer draws");

  // Reset volume writes that one field: the mute stays as it was and every other entry and key is carried
  // through, so a muted channel comes back at the gain it was reset to, still muted.
  const bx::Json reset = bx::ui::audio_apps_with_volume_reset(muted, 0);
  expect(failures, reset.items().size() == 2 && bx::ui::audio_app_volume(reset.items()[0]) == 1.0 &&
                       bx::ui::audio_app_muted(reset.items()[0]) &&
                       reset.items()[0]["note"].as_string() == "hand-edited" &&
                       reset.items()[0]["track"].as_int() == 3 && !bx::ui::audio_app_muted(reset.items()[1]),
         "a volume reset changes one gain and leaves the mute and every other entry alone");
  expect(failures, bx::ui::audio_volume_at_full(1.0) && !bx::ui::audio_volume_at_full(0.99) &&
                       !bx::ui::audio_volume_at_full(0.0),
         "reset is offered only to a channel that is not already at full gain");

  // ---- automatic app audio: one preference per executable, patched by key, merged without clobbering.
  bx::Json auto_config = bx::Json::object();
  auto_config.set("audio_capture_mode", bx::Json("auto"));
  expect(failures, bx::ui::audio_is_auto(auto_config), "the normal capture mode is the automatic one");
  bx::Json legacy_config = bx::Json::object();
  legacy_config.set("audio_capture_mode", bx::Json("apps"));
  legacy_config.set("audio_apps", mix_apps);
  expect(failures, !bx::ui::audio_is_auto(legacy_config) && legacy_config["audio_apps"].items().size() == 2,
         "a legacy Selected apps file still reads as legacy and keeps its saved routes");
  expect(failures, bx::ui::audio_exe_key("Firefox.EXE") == "firefox.exe",
         "a program is keyed by its lowercased executable");

  // Every field default, and a value outside 0..1 is read the way the strip draws it.
  const bx::Json no_prefs;
  expect(failures, bx::ui::audio_pref_volume(no_prefs, "x.exe") == 1.0 &&
                       !bx::ui::audio_pref_muted(no_prefs, "x.exe") &&
                       !bx::ui::audio_pref_excluded(no_prefs, "x.exe") && !bx::ui::audio_pref_has(no_prefs, "x.exe"),
         "a program with no preference plays at full volume, unmuted and captured");

  // The write is one program and the fields that changed: the engine merges it, so nothing else moves.
  const bx::Json mute_patch = bx::ui::audio_pref_patch("Discord.EXE", bx::ui::audio_muted_field(true));
  expect(failures, mute_patch["audio_app_prefs"].fields().size() == 1 &&
                       mute_patch["audio_app_prefs"]["discord.exe"]["muted"].as_bool(true) &&
                       mute_patch["audio_app_prefs"]["discord.exe"].fields().size() == 1 &&
                       !mute_patch["audio_app_prefs"]["discord.exe"].has("volume"),
         "a mute is one field of one program, addressed by executable");

  // The merge: a second program's edit leaves the first program's volume and mute where they were.
  bx::Json prefs = bx::Json::object();
  prefs = bx::ui::audio_prefs_merged(
      prefs, "Firefox.EXE", bx::ui::audio_fields_with(bx::ui::audio_volume_field(0.4), bx::ui::audio_muted_field(true)));
  prefs = bx::ui::audio_prefs_merged(prefs, "discord.exe", bx::ui::audio_volume_field(0.8));
  const bx::Json quiet = bx::ui::audio_prefs_merged(prefs, "FIREFOX.exe", bx::ui::audio_muted_field(false));
  expect(failures, quiet.fields().size() == 2 && bx::ui::audio_pref_volume(quiet, "firefox.exe") == 0.4 &&
                       !bx::ui::audio_pref_muted(quiet, "firefox.exe") &&
                       bx::ui::audio_pref_volume(quiet, "discord.exe") == 0.8,
         "one program's mute keeps the other program and this one's own volume");

  // The Other group's level is its own setting, beside the members' preferences rather than over them.
  const bx::Json group_patch = bx::ui::audio_other_volume_patch(0.5);
  const bx::Json member_patch = bx::ui::audio_pref_patch("spotify.exe", bx::ui::audio_volume_field(0.3));
  bx::Json combined = group_patch;
  for (const auto& field : member_patch.fields()) combined.set(field.first, field.second);
  expect(failures, !group_patch.has("audio_app_prefs") && !member_patch.has("audio_other_volume") &&
                       combined["audio_other_volume"].as_double() == 0.5 &&
                       bx::ui::audio_pref_volume(combined["audio_app_prefs"], "spotify.exe") == 0.3,
         "the Other group's level and a member's level are separate settings");

  // A member's row reads its own gain and mute, never the effective level the engine reports (own × group):
  // a group fader at 31% must not move every member's fader, and a member with no preference is at full gain.
  const bx::Json group_only = bx::Json::object();
  expect(failures, bx::ui::audio_member_volume(group_only, "Spotify.exe") == 1.0 &&
                       !bx::ui::audio_member_muted(group_only, "Spotify.exe"),
         "a member with no preference of its own shows full gain and no mute, whatever the group's");
  bx::Json member_prefs = bx::Json::object();
  member_prefs = bx::ui::audio_prefs_merged(
      member_prefs, "Spotify.exe", bx::ui::audio_fields_with(bx::ui::audio_volume_field(0.4), bx::ui::audio_muted_field(true)));
  expect(failures, bx::ui::audio_member_volume(member_prefs, "SPOTIFY.exe") == 0.4 &&
                       bx::ui::audio_member_muted(member_prefs, "spotify.exe"),
         "a member with its own preference shows that gain and mute");

  // The lane states follow the capture, not the legacy "saved selection" flag: an automatic lane is written by
  // the buffer or a recording, so it says Recording/Ready/Failed/Waiting while one runs.
  expect(failures, !bx::ui::audio_lanes_recorded(true, false, false) && bx::ui::audio_lanes_recorded(true, false, true) &&
                       bx::ui::audio_lanes_recorded(false, true, false) && !bx::ui::audio_lanes_recorded(false, false, true),
         "automatic lanes are recorded while a capture runs; a legacy route keeps the engine's own flag");

  // Programs the engine refused are named with the reason it gave, and the block they are drawn in is bounded:
  // a mixer that showed only its lanes would read as if every program were being recorded.
  const bx::Json quiet_status;
  expect(failures, bx::ui::audio_uncaptured_warnings(quiet_status, 3).empty() &&
                       bx::ui::audio_uncaptured_total(quiet_status) == 0 && bx::ui::audio_uncaptured_height(0, 0) == 0.0f,
         "a capture that refused nothing says nothing and takes no room");
  bx::Json blocked = bx::Json::object();
  blocked.set("name", bx::Json("Firefox"));
  blocked.set("exe", bx::Json("firefox.exe"));
  blocked.set("state", bx::Json("blocked"));
  blocked.set("error", bx::Json("Not captured: Steam is excluded and runs inside its process tree"));
  bx::Json failed_entry = bx::Json::object();
  failed_entry.set("name", bx::Json("Discord"));
  failed_entry.set("exe", bx::Json("discord.exe"));
  failed_entry.set("state", bx::Json("failed"));
  bx::Json unsupported = bx::Json::object();
  unsupported.set("exe", bx::Json("game.exe"));
  unsupported.set("state", bx::Json("unsupported"));
  bx::Json uncaptured_list = bx::Json::array();
  uncaptured_list.push(blocked);
  uncaptured_list.push(failed_entry);
  uncaptured_list.push(unsupported);
  bx::Json uncaptured_auto = bx::Json::object();
  uncaptured_auto.set("uncaptured", uncaptured_list);
  bx::Json uncaptured_status = bx::Json::object();
  uncaptured_status.set("auto", uncaptured_auto);
  const std::vector<bx::ui::AutoWarning> uncaptured_shown = bx::ui::audio_uncaptured_warnings(uncaptured_status, 3);
  expect(failures, uncaptured_shown.size() == 3 && uncaptured_shown[0].name == "Firefox" && uncaptured_shown[0].blocked &&
                       uncaptured_shown[0].reason == "Steam is excluded and runs inside its process tree" &&
                       !uncaptured_shown[1].blocked && uncaptured_shown[1].reason == "Audio capture failed" &&
                       uncaptured_shown[2].name == "game.exe" &&
                       uncaptured_shown[2].reason == "Process audio is not supported on this PC",
         "each refused program is named with the engine's own reason, and one sentence when it gave none");
  expect(failures, bx::ui::audio_uncaptured_total(uncaptured_status) == 3 &&
                       bx::ui::audio_uncaptured_height(3, 3) == bx::ui::kAutoWarningLine * 4 + 4.0f &&
                       bx::ui::audio_uncaptured_height(3, 9) == bx::ui::kAutoWarningLine * 5 + 4.0f,
         "the warning block is a head line, a line each, and one line for the rest");
  bx::Json many = bx::Json::array();
  for (int i = 0; i < 6; ++i) {
    bx::Json one = bx::Json::object();
    one.set("name", bx::Json(i == 5 ? "App1" : "App" + std::to_string(i + 1)));
    one.set("state", bx::Json("blocked"));
    many.push(one);
  }
  bx::Json many_auto = bx::Json::object();
  many_auto.set("uncaptured", many);
  bx::Json many_status = bx::Json::object();
  many_status.set("auto", many_auto);
  const std::vector<bx::ui::AutoWarning> many_shown = bx::ui::audio_uncaptured_warnings(many_status, 4);
  expect(failures, many_shown.size() == 4 && bx::ui::audio_uncaptured_total(many_status) == 6 &&
                       bx::ui::audio_uncaptured_height(many_shown.size(), bx::ui::audio_uncaptured_total(many_status)) ==
                           bx::ui::kAutoWarningLine * 6 + 4.0f,
         "a long list is cut to the limit, a name is never listed twice, and the block stays bounded");

  // Excluded programs are remembered, listed in a stable order, and restored without losing their volumes.
  bx::Json excluded_prefs = bx::Json::object();
  excluded_prefs = bx::ui::audio_prefs_merged(
      excluded_prefs, "Firefox.exe", bx::ui::audio_fields_with(bx::ui::audio_excluded_field(true), bx::ui::audio_volume_field(0.25)));
  excluded_prefs = bx::ui::audio_prefs_merged(excluded_prefs, "Discord.exe", bx::ui::audio_excluded_field(true));
  excluded_prefs = bx::ui::audio_prefs_merged(excluded_prefs, "spotify.exe", bx::ui::audio_volume_field(0.5));
  const std::vector<std::string> excluded = bx::ui::audio_excluded(excluded_prefs);
  expect(failures, excluded.size() == 2 && excluded[0] == "discord.exe" && excluded[1] == "firefox.exe",
         "every excluded program is listed, in one order");
  const bx::Json restore = bx::ui::audio_restore_excluded_patch(excluded_prefs);
  bx::Json restored = excluded_prefs;
  for (const auto& entry : restore["audio_app_prefs"].fields()) restored = bx::ui::audio_prefs_merged(restored, entry.first, entry.second);
  expect(failures, restore["audio_app_prefs"].fields().size() == 2 && bx::ui::audio_excluded(restored).empty() &&
                       bx::ui::audio_pref_volume(restored, "firefox.exe") == 0.25 &&
                       bx::ui::audio_pref_volume(restored, "spotify.exe") == 0.5,
         "restoring excluded apps clears one flag each and keeps every volume");

  // Picking a program by hand: a path is kept by file name, an earlier "don't record" is undone, and a program
  // that can never be recorded says why instead of taking a place in the list.
  const bx::Json by_path = bx::ui::audio_pin_many_patch({"C:\\Apps\\Firefox.exe"});
  bx::Json repinned = excluded_prefs;
  for (const auto& entry : by_path["audio_app_prefs"].fields())
    repinned = bx::ui::audio_prefs_merged(repinned, entry.first, entry.second);
  expect(failures, !bx::ui::audio_pref_excluded(repinned, "firefox.exe") &&
                       repinned["firefox.exe"]["pinned"].as_bool() && bx::ui::audio_pref_volume(repinned, "firefox.exe") == 0.25,
         "picking an app that was not being recorded records it again and keeps its volume");
  expect(failures, bx::ui::audio_browse_block_reason("C:\\Apps\\Discord.exe").empty(),
         "a browsed program can be recorded");
  expect(failures, !bx::ui::audio_browse_block_reason("C:\\Apps\\BuffrX.exe").empty() &&
                       !bx::ui::audio_browse_block_reason("C:\\Apps\\buffrx-engine.exe").empty() &&
                       !bx::ui::audio_browse_block_reason("C:\\Windows\\System32\\audiodg.exe").empty(),
         "BuffrX and the Windows audio host are refused when browsed");

  // The draw order: frozen while a hand is in the mixer, and a lane that left is never drawn again.
  const std::vector<std::string> frozen_order = bx::ui::audio_stable_order({"a", "b"}, {"b", "c", "a"}, true);
  const std::vector<std::string> live_order = bx::ui::audio_stable_order({"a", "b"}, {"b", "c"}, false);
  const std::vector<std::string> gone_order = bx::ui::audio_stable_order({"a", "b", "c"}, {"b", "c"}, true);
  expect(failures, frozen_order == std::vector<std::string>({"a", "b", "c"}) &&
                       live_order == std::vector<std::string>({"b", "c"}) &&
                       gone_order == std::vector<std::string>({"b", "c"}),
         "a frozen lane order keeps its rows and appends a new one; a departed lane is dropped");

  // A lane's identity and the two short words the row uses.
  bx::Json firefox_lane = bx::Json::object();
  firefox_lane.set("exe", bx::Json("Firefox.EXE"));
  firefox_lane.set("name", bx::Json("Firefox"));
  firefox_lane.set("state", bx::Json("connected"));
  bx::Json other_lane = bx::Json::object();
  other_lane.set("other", bx::Json(true));
  other_lane.set("name", bx::Json("Other audio"));
  other_lane.set("exe", bx::Json(""));
  expect(failures, bx::ui::audio_lane_key(firefox_lane) == "firefox.exe" &&
                       bx::ui::audio_lane_title(firefox_lane) == "Firefox" && !bx::ui::audio_lane_other(firefox_lane) &&
                       bx::ui::audio_lane_key(other_lane) == "other" &&
                       bx::ui::audio_lane_title(other_lane) == "Other audio" && bx::ui::audio_lane_other(other_lane),
         "the Other lane is one lane and a program is known by its executable");

  // The empty states: nothing is looked for while nothing captures, and an actual refusal is not called quiet.
  const bx::Json no_audio;
  expect(failures, bx::ui::audio_auto_state(no_audio, false) == bx::ui::AutoAudioState::idle &&
                       bx::ui::audio_auto_state(no_audio, true) == bx::ui::AutoAudioState::waiting,
         "with no capture running nothing is looked for, and a running capture with no stream waits calmly");
  const std::string idle_line = bx::ui::audio_auto_line(bx::ui::AutoAudioState::idle);
  const std::string waiting_line = bx::ui::audio_auto_line(bx::ui::AutoAudioState::waiting);
  expect(failures, idle_line.find("buffer") != std::string::npos && waiting_line == "Nothing playing" &&
                       idle_line != waiting_line,
         "the two empty states say different, calm things");
  bx::Json unsupported_status = bx::Json::object();
  bx::Json unsupported_info = bx::Json::object();
  unsupported_info.set("unsupported", bx::Json(true));
  unsupported_status.set("auto", unsupported_info);
  expect(failures, bx::ui::audio_auto_state(unsupported_status, true) == bx::ui::AutoAudioState::unsupported,
         "an unsupported capture is said plainly, never as waiting");
  bx::Json refused_status = bx::Json::object();
  bx::Json refused_info = bx::Json::object();
  refused_info.set("error", bx::Json("0x80070005: access denied"));
  refused_status.set("auto", refused_info);
  expect(failures, bx::ui::audio_auto_state(refused_status, true) == bx::ui::AutoAudioState::error,
         "an activation failure keeps its own state");
  bx::Json active_status = bx::Json::object();
  bx::Json active_info = bx::Json::object();
  active_info.set("on", bx::Json(true));
  active_status.set("auto", active_info);
  bx::Json active_lanes = bx::Json::array();
  active_lanes.push(firefox_lane);
  active_status.set("lanes", active_lanes);
  expect(failures, bx::ui::audio_auto_state(active_status, true) == bx::ui::AutoAudioState::active &&
                       std::string(bx::ui::audio_auto_line(bx::ui::AutoAudioState::active)).empty(),
         "a lane on screen is the active state, and it needs no line of its own");

  // The engine's own status puts the same array inside `auto`; both shapes read the same.
  bx::Json nested_status = bx::Json::object();
  bx::Json nested_info = bx::Json::object();
  nested_info.set("on", bx::Json(true));
  nested_info.set("lanes", active_lanes);
  nested_status.set("auto", nested_info);
  expect(failures, bx::ui::audio_auto_state(nested_status, true) == bx::ui::AutoAudioState::active &&
                       bx::ui::audio_lanes_of(nested_status).items().size() == 1,
         "the lanes read from status.audio.lanes and from status.audio.auto.lanes alike");

  // S1-B: a saved manual route for the Windows audio host or a virtual mixer stays in the selection, but
  // the routing plan makes no source for it; the slot keeps its position and title so the page can show it
  // inactive until replaced. A lookalike and a normal app beside it keep capturing.
  {
    bx::Config config;
    config.audio_capture_mode = "apps";
    const bx::AudioApp discord{"Discord:Chrome_WidgetWin_1:Discord.exe", "Discord.exe", "Discord", "", 0};
    const bx::AudioApp host{"audiodg:class:C:\\Windows\\System32\\AUDIODG.EXE",
                            "C:\\Windows\\System32\\AUDIODG.EXE", "Windows audio host", "", 0};
    const bx::AudioApp sonar{"Sonar:class:SteelSeriesSonar.exe",
                             "C:\\Program Files\\SteelSeries\\SteelSeries Sonar.exe", "SteelSeries Sonar",
                             "", 0};
    const bx::AudioApp lookalike{"Lookalike:class:notaudiodg.exe", "C:\\Games\\notaudiodg.exe",
                                 "Not audiodg", "", 0};
    config.audio_apps = {discord, host, sonar, lookalike};

    const std::vector<bx::AudioApp> saved = bx::effective_audio_apps(config);
    expect(failures, saved.size() == 4 && saved[1].exe == host.exe && saved[1].window == host.window &&
                         saved[2].exe == sonar.exe && saved[2].window == sonar.window,
           "saved manual routes for blocked targets remain stored and visible");
    bx::Config round_trip;
    bx::config_from_json(bx::config_to_json(config), round_trip);
    expect(failures, bx::effective_audio_apps(round_trip).size() == 4 &&
                         bx::effective_audio_apps(round_trip)[1].exe == host.exe,
           "a restart keeps a stale saved choice instead of silently deleting it");

    const bx::AudioRoutingPlan plan = bx::plan_audio_routing(config);
    expect(failures, plan.apps.size() == 4 && plan.track_count == 6 && !plan.desktop_captured &&
                         plan.apps[0].track == 3 && plan.apps[1].track == 4 &&
                         plan.apps[2].track == 5 && plan.apps[3].track == 6,
           "blocked routes keep their slots and the tracks of the routes after them");
    expect(failures, plan.apps[1].exe.empty() && plan.apps[1].window.empty() &&
                         plan.apps[1].title == host.title && plan.apps[2].exe.empty() &&
                         plan.apps[2].window.empty() && plan.apps[2].title == sonar.title,
           "a blocked route keeps its title but has no process identity to capture");
    expect(failures, plan.apps[0].exe == "Discord.exe" && plan.apps[0].window == discord.window &&
                         plan.apps[3].exe == lookalike.exe && plan.apps[3].window == lookalike.window,
           "a normal app and an unrelated lookalike are still routed");
    bool host_source = false;
    bool sonar_source = false;
    bool lookalike_source = false;
    for (const std::string& source : plan.tracks[0].sources) {
      host_source = host_source || source == "app:" + host.exe;
      sonar_source = sonar_source || source == "app:" + sonar.exe;
      lookalike_source = lookalike_source || source == "app:" + lookalike.exe;
    }
    expect(failures, !host_source && !sonar_source && lookalike_source,
           "the mix never names a blocked route and still names the valid lookalike");
    expect(failures, plan.tracks[3].sources.empty() && plan.tracks[4].sources.empty() &&
                         plan.tracks[3].title == "BuffrX Windows audio host" &&
                         plan.tracks[4].title == "BuffrX SteelSeries Sonar",
           "blocked tracks keep their saved labels but write no source");
    expect(failures, plan.tracks[2].sources.size() == 1 && plan.tracks[2].sources[0] == "app:Discord.exe",
           "a valid route before the blocked slots keeps its own source");
    expect(failures, !bx::audio_target_inactive_reason(host.exe).empty() &&
                         bx::audio_target_inactive_reason(host.exe).find("Windows audio component") !=
                             std::string::npos &&
                         bx::audio_target_inactive_reason(sonar.exe).find("SteelSeries Sonar") !=
                             std::string::npos &&
                         bx::audio_target_inactive_reason(sonar.exe).find("output device") != std::string::npos &&
                         bx::audio_target_inactive_reason("Discord.exe").empty(),
           "a skipped manual target has a reason naming the Windows component or mixer and the device choice");
  }

  // Current-game resolution uses the same rule: a captured target named audiodg or a mixer leaves the
  // Current game slot waiting instead of binding a process capture to it.
  {
    bx::Config config;
    config.audio_capture_mode = "apps";
    config.audio_apps = {bx::current_game_app()};
    bx::GameAudioTarget target;
    target.active = true;
    target.exe = "C:\\Windows\\System32\\AUDIODG.EXE";
    target.window = "Audiodg:class:audiodg.exe";
    target.title = "Windows audio host";
    const bx::AudioRoutingPlan blocked = bx::plan_audio_routing(config, target);
    expect(failures, blocked.game_slot == 0 && blocked.apps[0].exe.empty() && blocked.apps[0].window.empty(),
           "a Current game target that is the Windows audio host makes no source");
    bool blocked_source = false;
    bool game_source = false;
    for (const std::string& source : blocked.tracks[0].sources) {
      blocked_source = blocked_source || source == "app:" + target.exe;
      game_source = game_source || source == "app:game";
    }
    expect(failures, !blocked_source && game_source,
           "a blocked game target leaves only the generic waiting game lane in the mix");

    target.exe = "SteelSeriesSonar.exe";
    target.window = "Sonar:class:SteelSeriesSonar.exe";
    const bx::AudioRoutingPlan mixer = bx::plan_audio_routing(config, target);
    expect(failures, mixer.apps[0].exe.empty() && mixer.apps[0].window.empty(),
           "a Current game target that is a virtual mixer makes no source");

    target.exe = "audiodg-lookalike.exe";
    target.window = "Lookalike:class:audiodg-lookalike.exe";
    target.title = "Lookalike";
    const bx::AudioRoutingPlan allowed = bx::plan_audio_routing(config, target);
    expect(failures, allowed.apps[0].exe == target.exe && allowed.apps[0].window == target.window,
           "an ordinary game target with a lookalike name is still resolved and captured");
  }

  // ---- universal mixer: config model, validation, sync and routing ----
  {
    bx::MixerSource defaults;
    expect(failures, defaults.id.empty() && defaults.kind.empty() && defaults.device_id.empty() &&
                         defaults.exe.empty() && defaults.window.empty() && defaults.name.empty(),
           "a default mixer source starts with empty identity strings");
    expect(failures, defaults.enabled && !defaults.muted && defaults.volume == 1.0 && defaults.threshold_db == -60 &&
                         defaults.track == -1,
           "a default mixer source is enabled, unmuted, unity, gate off and automatic track");
    const bx::Config plain;
    expect(failures, !plain.mixer_enabled && plain.audio_sources.empty(),
           "a directly constructed config stays on the legacy mixer model");
  }

  // First launch: universal mixer on, enabled desktop output, disabled microphone, no automatic group.
  {
    const std::string temp = std::getenv("TEMP") ? std::getenv("TEMP") : ".";
    const std::string missing = temp + "\\buffrx-mixer-first-launch.json";
    std::remove(missing.c_str());
    bx::Config fresh;
    std::string error;
    expect(failures, bx::load_config(missing, fresh, error), "a missing first-launch config loads with defaults");
    expect(failures, fresh.mixer_enabled && fresh.audio_sources.size() == 2 &&
                         fresh.audio_sources[0].kind == "desktop" && fresh.audio_sources[0].name == "Desktop" &&
                         fresh.audio_sources[0].enabled &&
                         fresh.audio_sources[1].kind == "input" && !fresh.audio_sources[1].enabled &&
                         fresh.audio_sources[1].device_id == "default",
           "first launch defaults to an enabled Desktop source, a disabled default microphone and no Auto group");
    expect(failures, fresh.desktop_enabled && !fresh.mic_enabled && fresh.audio_capture_mode == "auto" &&
                         fresh.audio_apps.empty(),
           "first launch mirrors its Desktop source into the legacy fields and derives auto capture");
    bool has_auto = false;
    for (const bx::MixerSource& source : fresh.audio_sources) has_auto = has_auto || source.kind == "auto";
    expect(failures, !has_auto, "first launch has no automatic audio group");
  }

  // Wire shape, round trip, derived legacy fields and legacy->source patch sync.
  {
    const auto source = [](const char* id, const char* kind) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.name = id;
      return entry;
    };
    bx::Config chosen;
    chosen.mixer_enabled = true;
    bx::MixerSource output = source("out-main", "output");
    output.device_id = "speaker-endpoint";
    output.volume = 0.4;
    output.muted = true;
    bx::MixerSource input = source("in-main", "input");
    input.device_id = "mic-endpoint";
    input.enabled = true;
    input.volume = 0.8;
    input.threshold_db = -30;
    input.track = 3;
    bx::MixerSource app = source("app-discord", "app");
    app.exe = "C:\\Users\\Private\\Discord.exe";
    app.window = "Secret - Discord:class:Discord.exe";
    app.name = "Secret Window";
    app.volume = 0.35;
    app.threshold_db = -42;
    app.track = 4;
    bx::MixerSource game = source("game", "game");
    game.enabled = false;
    game.volume = 0.5;
    game.muted = true;
    chosen.audio_sources = {output, input, app, game};

    const bx::Json wire = bx::config_to_json(chosen);
    expect(failures, wire["mixer_enabled"].as_bool(false) && wire["audio_sources"].is_array() &&
                         wire["audio_sources"].items().size() == 4,
           "config JSON writes mixer_enabled and every audio source");
    expect(failures, wire["desktop_enabled"].as_bool(false) && wire["desktop_device"].as_string() == "speaker-endpoint" &&
                         wire["desktop_volume"].as_double(0.0) == 0.4 && wire["desktop_muted"].as_bool(false) &&
                         wire["mic_enabled"].as_bool(false) && wire["mic_device"].as_string() == "mic-endpoint" &&
                         wire["mic_volume"].as_double(0.0) == 0.8,
           "legacy desktop/mic fields mirror the first output/input source");
    expect(failures, wire["audio_capture_mode"].as_string() == "apps" && wire["audio_apps"].is_array() &&
                         wire["audio_apps"].items().size() == 1 &&
                         wire["audio_apps"].items()[0]["exe"].as_string() == app.exe,
           "audio_apps and audio_capture_mode derive from the enabled app/game sources");

    bx::Config back;
    bx::config_from_json(wire, back);
    expect(failures, back.mixer_enabled && back.audio_sources.size() == 4 &&
                         bx::mixer_sources_json(back.audio_sources).dump() ==
                             bx::mixer_sources_json(chosen.audio_sources).dump(),
           "the mixer source list and its fields survive a config round trip");
    expect(failures, back.desktop_device == "speaker-endpoint" && back.desktop_volume == 0.4 && back.desktop_muted &&
                         back.mic_enabled && back.mic_device == "mic-endpoint" && back.mic_volume == 0.8,
           "legacy fields are restored from the sources on load");

    bx::Json legacy = bx::Json::object();
    legacy.set("desktop_device", bx::Json("new-output"));
    legacy.set("desktop_volume", bx::Json(0.25));
    legacy.set("desktop_muted", bx::Json(true));
    legacy.set("mic_device", bx::Json("new-input"));
    legacy.set("mic_enabled", bx::Json(true));
    legacy.set("mic_volume", bx::Json(0.6));
    legacy.set("mic_muted", bx::Json(true));
    bx::Config patched = back;
    bx::config_apply_audio(legacy, patched);
    expect(failures, patched.audio_sources.size() == 5 && patched.audio_sources[0].id == "out-main" &&
                         patched.audio_sources[0].device_id == "speaker-endpoint" &&
                         patched.audio_sources[0].volume == 0.4 && patched.audio_sources[0].enabled &&
                         patched.audio_sources[1].id == "in-main" && patched.audio_sources[1].device_id == "new-input" &&
                         patched.audio_sources[1].enabled && patched.audio_sources[1].volume == 0.6 &&
                         patched.audio_sources[1].muted && patched.audio_sources[2].exe == app.exe &&
                         patched.audio_sources[4].kind == "desktop" && patched.audio_sources[4].enabled &&
                         patched.audio_sources[4].volume == 0.25 && patched.audio_sources[4].muted &&
                         patched.desktop_enabled && patched.desktop_device == "default" && patched.mic_enabled &&
                         patched.mic_volume == 0.6 && patched.mic_device == "new-input",
           "a hotkey/tray legacy patch creates a desktop source and updates the first input in place");

    bx::Json source_patch = bx::Json::object();
    bx::Json sources = bx::mixer_sources_json(patched.audio_sources);
    for (bx::Json& item : sources.items()) {
      if (item["kind"].as_string() == "desktop") {
        item.set("enabled", bx::Json(false));
        item.set("volume", bx::Json(0.2));
        item.set("muted", bx::Json(false));
      } else if (item["kind"].as_string() == "input") {
        item.set("enabled", bx::Json(false));
      }
    }
    source_patch.set("audio_sources", sources);
    bx::config_apply_audio(source_patch, patched);
    expect(failures, !patched.desktop_enabled && patched.desktop_volume == 0.2 && !patched.desktop_muted &&
                         patched.desktop_device == "default" && !patched.mic_enabled &&
                         patched.audio_capture_mode == "desktop",
           "a new-UI audio_sources patch mirrors its desktop/input sources into the legacy fields");
  }

  // Strict patch validation.
  {
    const auto wire_source = [](const std::string& id, const std::string& kind) {
      bx::Json entry = bx::Json::object();
      entry.set("id", bx::Json(id));
      entry.set("kind", bx::Json(kind));
      entry.set("device_id", bx::Json(""));
      entry.set("exe", bx::Json(""));
      entry.set("window", bx::Json(""));
      entry.set("name", bx::Json(id));
      entry.set("enabled", bx::Json(true));
      entry.set("muted", bx::Json(false));
      entry.set("volume", bx::Json(1.0));
      entry.set("threshold_db", bx::Json(-60));
      entry.set("track", bx::Json(-1));
      return entry;
    };
    std::string error;
    bx::Json kinds = bx::Json::array();
    bx::Json kind_output = wire_source("device:out", "output");
    kind_output.set("device_id", bx::Json("device-out"));
    bx::Json kind_input = wire_source("device:in", "input");
    kind_input.set("device_id", bx::Json("device-in"));
    bx::Json kind_app = wire_source("app:discord", "app");
    kind_app.set("exe", bx::Json("Discord.exe"));
    kinds.push(kind_output);
    kinds.push(kind_input);
    kinds.push(kind_app);
    kinds.push(wire_source("game", "game"));
    kinds.push(wire_source("auto", "auto"));
    expect(failures, bx::valid_mixer_sources(kinds, error) && error.empty(),
           "the five source kinds validate together");
    expect(failures, bx::valid_mixer_sources(bx::Json::array(), error), "an empty source list is valid");
    expect(failures, !bx::valid_mixer_sources(bx::Json::object(), error) && !error.empty(),
           "a non-array audio_sources patch is refused");

    bx::Json missing_app_exe = bx::Json::array();
    missing_app_exe.push(wire_source("app:no-exe", "app"));
    expect(failures, !bx::valid_mixer_sources(missing_app_exe, error) && !error.empty(),
           "an application source without an executable is refused");

    bx::Json empty_devices = bx::Json::array();
    empty_devices.push(wire_source("out:a", "output"));
    empty_devices.push(wire_source("out:b", "output"));
    expect(failures, !bx::valid_mixer_sources(empty_devices, error) && !error.empty(),
           "two outputs with empty device ids both mean the default and are refused");
    empty_devices.items()[1].set("device_id", bx::Json("out-b"));
    expect(failures, bx::valid_mixer_sources(empty_devices, error),
           "two outputs with distinct device ids validate");
    bx::Json default_alias = bx::Json::array();
    default_alias.push(wire_source("out:a", "output"));
    bx::Json explicit_default = wire_source("out:b", "output");
    explicit_default.set("device_id", bx::Json("DEFAULT"));
    default_alias.push(explicit_default);
    expect(failures, !bx::valid_mixer_sources(default_alias, error) && !error.empty(),
           "an empty output device id conflicts with an explicit default");

    bx::Json thirteen_devices = bx::Json::array();
    for (int i = 0; i < 13; ++i) {
      bx::Json entry = wire_source("device:" + std::to_string(i), i % 2 == 0 ? "output" : "input");
      entry.set("device_id", bx::Json("device:" + std::to_string(i)));
      thirteen_devices.push(entry);
    }
    expect(failures, !bx::valid_mixer_sources(thirteen_devices, error) && !error.empty(),
           "more than twelve output/input devices are refused");
    thirteen_devices.items().pop_back();
    expect(failures, bx::valid_mixer_sources(thirteen_devices, error),
           "twelve output/input devices are accepted together");

    bx::Json full_apps = bx::Json::array();
    for (int i = 0; i < bx::kMixerActiveManualMax; ++i) {
      bx::Json entry = wire_source("app:" + std::to_string(i), i == 0 ? "game" : "app");
      if (i > 0) entry.set("exe", bx::Json("app" + std::to_string(i) + ".exe"));
      full_apps.push(entry);
    }
#ifdef _WIN32
    const char* const limit_words = "Four active";
#else
    const char* const limit_words = "Fourteen active";
#endif
    expect(failures, bx::valid_mixer_sources(full_apps, error), "the cap of active manual app/game routes validates");
    bx::Json extra_active = full_apps;
    const std::string extra_number = std::to_string(bx::kMixerActiveManualMax + 1);
    bx::Json extra_entry = wire_source("app:" + extra_number, "app");
    extra_entry.set("exe", bx::Json("app" + extra_number + ".exe"));
    extra_active.push(extra_entry);
    expect(failures, !bx::valid_mixer_sources(extra_active, error) && error.find(limit_words) != std::string::npos,
           "an active app/game route past the cap is refused");
    bx::Json extra_inactive = full_apps;
    bx::Json inactive = extra_entry;
    inactive.set("enabled", bx::Json(false));
    extra_inactive.push(inactive);
    expect(failures, bx::valid_mixer_sources(extra_inactive, error),
           "a saved inactive app route past the cap is allowed");

    bx::Json two_auto = bx::Json::array();
    two_auto.push(wire_source("auto:1", "auto"));
    two_auto.push(wire_source("auto:2", "auto"));
    expect(failures, !bx::valid_mixer_sources(two_auto, error) && !error.empty(),
           "a second Auto group is refused");

    bx::Json duplicate_id = bx::Json::array();
    bx::Json duplicate_id_out = wire_source("same", "output");
    duplicate_id_out.set("device_id", bx::Json("duplicate-out"));
    bx::Json duplicate_id_in = wire_source("same", "input");
    duplicate_id_in.set("device_id", bx::Json("duplicate-in"));
    duplicate_id.push(duplicate_id_out);
    duplicate_id.push(duplicate_id_in);
    expect(failures, !bx::valid_mixer_sources(duplicate_id, error) && !error.empty(),
           "duplicate source ids are refused");
    bx::Json bad_kind = bx::Json::array();
    bad_kind.push(wire_source("x", "bogus"));
    expect(failures, !bx::valid_mixer_sources(bad_kind, error) && !error.empty(),
           "an unknown source kind is refused");

    bx::Json duplicate_output = bx::Json::array();
    bx::Json first_out = wire_source("out:1", "output");
    first_out.set("device_id", bx::Json("Endpoint-A"));
    bx::Json second_out = wire_source("out:2", "output");
    second_out.set("device_id", bx::Json("endpoint-a"));
    duplicate_output.push(first_out);
    duplicate_output.push(second_out);
    expect(failures, !bx::valid_mixer_sources(duplicate_output, error) && !error.empty(),
           "two output sources for the same device in one direction are refused");
    bx::Json same_device_directions = bx::Json::array();
    same_device_directions.push(first_out);
    bx::Json input_same = wire_source("in:1", "input");
    input_same.set("device_id", bx::Json("endpoint-a"));
    same_device_directions.push(input_same);
    expect(failures, bx::valid_mixer_sources(same_device_directions, error),
           "the same endpoint as one output and one input is allowed");

    bx::Json duplicate_programs = bx::Json::array();
    bx::Json discord_a = wire_source("app:1", "app");
    discord_a.set("exe", bx::Json("C:\\Games\\Discord.exe"));
    bx::Json discord_b = wire_source("app:2", "app");
    discord_b.set("exe", bx::Json("discord.EXE"));
    duplicate_programs.push(discord_a);
    duplicate_programs.push(discord_b);
    expect(failures, !bx::valid_mixer_sources(duplicate_programs, error) && !error.empty(),
           "the same program booked twice is refused");
    bx::Json two_games = bx::Json::array();
    two_games.push(wire_source("game:1", "game"));
    two_games.push(wire_source("game:2", "game"));
    expect(failures, !bx::valid_mixer_sources(two_games, error) && !error.empty(),
           "two game routes are refused");

    for (const char* unsafe : {"audiodg.exe", "C:\\Windows\\System32\\AUDIODG.EXE", "SteelSeriesSonar.exe",
                               "buffrx-ui.exe"}) {
      bx::Json bad = bx::Json::array();
      bx::Json entry = wire_source("app:bad", "app");
      entry.set("exe", bx::Json(unsafe));
      bad.push(entry);
      expect(failures, !bx::valid_mixer_sources(bad, error) && !error.empty(),
             "an unsafe process target is refused in a patch");
    }
    bx::Json lookalike = bx::Json::array();
    bx::Json safe = wire_source("app:safe", "app");
    safe.set("exe", bx::Json("notaudiodg.exe"));
    lookalike.push(safe);
    expect(failures, bx::valid_mixer_sources(lookalike, error),
           "a safe lookalike process passes validation");

    bx::Json nonfinite = bx::Json::array();
    bx::Json bad_volume = wire_source("app:nan", "app");
    bad_volume.set("exe", bx::Json("nan.exe"));
    bad_volume.set("volume", bx::Json(std::numeric_limits<double>::quiet_NaN()));
    nonfinite.push(bad_volume);
    expect(failures, !bx::valid_mixer_sources(nonfinite, error) && !error.empty(),
           "a non-finite volume is refused");
    nonfinite.items()[0].set("volume", bx::Json(std::numeric_limits<double>::infinity()));
    expect(failures, !bx::valid_mixer_sources(nonfinite, error), "an infinite volume is refused");
    nonfinite.items()[0].set("volume", bx::Json(2.5));
    expect(failures, !bx::valid_mixer_sources(nonfinite, error), "an out-of-range volume is refused");

    for (int track = 7; track <= bx::kMaxAudioTracks; ++track) {  // Linux only: Windows stops at six
      bx::Json wide_track = bx::Json::array();
      bx::Json entry = wire_source("app:track", "app");
      entry.set("exe", bx::Json("track.exe"));
      entry.set("track", bx::Json(track));
      wide_track.push(entry);
      expect(failures, bx::valid_mixer_sources(wide_track, error), "a track past six is valid where the build has it");
    }
    for (int track : {-2, 1, bx::kMaxAudioTracks + 1}) {
      bx::Json bad_track = bx::Json::array();
      bx::Json entry = wire_source("app:track", "app");
      entry.set("exe", bx::Json("track.exe"));
      entry.set("track", bx::Json(track));
      bad_track.push(entry);
      expect(failures, !bx::valid_mixer_sources(bad_track, error) && !error.empty(),
             "an unknown track number is refused");
    }
  }

  // Universal routing: track 1 mix, auto-allocated stems, desktop output isolation and honest warnings.
  {
    const auto source = [](const char* id, const char* kind) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.name = id;
      return entry;
    };
    bx::Config config;
    config.mixer_enabled = true;
    bx::MixerSource output = source("out-main", "output");
    output.device_id = "speaker";
    bx::MixerSource input = source("in-main", "input");
    input.device_id = "mic";
    bx::MixerSource app = source("app-discord", "app");
    app.exe = "C:\\Users\\Private\\Discord.exe";
    app.window = "Secret - Discord:class:Discord.exe";
    config.audio_sources = {output, input, app};
    bx::config_apply_audio(bx::Json::object(), config);
    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(config);
    expect(failures, plan.track_count == bx::audio_track_count(config) && plan.track_count == 4 &&
                         plan.tracks.size() == 4 && plan.source_mixers.size() == 3 &&
                         plan.source_warnings.size() == 3,
           "the mixer plan builds one mix plus one stem per source and stays aligned with audio_track_count");
    expect(failures, plan.source_mixers[0] == ((1u << 0) | (1u << 1)) &&
                         plan.source_mixers[1] == ((1u << 0) | (1u << 2)) &&
                         plan.source_mixers[2] == (1u << 3),
           "output and microphone feed the mix and their stems; an app beside an output is isolated only");
    expect(failures, plan.desktop_mixers == plan.source_mixers[0] && plan.mic_mixers == plan.source_mixers[1] &&
                         plan.desktop_captured,
           "the legacy desktop/mic mixer masks stay aligned with the first device sources");
    bool app_in_mix = false;
    for (const std::string& id : plan.tracks[0].sources) app_in_mix = app_in_mix || id == "app:discord.exe";
    bool output_in_mix = false;
    bool mic_in_mix = false;
    for (const std::string& id : plan.tracks[0].sources) {
      output_in_mix = output_in_mix || id == "desktop";
      mic_in_mix = mic_in_mix || id == "microphone";
    }
    expect(failures, output_in_mix && mic_in_mix && !app_in_mix,
           "track 1 lists exactly the sources in the mix and never an isolated app");
    expect(failures, plan.tracks[1].role == "desktop" && plan.tracks[1].sources == std::vector<std::string>{"desktop"} &&
                         plan.tracks[1].title == "BuffrX Desktop" && plan.tracks[2].role == "microphone" &&
                         plan.tracks[2].sources == std::vector<std::string>{"microphone"} &&
                         plan.tracks[3].role == "isolated" &&
                         plan.tracks[3].sources == std::vector<std::string>{"app:discord.exe"} &&
                         plan.tracks[3].title == "BuffrX Discord",
           "dedicated isolated stems get role isolated and stable non-private ids/titles");
    expect(failures, plan.source_warnings[0].find("includes the apps you added") != std::string::npos &&
                         plan.source_warnings[0].find("Automatic") == std::string::npos &&
                         !plan.source_warnings[2].empty(),
           "desktop output names the added apps, and no exclusions while Auto is off");
    const std::string metadata = bx::audio_track_metadata(plan).dump();
    expect(failures, metadata.find("Private") == std::string::npos &&
                         metadata.find("Secret") == std::string::npos &&
                         metadata.find("Users") == std::string::npos,
           "sidecar metadata carries no path or window title");
    const bx::AudioRoutingPlan shared = bx::plan_audio_routing(config);
    expect(failures, shared.track_count == plan.track_count && shared.source_mixers == plan.source_mixers &&
                         shared.source_warnings == plan.source_warnings,
           "plan_audio_routing uses the shared mixer plan for a universal config");

    // Without an enabled output the app is part of track 1 and its stem.
    bx::Config no_output = config;
    no_output.audio_sources[0].enabled = false;
    bx::config_apply_audio(bx::Json::object(), no_output);
    const bx::AudioRoutingPlan mixed = bx::plan_mixer_audio(no_output);
    bool mixed_app = false;
    for (const std::string& id : mixed.tracks[0].sources) mixed_app = mixed_app || id == "app:discord.exe";
    expect(failures, mixed_app && mixed.source_mixers[2] == ((1u << 0) | (1u << 2)) &&
                         mixed.tracks[2].role == "application" &&
                         mixed.source_warnings[2].find("Desktop") == std::string::npos,
           "without an enabled output an app joins track 1 and keeps its own stem");
  }

  // Explicit slots first, excess grouping on the last automatic track and no-free-slot conflicts.
  {
    const auto source = [](const char* id, const char* kind) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.name = id;
      return entry;
    };
    bx::Config explicit_config;
    explicit_config.mixer_enabled = true;
    bx::MixerSource input5 = source("in-5", "input");
    input5.track = 5;
    bx::MixerSource app2 = source("app-2", "app");
    app2.exe = "Discord.exe";
    app2.track = 2;
    bx::MixerSource input_auto = source("in-auto", "input");
    explicit_config.audio_sources = {input5, app2, input_auto};
    const bx::AudioRoutingPlan explicit_plan = bx::plan_mixer_audio(explicit_config);
    expect(failures, explicit_plan.track_count == 5 && explicit_plan.track_count == bx::audio_track_count(explicit_config) &&
                         explicit_plan.source_mixers[0] == ((1u << 0) | (1u << 4)) &&
                         explicit_plan.source_mixers[1] == ((1u << 0) | (1u << 1)) &&
                         explicit_plan.source_mixers[2] == ((1u << 0) | (1u << 2)),
           "explicit mixer tracks are reserved before automatic allocation");

    bx::Config duplicate_track;
    duplicate_track.mixer_enabled = true;
    bx::MixerSource first_app = source("app-a", "app");
    first_app.exe = "a.exe";
    first_app.track = 3;
    bx::MixerSource second_app = source("app-b", "app");
    second_app.exe = "b.exe";
    second_app.track = 3;
    duplicate_track.audio_sources = {first_app, second_app};
    const bx::AudioRoutingPlan duplicate_plan = bx::plan_mixer_audio(duplicate_track);
    expect(failures, duplicate_plan.source_mixers[0] == ((1u << 0) | (1u << 2)) &&
                         duplicate_plan.source_mixers[1] == ((1u << 0) | (1u << 2)) &&
                         duplicate_plan.source_warnings[1].find("shared") != std::string::npos &&
                         duplicate_plan.tracks[2].sources ==
                             std::vector<std::string>{"app:a.exe", "app:b.exe"} &&
                         duplicate_plan.tracks[2].title == "BuffrX a + b",
           "two explicit in-mix routes share one track, both capture and the title names both");

    // Device/application labels are generic and numbered in source order; private ids, device
    // names and paths never reach the recorded track titles.
    bx::Config numbered;
    numbered.mixer_enabled = true;
    bx::MixerSource out_a = source("out-a", "output");
    out_a.device_id = "private-out-a";
    out_a.name = "Private Speaker Name";
    bx::MixerSource in_a = source("in-a", "input");
    in_a.device_id = "private-in-a";
    in_a.name = "Private Mic Name";
    bx::MixerSource out_b = source("out-b", "output");
    out_b.device_id = "private-out-b";
    out_b.name = "Private Speaker Name";
    bx::MixerSource in_b = source("in-b", "input");
    in_b.device_id = "private-in-b";
    in_b.name = "Private Mic Name";
    numbered.audio_sources = {out_a, in_a, out_b, in_b};
    const bx::AudioRoutingPlan numbered_plan = bx::plan_mixer_audio(numbered);
    expect(failures, numbered_plan.track_count == bx::audio_track_count(numbered) &&
                         numbered_plan.tracks[1].title == "BuffrX Desktop" &&
                         numbered_plan.tracks[2].title == "BuffrX Microphone" &&
                         numbered_plan.tracks[3].title == "BuffrX Desktop 2" &&
                         numbered_plan.tracks[4].title == "BuffrX Microphone 2" &&
                         numbered_plan.tracks[3].title.find("Private") == std::string::npos &&
                         numbered_plan.tracks[3].title.find("private") == std::string::npos &&
                         numbered_plan.tracks[4].title.find("private") == std::string::npos,
           "similar devices are distinguished by generic Desktop/Microphone numbering without ids or names");

    bx::Config shared_inputs;
    shared_inputs.mixer_enabled = true;
    bx::MixerSource main_out = source("main-out", "output");
    main_out.device_id = "speaker";
    bx::MixerSource input_a = source("input-a", "input");
    input_a.device_id = "mic-a";
    input_a.track = 3;
    bx::MixerSource input_b = source("input-b", "input");
    input_b.device_id = "mic-b";
    input_b.track = 3;
    shared_inputs.audio_sources = {main_out, input_a, input_b};
    const bx::AudioRoutingPlan shared_input_plan = bx::plan_mixer_audio(shared_inputs);
    expect(failures, shared_input_plan.track_count == bx::audio_track_count(shared_inputs) &&
                         shared_input_plan.source_mixers[1] == ((1u << 0) | (1u << 2)) &&
                         shared_input_plan.source_mixers[2] == ((1u << 0) | (1u << 2)) &&
                         shared_input_plan.source_warnings[2].find("shared") != std::string::npos &&
                         shared_input_plan.tracks[2].sources ==
                             std::vector<std::string>{"microphone", "mixer:input-b"} &&
                         shared_input_plan.tracks[2].title == "BuffrX Microphone + Microphone 2",
           "two in-mix explicit inputs share and number their combined device title");

    bx::Config shared_apps;
    shared_apps.mixer_enabled = true;
    bx::MixerSource output_only = source("out", "output");
    output_only.device_id = "speaker";
    bx::MixerSource discord = source("discord", "app");
    discord.exe = "Discord.exe";
    discord.track = 3;
    bx::MixerSource steam = source("steam", "app");
    steam.exe = "Steam.exe";
    steam.track = 3;
    shared_apps.audio_sources = {output_only, discord, steam};
    const bx::AudioRoutingPlan shared_app_plan = bx::plan_mixer_audio(shared_apps);
    expect(failures, shared_app_plan.track_count == bx::audio_track_count(shared_apps) &&
                         shared_app_plan.source_mixers[1] == (1u << 2) &&
                         shared_app_plan.source_mixers[2] == (1u << 2) &&
                         shared_app_plan.source_warnings[2].find("shared") != std::string::npos &&
                         shared_app_plan.tracks[2].role == "isolated" &&
                         shared_app_plan.tracks[2].sources ==
                             std::vector<std::string>{"app:discord.exe", "app:steam.exe"} &&
                         shared_app_plan.tracks[2].title == "BuffrX Discord + Steam",
           "two isolated explicit apps share one separate-only stem beside an output");

    bx::Config incompatible_explicit;
    incompatible_explicit.mixer_enabled = true;
    bx::MixerSource explicit_output = source("out", "output");
    explicit_output.device_id = "speaker";
    explicit_output.track = 3;
    bx::MixerSource blocked_app = source("app", "app");
    blocked_app.exe = "Discord.exe";
    blocked_app.track = 3;
    incompatible_explicit.audio_sources = {explicit_output, blocked_app};
    const bx::AudioRoutingPlan incompatible_plan = bx::plan_mixer_audio(incompatible_explicit);
    expect(failures, incompatible_plan.track_count == bx::audio_track_count(incompatible_explicit) &&
                         incompatible_plan.source_mixers[0] == ((1u << 0) | (1u << 2)) &&
                         incompatible_plan.source_mixers[1] == 0 &&
                         incompatible_plan.source_warnings[1].find("incompatible") != std::string::npos &&
                         incompatible_plan.tracks[2].sources == std::vector<std::string>{"desktop"} &&
                         incompatible_plan.tracks[0].sources == std::vector<std::string>{"desktop"},
           "an isolated app never shares an in-mix device stem beside an output and is warned inactive");

    bx::Config no_output_shared;
    no_output_shared.mixer_enabled = true;
    bx::MixerSource input_mix = source("in", "input");
    input_mix.device_id = "mic";
    input_mix.track = 3;
    bx::MixerSource app_mix = source("app", "app");
    app_mix.exe = "Discord.exe";
    app_mix.track = 3;
    no_output_shared.audio_sources = {input_mix, app_mix};
    const bx::AudioRoutingPlan no_output_plan = bx::plan_mixer_audio(no_output_shared);
    expect(failures, no_output_plan.track_count == bx::audio_track_count(no_output_shared) &&
                         no_output_plan.source_mixers[0] == ((1u << 0) | (1u << 2)) &&
                         no_output_plan.source_mixers[1] == ((1u << 0) | (1u << 2)) &&
                         no_output_plan.source_warnings[1].find("shared") != std::string::npos &&
                         no_output_plan.tracks[2].role == "combined" &&
                         no_output_plan.tracks[2].sources ==
                             std::vector<std::string>{"microphone", "app:discord.exe"} &&
                         no_output_plan.tracks[2].title == "BuffrX Microphone + Discord",
           "without an enabled output an app and device are both in mix and may share a stem");

    bx::Config grouped;
    grouped.mixer_enabled = true;
    for (int i = 0; i < bx::kMaxAudioTracks; ++i) {  // one more microphone than there are stems
      bx::MixerSource mic = source(("mic-" + std::to_string(i)).c_str(), "input");
      mic.device_id = "device-" + std::to_string(i);
      grouped.audio_sources.push_back(mic);
    }
    const bx::AudioRoutingPlan grouped_plan = bx::plan_mixer_audio(grouped);
    const size_t last = static_cast<size_t>(bx::kMaxAudioTracks - 1);
    expect(failures, grouped_plan.track_count == bx::kMaxAudioTracks &&
                         grouped_plan.track_count == bx::audio_track_count(grouped) &&
                         grouped_plan.tracks[last].sources.size() == 2 &&
                         grouped_plan.tracks[last].role == "combined" &&
                         !grouped_plan.source_warnings[last].empty() &&
                         grouped_plan.source_warnings[last].find("grouped") != std::string::npos,
           "excess automatic sources group on the last automatic track with a warning");
    bool all_tracks_in_mix = true;
    for (int i = 0; i < bx::kMaxAudioTracks; ++i) all_tracks_in_mix = all_tracks_in_mix && (grouped_plan.source_mixers[i] & 1u) != 0;
    expect(failures, all_tracks_in_mix, "every grouped input still feeds the track 1 mix");
  }

  // Automatic bus masks and identities stay stable across occupancy, and are isolated from an output.
  {
    bx::Config config;
    config.mixer_enabled = true;
    bx::MixerSource automatic;
    automatic.id = "auto";
    automatic.kind = "auto";
    automatic.name = "Auto";
    config.audio_sources = {automatic};
    const bx::AudioRoutingPlan empty_lanes = bx::plan_mixer_audio(config);
    expect(failures, empty_lanes.track_count == 6 && empty_lanes.track_count == bx::audio_track_count(config) &&
                         empty_lanes.auto_mixers[0] == ((1u << 0) | (1u << 2)) &&
                         empty_lanes.auto_mixers[1] == ((1u << 0) | (1u << 3)) &&
                         empty_lanes.auto_mixers[2] == ((1u << 0) | (1u << 4)) &&
                         empty_lanes.auto_mixers[3] == ((1u << 0) | (1u << 5)) &&
                         empty_lanes.source_mixers[0] ==
                             (empty_lanes.auto_mixers[0] | empty_lanes.auto_mixers[1] |
                              empty_lanes.auto_mixers[2] | empty_lanes.auto_mixers[3]) &&
                         empty_lanes.tracks[0].sources ==
                             std::vector<std::string>{"auto:bus:3", "auto:bus:4", "auto:bus:5", "auto:bus:6"} &&
                         empty_lanes.tracks[2].sources == std::vector<std::string>{"auto:bus:3"} &&
                         empty_lanes.tracks[3].sources == std::vector<std::string>{"auto:bus:4"} &&
                         empty_lanes.tracks[4].sources == std::vector<std::string>{"auto:bus:5"} &&
                         empty_lanes.tracks[5].sources == std::vector<std::string>{"auto:bus:6"},
           "an enabled Auto group keeps every stable lane mask, bus id and metadata slot before programs appear");

    bx::AutoAudioLane lane;
    lane.track = 3;
    lane.exe = "Discord.exe";
    lane.name = "Discord";
    lane.state = "connected";
    const bx::AudioRoutingPlan one_lane = bx::plan_auto_audio_routing(config, {lane});
    expect(failures, one_lane.auto_mixers[0] == ((1u << 0) | (1u << 2)) &&
                         one_lane.auto_mixers[1] == empty_lanes.auto_mixers[1] &&
                         one_lane.tracks[2].sources == std::vector<std::string>{"auto:bus:3"} &&
                         one_lane.tracks[2].role == "application" &&
                         one_lane.tracks[2].title == "BuffrX Discord" &&
                         one_lane.tracks[0].sources ==
                             std::vector<std::string>{"auto:bus:3", "auto:bus:4", "auto:bus:5", "auto:bus:6"},
           "a lane keeps its bus identity and mask while vacant sibling buses stay stable in metadata");

    bx::MixerSource output;
    output.id = "out";
    output.kind = "output";
    output.device_id = "speaker";
    config.audio_sources.push_back(output);
    const bx::AudioRoutingPlan isolated = bx::plan_mixer_audio(config, bx::GameAudioTarget{}, {lane});
    expect(failures, isolated.auto_mixers[0] == (1u << 2) && isolated.auto_mixers[1] == (1u << 3) &&
                         isolated.auto_mixers[2] == (1u << 4) && isolated.auto_mixers[3] == (1u << 5) &&
                         isolated.source_mixers[1] == ((1u << 0) | (1u << 1)),
           "an enabled output isolates every Auto lane from the track 1 mix");
    bool auto_in_mix = false;
    for (const std::string& id : isolated.tracks[0].sources)
      auto_in_mix = auto_in_mix || id == "auto:bus:3" || id == "auto:bus:4";
    bool output_in_mix = false;
    for (const std::string& id : isolated.tracks[0].sources) output_in_mix = output_in_mix || id == "desktop";
    expect(failures, !auto_in_mix && output_in_mix && isolated.tracks[2].role == "isolated" &&
                         isolated.tracks[2].sources == std::vector<std::string>{"auto:bus:3"},
           "Auto lanes beside an output are isolated-only stems and absent from track 1");
    expect(failures, !isolated.source_warnings[0].empty() && !isolated.source_warnings[1].empty() &&
                         isolated.source_warnings[0].find("cannot remove") != std::string::npos &&
                         isolated.source_warnings[1].find("cannot remove") != std::string::npos,
           "the Auto source and output warn that desktop includes apps and exclusions cannot remove them");

    // Compatible explicit route on a fixed Auto lane shares it; both stay active with combined title.
    bx::MixerSource explicit_app;
    explicit_app.id = "app";
    explicit_app.kind = "app";
    explicit_app.exe = "Steam.exe";
    explicit_app.track = 3;
    config.audio_sources.push_back(explicit_app);
    const bx::AudioRoutingPlan conflict = bx::plan_mixer_audio(config, bx::GameAudioTarget{}, {lane});
    expect(failures, conflict.auto_mixers[0] == (1u << 2) && conflict.auto_mixers[1] == (1u << 3) &&
                         conflict.auto_mixers[2] == (1u << 4) && conflict.auto_mixers[3] == (1u << 5) &&
                         conflict.source_mixers[2] == (1u << 2) &&
                         conflict.tracks[2].sources ==
                             std::vector<std::string>{"app:steam.exe", "auto:bus:3"} &&
                         conflict.tracks[2].role == "isolated" &&
                         conflict.tracks[2].title == "BuffrX Steam + Discord" &&
                         !conflict.source_warnings[0].empty(),
           "an isolated explicit route shares a compatible fixed Auto lane and both stay recorded");

    // An in-mix explicit device on a fixed Auto lane displaces that Auto bus onto the highest compatible
    // Auto stem; masks, metadata and the combined title point to the real destination.
    bx::Config displaced_config;
    displaced_config.mixer_enabled = true;
    bx::MixerSource automatic_source;
    automatic_source.id = "auto";
    automatic_source.kind = "auto";
    automatic_source.name = "Auto";
    bx::MixerSource explicit_device;
    explicit_device.id = "device-out";
    explicit_device.kind = "output";
    explicit_device.device_id = "speaker";
    explicit_device.track = 3;
    displaced_config.audio_sources = {automatic_source, explicit_device};
    bx::AutoAudioLane discord_lane;
    discord_lane.track = 3;
    discord_lane.exe = "Discord.exe";
    discord_lane.name = "Discord";
    bx::AutoAudioLane other_lane;
    other_lane.track = 6;
    other_lane.other = true;
    other_lane.name = "Other audio";
    other_lane.apps.push_back(bx::AutoAudioApp{"other.exe", "Other", "connected", 50, 1.0, false, {}, "other.exe", true, std::string()});
    const bx::AudioRoutingPlan displaced =
        bx::plan_mixer_audio(displaced_config, bx::GameAudioTarget{}, {discord_lane, other_lane});
    expect(failures, displaced.track_count == bx::audio_track_count(displaced_config) &&
                         displaced.source_mixers[1] == ((1u << 0) | (1u << 2)) &&
                         displaced.source_mixers[0] ==
                             ((1u << 3) | (1u << 4) | (1u << 5)) &&
                         displaced.auto_mixers[0] == (1u << 5) &&
                         displaced.auto_mixers[3] == (1u << 5) &&
                         displaced.tracks[2].sources == std::vector<std::string>{"desktop"} &&
                         displaced.tracks[5].sources ==
                             std::vector<std::string>{"auto:bus:3", "auto:bus:6"} &&
                         displaced.tracks[5].title == "BuffrX Discord + Other audio" &&
                         !displaced.source_warnings[0].empty(),
           "a displaced Auto bus groups on the highest compatible Auto stem and reports its real track");
  }

  // Full Auto lanes beside an output: excess routes group on compatible stems, never disabled, while
  // incompatible categories still share nothing.
  {
    bx::Config config;
    config.mixer_enabled = true;
    bx::MixerSource output;
    output.id = "out";
    output.kind = "output";
    output.device_id = "speaker";
    bx::MixerSource input;
    input.id = "in";
    input.kind = "input";
    input.device_id = "mic";
    bx::MixerSource app;
    app.id = "app";
    app.kind = "app";
    app.exe = "Discord.exe";
    bx::MixerSource automatic;
    automatic.id = "auto";
    automatic.kind = "auto";
    config.audio_sources = {output, input, app, automatic};
    bx::config_apply_audio(bx::Json::object(), config);
    std::vector<bx::AutoAudioLane> lanes;
    for (int track = 3; track <= 6; ++track) {
      bx::AutoAudioLane lane;
      lane.track = track;
      if (track == 6) {
        lane.other = true;
        lane.name = "Other audio";
        lane.apps.push_back(bx::AutoAudioApp{"other.exe", "Other", "connected", 50, 1.0, false, {}, "other.exe", true, std::string()});
      } else {
        lane.exe = "app" + std::to_string(track) + ".exe";
        lane.name = "App" + std::to_string(track);
      }
      lanes.push_back(lane);
    }
    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(config, bx::GameAudioTarget{}, lanes);
#ifdef _WIN32
    expect(failures, plan.track_count == bx::audio_track_count(config) &&
                         plan.source_mixers[2] == (1u << 5) &&
                         plan.source_warnings[2].find("No free track") != std::string::npos &&
                         plan.source_warnings[2].find("grouped") != std::string::npos &&
                         plan.source_warnings[2].find("6") != std::string::npos,
           "full Auto lanes still group an isolated app on the compatible Auto stem and warn with its track");
    expect(failures, plan.source_mixers[0] == ((1u << 0) | (1u << 1)) &&
                         plan.source_mixers[1] == ((1u << 0) | (1u << 1)) &&
                         plan.tracks[1].role == "combined" &&
                         plan.tracks[1].sources == std::vector<std::string>{"desktop", "microphone"} &&
                         plan.tracks[1].title == "BuffrX Desktop + Microphone",
           "device sources share a stem together but never with an isolated app");
    expect(failures, plan.tracks[2].sources == std::vector<std::string>{"auto:bus:3"} &&
                         plan.tracks[3].sources == std::vector<std::string>{"auto:bus:4"} &&
                         plan.tracks[4].sources == std::vector<std::string>{"auto:bus:5"} &&
                         plan.tracks[5].sources ==
                             std::vector<std::string>{"app:discord.exe", "auto:bus:6"} &&
                         plan.tracks[5].role == "isolated" &&
                         plan.tracks[5].title == "BuffrX Discord + Other audio",
           "the grouped app and Other audio share only their compatible isolated stem and combined title");
#else
    expect(failures, plan.track_count == 8 && plan.track_count == bx::audio_track_count(config) &&
                         plan.source_mixers[2] == (1u << 7) &&
                         plan.source_warnings[2].find("No free track") == std::string::npos &&
                         plan.source_warnings[2].find("grouped") == std::string::npos,
           "full Auto lanes leave an isolated app its own track past six");
    expect(failures, plan.source_mixers[0] == ((1u << 0) | (1u << 1)) &&
                         plan.source_mixers[1] == ((1u << 0) | (1u << 6)) &&
                         plan.tracks[1].sources == std::vector<std::string>{"desktop"} &&
                         plan.tracks[6].sources == std::vector<std::string>{"microphone"},
           "with sixteen tracks each device keeps a stem of its own");
    expect(failures, plan.auto_mixers[0] == (1u << 2) && plan.auto_mixers[1] == (1u << 3) &&
                         plan.auto_mixers[2] == (1u << 4) && plan.auto_mixers[3] == (1u << 5) &&
                         plan.tracks[2].sources == std::vector<std::string>{"auto:bus:3"} &&
                         plan.tracks[3].sources == std::vector<std::string>{"auto:bus:4"} &&
                         plan.tracks[4].sources == std::vector<std::string>{"auto:bus:5"} &&
                         plan.tracks[5].sources == std::vector<std::string>{"auto:bus:6"} &&
                         plan.tracks[5].title == "BuffrX Other audio" &&
                         plan.tracks[7].sources == std::vector<std::string>{"app:discord.exe"} &&
                         plan.tracks[7].role == "isolated" && plan.tracks[7].title == "BuffrX Discord",
           "the app and Other audio have separate isolated stems and titles");
#endif
    expect(failures, plan.tracks[0].sources == std::vector<std::string>{"desktop", "microphone"},
           "track 1 lists exactly the two mixed device sources and no isolated app or Auto bus");
  }

  // Category fairness while auto-allocating: every mix category keeps at least one stem, and
  // overflow groups on the highest already-allocated compatible stem.
  {
    const auto source = [](const std::string& id, const char* kind) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.name = id;
      return entry;
    };
    bx::Config output_mic_app_auto;
    output_mic_app_auto.mixer_enabled = true;
    bx::MixerSource output = source("out", "output");
    output.device_id = "speaker";
    bx::MixerSource input = source("in", "input");
    input.device_id = "mic";
    bx::MixerSource app = source("app", "app");
    app.exe = "Discord.exe";
    bx::MixerSource automatic = source("auto", "auto");
    output_mic_app_auto.audio_sources = {output, input, app, automatic};
    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(output_mic_app_auto);
#ifdef _WIN32
    expect(failures, plan.track_count == bx::audio_track_count(output_mic_app_auto) &&
                         plan.source_mixers[0] == ((1u << 0) | (1u << 1)) &&
                         plan.source_mixers[1] == ((1u << 0) | (1u << 1)) &&
                         plan.source_mixers[2] == (1u << 5) &&
                         plan.source_mixers[3] != 0 &&
                         plan.tracks[1].sources == std::vector<std::string>{"desktop", "microphone"} &&
                         plan.tracks[5].sources ==
                             std::vector<std::string>{"app:discord.exe", "auto:bus:6"} &&
                         plan.tracks[5].role == "isolated" &&
                         plan.tracks[0].sources == std::vector<std::string>{"desktop", "microphone"},
           "output, mic and a manual app stay active beside Auto with one stem per mix category");
#else
    expect(failures, plan.track_count == 8 && plan.track_count == bx::audio_track_count(output_mic_app_auto) &&
                         plan.source_mixers[0] == ((1u << 0) | (1u << 1)) &&
                         plan.source_mixers[1] == ((1u << 0) | (1u << 6)) &&
                         plan.source_mixers[2] == (1u << 7) &&
                         plan.source_mixers[3] == ((1u << 2) | (1u << 3) | (1u << 4) | (1u << 5)) &&
                         plan.tracks[1].sources == std::vector<std::string>{"desktop"} &&
                         plan.tracks[5].sources == std::vector<std::string>{"auto:bus:6"} &&
                         plan.tracks[6].sources == std::vector<std::string>{"microphone"} &&
                         plan.tracks[7].sources == std::vector<std::string>{"app:discord.exe"} &&
                         plan.tracks[7].role == "isolated" &&
                         plan.tracks[0].sources == std::vector<std::string>{"desktop", "microphone"},
           "output, mic and a manual app stay active beside Auto with a stem each");
#endif

    const auto six_devices_and_app = [&](bool app_first) {
      bx::Config config;
      config.mixer_enabled = true;
      bx::MixerSource app = source("app", "app");
      app.exe = "Discord.exe";
      bx::MixerSource output = source("out", "output");
      output.device_id = "speaker";
      std::vector<bx::MixerSource> devices;
      devices.push_back(output);
      for (int i = 1; i <= 5; ++i) {
        bx::MixerSource mic = source("in-" + std::to_string(i), "input");
        mic.device_id = "mic-" + std::to_string(i);
        devices.push_back(mic);
      }
      config.audio_sources.clear();
      if (app_first) {
        config.audio_sources.push_back(app);
        for (const bx::MixerSource& device : devices) config.audio_sources.push_back(device);
      } else {
        for (const bx::MixerSource& device : devices) config.audio_sources.push_back(device);
        config.audio_sources.push_back(app);
      }
      const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(config);
      bool all_active = true;
      for (const uint32_t mask : plan.source_mixers) all_active = all_active && mask != 0;
      const size_t app_index = app_first ? 0 : plan.source_mixers.size() - 1;
      const size_t first_device_index = app_first ? 1 : 0;
      bool stems_segregated = true;
      bool app_stem_isolated = false;
      for (int track = 2; track <= plan.track_count; ++track) {
        const bx::AudioTrackInfo& info = plan.tracks[static_cast<size_t>(track - 1)];
        bool has_app = false;
        bool has_device = false;
        for (const std::string& id : info.sources) {
          if (id == "app:discord.exe") has_app = true;
          else has_device = true;
        }
        if (has_app && has_device) stems_segregated = false;
        if (has_app) {
          app_stem_isolated = true;
          if (info.role != "isolated" || info.sources.size() != 1) stems_segregated = false;
        }
        if (has_device && info.role == "isolated") stems_segregated = false;
      }
      return all_active && app_stem_isolated && stems_segregated &&
             plan.track_count == bx::audio_track_count(config) &&
             (plan.source_mixers[app_index] & 1u) == 0 &&
             plan.source_mixers[app_index] != 0 &&
             (plan.source_mixers[first_device_index] & 1u) != 0;
    };
    expect(failures, six_devices_and_app(false),
           "six devices followed by one app keep a separate isolated stem for the last category");
    expect(failures, six_devices_and_app(true),
           "one app followed by six devices keep a separate isolated stem for the first category");

    bx::Config explicit_overflow;
    explicit_overflow.mixer_enabled = true;
    bx::MixerSource explicit_app = source("app", "app");
    explicit_app.exe = "Discord.exe";
    explicit_app.track = bx::kMaxAudioTracks;
    explicit_overflow.audio_sources.push_back(explicit_app);
    for (int i = 1; i < bx::kMaxAudioTracks; ++i) {
      bx::MixerSource mic = source("in-" + std::to_string(i), "input");
      mic.device_id = "mic-" + std::to_string(i);
      explicit_overflow.audio_sources.push_back(mic);
    }
    const bx::AudioRoutingPlan overflow_plan = bx::plan_mixer_audio(explicit_overflow);
    const size_t top = static_cast<size_t>(bx::kMaxAudioTracks - 1);
    const std::string top_mic = std::to_string(bx::kMaxAudioTracks - 1);
    expect(failures, overflow_plan.track_count == bx::kMaxAudioTracks &&
                         overflow_plan.track_count == bx::audio_track_count(explicit_overflow) &&
                         overflow_plan.source_mixers[0] == ((1u << 0) | (1u << top)) &&
                         overflow_plan.source_mixers[top] == ((1u << 0) | (1u << top)) &&
                         overflow_plan.source_warnings[top].find("No free track") != std::string::npos &&
                         overflow_plan.source_warnings[top].find(std::to_string(bx::kMaxAudioTracks)) != std::string::npos &&
                         overflow_plan.tracks[top].sources ==
                             std::vector<std::string>{"app:discord.exe", "mixer:in-" + top_mic} &&
                         overflow_plan.tracks[top].title == "BuffrX Discord + Microphone " + top_mic,
           "overflow finds the highest compatible explicit stem and records both sources");

    // Impossible routes (all stems occupied by the incompatible category) warn and stay inactive.
    bx::Config all_in_mix;
    all_in_mix.mixer_enabled = true;
    bx::MixerSource device_out = source("out", "output");
    device_out.device_id = "speaker";
    device_out.track = 2;
    all_in_mix.audio_sources.push_back(device_out);
    for (int i = 0; i < bx::kMaxAudioTracks - 2; ++i) {  // tracks 3 to the last one
      bx::MixerSource mic = source("pin-" + std::to_string(i), "input");
      mic.device_id = "pin-mic-" + std::to_string(i);
      mic.track = 3 + i;
      all_in_mix.audio_sources.push_back(mic);
    }
    bx::MixerSource stranded_app = source("stranded", "app");
    stranded_app.exe = "Discord.exe";
    all_in_mix.audio_sources.push_back(stranded_app);
    const bx::AudioRoutingPlan impossible = bx::plan_mixer_audio(all_in_mix);
    bool app_in_metadata = false;
    for (const bx::AudioTrackInfo& info : impossible.tracks) {
      for (const std::string& id : info.sources) app_in_metadata = app_in_metadata || id == "app:discord.exe";
    }
    const size_t stranded = static_cast<size_t>(bx::kMaxAudioTracks - 1);  // the app is the last source
    expect(failures, impossible.track_count == bx::kMaxAudioTracks &&
                         impossible.track_count == bx::audio_track_count(all_in_mix) &&
                         impossible.source_mixers[stranded] == 0 &&
                         impossible.source_warnings[stranded].find("No free track") != std::string::npos &&
                         impossible.source_warnings[stranded].find("not active") != std::string::npos &&
                         !app_in_metadata &&
                         impossible.source_mixers[0] == ((1u << 0) | (1u << 1)) &&
                         impossible.source_mixers[stranded - 1] == ((1u << 0) | (1u << stranded)),
           "an isolated route with no compatible stem warns and records nothing rather than sharing an in-mix stem");

    bx::Config all_in_mix_auto;
    all_in_mix_auto.mixer_enabled = true;
    bx::MixerSource automatic_blocked = source("auto", "auto");
    automatic_blocked.name = "Auto";
    all_in_mix_auto.audio_sources.push_back(automatic_blocked);
    for (int track = 2; track <= 6; ++track) {
      const bool first_output = track == 2;
      bx::MixerSource device =
          source(std::string(first_output ? "d-out" : "d-in-") + std::to_string(track),
                 first_output ? "output" : "input");
      device.device_id = "device-" + std::to_string(track);
      device.track = track;
      all_in_mix_auto.audio_sources.push_back(device);
    }
    const bx::AudioRoutingPlan impossible_auto = bx::plan_mixer_audio(all_in_mix_auto);
    expect(failures, impossible_auto.track_count == bx::audio_track_count(all_in_mix_auto) &&
                         impossible_auto.source_mixers[0] == 0 &&
                         impossible_auto.auto_mixers[0] == 0 && impossible_auto.auto_mixers[3] == 0 &&
                         !impossible_auto.source_warnings[0].empty() &&
                         impossible_auto.tracks[0].sources ==
                             std::vector<std::string>{"desktop", "microphone", "mixer:d-in-4", "mixer:d-in-5",
                                                      "mixer:d-in-6"},
           "Auto with no compatible stem warns and stays inactive instead of sharing an in-mix stem");
  }

  // Game resolution shares the legacy apps/app_mixers/game fields and stays generic and non-private.
  {
    const auto source = [](const char* id, const char* kind) {
      bx::MixerSource entry;
      entry.id = id;
      entry.kind = kind;
      entry.name = id;
      return entry;
    };
    bx::Config config;
    config.mixer_enabled = true;
    bx::MixerSource app = source("app-game", "app");
    app.exe = "game.exe";
    app.window = "GameWindow";
    bx::MixerSource game = source("game-src", "game");
    config.audio_sources = {app, game};
    bx::GameAudioTarget target;
    target.active = true;
    target.exe = "C:\\Games\\Private\\Game.exe";
    target.window = "Private Game:class:game.exe";
    target.title = "Private Game Title";
    const bx::AudioRoutingPlan plan = bx::plan_mixer_audio(config, target);
    expect(failures, plan.apps.size() == 2 && plan.app_mixers.size() == 2 && plan.game_slot == 1 &&
                         plan.game_covered_slot == 0 && plan.apps[1].exe.empty() && plan.apps[1].window.empty() &&
                         plan.source_mixers[1] == 0 && !plan.source_warnings[1].empty(),
           "a game target covered by a named app keeps its slot but gives the game route no second capture");
    expect(failures, plan.game_track == 3 && plan.app_mixers[1] == 0,
           "the covered game track stays aligned with the allocation but has no active mixer mask");

    bx::Config game_only = config;
    game_only.audio_sources = {game};
    const bx::AudioRoutingPlan resolved = bx::plan_mixer_audio(game_only, target);
    expect(failures, resolved.apps.size() == 1 && resolved.game_slot == 0 && resolved.game_track == 2 &&
                         resolved.apps[0].exe == target.exe && resolved.apps[0].window == target.window &&
                         resolved.source_mixers[0] == ((1u << 0) | (1u << 1)) &&
                         resolved.tracks[1].sources == std::vector<std::string>{"app:game"} &&
                         resolved.tracks[1].title == "BuffrX Game",
           "a captured game resolves into the game route and its legacy app slot");
    const std::string metadata = bx::audio_track_metadata(resolved).dump();
    expect(failures, metadata.find("Private") == std::string::npos &&
                         metadata.find("Game Title") == std::string::npos &&
                         metadata.find("Games") == std::string::npos,
           "game metadata stays generic and carries no path or window title");

    bx::GameAudioTarget blocked;
    blocked.active = true;
    blocked.exe = "C:\\Windows\\System32\\AUDIODG.EXE";
    blocked.window = "Blocked";
    const bx::AudioRoutingPlan refused = bx::plan_mixer_audio(game_only, blocked);
    expect(failures, refused.source_mixers[0] == 0 && !refused.source_warnings[0].empty() &&
                         refused.apps[0].exe.empty() && refused.apps[0].window.empty(),
           "a blocked captured game leaves the game route waiting with a warning");
    bool game_source = false;
    for (const std::string& source : refused.tracks[1].sources) game_source = game_source || source == "app:game";
    expect(failures, !game_source, "a waiting game route writes no game source into metadata");
  }

  // Control changes apply in place; topology changes rebuild the encoders.
  {
    bx::Config before;
    before.mixer_enabled = true;
    bx::MixerSource output;
    output.id = "out";
    output.kind = "output";
    output.device_id = "speaker-a";
    output.name = "Speakers";
    bx::MixerSource app;
    app.id = "app";
    app.kind = "app";
    app.exe = "Discord.exe";
    app.window = "Discord";
    app.track = 3;
    before.audio_sources = {output, app};
    bx::config_apply_audio(bx::Json::object(), before);
    const auto changed = [&before](const std::function<void(bx::Config&)>& edit) {
      bx::Config after = before;
      edit(after);
      return bx::config_change_bits(before, after);
    };
    expect(failures, changed([](bx::Config& c) { c.audio_sources[0].volume = 0.4; }) == 0 &&
                         changed([](bx::Config& c) { c.audio_sources[0].muted = true; }) == 0 &&
                         changed([](bx::Config& c) { c.audio_sources[0].threshold_db = -30; }) == 0 &&
                         changed([](bx::Config& c) { c.audio_sources[0].name = "Renamed"; }) == 0,
           "source volume, mute, threshold and label changes are live controls");
    expect(failures, changed([](bx::Config& c) { c.audio_sources[0].device_id = "speaker-b"; }) == 0,
           "a device id change is a live device swap, not an encoder rebuild");
    expect(failures, (changed([](bx::Config& c) { c.audio_sources[0].track = 4; }) & bx::kConfigRebuilds) != 0 &&
                         (changed([](bx::Config& c) { c.audio_sources[0].enabled = false; }) & bx::kConfigRebuilds) != 0 &&
                         (changed([](bx::Config& c) { c.audio_sources[1].exe = "Other.exe"; }) & bx::kConfigRebuilds) != 0 &&
                         (changed([](bx::Config& c) { c.audio_sources[0].id = "out-2"; }) & bx::kConfigRebuilds) != 0 &&
                         (changed([](bx::Config& c) { c.audio_sources.push_back(bx::MixerSource{}); }) &
                          bx::kConfigRebuilds) != 0,
           "track, enablement, program identity, id and source-set changes are topology and rebuild");
  }

  return failures;
}
