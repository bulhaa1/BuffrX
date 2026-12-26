// A notice to the person ("Clip saved", "Screenshot saved", "Recording started"): what is drawn, what is heard and in which colours,
// decided apart from the window that draws it (toast.h on Windows).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "sound_sets.h"

namespace bx {

enum class ToastKind { success, info, warning, update };  // update: a new version waits, so its card stays longer

// Which sound a notice asks for. `none` is the default of every notice: a background notice (the buffer
// lowered its peak, an encoder step) is a card and nothing else - over a game, where the card is skipped, it
// used to be an unexplained beep.
enum class ToastChime { none, saved, quick, shot, started, stopped, alert };
inline bool toast_plays_sound(ToastChime chime) { return chime != ToastChime::none; }
// The chime plays when the notice asked for one and the person has the sound on - or the card was skipped over
// a fullscreen game while cards are enabled (the old fullscreen exception), where nothing else says the clip was
// saved. A hidden-cards skip is not passed as `card_skipped`, so muted hidden cards never force sound. Never while
// the buffer, a recording or Timeline is capturing unless Sound while recording is on: the sound would be recorded
// into the clip.
inline bool toast_should_play(ToastChime chime, bool sound_enabled, bool card_skipped, bool capture_active,
                                bool sound_while_capturing = false) {
  if (!toast_plays_sound(chime)) return false;
  if (capture_active && !sound_while_capturing) return false;
  return sound_enabled || card_skipped;
}

// Over a fullscreen app the card is skipped, except a warning: a saved clip or a started recording is
// not worth the game's frame pacing, but a problem has to be seen.
inline bool toast_visible_over_fullscreen(ToastKind kind) { return kind == ToastKind::warning; }

// Whether a card is drawn: always off a fullscreen app; over one, a warning, or any card when the person
// asked for them (`show_over_fullscreen`, the notify_over_fullscreen setting).
inline bool toast_card_visible(ToastKind kind, bool over_fullscreen, bool show_over_fullscreen) {
  return !over_fullscreen || show_over_fullscreen || toast_visible_over_fullscreen(kind);
}

// What happens to one notice's card. `skip_panel`: a BuffrX window is really in front of the user and draws its own
// card for a clip or screenshot saved, so the desktop card would be a second one. A warning never defers to the
// panel (it has no card for a hotkey failure), and a panel that is merely open - minimized, behind a game - is not
// "in front": it used to swallow the card and the chime together. `skip_hidden`: the person opted into no desktop
// cards; every card, warnings included, is suppressed, and this skip never forces a chime.
enum class ToastCardDecision { draw, skip_fullscreen, skip_panel, skip_hidden };

inline ToastCardDecision toast_card_decision(ToastKind kind, bool over_fullscreen, bool show_over_fullscreen,
                                             bool panel_in_front, bool cards_enabled = true) {
  if (!cards_enabled) return ToastCardDecision::skip_hidden;
  if (panel_in_front && kind != ToastKind::warning) return ToastCardDecision::skip_panel;
  return toast_card_visible(kind, over_fullscreen, show_over_fullscreen) ? ToastCardDecision::draw
                                                                         : ToastCardDecision::skip_fullscreen;
}

// Whether the chime plays: only for a notice that asked for one, when the sound is on - or when the card was skipped
// over a fullscreen game while cards are enabled, where the chime is the only sign. A panel or hidden-cards skip
// never forces it: sound off stays silent in hidden-cards mode. `capture_active` holds every chime unless Sound while
// recording is on: the buffer, a recording or Timeline is writing, and the sound would end up in the file.
inline bool toast_chime_plays(ToastCardDecision decision, ToastChime chime, bool sound_enabled, bool capture_active,
                               bool sound_while_capturing = false) {
  return toast_should_play(chime, sound_enabled, decision == ToastCardDecision::skip_fullscreen, capture_active,
                           sound_while_capturing);
}

// 0xRRGGBB colours of one theme, from the table every surface paints from (themes.h).
struct ToastColors {
  uint32_t accent = 0xff6b2c;
  uint32_t on_accent = 0x140a04;
  uint32_t surface = 0x141517;
  uint32_t line = 0x2b2e33;
  uint32_t ink = 0xe6e2da;
  uint32_t muted = 0x8f8b84;
  uint32_t warn = 0xf2c14e;
};

// The card's colours for a stored theme id; an older cockpit or an unknown id paints the main theme.
ToastColors toast_colors(const std::string& theme);

// A short chime as a complete in-memory WAV (44.1 kHz, 16-bit mono), played with PlaySound from memory, no
// file on disk. Saved is Rewind's two notes (1046.5 Hz, then 1568 Hz 60 ms later); started climbs, stopped
// falls, an alert is two flat pulses. `none` is an empty sound that is never played. This is the air_classic
// set kept for callers of the original chime table.
const std::vector<uint8_t>& toast_chime_wav(ToastChime chime);

// Maps a notice's chime request to a sound event; `none` maps to nothing.
bool sound_event_of(ToastChime chime, SoundEvent& out);

using SoundBytes = std::shared_ptr<const std::vector<uint8_t>>;
// The WAV for one event: the custom file when `custom_leaf` names a playable file in <data_root>\sounds\,
// else the set's own sound.
SoundBytes notice_sound(SoundEvent event, const std::string& set, const std::string& custom_leaf,
                        const std::string& data_root);
// The set's synthesized sound, rendered once on first use and cached.
SoundBytes set_sound(const std::string& set, SoundEvent event);
}  // namespace bx
