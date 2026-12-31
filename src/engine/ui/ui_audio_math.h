// The audio mixer's array edits, kept pure so the panel's faders and menus can be checked without a window.
// An app entry is written whole and every other entry and key is carried through: the engine's own fields
// (window, exe, title, track) and a hand-edited key the person added are never dropped by an adjustment.
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "../../shared/l10n.h"
#include "../audio_router.h"
#include "../audio_routing.h"
#include "../../shared/json.h"
#include "../../shared/system_words.h"

namespace bx::ui {

// The level a strip shows for an app whose entry predates the field, or a hand-edited value outside 0..1.
inline double audio_app_volume(const Json& app) {
  return std::clamp(app["volume"].as_double(1.0), 0.0, 1.0);
}

inline bool audio_app_muted(const Json& app) { return app["muted"].as_bool(false); }

// One pick in the expanded mixer: the program's window and name, its slot placeholder, and the two mixer
// fields at their defaults (full volume, unmuted).
inline Json audio_app_entry(const Json& window) {
  Json entry = Json::object();
  entry.set("window", Json(window["id"].as_string()));
  entry.set("exe", Json(window["exe"].as_string()));
  entry.set("title", Json(window["name"].as_string()));
  entry.set("track", Json(2));  // the slot's position decides the real track; kept for older builds
  entry.set("volume", Json(1.0));
  entry.set("muted", Json(false));
  return entry;
}

// Add (append, until `limit`) or replace one slot. The other entries keep their order and every key.
inline Json audio_apps_with_entry(const Json& apps, const Json& entry, int replace_slot, size_t limit) {
  const std::vector<Json>& items = apps.items();
  Json out = Json::array();
  bool placed = false;
  for (size_t i = 0; i < items.size(); ++i) {
    if (replace_slot >= 0 && i == static_cast<size_t>(replace_slot)) {
      out.push(entry);
      placed = true;
    } else {
      out.push(items[i]);
    }
  }
  if (!placed && replace_slot < 0 && items.size() < limit) out.push(entry);
  return out;
}

// One field of one slot, leaving the entry's other fields and every other entry as they were.
inline Json audio_apps_with_field(const Json& apps, size_t slot, const char* key, Json value) {
  const std::vector<Json>& items = apps.items();
  Json out = Json::array();
  for (size_t i = 0; i < items.size(); ++i) {
    Json entry = items[i];
    if (i == slot) entry.set(key, value);
    out.push(entry);
  }
  return out;
}

inline Json audio_apps_without(const Json& apps, size_t slot) {
  const std::vector<Json>& items = apps.items();
  Json out = Json::array();
  for (size_t i = 0; i < items.size(); ++i) {
    if (i != slot) out.push(items[i]);
  }
  return out;
}

// A strip's one-line state: short enough for a 76-unit channel, and only ever what the engine reported.
// The full sentence (audio_slot_hint) stays in the strip's hover card, so the line never has to carry a
// reason. Muted and off come first: a channel that is not heard says so before anything about capture.
enum class StripState { off, muted, saved, failed, recording, ready, shared, waiting };

inline StripState audio_strip_state(bool enabled, bool muted, bool recorded, const std::string& slot_state,
                                    bool recording_now) {
  if (!enabled) return StripState::off;
  if (muted) return StripState::muted;
  if (!recorded) return StripState::saved;
  if (slot_state == "off") return StripState::off;
  if (slot_state == "failed") return StripState::failed;
  if (slot_state == "connected") return recording_now ? StripState::recording : StripState::ready;
  if (slot_state == "covered") return StripState::shared;
  return StripState::waiting;
}

inline const char* audio_strip_label(StripState state) {
  switch (state) {
    case StripState::off: return tr("Off");
    case StripState::muted: return tr("Muted");
    case StripState::saved: return tr("Saved");
    case StripState::failed: return tr("Failed");
    case StripState::recording: return tr_as("Recording", N_("Recording now"));
    case StripState::ready: return tr("Ready");
    case StripState::shared: return tr("Shared");
    case StripState::waiting: return tr("Waiting");
  }
  return "";
}

// "Reset volume" is offered only when it would change something: a channel already at full gain, or one
// that is off, has nothing to reset.
inline bool audio_volume_at_full(double volume) { return volume >= 0.9995; }

// The reset writes the one field: the mute and every other entry are carried through untouched, so a
// muted channel stays muted and comes back at the gain the person chose.
inline Json audio_apps_with_volume_reset(const Json& apps, size_t slot) {
  return audio_apps_with_field(apps, slot, "volume", Json(1.0));
}

// ---------------------------------------------------------------- automatic app audio
// `config.audio_capture_mode == "auto"` is the normal experience: every application that plays sound is
// captured on a lane of its own and is heard again after a restart, whatever process id it has. A program
// is known by its lowercased executable, never by a slot or lane index, so a lane that leaves while a hand
// is on the mixer can never be mistaken for the one that took its place. Every override below is written
// into config.audio_app_prefs as a patch addressed by that key.

inline bool audio_is_auto(const Json& config) { return config["audio_capture_mode"].as_string() == "auto"; }

// The preferences key: the executable, lowercased. An entry the person made for "Firefox.EXE" is the one
// "firefox.exe" reads and the one the engine merges into.
inline std::string audio_exe_key(std::string exe) {
  for (char& c : exe) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z') c = static_cast<char>(u + 32);
  }
  return exe;
}

inline bool audio_pref_has(const Json& prefs, const std::string& exe) { return prefs.has(audio_exe_key(exe)); }
inline double audio_pref_volume(const Json& prefs, const std::string& exe) {
  return std::clamp(prefs[audio_exe_key(exe)]["volume"].as_double(1.0), 0.0, 1.0);
}
inline bool audio_pref_muted(const Json& prefs, const std::string& exe) {
  return prefs[audio_exe_key(exe)]["muted"].as_bool(false);
}
inline bool audio_pref_excluded(const Json& prefs, const std::string& exe) {
  return prefs[audio_exe_key(exe)]["excluded"].as_bool(false);
}

// One field of one program. The patch carries only what changed, so the other fields of this program and
// every other program stay as they are when the engine merges it.
inline Json audio_volume_field(double volume) {
  Json fields = Json::object();
  fields.set("volume", Json(std::clamp(volume, 0.0, 1.0)));
  return fields;
}
inline Json audio_muted_field(bool muted) {
  Json fields = Json::object();
  fields.set("muted", Json(muted));
  return fields;
}
inline Json audio_excluded_field(bool excluded) {
  Json fields = Json::object();
  fields.set("excluded", Json(excluded));
  return fields;
}
inline Json audio_fields_with(Json fields, const Json& more) {
  for (const auto& field : more.fields()) fields.set(field.first, field.second);
  return fields;
}

// The one write the panel sends: `store.set_config(audio_pref_patch("firefox.exe", audio_muted_field(true)))`.
inline Json audio_pref_patch(const std::string& exe, const Json& fields) {
  Json entry = Json::object();
  entry.set(audio_exe_key(exe), fields);
  Json patch = Json::object();
  patch.set("audio_app_prefs", entry);
  return patch;
}

// The merge the engine performs, kept pure so a test proves it: the named program's fields change and every
// other program, and every other field of this one, is carried through untouched.
inline Json audio_prefs_merged(const Json& prefs, const std::string& exe, const Json& fields) {
  Json out = prefs.fields().empty() ? Json::object() : prefs;
  const std::string key = audio_exe_key(exe);
  Json entry = prefs[key].fields().empty() ? Json::object() : prefs[key];
  for (const auto& field : fields.fields()) entry.set(field.first, field.second);
  out.set(key, entry);
  return out;
}

// Every program the person excluded, in a stable order, and the one patch that brings them all back. An
// exclude is a preference, not a deletion: the program's volume and mute are still there when it returns.
inline std::vector<std::string> audio_excluded(const Json& prefs) {
  std::vector<std::string> out;
  for (const auto& field : prefs.fields()) {
    if (field.second["excluded"].as_bool()) out.push_back(field.first);
  }
  std::sort(out.begin(), out.end());
  return out;
}
inline Json audio_restore_excluded_patch(const Json& prefs) {
  Json entry = Json::object();
  for (const std::string& exe : audio_excluded(prefs)) entry.set(exe, audio_excluded_field(false));
  Json patch = Json::object();
  patch.set("audio_app_prefs", entry);
  return patch;
}

// ---------------------------------------------------------------- group layout (Desktop, Game, own track)
// Preferences and rows for the redesigned audio group: track 3 is Desktop, track 4 is the captured game
// unless it is placed in Desktop, track 5 is at most one program moved to its own track. Patches are
// addressed by the preference key and merged by the engine, so every other key stays as it is.
inline Json audio_place_field(const char* place) {
  Json fields = Json::object();
  fields.set("place", Json(place));
  return fields;
}

inline Json audio_move_out_patch(const Json& prefs, const std::string& key, bool game) {
  if (game) return audio_pref_patch(key, audio_place_field(""));
  const std::string normalized = audio_exe_key(key);
  Json entries = Json::object();
  entries.set(normalized, audio_place_field("own"));
  for (const auto& field : prefs.fields()) {
    // Where only one app can be kept apart (Windows), the one that was goes back.
    if (kOwnTrackAppMax > 1 || audio_exe_key(field.first) == normalized) continue;
    if (field.second["place"].as_string() != "own") continue;
    entries.set(field.first, audio_place_field(""));
  }
  Json patch = Json::object();
  patch.set("audio_app_prefs", entries);
  return patch;
}

inline Json audio_move_back_patch(const std::string& key, bool game) {
  return audio_pref_patch(key, audio_place_field(game ? "desktop" : ""));
}

// The program already on track 5 other than `key`: moving `key` out replaces it. Empty when the track is free, and
// where several apps can be kept apart (Linux).
inline std::string audio_own_holder(const Json& prefs, const std::string& key) {
  if (kOwnTrackAppMax > 1) return std::string();
  const std::string want = audio_exe_key(key);
  for (const auto& field : prefs.fields()) {
    if (audio_exe_key(field.first) == want || field.second["place"].as_string() != "own") continue;
    return audio_exe_key(field.first) == kWindowsSoundsKey ? std::string(kWindowsSoundsLabel) : auto_display_name(field.first);
  }
  return std::string();
}

inline Json audio_pin_patch(const std::string& key, bool pinned) {
  Json fields = Json::object();
  fields.set("pinned", Json(pinned));
  return audio_pref_patch(key, fields);
}

