// The engine's own notification card: "Clip saved", "Screenshot saved", "Recording started".
//
// Drawn by the engine with Direct2D and DirectWrite into a per-pixel-alpha layered window, so a
// notification needs no interface process, no WebView and no Windows toast history: it appears at the
// top right of the monitor being played on, stays ~3 s, fades, and is gone with every byte it used. It
// never takes focus. Over a fullscreen game, borderless included, a topmost card can cost the game its
// independent flip and stutter the game and the clip, so there the card is skipped unless the person asked
// for it (notify_over_fullscreen). A chime plays for a notice that asked for one when the sound setting is on,
// and also when its card was skipped over a game while cards are enabled, because then the chime is the only way to
// know a clip was saved; each event has its own, so the ear says which one it was. Hidden desktop cards are an
// opt-in sound-only mode: no card is drawn, and a hidden card never forces a chime when sound is off. While the
// buffer, a recording or Timeline is capturing, the chime follows Sound while recording; the card still draws when
// cards are enabled. A notice that asked for no sound makes none, drawn or skipped. A click brings BuffrX forward.
// One card at a time: a new notification replaces the one on screen.
#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "notice.h"

namespace bx {

// True while a fullscreen app owns the foreground, borderless games included: a topmost window can
// take such a game out of independent flip, and the stutter shows in the game and in every clip. The
// notification card and the recording mark stay away then (a chime a notice asked for still plays).
bool fullscreen_app_running();

// Plays one complete in-memory WAV asynchronously; keeps its bytes alive until the next play.
void play_sound(const SoundBytes& wav);
// The GetTickCount64 window of the last sound play_sound started: {0, 0} before the first.
std::pair<uint64_t, uint64_t> own_sound_window();

class Toast {
public:
  ~Toast();

  // Creates the hidden card window on the calling thread, which must run a message loop (the engine's
  // main thread). `on_click` runs on that thread.
  // `font_dir` holds the interface's JetBrains Mono files; without them the card is set in Consolas.
  bool create(std::function<void()> on_click, const std::string& font_dir = std::string());
  void destroy();
  // Resolves the bytes for each requested chime when a notice is shown, on the caller's thread.
  void set_sound_resolver(std::function<SoundBytes(ToastChime)> resolver);

  // Thread-safe: queues the card to the window's thread. `detail` is one line under the title.
  // `chime` is what the notice asks for; `sound_enabled` is the person's setting. `show_over_fullscreen` draws
  // the card even over a fullscreen game (the person's choice, at the cost described above). `panel_in_front`: a
  // BuffrX window is really in front of the user (UiHost::foreground_is_ours) and draws its own card for a success
  // or info notice. `capture_active`: the buffer, a recording or Timeline is writing, so the chime follows
  // sound_while_capturing while the card still draws when cards are enabled. `cards_enabled` false is the hidden-
  // cards opt-in: no card draws, the notice still logs its chime decision, and a muted notice stays silent. Every
  // notice logs what was decided.
  void show(ToastKind kind, const std::string& title, const std::string& detail, ToastChime chime, bool sound_enabled,
            const ToastColors& colors, bool show_over_fullscreen = false, bool panel_in_front = false, bool compact = false,
            bool capture_active = false, bool sound_while_capturing = true, bool cards_enabled = true);

private:
  struct Card;
  static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
  LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
  void present(Card* card);
  bool render(const Card& card);
  void set_alpha(BYTE alpha);
  void hide();
  void set_fine_timer(bool on);

  HWND window_ = nullptr;
  std::function<void()> on_click_;
  std::function<SoundBytes(ToastChime)> sound_resolver_;
  std::string font_dir_;
  // The rendered card, kept for the fades: a DIB section selected into a memory DC.
  HDC memory_dc_ = nullptr;
  HBITMAP bitmap_ = nullptr;
  HGDIOBJ previous_bitmap_ = nullptr;
  POINT position_{};
  SIZE size_{};
  // Fade state, driven by a 15 ms timer while the card is up.
  uint32_t shown_at_ = 0;
  uint32_t hold_ms_ = 3400;
  uint32_t fade_out_at_ = 0;
  bool visible_ = false;
  bool leaving_ = false;
  bool fine_timer_ = false;  // timeBeginPeriod(1) is held: only while the card fades, so the fade steps every ~8 ms
};

}  // namespace bx
