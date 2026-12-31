// #27 step 7: notification cards can be hidden independently of the master switch and their chimes.
// Included by engine_tests.cpp after the shared headers, like capture_recovery_tests.h.
#pragma once

#include "../src/engine/config.h"
#include "../src/engine/notice.h"
#include "../src/engine/toast.h"
#include "../src/engine/notice_policy.h"

void test_notification_cards() {
  using bx::ToastCardDecision;
  using bx::ToastChime;
  using bx::ToastKind;

  bx::Toast::Poster still;
  check(!still.valid(), "empty preview falls back to Play");
  still.width = 2;
  still.height = 3;
  still.pixels.resize(24);
  check(still.valid(), "portrait previews accept one BGRA pixel per sample");
  still.pixels.pop_back();
  check(!still.valid(), "a truncated preview cannot reach Direct2D");
  still.width = 625;
  still.height = 1;
  still.pixels.resize(625 * 4);
  check(!still.valid(), "previews stay within the notification decode budget");

  // The sound-only opt-in is a new default-false setting, never inferred for an old profile.
  bx::Config fresh;
  check(fresh.hotkey_expand == "Alt+C" && fresh.hotkey_toggle_ui == "Alt+X",
        "expand is independent of the panel shortcut");
  bx::Config prior = fresh;
  prior.config_version = 15;
  prior.hotkey_expand = "Alt+6";
  bx::migrate_config(prior);
  check(prior.hotkey_expand == "Alt+C", "old expand default moves next to the panel key");
  prior.hotkey_expand = "Alt+6";
  bx::migrate_config(prior);
  check(prior.hotkey_expand == "Alt+6", "a later explicit Alt+6 binding survives reload");
  prior.config_version = 15;
  prior.hotkey_marker = "alt + c";
  bx::migrate_config(prior);
  check(prior.hotkey_expand == "Alt+6" && prior.hotkey_marker == "alt + c",
        "an existing binding takes priority over the new expand default");
  for (const std::string custom : {"Ctrl+K", ""}) {
    prior.config_version = 15;
    prior.hotkey_expand = custom;
    bx::migrate_config(prior);
    check(prior.hotkey_expand == custom, "keep custom and unbound expand shortcuts");
  }
  bx::Config prefs = fresh;
  prefs.notification_seconds = 12;
  prefs.notify_game = prefs.notify_marker = prefs.notify_session = prefs.notify_saves = false;
  prefs.hotkey_expand = "Ctrl+K";
  bx::Config loaded;
  bx::config_from_json(bx::config_to_json(prefs), loaded);
  check(!loaded.notify_game && !loaded.notify_marker && !loaded.notify_session && !loaded.notify_saves &&
            loaded.notification_seconds == 12 && loaded.hotkey_expand == "Ctrl+K" &&
            bx::config_change_bits(fresh, loaded) == 0, "notification preferences persist without restarting capture");
  check(bx::notice_seconds(-1) == 1 && bx::notice_seconds(200) == 30, "notification duration is bounded");
#ifdef _WIN32
  check(bx::Toast::test_controls(), "native cards expose only the controls valid for their current state");
#endif
  bx::NoticeData card;
  check(!card.expandable(), "plain cards expire without clickable controls");
  check(!bx::notice_matches_capture("window", false, "Game:Class:game.exe", "", "other.exe") &&
            bx::notice_matches_capture("window", false, "Game:Class:game.exe", "", "GAME.exe") &&
            !bx::notice_matches_capture("game", false, "", "Game:Class:game.exe", "other.exe") &&
            bx::notice_matches_capture("game", false, "", "", "other.exe") &&
            bx::notice_matches_capture("window", true, "Game:Class:game.exe", "", "other.exe") &&
            bx::notice_matches_capture("display", false, "", "", "other.exe"),
        "an unrelated foreground window cannot take a fixed recording's session");
  card.marker = "marker";
  check(!card.expandable(), "an incomplete marker cannot be removed");
  card.session = "session";
  check(card.expandable() && !card.recap(), "only an identified marker can be undone");
  check(bx::marker_elapsed_ms(745000, 17000) == 728000 && bx::marker_elapsed_ms(600, UINT32_MAX-399) == 1000,
        "marker card shows session time across tick wrap, not Windows uptime");
  check(bx::recap_time(20000) == "under 1 min" && bx::recap_time(60000 * 42) == "42 min" && bx::recap_time(60000 * 60) == "1 h" &&
            bx::recap_time(60000 * 125) == "2 h 5 min",
        "a recap never says 0 min");
  bx::NoticeData recap;
  recap.game = "Example";
  check(!recap.recap(), "nothing saved means no recap");
  recap.add("a.mp4", bx::SaveKind::clip);
  recap.add("a.mp4", bx::SaveKind::clip);
  recap.add("b.png", bx::SaveKind::shot);
  recap.add("c.mp4", bx::SaveKind::recording);
  check(recap.recap() && !recap.expandable() && recap.files.size() == 3 && recap.count(bx::SaveKind::shot) == 1 &&
            recap.count(bx::SaveKind::clip) == 1 && recap.count(bx::SaveKind::recording) == 1,
        "a game exit starts expanded, cannot collapse and counts only distinct saved files");
  check(!fresh.hide_notification_cards, "hiding desktop notification cards is off by default");
  check(fresh.notifications && fresh.notification_sound && fresh.notify_sound_while_recording && fresh.notify_over_fullscreen,
        "the existing notification defaults are unchanged");
  const bx::Json wire = bx::config_to_json(fresh);
  check(wire.has("hide_notification_cards") && !wire["hide_notification_cards"].as_bool(true),
        "the hidden-cards choice is written, off by default");
  bx::Config chosen;
  chosen.hide_notification_cards = true;
  bx::Config back;
  bx::config_from_json(bx::config_to_json(chosen), back);
  check(back.hide_notification_cards && back.notifications, "hidden cards survives a config round trip while the master stays on");
  bx::Config before;
  bx::Config after = before;
  after.hide_notification_cards = true;
  check(bx::config_change_bits(before, after) == 0, "hiding notification cards rebuilds nothing");

  // A profile written when notifications were master-off keeps its dormant sound preference, but stays master-off:
  // upgrading must never turn its old sound preference into an audible sound-only mode. The old schema has no field.
  std::string error;
  bx::Json legacy_json;
  check(bx::Json::parse(R"json({"notifications":false,"notification_sound":true,"notify_sound_while_recording":true,"notify_over_fullscreen":true})json",
                        legacy_json, error),
        "an old master-off notification profile parses");
  bx::Config legacy;
  bx::config_from_json(legacy_json, legacy);
  bx::migrate_config(legacy);
  check(!legacy.notifications && !legacy.hide_notification_cards && legacy.notification_sound,
        "an old master-off profile stays fully muted with hidden cards off and its dormant sound kept");
  const bx::Json saved_legacy = bx::config_to_json(legacy);
  check(!saved_legacy["notifications"].as_bool(true) && !saved_legacy["hide_notification_cards"].as_bool(true),
        "saving an old master-off profile stays master-off and never migrates to sound-only");

  // Existing profiles with cards enabled keep the fullscreen exception: a card skipped over a fullscreen game still
  // requests its chime even with sound off. Hidden-cards mode must not use that force path.
  check(bx::toast_card_decision(ToastKind::success, true, false, false) == ToastCardDecision::skip_fullscreen,
        "cards enabled still skip success over a fullscreen game");
  check(bx::toast_chime_plays(ToastCardDecision::skip_fullscreen, ToastChime::saved, false, false),
        "fullscreen skip with cards enabled still keeps the old forced chime");
  check(bx::toast_card_decision(ToastKind::success, false, false, true) == ToastCardDecision::skip_panel,
        "a panel in front still takes the duplicate desktop card");
  check(bx::toast_chime_plays(ToastCardDecision::skip_panel, ToastChime::saved, true, false) &&
            !bx::toast_chime_plays(ToastCardDecision::skip_panel, ToastChime::saved, false, false),
        "the panel skip still follows the sound setting without a second chime");

  for (const ToastKind kind : {ToastKind::success, ToastKind::info, ToastKind::warning}) {
    check(bx::toast_card_decision(kind, false, false, false, false) == ToastCardDecision::skip_hidden,
          "hidden cards suppress every desktop card, warnings included");
    check(bx::toast_card_decision(kind, true, true, true, false) == ToastCardDecision::skip_hidden,
          "hidden cards override fullscreen and panel exceptions");
  }
  check(bx::toast_card_decision(ToastKind::success, false, false, true, false) == ToastCardDecision::skip_hidden,
        "a panel in front does not duplicate or alter an explicitly hidden card");

  // Every requested save chime survives hidden cards when sound is on, follows Sound while recording, and stays
  // silent when sound is off even over a fullscreen game or while capturing. Silent background notices stay silent.
  for (const ToastChime chime : {ToastChime::saved, ToastChime::quick, ToastChime::shot, ToastChime::started, ToastChime::stopped,
                                 ToastChime::alert}) {
    check(!bx::toast_chime_plays(ToastCardDecision::skip_hidden, chime, false, false),
          "hidden cards with sound off never force a chime");
    check(!bx::toast_chime_plays(ToastCardDecision::skip_hidden, chime, false, false, true),
          "the recording sound flag never overrides sound off in hidden-cards mode");
    check(bx::toast_chime_plays(ToastCardDecision::skip_hidden, chime, true, false),
          "hidden cards keep a requested chime when sound is on");
    check(!bx::toast_chime_plays(ToastCardDecision::skip_hidden, chime, true, true, false),
          "hidden cards honor Sound while recording off");
    check(bx::toast_chime_plays(ToastCardDecision::skip_hidden, chime, true, true, true),
          "hidden cards honor Sound while recording on");
  }
  check(!bx::toast_chime_plays(ToastCardDecision::skip_hidden, ToastChime::none, true, false) &&
            !bx::toast_chime_plays(ToastCardDecision::skip_hidden, ToastChime::none, true, true, true),
        "hidden cards never chime a silent background or low-memory notice");
  check(!bx::toast_chime_plays(bx::toast_card_decision(ToastKind::info, false, false, true, false), ToastChime::saved, false, false),
        "a panel-in-front hidden card still obeys sound off");
}