// Several apps kept listed in one write (the Settings "App" picker).
inline Json audio_pin_many_patch(const std::vector<std::string>& keys) {
  Json entries = Json::object();
  for (const std::string& key : keys) {
    const size_t slash = key.find_last_of("\\/");  // a browsed path keeps only its file name
    const std::string normalized = audio_exe_key(slash == std::string::npos ? key : key.substr(slash + 1));
    if (normalized.empty() || normalized == kWindowsSoundsKey) continue;
    Json fields = Json::object();
    fields.set("pinned", Json(true));
    fields.set("excluded", Json(false));  // picking it by hand undoes an earlier "don't record"
    entries.set(normalized, fields);
  }
  Json patch = Json::object();
  patch.set("audio_app_prefs", entries);
  return patch;
}

inline Json audio_remove_patch(const std::string& key) {
  return audio_pref_patch(key, audio_excluded_field(true));
}

inline Json audio_bring_back_patch(const std::string& key) {
  return audio_pref_patch(key, audio_excluded_field(false));
}

struct GroupAppRow {
  std::string key, name, exe, state, note;
  int track = 3;
  bool game = false, capturable = true, pinned = false;
  double volume = 1.0;
  bool muted = false;
};

inline GroupAppRow audio_group_row(const Json& app, int track, bool lane_game, const Json& prefs) {
  GroupAppRow row;
  row.key = app["key"].as_string();
  if (row.key.empty()) row.key = audio_exe_key(app["exe"].as_string());
  row.name = app["name"].as_string();
  if (row.name.empty() && row.key == kWindowsSoundsKey) row.name = kWindowsSoundsLabel;
  row.exe = app["exe"].as_string();
  row.state = app["state"].as_string();
  row.note = tr_message(app["note"].as_string());
  row.track = track;
  row.game = app["game"].as_bool(lane_game);
  row.capturable = app["capturable"].as_bool(true);
  const std::string normalized = audio_exe_key(row.key);
  const bool has_pref = !normalized.empty() && prefs.has(normalized);
  row.pinned = has_pref && prefs[normalized]["pinned"].as_bool(false);
  row.volume = has_pref ? audio_pref_volume(prefs, normalized)
                        : std::clamp(app["volume"].as_double(1.0), 0.0, 1.0);
  row.muted = has_pref ? audio_pref_muted(prefs, normalized) : app["muted"].as_bool(false);
  return row;
}

inline std::vector<GroupAppRow> audio_group_rows(const Json& auto_status, const Json& prefs, const Json& sources = Json()) {
  const Json& auto_info =
      auto_status.has("auto") && auto_status["auto"].is_object() ? auto_status["auto"] : auto_status;
  std::vector<GroupAppRow> lanes_head;
  std::vector<GroupAppRow> desktop;
  bool game_track_taken = false;
  bool own_track_device[kMaxAudioTracks + 1] = {};
  for (const Json& source : sources.items()) {
    if (!source["enabled"].as_bool(true)) continue;
    const int device_track = static_cast<int>(source["device_track"].as_int());
    game_track_taken = game_track_taken || device_track == 4;
    if (device_track >= 4 && device_track <= kMaxAudioTracks) own_track_device[device_track] = true;
  }
  // The tracks an app can be kept apart on: 5, then 7 and up (Linux), less those a device holds.
  std::vector<int> own_slots;
  for (int track = 5; track <= kMaxAudioTracks; ++track) {
    if (track != 6 && !own_track_device[track]) own_slots.push_back(track);
  }
  const bool app_track_taken = own_slots.empty();
  for (const Json& lane : auto_info["lanes"].items()) {
    const int track = static_cast<int>(lane["track"].as_int(0));
    if (track == 4 || track == 5 || track > 6) {
      Json app = Json::object();
      if (!lane["apps"].items().empty()) {
        app = lane["apps"].items()[0];
      } else {
        app.set("key", Json(audio_exe_key(lane["exe"].as_string())));
        app.set("name", lane["name"]);
        app.set("exe", lane["exe"]);
        app.set("state", lane["state"]);
        app.set("volume", lane["volume"]);
        app.set("muted", lane["muted"]);
      }
      lanes_head.push_back(audio_group_row(app, track, track == 4, prefs));
    } else if (track == 3) {
      for (const Json& app : lane["apps"].items()) {
        GroupAppRow row = audio_group_row(app, 3, false, prefs);
        if (row.capturable && (row.game ? game_track_taken : app_track_taken)) {
          row.capturable = false;
          row.note = row.game ? tr("A device is using the Game track.") : tr("A device is using the separate-app track.");
        }
        desktop.push_back(std::move(row));
      }
    }
  }
  // An app kept listed stays here with its saved controls even when the engine reports no lanes (nothing is
  // recording) or the app is closed; a live row for the same program wins.
  for (const auto& field : prefs.fields()) {
    const std::string key = audio_exe_key(field.first);
    if (key.empty() || key == kWindowsSoundsKey || !field.second["pinned"].as_bool(false) ||
        field.second["excluded"].as_bool(false) || field.second["place"].as_string() == "own")
      continue;
    const auto has_key = [&key](const std::vector<GroupAppRow>& list) {
      return std::any_of(list.begin(), list.end(), [&key](const GroupAppRow& row) { return audio_exe_key(row.key) == key; });
    };
    if (has_key(desktop) || has_key(lanes_head)) continue;
    Json app = Json::object();
    app.set("key", Json(key));
    app.set("exe", Json(key));
    app.set("name", Json(auto_display_name(key)));
    app.set("state", Json("closed"));
    desktop.push_back(audio_group_row(app, 3, false, prefs));
  }
  // The one program the person put on its own track is shown there from the moment they choose it, whether or not
  // the engine has a lane for it yet (nothing records, or the lane list is a moment behind). The program it replaced
  // goes back to the shared list the same way, so a press never leaves the wrong row in either place.
  // The engine gives the tracks out in the order of the preference keys (audio_auto.cpp).
  std::map<std::string, int> own_order;
  for (const auto& field : prefs.fields()) {
    if (!field.first.empty() && field.second["place"].as_string() == "own" && !field.second["excluded"].as_bool(false))
      own_order[field.first] = 0;
  }
  {
    size_t next = 0;
    for (auto& entry : own_order) entry.second = next < own_slots.size() ? own_slots[next++] : 0;
  }
  for (const auto& field : prefs.fields()) {
    const std::string key = audio_exe_key(field.first);
    if (key.empty() || field.second["place"].as_string() != "own" || field.second["excluded"].as_bool(false)) continue;
    const int assigned = kOwnTrackAppMax > 1 ? own_order[field.first] : (own_slots.empty() ? 0 : own_slots.front());
    if (assigned == 0) continue;  // no free own-track slot: engine keeps it in Sound
    const auto same = [&key](const GroupAppRow& row) { return audio_exe_key(row.key) == key; };
    if (std::any_of(lanes_head.begin(), lanes_head.end(), same)) continue;
    GroupAppRow row;
    const auto live = std::find_if(desktop.begin(), desktop.end(), same);
    if (live != desktop.end()) {
      row = *live;
      desktop.erase(live);
    } else {
      Json app = Json::object();
      app.set("key", Json(key));
      app.set("exe", Json(key));
      app.set("name", Json(key == kWindowsSoundsKey ? std::string(kWindowsSoundsLabel) : auto_display_name(key)));
      app.set("state", Json("closed"));
      row = audio_group_row(app, assigned, false, prefs);
    }
    row.track = assigned;
    row.capturable = true;
    lanes_head.push_back(std::move(row));
  }
  for (auto row = lanes_head.begin(); row != lanes_head.end();) {
    const std::string key = audio_exe_key(row->key);
    // A game the person put in Desktop (merge) leaves the Game track at once, as an app leaves the own track.
    const bool game_to_desktop = row->track == 4 && row->game && !key.empty() && prefs.has(key) &&
                                 prefs[key]["place"].as_string() == "desktop";
    if (game_to_desktop ||
        ((row->track == 5 || row->track > 6) && !row->game && !key.empty() && prefs.has(key) &&
         prefs[key]["place"].as_string() != "own")) {
      row->track = 3;
      desktop.push_back(std::move(*row));
      row = lanes_head.erase(row);
    } else {
      ++row;
    }
  }
  // An app taken out of the recording leaves the list when it is chosen, not when the next lane list says so.
  const auto removed = [&prefs](const GroupAppRow& row) {
    const std::string key = audio_exe_key(row.key);
    return !key.empty() && prefs.has(key) && prefs[key]["excluded"].as_bool(false);
  };
  desktop.erase(std::remove_if(desktop.begin(), desktop.end(), removed), desktop.end());
  lanes_head.erase(std::remove_if(lanes_head.begin(), lanes_head.end(), removed), lanes_head.end());
  std::stable_sort(lanes_head.begin(), lanes_head.end(), [](const GroupAppRow& left, const GroupAppRow& right) {
    return (left.track == 4 ? 0 : 1) < (right.track == 4 ? 0 : 1);
  });
  const auto lower = [](std::string text) {
    for (char& c : text) {
      const unsigned char u = static_cast<unsigned char>(c);
      if (u >= 'A' && u <= 'Z') c = static_cast<char>(u + 32);
    }
    return text;
  };
  std::sort(desktop.begin(), desktop.end(), [&lower](const GroupAppRow& left, const GroupAppRow& right) {
    const bool sounds_left = left.key == kWindowsSoundsKey;
    const bool sounds_right = right.key == kWindowsSoundsKey;
    if (sounds_left != sounds_right) return !sounds_left;
    const std::string left_name = lower(left.name), right_name = lower(right.name);
    if (left_name != right_name) return left_name < right_name;
    return left.key < right.key;
  });
  std::vector<GroupAppRow> out = std::move(lanes_head);
  out.insert(out.end(), desktop.begin(), desktop.end());
  return out;
}

inline std::string audio_group_place_word(const GroupAppRow& row) {
  if (row.track == 4) return tr("Game track");
  if (row.track == 5) return tr("Own track");
  if (row.track == 3) return tr("Sound");
  return std::string();
}

inline std::string audio_spare_word(const Json& spare) {
  const std::string state = spare["state"].as_string();
  if (state == "ready") return tr("Ready");
  if (state == "waiting") return tr("Starting");
  if (state == "failed") return tr("Unavailable");
  return std::string();
}

// The Other group's own controls: one level and one mute for the lane the overflow apps share. A member's
// own volume and mute sit in the preferences above, so the two never overwrite each other.
inline double audio_other_volume(const Json& config) {
  return std::clamp(config["audio_other_volume"].as_double(1.0), 0.0, 1.0);
}
inline bool audio_other_muted(const Json& config) { return config["audio_other_muted"].as_bool(false); }
inline Json audio_other_volume_patch(double volume) {
  Json patch = Json::object();
  patch.set("audio_other_volume", Json(std::clamp(volume, 0.0, 1.0)));
  return patch;
}
inline Json audio_other_muted_patch(bool muted) {
  Json patch = Json::object();
  patch.set("audio_other_muted", Json(muted));
  return patch;
}

// A member of the Other group, as its own row reads it: its own gain and mute, which are what that row
// writes. The engine reports each member's effective level and mute (its own value combined with the group's),
// so a row that read the reported value would show the group's gain on every member and its first drag would
// jump away from the pointer. A member with no preference of its own is at full gain and unmuted.
inline double audio_member_volume(const Json& prefs, const std::string& exe) {
  return audio_pref_has(prefs, exe) ? audio_pref_volume(prefs, exe) : 1.0;
}
inline bool audio_member_muted(const Json& prefs, const std::string& exe) {
  return audio_pref_has(prefs, exe) ? audio_pref_muted(prefs, exe) : false;
}

// Whether the lanes on screen are what a running capture writes. `status.audio.recorded` is the legacy apps-mode
// flag (a saved selection that is not being written); an automatic lane is written by the buffer or a recording,
// so while one runs its state is Recording/Ready/Failed/Waiting, never the "Saved" of a stored route.
inline bool audio_lanes_recorded(bool auto_mode, bool reported_recorded, bool capturing) {
  return auto_mode ? capturing : reported_recorded;
}

// A program the engine could not capture (`status.audio.auto.uncaptured`): its name and the one sentence why.
// `blocked` is a process tree that holds an excluded program or BuffrX's own playback, so none of it is
// recorded; `failed` and `unsupported` are capture failures. A mixer that drew only its lanes would claim
// every program is being recorded, so both the mixer and Settings say these out loud.
struct AutoWarning {
  std::string name;
  std::string reason;
  bool blocked = false;
};

inline std::string audio_uncaptured_name(const Json& entry) {
  const std::string name = entry["name"].as_string();
  if (!name.empty()) return name;
  const std::string exe = entry["exe"].as_string();
  return exe.empty() ? std::string(tr("An app")) : exe;
}
// The engine's own sentence without its "Not captured: " lead, because the row already says that.
inline std::string audio_uncaptured_reason(const Json& entry) {
  std::string error = entry["error"].as_string();
  const std::string lead = "Not captured: ";
  if (error.rfind(lead, 0) == 0) error = error.substr(lead.size());
  if (!error.empty()) return tr_message(error);
  if (entry["state"].as_string() == "unsupported") return tr("Process audio is not supported on this PC");
  if (entry["state"].as_string() == "blocked") return tr("Its process tree holds a program that is not captured");
  return tr("Audio capture failed");
}
// At most `limit` of them, in the engine's order and without one name twice.
inline std::vector<AutoWarning> audio_uncaptured_warnings(const Json& audio_status, size_t limit) {
  std::vector<AutoWarning> out;
  for (const Json& entry : audio_status["auto"]["uncaptured"].items()) {
    if (out.size() >= limit) break;
    AutoWarning warning;
    warning.name = audio_uncaptured_name(entry);
    warning.reason = audio_uncaptured_reason(entry);
    warning.blocked = entry["state"].as_string() == "blocked";
    bool seen = false;
    for (const AutoWarning& one : out) seen = seen || one.name == warning.name;
    if (!seen) out.push_back(std::move(warning));
  }
  return out;
}
inline size_t audio_uncaptured_total(const Json& audio_status) { return audio_status["auto"]["uncaptured"].items().size(); }
// One line of the warning block: a head line, one line per warning, and a "+N more" line. The mixer's popup is
// sized from the same numbers, so a long list can never outgrow the box it is drawn in.
constexpr float kAutoWarningLine = 15.0f;
inline float audio_uncaptured_height(size_t shown, size_t total) {
  if (total == 0) return 0.0f;
  float height = kAutoWarningLine;  // the head line
  height += static_cast<float>(shown) * kAutoWarningLine;
  if (total > shown) height += kAutoWarningLine;
  return height + 4.0f;  // and the gap under the block
}

// The lanes the mixer draws. The pipe contract puts them at status.audio.lanes; the engine's own status
// carries the same array inside status.audio.auto, so both shapes are read and neither is guessed from.
inline const Json& audio_lanes_of(const Json& audio_status) {
  const Json& lanes = audio_status["lanes"];
  if (!lanes.items().empty()) return lanes;
  return audio_status["auto"]["lanes"];
}

// One lane from status.audio.lanes. The Other lane has no executable; its members are in `apps`.
inline bool audio_lane_other(const Json& lane) { return lane["other"].as_bool(); }
inline std::string audio_lane_key(const Json& lane) {
  return audio_lane_other(lane) ? std::string("other") : audio_exe_key(lane["exe"].as_string());
}
inline std::string audio_lane_title(const Json& lane) {
  const std::string name = lane["name"].as_string();
  if (!name.empty()) return name;
  return audio_lane_other(lane) ? std::string(tr("Other audio")) : audio_exe_key(lane["exe"].as_string());
}

// The rows' order: the engine's, frozen while a hand is in the mixer so a stream that appears cannot move
// the row under the pointer. A lane that left is dropped and a new one joins after the ones already shown.
inline std::vector<std::string> audio_stable_order(const std::vector<std::string>& previous,
                                                   const std::vector<std::string>& current, bool frozen) {
  if (!frozen || previous.empty()) return current;
  std::vector<std::string> out;
  for (const std::string& key : previous) {
    if (std::find(current.begin(), current.end(), key) != current.end()) out.push_back(key);
  }
  for (const std::string& key : current) {
    if (std::find(out.begin(), out.end(), key) == out.end()) out.push_back(key);
  }
  return out;
}

// ---------------------------------------------------------------- explicit output device choice
// Settings > Audio's output picker is built only from devices.list outputs. Process-target rules are
// never applied to an endpoint's name or ID: virtual outputs such as Sonar Media are valid devices.
// Windows default is first; every named output keeps its exact endpoint ID, duplicate display names get
// stable ordinal suffixes, and raw IDs or unnamed devices get a readable label. A saved ID that is not
// connected stays at its exact ID with a disconnected label, marked unavailable as a new target so it
// cannot cause an accidental mode switch. `choose_placeholder` puts a leading placeholder in the list
// and selects it, so choosing any output in Automatic/Manual is an explicit change.
struct AudioOutputList {
  std::vector<std::string> ids;
  std::vector<std::string> labels;
  std::vector<bool> unavailable;
  int selected = 0;
};

inline constexpr const char* kAudioRouteLimitText =
    kMaxAudioTracks == 6 ? N_("Four app and game sources can be active. Disable or remove one first.")
                         : N_("Fourteen app and game sources can be active. Disable or remove one first.");
inline constexpr const char* kAudioOutputChoose = N_("Choose output device");
inline constexpr const char* kAudioOutputDisconnected = N_("Selected device (not connected)");
inline constexpr const char* kAudioOutputUnnamed = N_("Output device");

inline AudioOutputList audio_output_choices(const Json& devices, const std::string& current_device,
                                            bool choose_placeholder = false) {
  AudioOutputList out;
  const auto add = [&out](std::string id, std::string label, bool unavailable) {
    out.ids.push_back(std::move(id));
    out.labels.push_back(std::move(label));
    out.unavailable.push_back(unavailable);
  };
  if (choose_placeholder) add(std::string(), tr(kAudioOutputChoose), false);
  add("default", tr(kSystemDefaultDevice), false);

  // Gather named outputs first so duplicate labels can be suffixed by their stable list order.
  std::vector<std::string> named_ids;
  std::vector<std::string> named_labels;
  std::map<std::string, int> label_total;
  for (const Json& device : devices["outputs"].items()) {
    const std::string id = device["id"].as_string();
    if (id.empty()) continue;
    const std::string lower_id = audio_router_detail::ascii_lower(id);
    if (device["default"].as_bool(false) || lower_id == "default") continue;
    if (std::find(named_ids.begin(), named_ids.end(), id) != named_ids.end()) continue;
    const std::string raw_name = device["name"].as_string();
    const std::string base = raw_name.empty() || raw_name == id ? std::string(tr(kAudioOutputUnnamed)) : raw_name;
    named_ids.push_back(id);
    named_labels.push_back(base);
    ++label_total[base];
  }
  std::map<std::string, int> label_seen;
  for (size_t i = 0; i < named_ids.size(); ++i) {
    const std::string& base = named_labels[i];
    std::string label = base;
    if (label_total[base] > 1) label += " (" + std::to_string(++label_seen[base]) + ")";
    add(named_ids[i], label, false);
  }

  const std::string saved = current_device.empty() ? std::string("default") : current_device;
  const auto first_choice = out.ids.begin() + (choose_placeholder ? 1 : 0);
  const auto found = std::find(first_choice, out.ids.end(), saved);
  if (found == out.ids.end()) {
    add(saved, tr(kAudioOutputDisconnected), true);
    if (!choose_placeholder) out.selected = static_cast<int>(out.ids.size() - 1);
  } else if (!choose_placeholder) {
    out.selected = static_cast<int>(found - out.ids.begin());
  }
  return out;
}

// A recording, a pending recording start or a rebuild blocks both a mode change and an output switch;
// being disconnected cannot write either.
inline std::string audio_output_choice_block_reason(const Json& status, bool connected) {
  if (status["recording"].as_bool()) return tr("Stop the recording first: changing audio mode rebuilds the encoder.");
  if (status["recording_pending"].as_bool(false)) return tr("Wait for the recording to start before changing audio mode.");
  if (status["rebuilding"].as_bool(false)) return tr("Wait for the encoder to finish rebuilding.");
  if (!connected) return tr("Connect to the engine to change audio mode.");
  return std::string();
}

inline bool audio_output_choice_locked(const Json& status, bool connected) {
  return !audio_output_choice_block_reason(status, connected).empty();
}

// Intentional selection writes only the exact endpoint ID and desktop mode in one partial patch. Every
// other setting (microphone, gains, mute, desktop_enabled, track preferences, app choices) is carried
// through by the engine. An empty ID is the placeholder/open-cancel case and writes nothing.
inline Json audio_output_choice_patch(const Json& status, bool connected, const std::string& device_id) {
  if (device_id.empty() || audio_output_choice_locked(status, connected)) return Json();
  Json patch = Json::object();
  patch.set("desktop_device", Json(device_id));
  patch.set("audio_capture_mode", Json("desktop"));
  return patch;
}

// Segmented mode changes carry only the mode and, for Manual/All sound, the mode's own track shape.
// They never enable or unmute desktop audio: the visible desktop switch is the only place that does.
inline Json audio_mode_choice_patch(int selected_mode) {
  Json patch = Json::object();
  patch.set("audio_capture_mode", Json(selected_mode == 0 ? "auto" : selected_mode == 1 ? "apps" : "desktop"));
  if (selected_mode != 0) {
    patch.set("audio_tracks", Json(selected_mode == 1 ? 3 : 1));
    patch.set("separate_tracks", Json(selected_mode == 1));
  }
  return patch;
}

// What the mode row says underneath its choice. Desktop mode only claims one track when the retained
// settings really build one; a retained multi-track layout keeps a truthful sentence.
inline std::string audio_mode_description(const Json& config, bool auto_mode, bool apps_mode) {
  if (auto_mode) return tr("Apps are discovered automatically; up to three have their own track and the rest share Other audio.");
  if (apps_mode) return tr(kMaxAudioTracks == 6 ? N_("Choose up to four apps to record on separate tracks.") : N_("Choose up to fourteen apps to record on separate tracks."));
  const int tracks = std::clamp(static_cast<int>(config["audio_tracks"].as_int(1)), 1, kMaxAudioTracks);
  const bool separate = config["separate_tracks"].as_bool(false);
  if (tracks <= 1 && !separate) return tr("Desktop sound and the enabled microphone are recorded together on one track.");
  return tr("Desktop sound and the enabled microphone are recorded using your saved track layout.");
}

// The visible desktop switch's state explanation, empty while desktop sound is on and unmuted.
inline std::string audio_desktop_state_note(bool enabled, bool muted) {
  if (!enabled && muted)
    return tr("Desktop sound is off and muted: turn on Record desktop sound and unmute it to record the selected output.");
  if (!enabled) return tr("Desktop sound is off: turn on Record desktop sound to record the selected output.");
  if (muted) return tr("Desktop sound is muted: unmute it to record the selected output.");
  return std::string();
}

// devices.list arguments. Only an explicit refresh asks the engine to bypass its device cache.
inline Json audio_devices_request(bool refresh) {
  Json args = Json::object();
  if (refresh) args.set("refresh", Json(true));
  return args;
}

// Why a saved manual app route is inactive, using the engine's one target rule. Empty for an allowed app.
inline std::string audio_saved_app_inactive_reason(const std::string& exe) {
  return audio_target_inactive_reason(exe);
}

// Why a browsed program can never be recorded, empty when it can. The launcher BuffrX.exe is refused too.
inline std::string audio_browse_block_reason(const std::string& path) {
  const std::string name = audio_router_detail::ascii_lower(audio_router_detail::file_name_of(path));
  return audio_target_inactive_reason(name.rfind("buffrx", 0) == 0 ? "buffrx-engine.exe" : name);
}

// The shared picker helper: one row per allowed running program, deduplicated case-insensitively.
// Blocked process targets (Windows audio host, virtual mixers, BuffrX's own processes) never enter it.
inline std::vector<Json> audio_manual_picker_choices(const Json& windows) {
  std::vector<Json> choices;
  std::vector<std::string> seen;
  for (const Json& window : windows.items()) {
    const std::string exe = window["exe"].as_string();
    if (exe.empty() || exe == "unknown") continue;
    const std::string key = audio_router_detail::ascii_lower(exe);
    if (key.rfind("buffrx", 0) == 0 || !audio_target_allowed(exe)) continue;
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
    seen.push_back(key);
    choices.push_back(window);
  }
  return choices;
}

// What the automatic mixer says when it has no row to show. `capturing` is the buffer or a recording: with
// neither, the watcher is off and an empty list means nothing is being looked for, not that nothing plays.
enum class AutoAudioState { idle, waiting, active, unsupported, error };

inline AutoAudioState audio_auto_state(const Json& audio_status, bool capturing) {
  const Json& auto_info = audio_status["auto"];
  if (auto_info["unsupported"].as_bool()) return AutoAudioState::unsupported;
  if (!auto_info["error"].as_string().empty()) return AutoAudioState::error;
  if (!capturing) return AutoAudioState::idle;
  if (!audio_lanes_of(audio_status).items().empty() || !auto_info["sources"].items().empty()) return AutoAudioState::active;
  return AutoAudioState::waiting;
}

// The calm line for that state; empty while there are rows to show.
inline const char* audio_auto_line(AutoAudioState state) {
  switch (state) {
    case AutoAudioState::idle: return tr("Start the buffer or recording to detect app audio.");
    case AutoAudioState::waiting: return tr("Nothing playing");
    case AutoAudioState::unsupported: return tr("App audio cannot be captured on this PC. Desktop sound can be recorded instead.");
    case AutoAudioState::error: return tr("App audio could not start.");
    case AutoAudioState::active: return "";
  }
  return "";
}

// ---------------------------------------------------------------- unified audio source list
// config.audio_sources is one coherent list: outputs, inputs, manual applications, the current game and
// the one automatic application group. Every mutation is addressed by the stable opaque id and writes
// the whole array back with a one-field patch, so unknown keys and every other source survive untouched.

// Backend limits: twelve output/input devices together, four enabled app/game routes, one current
// game and one Automatic applications source. There is no total-entry ceiling: migrated disabled
// app/game entries beyond four stay visible, removable and replaceable.
inline constexpr size_t kAudioSourceDeviceMax = 12;
inline constexpr size_t kAudioSourceMax = kAudioSourceDeviceMax;  // kept name: device bound, not total list size
inline constexpr size_t kAudioSourceManualAppMax = static_cast<size_t>(kMixerActiveManualMax);
inline constexpr int kAudioSourceTrackAutomatic = -1;
inline constexpr int kAudioSourceTrackMixOnly = 0;
inline constexpr int kAudioSourceTrackMin = 2;
inline constexpr int kAudioSourceTrackMax = kMaxAudioTracks;
inline constexpr int kAudioSourceThresholdOff = -60;
inline constexpr int kAudioSourceThresholdMin = -60;
inline constexpr int kAudioSourceThresholdMax = 0;
inline constexpr double kAudioSourceSilenceDb = -60.0;

inline const Json& audio_sources_of(const Json& config) {
  static const Json empty = Json::array();
  return config["audio_sources"].is_array() ? config["audio_sources"] : empty;
}

inline bool audio_source_kind_valid(const std::string& kind) {
  return kind == "output" || kind == "input" || kind == "app" || kind == "game" || kind == "auto";
}

inline bool audio_source_is_device(const std::string& kind) { return kind == "output" || kind == "input"; }

inline std::string audio_source_kind(const Json& source) { return source["kind"].as_string(); }
inline std::string audio_source_id(const Json& source) { return source["id"].as_string(); }
inline std::string audio_source_device_id(const Json& source) { return source["device_id"].as_string(); }
inline bool audio_source_enabled(const Json& source) { return source["enabled"].as_bool(true); }
inline bool audio_source_muted(const Json& source) { return source["muted"].as_bool(false); }
inline bool audio_source_legacy_blocked(const Json& source) { return source["legacy_blocked"].as_bool(false); }

// RNNoise (mic_noise_suppress) is applied to the first input only (mixer_source_is_legacy_device).
inline bool audio_source_is_legacy_mic(const Json& sources, const std::string& id) {
  for (const Json& source : sources.items()) {
    if (audio_source_kind(source) != "input") continue;
    return audio_source_id(source) == id;
  }
  return false;
}

inline double audio_source_volume(const Json& source) {
  const double value = source["volume"].as_double(1.0);
  return std::isfinite(value) ? std::clamp(value, 0.0, 1.0) : 1.0;
}

inline int audio_source_threshold_db(const Json& source) {
  const int value = static_cast<int>(source["threshold_db"].as_int(kAudioSourceThresholdOff));
  return std::clamp(value, kAudioSourceThresholdMin, kAudioSourceThresholdMax);
}

inline int audio_source_track(const Json& source) {
  const int value = static_cast<int>(source["track"].as_int(kAudioSourceTrackAutomatic));
  return value == kAudioSourceTrackAutomatic || value == kAudioSourceTrackMixOnly ||
                 (value >= kAudioSourceTrackMin && value <= kAudioSourceTrackMax)
             ? value
             : kAudioSourceTrackAutomatic;
}

// The name as it is saved, in English in every language (the file and the protocol keep it).
inline std::string audio_source_default_english(const std::string& kind, const std::string& exe) {
  if (kind == "desktop") return N_("Sound");
  if (kind == "output") return N_("Output device");
  if (kind == "input") return N_("Microphone");
  if (kind == "game") return N_("Current game");
  if (kind == "auto") return N_("Automatic applications");
  if (kind == "app") {
    std::string name = audio_router_detail::file_name_of(exe);
    const std::string lower = audio_router_detail::ascii_lower(name);
    if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".exe") == 0) name.resize(name.size() - 4);
    return name.empty() ? N_("Application") : name;
  }
  return N_("Audio source");
}

inline std::string audio_source_display_name(const Json& source) {
  const std::string name = source["name"].as_string(), kind = audio_source_kind(source);
  const std::string plain = audio_source_default_english(kind, source["exe"].as_string());
  // The Desktop group is shown as Sound. The saved name stays "Desktop" (the file and the protocol keep it); a name
  // the person typed themselves is theirs and is never replaced.
  if (!name.empty() && name != plain && !(name == "Desktop" && kind == "desktop")) return name;
  return kind == "app" && !source["exe"].as_string().empty() ? plain : tr(plain);
}

// The panel shows one microphone and one Sound fader; the rest of that kind (a second mic, a second headset) are the
// "extras": counted under the fader, listed in its device box, and run from Settings.
struct AudioExtraSource {
  std::string id, name;
  bool enabled = false;
};
inline std::vector<AudioExtraSource> audio_extra_sources(const Json& sources, const std::string& shown_id,
                                                         const std::string& kind) {
  std::vector<AudioExtraSource> out;
  for (const Json& source : sources.items()) {
    if (audio_source_kind(source) != kind || audio_source_id(source) == shown_id) continue;
    out.push_back({audio_source_id(source), audio_source_display_name(source), audio_source_enabled(source)});
  }
  return out;
}
// "+2" (the extras that are on), or "+0" when they exist but are all off; empty when there are none.
// Past this many devices on at once a soft note says so; the hard limit (kAudioSourceDeviceMax) still stops adding.
constexpr size_t kAudioSoftLimit = 6;
inline std::string audio_many_note(const Json& sources) {
  size_t on = 0;
  for (const Json& source : sources.items()) {
    const std::string kind = audio_source_kind(source);
    if ((kind == "input" || kind == "output" || kind == "desktop") && audio_source_enabled(source)) ++on;
  }
  if (on < kAudioSoftLimit) return std::string();
  return trn("{n} device is on at once. Turn off the ones you do not need.", "{n} devices are on at once. Turn off the ones you do not need.", static_cast<int64_t>(on));
}

inline std::string audio_extra_badge(const std::vector<AudioExtraSource>& extras) {
  if (extras.empty()) return std::string();
  size_t on = 0;
  for (const AudioExtraSource& extra : extras) on += extra.enabled ? 1 : 0;
  return "+" + std::to_string(on);
}

// Settings has the room to say what the group is: everything the computer plays, apps mixed in.
inline std::string audio_source_settings_name(const Json& source) {
  const std::string name = audio_source_display_name(source);
  return audio_source_kind(source) == "desktop" && name == "Sound" ? std::string(tr("Desktop sounds")) : name;
}

inline std::string audio_source_kind_label(const std::string& kind) {
  if (kind == "desktop") return tr("Sound");
  if (kind == "output") return tr("Output device");
  if (kind == "input") return tr("Input device");
  if (kind == "app") return tr("Application");
  if (kind == "game") return tr("Current game");
  if (kind == "auto") return tr("Automatic applications");
  return tr("Audio source");
}

inline std::vector<std::string> audio_source_menu_kinds() {
  return {"output", "input", "app", "game", "auto"};
}

// Opaque, never derived from a device, window title, executable or display name: "src-<n>", choosing one
// past the highest existing source number so removing a source does not hand its ID to another.
inline std::string audio_source_mint_id(const Json& sources) {
  uint64_t highest = 0;
  for (const Json& source : sources.items()) {
    const std::string id = audio_source_id(source);
    if (id.rfind("src-", 0) != 0 || id.size() == 4) continue;
    bool digits = true;
    uint64_t value = 0;
    for (size_t i = 4; i < id.size(); ++i) {
      const char c = id[i];
      if (c < '0' || c > '9') {
        digits = false;
        break;
      }
      if (value <= 100000000000ULL) value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    if (digits && value > highest) highest = value;
  }
  return "src-" + std::to_string(highest + 1);
}

inline size_t audio_sources_index_of(const Json& sources, const std::string& id) {
  const std::vector<Json>& items = sources.items();
  for (size_t i = 0; i < items.size(); ++i) {
    if (audio_source_id(items[i]) == id) return i;
  }
  return items.size();
}

inline bool audio_sources_has_kind(const Json& sources, const std::string& kind) {
  for (const Json& source : sources.items()) {
    if (audio_source_kind(source) == kind) return true;
  }
  return false;
}

// The order sources are drawn in: microphones first, then everything else, each in its saved order.
inline std::vector<const Json*> audio_sources_voice_first(const Json& sources) {
  std::vector<const Json*> out;
  for (const Json& source : sources.items())
    if (audio_source_kind(source) == "input") out.push_back(&source);
  for (const Json& source : sources.items())
    if (audio_source_kind(source) != "input") out.push_back(&source);
  return out;
}

inline bool audio_sources_has_enabled_output(const Json& sources) {
  for (const Json& source : sources.items()) {
    if (audio_source_kind(source) == "output" && audio_source_enabled(source)) return true;
  }
  return false;
}

inline size_t audio_source_device_count(const Json& sources) {
  size_t count = 0;
  for (const Json& source : sources.items()) {
    if (audio_source_is_device(audio_source_kind(source))) ++count;
  }
  return count;
}

inline std::string audio_source_endpoint_key(const std::string& device_id) {
  size_t first = 0;
  while (first < device_id.size() && std::isspace(static_cast<unsigned char>(device_id[first]))) ++first;
  size_t last = device_id.size();
  while (last > first && std::isspace(static_cast<unsigned char>(device_id[last - 1]))) --last;
  const std::string key = audio_router_detail::ascii_lower(device_id.substr(first, last - first));
  return key.empty() || key == "default" ? std::string("default") : key;
}

inline bool audio_source_has_endpoint(const Json& sources, const std::string& kind, const std::string& device_id,
                                      const std::string& ignore_id = std::string()) {
  if (!audio_source_is_device(kind)) return false;
  const std::string key = audio_source_endpoint_key(device_id);
  for (const Json& source : sources.items()) {
    if (audio_source_kind(source) != kind) continue;
    if (!ignore_id.empty() && audio_source_id(source) == ignore_id) continue;
    if (audio_source_endpoint_key(audio_source_device_id(source)) == key) return true;
  }
  return false;
}

inline bool audio_source_has_program(const Json& sources, const std::string& exe,
                                     const std::string& ignore_id = std::string()) {
  const std::string key = bx::audio_exe_key(exe);
  if (key.empty()) return false;
  for (const Json& source : sources.items()) {
    if (audio_source_kind(source) != "app") continue;
    if (!ignore_id.empty() && audio_source_id(source) == ignore_id) continue;
    if (bx::audio_exe_key(source["exe"].as_string()) == key) return true;
  }
  return false;
}

inline std::string audio_source_device_duplicate_reason(const Json& sources, const std::string& kind,
                                                        const std::string& device_id,
                                                        const std::string& ignore_id = std::string()) {
  if (!audio_source_has_endpoint(sources, kind, device_id, ignore_id)) return std::string();
  return kind == "output" ? tr("Each output device can be selected once.") : tr("Each input device can be selected once.");
}

inline std::string audio_source_program_duplicate_reason(const Json& sources, const std::string& exe,
                                                         const std::string& ignore_id = std::string()) {
  if (!audio_source_has_program(sources, exe, ignore_id)) return std::string();
  return tr("Each program can be routed once.");
}

inline std::string audio_source_legacy_blocked_reason(const Json& source) {
  const std::string target = audio_target_inactive_reason(source["exe"].as_string());
  const std::string lead = target.empty() ? tr("Blocked legacy route.") : trf("Blocked legacy route: {target}", {{"target", target}});
  return lead + " " + tr("It stays off and cannot be enabled; remove it or choose another application.");
}

inline size_t audio_source_manual_active(const Json& sources) {
  size_t active = 0;
  for (const Json& source : sources.items()) {
    const std::string kind = audio_source_kind(source);
    if ((kind == "app" || kind == "game") && audio_source_enabled(source)) ++active;
  }
  return active;
}

inline std::string audio_source_add_block_reason(const Json& sources, const std::string& kind) {
  if (!audio_source_kind_valid(kind)) return tr("Choose a source type.");
  if (audio_source_is_device(kind) && audio_source_device_count(sources) >= kAudioSourceDeviceMax)
    return tr("Twelve output and input devices can be selected at most. Remove one first.");
  if ((kind == "app" || kind == "game") && audio_source_manual_active(sources) >= kAudioSourceManualAppMax)
    return tr(kAudioRouteLimitText);
  if (kind == "game" && audio_sources_has_kind(sources, "game"))
    return tr("Only one Current game source can be selected.");
  if (kind == "auto" && audio_sources_has_kind(sources, "auto"))
    return tr("Only one Automatic applications source can be added.");
  return std::string();
}

inline std::string audio_source_add_block_reason(const Json& sources, const std::string& kind,
                                                 const std::string& identity) {
  const std::string base = audio_source_add_block_reason(sources, kind);
  if (!base.empty()) return base;
  if (audio_source_is_device(kind)) return audio_source_device_duplicate_reason(sources, kind, identity);
  if (kind == "app") {
    if (identity.empty()) return tr("Each application source needs an executable.");
    if (!audio_target_allowed(identity)) {
      const std::string reason = audio_target_inactive_reason(identity);
      return reason.empty() ? tr("This process cannot be captured safely.") : reason;
    }
    return audio_source_program_duplicate_reason(sources, identity);
  }
  return std::string();
}

inline bool audio_sources_any_addable(const Json& sources) {
  for (const std::string& kind : audio_source_menu_kinds()) {
    if (audio_source_add_block_reason(sources, kind).empty()) return true;
  }
  return false;
}

inline std::string audio_source_enable_block_reason(const Json& sources, const std::string& id) {
  const size_t at = audio_sources_index_of(sources, id);
  if (at >= sources.items().size()) return std::string();
  const Json& source = sources.items()[at];
  if (audio_source_enabled(source)) return std::string();
  if (audio_source_legacy_blocked(source)) return audio_source_legacy_blocked_reason(source);
  const std::string kind = audio_source_kind(source);
  if (kind == "desktop") return std::string();  // the one Desktop group cannot be removed and can always be turned on
  if (!audio_source_kind_valid(kind)) return tr("This source type is not supported.");
  if (audio_source_is_device(kind)) {
    if (audio_source_device_count(sources) > kAudioSourceDeviceMax)
      return tr("Twelve output and input devices can be selected at most. Remove one first.");
    const std::string duplicate = audio_source_device_duplicate_reason(sources, kind, audio_source_device_id(source), id);
    if (!duplicate.empty()) return duplicate;
  } else if (kind == "app") {
    const std::string exe = source["exe"].as_string();
    if (exe.empty()) return tr("Choose an application for this source first.");
    if (!audio_target_allowed(exe)) {
      const std::string reason = audio_target_inactive_reason(exe);
      return reason.empty() ? tr("This process cannot be captured safely.") : reason;
    }
    const std::string duplicate = audio_source_program_duplicate_reason(sources, exe, id);
    if (!duplicate.empty()) return duplicate;
  } else if (kind == "game") {
    for (const Json& other : sources.items()) {
      if (audio_source_id(other) != id && audio_source_kind(other) == "game")
        return tr("Only one Current game source can be selected.");
    }
    const std::string exe = source["exe"].as_string();
    if (!exe.empty() && !audio_target_allowed(exe)) {
      const std::string reason = audio_target_inactive_reason(exe);
      return reason.empty() ? tr("This process cannot be captured safely.") : reason;
    }
  } else if (kind == "auto") {
    for (const Json& other : sources.items()) {
      if (audio_source_id(other) != id && audio_source_kind(other) == "auto")
        return tr("Only one Automatic applications source can be selected.");
    }
  }
  if ((kind == "app" || kind == "game") && audio_source_manual_active(sources) >= kAudioSourceManualAppMax)
    return tr(kAudioRouteLimitText);
  return std::string();
}

// A source's shape or capture device is structural, like the old app slots and output picker; live gain,
// mute, threshold and naming stay available while a recording runs.
inline std::string audio_sources_change_block_reason(const Json& status, bool connected) {
  if (status["recording"].as_bool()) return tr("Stop the recording first: changing audio sources rebuilds the encoder.");
  if (status["recording_pending"].as_bool(false)) return tr("Wait for the recording to start before changing audio sources.");
  if (status["rebuilding"].as_bool(false)) return tr("Wait for the encoder to finish rebuilding.");
  if (!connected) return tr("Connect to the engine to change audio sources.");
  return std::string();
}

inline Json audio_source_entry_with_defaults(const char* kind, const std::string& id, const std::string& name,
                                             const std::string& device_id, const std::string& exe,
                                             const std::string& window) {
  Json entry = Json::object();
  entry.set("id", Json(id));
  entry.set("kind", Json(kind));
  entry.set("device_id", Json(device_id));
  entry.set("exe", Json(exe));
  entry.set("window", Json(window));
  const std::string label = name.empty() ? audio_source_default_english(kind, exe) : name;
  entry.set("name", Json(label));
  entry.set("enabled", Json(true));
  entry.set("muted", Json(false));
  entry.set("volume", Json(1.0));
  entry.set("threshold_db", Json(kAudioSourceThresholdOff));
  entry.set("track", Json(kAudioSourceTrackAutomatic));
  return entry;
}

inline Json audio_source_make_output(const std::string& id, const std::string& device_id, const std::string& name) {
  return audio_source_entry_with_defaults("output", id, name, device_id, std::string(), std::string());
}

inline Json audio_source_make_input(const std::string& id, const std::string& device_id, const std::string& name) {
  return audio_source_entry_with_defaults("input", id, name, device_id, std::string(), std::string());
}

inline Json audio_source_make_app(const std::string& id, const Json& window) {
  const std::string exe = window["exe"].as_string();
  const std::string name = window["name"].as_string();
  return audio_source_entry_with_defaults("app", id, name, std::string(), exe, window["id"].as_string());
}

inline Json audio_source_make_game(const std::string& id) {
  return audio_source_entry_with_defaults("game", id, "Current game", std::string(), std::string(), std::string());
}

inline Json audio_source_make_auto(const std::string& id) {
  return audio_source_entry_with_defaults("auto", id, "Automatic applications", std::string(), std::string(), std::string());
}

inline Json audio_sources_with_entry(const Json& sources, const Json& entry,
                                     size_t limit = static_cast<size_t>(-1)) {
  Json out = Json::array();
  for (const Json& item : sources.items()) out.push(item);
  if (out.items().size() >= limit) return out;
  const std::string id = audio_source_id(entry);
  if (id.empty() || audio_sources_index_of(out, id) < out.items().size()) return out;
  out.push(entry);
  return out;
}

inline Json audio_sources_with_fields(const Json& sources, const std::string& id, const Json& fields) {
  Json out = Json::array();
  for (const Json& item : sources.items()) {
    Json entry = item;
    if (audio_source_id(item) == id) {
      for (const auto& field : fields.fields()) entry.set(field.first, field.second);
    }
    out.push(entry);
  }
  return out;
}

inline Json audio_sources_with_field(const Json& sources, const std::string& id, const char* key, Json value) {
  Json fields = Json::object();
  fields.set(key, std::move(value));
  return audio_sources_with_fields(sources, id, fields);
}

inline Json audio_sources_without(const Json& sources, const std::string& id) {
  Json out = Json::array();
  for (const Json& item : sources.items()) {
    if (audio_source_id(item) != id) out.push(item);
  }
  return out;
}

inline Json audio_sources_patch(const Json& list) {
  Json patch = Json::object();
  patch.set("audio_sources", list);
  return patch;
}

// The input picker mirrors audio_output_choices: exact endpoint IDs, stable duplicate-name ordinals,
// readable raw/unnamed labels, Windows default first, and a disconnected saved endpoint shown but unavailable
// as a new target. Process-target rules are never applied to endpoint names.
inline constexpr const char* kAudioInputChoose = N_("Choose input device");
inline constexpr const char* kAudioInputUnnamed = N_("Input device");

inline AudioOutputList audio_input_choices(const Json& devices, const std::string& current_device,
                                           bool choose_placeholder = false) {
  AudioOutputList out;
  const auto add = [&out](std::string id, std::string label, bool unavailable) {
    out.ids.push_back(std::move(id));
    out.labels.push_back(std::move(label));
    out.unavailable.push_back(unavailable);
  };
  if (choose_placeholder) add(std::string(), tr(kAudioInputChoose), false);
  add("default", tr(kSystemDefaultDevice), false);
  std::vector<std::string> named_ids;
  std::vector<std::string> named_labels;
  std::map<std::string, int> label_total;
  for (const Json& device : devices["inputs"].items()) {
    const std::string id = device["id"].as_string();
    if (id.empty()) continue;
    const std::string lower_id = audio_router_detail::ascii_lower(id);
    if (device["default"].as_bool(false) || lower_id == "default") continue;
    if (std::find(named_ids.begin(), named_ids.end(), id) != named_ids.end()) continue;
    const std::string raw_name = device["name"].as_string();
    const std::string base = raw_name.empty() || raw_name == id ? std::string(tr(kAudioInputUnnamed)) : raw_name;
    named_ids.push_back(id);
    named_labels.push_back(base);
    ++label_total[base];
  }
  std::map<std::string, int> label_seen;
  for (size_t i = 0; i < named_ids.size(); ++i) {
    const std::string& base = named_labels[i];
    std::string label = base;
    if (label_total[base] > 1) label += " (" + std::to_string(++label_seen[base]) + ")";
    add(named_ids[i], label, false);
  }
  const std::string saved = current_device.empty() ? std::string("default") : current_device;
  const auto first_choice = out.ids.begin() + (choose_placeholder ? 1 : 0);
  const auto found = std::find(first_choice, out.ids.end(), saved);
  if (found == out.ids.end()) {
    add(saved, tr(kAudioOutputDisconnected), true);
    if (!choose_placeholder) out.selected = static_cast<int>(out.ids.size() - 1);
  } else if (!choose_placeholder) {
    out.selected = static_cast<int>(found - out.ids.begin());
  }
  return out;
}

// Windows names a device "Microphone (Audio Array AM-C47 Device)" or "SteelSeries Sonar - Microphone (SteelSeries Sonar
// Virtual Audio Device)": the part in brackets is the driver, which a small card does not need. A generic front name
// ("Microphone", "Speakers") says nothing, so for those the bracket is the name.
inline std::string audio_device_short(const std::string& name) {
  const size_t open = name.rfind(" (");
  if (open == std::string::npos || open == 0 || name.size() < open + 4 || name.back() != ')') return name;
  const std::string front = name.substr(0, open);
  if (front == "Microphone" || front == "Speakers" || front == "Headphones" || front == "Headset")
    return name.substr(open + 2, name.size() - open - 3);
  return front;
}

// The badge hover: the others that are recording, by short name.
inline std::string audio_extra_hint(const std::vector<AudioExtraSource>& extras, const std::string& note = std::string()) {
  std::string out = tr("Also recording");
  size_t on = 0;
  for (const AudioExtraSource& extra : extras) {
    if (!extra.enabled) continue;
    out += "\n" + audio_device_short(extra.name);
    ++on;
  }
  if (on == 0) out += std::string("\n") + tr("Nothing else");
  if (!note.empty()) out += "\n" + note;
  return out + "\n" + tr("Press to manage");
}

// What a strip says about the device it records. The chip is short ("Default" or the device's own name, "Not
// connected" for an unplugged one); the hover line names it too ("Default: <the device it is now>").
inline std::string audio_device_chip_label(const Json& devices, bool is_input, const std::string& id) {
  if (id.empty() || id == "default") return tr("Default");
  const AudioOutputList list = is_input ? audio_input_choices(devices, id) : audio_output_choices(devices, id);
  if (list.selected < 0 || static_cast<size_t>(list.selected) >= list.ids.size() || list.unavailable[list.selected])
    return tr("Not connected");
  return audio_device_short(list.labels[list.selected]);
}

inline std::string audio_device_line(const Json& devices, bool is_input, const std::string& id) {
  if (id.empty() || id == "default") {
    const std::string now = audio_router_detail::ascii_lower(devices[is_input ? "default_input_id" : "default_output_id"].as_string());
    for (const Json& device : devices[is_input ? "inputs" : "outputs"].items()) {
      const std::string name = device["name"].as_string();
      if (!now.empty() && audio_router_detail::ascii_lower(device["id"].as_string()) == now && !name.empty())
        return trf("Default: {name}", {{"name", audio_device_short(name)}});
    }
    return tr(kSystemDefaultDevice);
  }
  return audio_device_chip_label(devices, is_input, id);
}

// Live source states and wording. status.audio.source_states is keyed by the opaque source ID; the actual
// track is 0 for a shared/mix-only capture or 2..kMaxAudioTracks for an isolated track.
enum class SourceState { off, muted, waiting, failed, recording, ready };

struct AudioSourceState {
  std::string id;
  double level_db = kAudioSourceSilenceDb;
  std::string state;
  std::string warning;  // every note, routing included: shown only where routing is chosen
  std::string problem;  // a fault the person must act on: the one thing a source line shows beside its state
  int track = 0;
};

inline bool audio_source_state_valid(const std::string& state) {
  return state == "off" || state == "muted" || state == "waiting" || state == "failed" || state == "recording" ||
         state == "ready";
}

inline SourceState audio_source_state_kind(const std::string& state) {
  if (state == "off") return SourceState::off;
  if (state == "muted") return SourceState::muted;
  if (state == "failed") return SourceState::failed;
  if (state == "recording") return SourceState::recording;
  if (state == "ready") return SourceState::ready;
  return SourceState::waiting;
}

inline const char* audio_source_state_label(SourceState state) {
  switch (state) {
    case SourceState::off: return tr("Off");
    case SourceState::muted: return tr("Muted");
    case SourceState::waiting: return tr("Waiting");
    case SourceState::failed: return tr("Failed");
    case SourceState::recording: return tr_as("Recording", N_("Recording now"));
    case SourceState::ready: return tr("Ready");
  }
  return "";
}

inline AudioSourceState audio_source_state_of(const Json& audio_status, const std::string& id) {
  AudioSourceState out;
  out.id = id;
  for (const Json& entry : audio_status["source_states"].items()) {
    if (entry["id"].as_string() != id) continue;
    const double level = entry["level_db"].as_double(kAudioSourceSilenceDb);
    out.level_db = std::isfinite(level) ? level : kAudioSourceSilenceDb;
    const std::string reported = entry["state"].as_string();
    out.state = audio_source_state_valid(reported) ? reported : std::string();
    out.warning = entry["warning"].as_string();
    out.problem = entry["problem"].as_string();
    const int track = static_cast<int>(entry["track"].as_int(0));
    out.track = track >= kAudioSourceTrackMin && track <= kAudioSourceTrackMax ? track : 0;
    break;
  }
  return out;
}

inline AudioSourceState audio_source_state_for(const Json& audio_status, const Json& source) {
  AudioSourceState out = audio_source_state_of(audio_status, audio_source_id(source));
  if (!audio_source_state_valid(out.state)) {
    out.state = !audio_source_enabled(source) ? "off" : audio_source_muted(source) ? "muted" : "waiting";
  } else if (!audio_source_enabled(source) && out.state != "off") {
    // Switched off a moment ago: the status still says what it was doing, the saved choice is the truth.
    out.state = "off";
    out.problem.clear();
    out.warning.clear();
  }
  if (audio_source_legacy_blocked(source)) {
    out.state = "off";
    if (out.warning.empty()) out.warning = audio_source_legacy_blocked_reason(source);
    if (out.problem.empty()) out.problem = audio_source_legacy_blocked_reason(source);
  }
  return out;
}

// Something is wrong with this source and the person can do something about it.
inline bool audio_source_needs_attention(const AudioSourceState& state) {
  return state.state == "failed" || !state.problem.empty();
}

// The line under a source's name: its state, and a fault only when there is one. Tracks and routing notes
// live in Advanced, where routing is chosen.
inline std::string audio_source_state_line(const AudioSourceState& state) {
  std::string out = audio_source_state_label(audio_source_state_kind(state.state));
  if (!state.problem.empty()) out += " \xC2\xB7 " + state.problem;
  return out;
}

// dBFS to the 0..1 amplitude the cell meters draw: -60 dB and below (and anything non-finite) is silent.
inline float audio_source_level_from_db(double level_db) {
  if (!std::isfinite(level_db) || level_db <= kAudioSourceSilenceDb) return 0.0f;
  const double magnitude = std::pow(10.0, std::min(level_db, 0.0) / 20.0);
  return static_cast<float>(std::clamp(magnitude, 0.0, 1.0));
}

inline std::string audio_source_track_status(int track) {
  return track >= kAudioSourceTrackMin && track <= kAudioSourceTrackMax ? trf("Track {n}", {{"n", std::to_string(track)}})
                                                                         : tr("Shared track");
}

// A microphone's boost: the steps the dropdown offers, in dB (0 is off). A stored value between steps (a hand-edited
// file) reads as its own entry, so the dropdown never claims a boost the engine is not applying.
inline int audio_source_gain_db(const Json& source) {
  return std::clamp(static_cast<int>(source["gain_db"].as_int(0)), -12, 20);
}
inline bool audio_source_mono(const Json& source) { return source["mono"].as_bool(false); }
inline std::vector<int> audio_gain_steps(int current) {
  std::vector<int> steps = {0, 3, 6, 9, 12, 15, 18};
  if (std::find(steps.begin(), steps.end(), current) == steps.end()) steps.push_back(current);
  return steps;
}
// Words, not decibels: a person picks "more" or "less", the engine gets the dB.
inline std::string audio_gain_text(int gain_db) {
  static const char* const words[] = {N_("Off"), N_("Slight"), N_("Low"), N_("Medium"), N_("High"), N_("Higher"), N_("Max")};
  return gain_db >= 0 && gain_db <= 18 && gain_db % 3 == 0 ? tr(words[gain_db / 3]) : tr("Custom");
}

// The background-noise cut as the person sees it: eight steps, no decibels. A stored value between the steps (a
// hand-edited file) reads as "Custom", so the box never claims a step the engine is not applying.
inline std::vector<int> audio_noise_steps(int current) {
  std::vector<int> steps = {-60, -54, -48, -43, -38, -33, -28, -22};
  if (current <= kAudioSourceThresholdOff) return steps;
  if (std::find(steps.begin(), steps.end(), current) == steps.end()) steps.push_back(current);
  return steps;
}
inline std::string audio_noise_text(int threshold_db) {
  static const std::pair<int, const char*> words[] = {{-54, N_("Very low")}, {-48, N_("Low")},       {-43, N_("Low-mid")},
                                                      {-38, N_("Medium")},   {-33, N_("Mid-high")}, {-28, N_("High")},
                                                      {-22, N_("Very high")}};
  if (threshold_db <= kAudioSourceThresholdOff) return tr("Off");
  for (const auto& word : words)
    if (word.first == threshold_db) return tr(word.second);
  return tr("Custom");
}

inline std::string audio_source_threshold_text(int threshold_db) {
  const int value = std::clamp(threshold_db, kAudioSourceThresholdMin, kAudioSourceThresholdMax);
  return value <= kAudioSourceThresholdOff ? tr("Off") : trf("{n} dB", {{"n", std::to_string(value)}});
}

inline std::vector<std::string> audio_source_routing_choices() {
  std::vector<std::string> out{tr("Automatic"), tr("Mix only")};
  for (int track = kAudioSourceTrackMin; track <= kAudioSourceTrackMax; ++track) out.push_back(trf("Track {n}", {{"n", std::to_string(track)}}));
  return out;
}

inline std::vector<int> audio_source_routing_values() {
  std::vector<int> out{-1, 0};
  for (int track = kAudioSourceTrackMin; track <= kAudioSourceTrackMax; ++track) out.push_back(track);
  return out;
}

inline int audio_source_track_index(int track) {
  if (track == kAudioSourceTrackMixOnly) return 1;
  if (track >= kAudioSourceTrackMin && track <= kAudioSourceTrackMax) return track;
  return 0;
}

inline int audio_source_track_value(int index) {
  if (index == 1) return kAudioSourceTrackMixOnly;
  if (index >= kAudioSourceTrackMin && index <= kAudioSourceTrackMax) return index;
  return kAudioSourceTrackAutomatic;
}

inline bool audio_source_routing_supported(const Json& source) {
  return audio_source_kind(source) != "auto";
}

inline std::string audio_source_mix_only_block_reason(const Json& sources, const Json& source) {
  const std::string kind = audio_source_kind(source);
  if (kind != "app" && kind != "game") return std::string();
  if (!audio_sources_has_enabled_output(sources)) return std::string();
  return tr("Mix only is unavailable while an output device is enabled: this route would be inactive. "
         "Choose Automatic or an isolated track, or turn off the output device.");
}

inline std::vector<bool> audio_source_routing_unavailable(const Json& sources, const Json& source) {
  std::vector<bool> unavailable(audio_source_routing_values().size(), false);
  if (!audio_source_routing_supported(source)) {
    std::fill(unavailable.begin(), unavailable.end(), true);
    return unavailable;
  }
  if (!audio_source_mix_only_block_reason(sources, source).empty()) {
    unavailable[static_cast<size_t>(audio_source_track_index(kAudioSourceTrackMixOnly))] = true;
  }
  return unavailable;
}

inline std::string audio_source_routing_line(const Json& source, const AudioSourceState& state,
                                             bool output_enabled) {
  const std::string kind = audio_source_kind(source);
  const int wanted = audio_source_track(source);
  const int actual = state.track;
  const bool actual_isolated = actual >= kAudioSourceTrackMin && actual <= kAudioSourceTrackMax;
  const bool program = kind == "app" || kind == "game";
  const std::string app_word = kind == "game" ? tr("this game") : tr("this app");

  if (kind == "auto") {
    std::string out =
        tr("Automatic applications: 4 dynamic lanes (tracks 3-6) are managed automatically, so this source has "
        "no fixed track assignment.");
    if (!audio_source_enabled(source)) return out + " " + tr("This source is off.");
    if (output_enabled) {
      out += std::string(" ") +
             tr("While an output device is enabled, its lanes are kept out of the combined track. The output may "
                "still play those apps; program mute or exclusion cannot remove them from the endpoint.");
    }
    return out;
  }
  if (audio_source_legacy_blocked(source)) {
    return tr("Blocked legacy route: it cannot be enabled; remove it or choose another application.");
  }
  if (!audio_source_enabled(source)) {
    if (wanted == kAudioSourceTrackMixOnly) {
      if (program && output_enabled) {
        return trf("Mix only: inactive while an output device is enabled. Choose Automatic or an isolated track, or turn off the output. The output may still play {app}.", {{"app", app_word}});
      }
      return tr("Mix only: recorded only in the main mix (track 1) when this source is on.");
    }
    if (wanted == kAudioSourceTrackAutomatic) {
      return trf("Automatic: chooses the track; currently {track}.", {{"track", audio_source_track_status(actual)}});
    }
    if (actual_isolated && actual != wanted) {
      return trf("Track {n} requested; currently Track {now}.", {{"n", std::to_string(wanted)}, {"now", std::to_string(actual)}});
    }
    return trf("Track {n}: chosen for this source's own track when it is turned on.", {{"n", std::to_string(wanted)}});
  }
  if (wanted == kAudioSourceTrackMixOnly) {
    if (program && output_enabled) {
      return trf("Mix only: inactive while an output device is enabled. Choose Automatic or an isolated track, or turn off the output. The output may still play {app}; program mute or exclusion cannot remove it from the endpoint.", {{"app", app_word}});
    }
    return tr("Mix only: recorded only in the main mix (track 1), with no separate track.");
  }
  if (wanted == kAudioSourceTrackAutomatic) {
    std::string out = trf("Automatic: chooses the track; currently {track}.", {{"track", audio_source_track_status(actual)}});
    if (program && output_enabled) {
      if (actual_isolated) {
        out += " " + trf("Recorded on Track {n}; this route is kept out of the combined track while an output device is enabled. The output may still play {app}; program mute or exclusion cannot remove it from the endpoint.", {{"n", std::to_string(actual)}, {"app", app_word}});
      } else {
        out += " " + trf("This route is inactive or not isolated while an output device is enabled. The output may still play {app}; program mute or exclusion cannot remove it from the endpoint.", {{"app", app_word}});
      }
    } else if (program && actual_isolated) {
      out += " " + trf("Recorded on Track {n} and in the main mix.", {{"n", std::to_string(actual)}});
    }
    return out;
  }
  if (wanted >= kAudioSourceTrackMin && wanted <= kAudioSourceTrackMax) {
    if (actual_isolated) {
      std::string out = actual == wanted ? trf("Track {n}:", {{"n", std::to_string(wanted)}})
                                         : trf("Track {n} requested; currently Track {now}.", {{"n", std::to_string(wanted)}, {"now", std::to_string(actual)}});
      out += " ";
      if (program && output_enabled) {
        const std::string track_name = trf("Track {n}", {{"n", std::to_string(actual)}});
        out += trf("Recorded on {track} only; this route is kept out of the combined track while an output device is enabled. The output may still play {app}; program mute or exclusion cannot remove it from the endpoint.", {{"track", track_name}, {"app", app_word}});
      } else {
        out += tr("Recorded on its own track and in the main mix.");
      }
      return out;
    }
    if (program && output_enabled) {
      return trf("Track {n} requested; currently {track}. This route is inactive or not isolated while an output device is enabled; choose a free isolated track or turn off the output. The output may still play {app}.", {{"n", std::to_string(wanted)}, {"track", audio_source_track_status(actual)}, {"app", app_word}});
    }
    return trf("Track {n} requested; currently {track}.", {{"n", std::to_string(wanted)}, {"track", audio_source_track_status(actual)}});
  }
  return tr("Mix only: recorded only in the main mix (track 1), with no separate track.");
}

inline std::string audio_source_routing_line(const Json& source, const AudioSourceState& state,
                                             const Json& sources) {
  return audio_source_routing_line(source, state, audio_sources_has_enabled_output(sources));
}

inline std::string audio_source_routing_line(const Json& source, const AudioSourceState& state) {
  return audio_source_routing_line(source, state, false);
}

// The one sentence above the routing choices.
inline std::string audio_tracks_note() {
  return trf("Track 1 is the full mix. Tracks 2-{n} keep a source on its own, so the editor can change it separately.", {{"n", std::to_string(kMaxAudioTracks)}});
}

// ---- the diagram of how the six tracks are shared out (panel pane and Settings, ui_audio_diagram.cpp)
// Left: who is recorded, in one group per track (2 microphones, 3 Sound, 4 game or a device, 5 one app or a device).
// Right: the six tracks with what each holds. Built from the same rows and sources the panel lists, so it cannot
// disagree with them.
struct AudioDiagramMember {
  std::string key, name, exe;
  bool closed = false;       // an app that is not open now
  bool to_own = false;       // a press gives it the own track (Sound apps)
  bool to_sound = false;     // a press puts it back into Sound (the own-track app)
  bool game = false;
};
struct AudioDiagramGroup {
  int track = 0;
  std::vector<AudioDiagramMember> members;
};
struct AudioDiagramTrack {
  int n = 0;
  std::string title, tag;
  int tone = 0;  // 0 plain, 1 full (amber), 2 free or open (accent)
};
struct AudioDiagram {
  std::vector<AudioDiagramGroup> groups;  // tracks 2..5, then 6 and up only when something sits there
  AudioDiagramTrack tracks[kMaxAudioTracks];
  int used = 0;                           // tracks carrying something: the mix and the backup always count
  AudioDiagramGroup* group(int track) {
    for (AudioDiagramGroup& g : groups)
      if (g.track == track) return &g;
    return nullptr;
  }
  const AudioDiagramGroup* group(int track) const {
    for (const AudioDiagramGroup& g : groups)
      if (g.track == track) return &g;
    return nullptr;
  }
};

inline AudioDiagram audio_diagram_model(const Json& audio_status, const Json& prefs, const Json& sources) {
  AudioDiagram out;
  for (int track = 2; track <= 5; ++track) out.groups.push_back({track, {}});
  const auto group_for = [&out](int track) -> AudioDiagramGroup& {
    if (AudioDiagramGroup* found = out.group(track)) return *found;
    out.groups.push_back({track, {}});
    return out.groups.back();
  };
  for (const Json& source : sources.items()) {
    if (!audio_source_enabled(source)) continue;
    const std::string kind = audio_source_kind(source);
    if (kind != "input" && kind != "output" && kind != "desktop") continue;
    const int device_track = static_cast<int>(source["device_track"].as_int(0));
    const int track = device_track >= 4 && device_track <= kMaxAudioTracks ? device_track : kind == "input" ? 2 : 3;
    AudioDiagramMember member;
    member.key = audio_source_id(source);
    member.name = audio_source_settings_name(source);
    group_for(track).members.push_back(std::move(member));
  }
  for (const GroupAppRow& row : audio_group_rows(audio_status, prefs, sources)) {
    AudioDiagramGroup& group = group_for(row.track);
    // A device that sits on the game or app track wins it: the app stays in Sound's list, not here.
    if (row.track != 3 && !group.members.empty()) continue;
    AudioDiagramMember member;
    member.key = row.key;
    member.exe = row.exe;
    member.name = row.name.empty() ? row.key : row.name;
    member.closed = row.state == "closed";
    member.game = row.game;
    member.to_own = row.track == 3 && row.capturable;
    member.to_sound = row.track == 5 || row.track > 6;
    group.members.push_back(std::move(member));
  }
  std::sort(out.groups.begin(), out.groups.end(),
            [](const AudioDiagramGroup& a, const AudioDiagramGroup& b) { return a.track < b.track; });
  const auto count = [&out](int track) {
    const AudioDiagramGroup* g = out.group(track);
    return g ? g->members.size() : size_t(0);
  };
  const char* const titles[6] = {tr("Mix"), tr("Mic"), tr("Sound"), tr("Game"), tr("Own track"), tr("Backup")};
  for (int i = 0; i < kMaxAudioTracks; ++i) {
    out.tracks[i].n = i + 1;
    out.tracks[i].title = i < 6 ? titles[i] : tr("Extra");
  }
  out.tracks[0].tag = tr("Everything");
  out.tracks[1].tag = tr("Your voice");
  out.tracks[2].tag = tr("Desktop + apps");
  out.tracks[2].tone = 2;
  for (int track = 4; track <= 6; ++track) {
    AudioDiagramTrack& t = out.tracks[track - 1];
    if (track == 6 && count(6) == 0) {
      t.tag = tr("Safety copy");
    } else if (count(track) > 0) {
      t.tag = track == 4 ? tr("In use") : tr("Taken");
      t.tone = track == 4 ? 0 : 1;
    } else {
      t.tag = tr("Free");
      t.tone = 2;
    }
  }
  out.used = 2 + (count(2) > 0) + (count(3) > 0) + (count(4) > 0) + (count(5) > 0);  // mix and backup, then the rest
  if (count(6) > 0) out.used = std::min(6, out.used);
  for (int track = 7; track <= kMaxAudioTracks; ++track) out.used += count(track) > 0;
  return out;
}

// One app or device assigned to an isolated own-track slot (track 5, and tracks 7..16 on Linux).
struct AudioSeparateSlot {
  int track = 0;
  const AudioDiagramMember* member = nullptr;
  size_t more = 0;  // additional members sharing the same track (rare, e.g. manual overflow)
};

inline std::vector<AudioSeparateSlot> audio_separate_slots(const AudioDiagram& model) {
  std::vector<AudioSeparateSlot> out;
  for (const AudioDiagramGroup& group : model.groups) {
    if ((group.track != 5 && group.track <= 6) || group.members.empty()) continue;
    out.push_back({group.track, &group.members.front(), group.members.size() - 1});
  }
  return out;
}

inline size_t audio_separate_free_slots(size_t used) {
  const size_t cap = static_cast<size_t>(std::max(1, kOwnTrackAppMax));
  return used < cap ? cap - used : 0;
}

// The explanation and track guide shown when "Why only 6?" (Windows) or "How tracks work" (Linux) is pressed.
struct AudioWhyRow {
  std::string name, desc;
};
struct AudioWhy {
  std::string heading;
  std::vector<std::string> reason;  // paragraphs
  std::string callout;              // the consequence for the person
  std::vector<AudioWhyRow> rows;    // roles shown beside the explanation
};
inline AudioWhy audio_why() {
  AudioWhy out;
  out.heading = tr("Why only six tracks?");
  out.reason = {
      tr("This limit comes from the recording engine. BuffrX is built on the same engine as OBS Studio, and it can record at most six audio tracks. OBS has the same six."),
      tr("BuffrX gives each track a job. Track 1 is the full mix, so a clip sounds right in any player. Tracks 2 to 5 keep your mic, apps and game apart, so you can turn each one up, down or off in the editor. Track 6 is a spare copy, used if an app's sound is missed."),
  };
  out.callout = tr("That is why only the game and one app you pick get a track of their own. All your other apps share the Sound track.");
  out.rows = {
      {tr("Mix"), tr("Everything. This is what plays.")},
      {tr("Mic"), tr("Your microphone.")},
      {tr("Sound"), tr("Desktop and other apps.")},
      {tr("Game"), tr("The game you are playing.")},
      {tr("Own track"), tr("One app you pick.")},
      {tr("Backup"), tr("Spare, if app sound is missed.")},
  };
#ifndef _WIN32
  out.heading = tr("How tracks work");
  out.reason = {
      tr("Every clip records a Final Mix so it plays normally in any player, while keeping your mic, game, shared sound and separate apps apart for the editor."),
      tr("A hidden Backup copy sits beside the mix and steps in automatically if an app's audio is ever missed."),
  };
  out.callout = tr("Your game and up to eleven apps you pick each get a track of their own. Everything else shares the Sound track.");
  out.rows = {
      {tr("Final Mix"), tr("Everything combined. Plays everywhere.")},
      {tr("Mic"), tr("Your microphone, always separate.")},
      {tr("Sound"), tr("Desktop and all other apps together.")},
      {tr("Game"), tr("The game you are playing, auto isolated.")},
      {tr("Separate apps"), tr("Up to eleven apps or devices kept apart.")},
      {tr("Backup"), tr("Hidden safety copy of the mix.")},
  };
#endif
  return out;
}

inline size_t audio_mixer_columns(size_t item_count, size_t max_columns) {
  const size_t cap = std::max<size_t>(1, max_columns);
  if (item_count == 0) return 1;
  return std::min(item_count, cap);
}

inline size_t audio_mixer_rows(size_t item_count, size_t columns) {
  if (item_count == 0) return 0;
  const size_t width = std::max<size_t>(1, columns);
  return (item_count + width - 1) / width;
}

}  // namespace bx::ui
