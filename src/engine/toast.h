// The engine's own notification card: "Clip saved", "Screenshot saved", "Recording started".
//
// On Windows it is drawn by the engine with Direct2D and DirectWrite into a per-pixel-alpha layered window, so a
// compact notification needs no interface process or WebView. It expires in place and takes no input.
// A shortcut opens the controls. Only Play or View creates a WebView, released on close or collapse.
// Over a fullscreen game, borderless included, a topmost card can cost the game its
// independent flip and stutter the game and the clip, so there the card is skipped unless the person asked
// for it (notify_over_fullscreen). A chime plays for a notice that asked for one when the sound setting is on,
// and also when its card was skipped over a game while cards are enabled, because then the chime is the only way to
// know a clip was saved; each event has its own, so the ear says which one it was. Hidden desktop cards are an
// opt-in sound-only mode: no card is drawn, and a hidden card never forces a chime when sound is off. While the
// buffer, a recording or Timeline is capturing, the chime follows Sound while recording; the card still draws when
// cards are enabled. A notice that asked for no sound makes none, drawn or skipped.
// One card at a time. A pending card waits for an interaction to finish. On Linux the card is the
// desktop's own notification with its buttons; the shortcut opens the save it is about in the panel.
#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../shared/json.h"
#include "notice.h"
#include "notice_policy.h"

namespace bx {

// True while a fullscreen app owns the foreground, borderless games included: a topmost window can
// take such a game out of independent flip, and the stutter shows in the game and in every clip. The
// notification card and the recording mark stay away then (a chime a notice asked for still plays).
bool fullscreen_app_running();

class Toast {
public:
#ifdef BUFFRX_TEST_HOOKS
  static bool test_controls();
#endif
  ~Toast();

  // On the thread that runs the message loop (the engine's main thread). A compact card on Windows never accepts focus or clicks.
  // `font_dir` holds the interface's JetBrains Mono files; without them the card is set in Consolas.
  bool create(const std::string& font_dir);
  void toggle(bool from_pad = false);
  void back();
  void preview_failed();
  void disable();
#ifdef _WIN32
  // Thread-safe: true while an expanded notification card owns interaction.
  bool expanded() const { return expanded_atomic_.load(std::memory_order_relaxed); }
  // Thread-safe: delivers controller button presses to an expanded notification card.
  void pad_input(uint32_t pressed);
#else
  bool expanded() const { return false; }  // the panel takes over: a desktop's notification has no expanded form
  void pad_input(uint32_t) {}
  // From any thread: the panel with these saves open, or the Share sheet of the first. None: the panel alone.
  std::function<void(const std::vector<std::string>& files, bool share)> open;
#endif
  using Reply = std::function<void(bool, const Json&, const std::string&)>;
  std::function<void(const std::string&, Json, Reply)> command;
#ifdef _WIN32
  std::function<void(HWND, RECT, const std::string&)> picture;
  std::function<void(const std::string&)> picture_control;
#endif
  std::function<void(bool)> on_expanded_change;
  struct Poster {
    static constexpr int limit = 624;
    int width = 0, height = 0;
    std::vector<uint8_t> pixels;
    bool valid() const {
      return width > 0 && height > 0 && width <= limit && height <= limit &&
             pixels.size() == static_cast<size_t>(width) * height * 4;
    }
  };
  using PosterReady = std::function<void(std::shared_ptr<const Poster>)>;
  std::function<void(const std::string&, PosterReady)> load_poster;
  std::function<bool(const std::string&, bool)> favorite;
  std::function<bool()> panel_front;
  std::function<std::string()> expand_key;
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
            bool capture_active = false, bool sound_while_capturing = true, bool cards_enabled = true,
            int seconds = 5, NoticeData data = {});

private:
  std::function<SoundBytes(ToastChime)> sound_resolver_;
#ifdef _WIN32
  struct Card;
  static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
  LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
  void present(Card* card);
  bool render(const Card& card);
  void set_alpha(BYTE alpha, int dx = 0);
  void hide();
  void set_fine_timer(bool on);
  void handle_pad(uint32_t pressed);
  void reset_pad_focus();

  HWND window_ = nullptr;
  void expand(bool open);
  void refresh(bool repaint_only = false);
  void request_poster();
  static constexpr size_t kStrip = 3;  // pictures in a game's recap
  std::shared_ptr<const Poster> poster_, strip_posters_[kStrip];
  void click(const std::string& action);
  void request(std::string name, Json args);
  void undo_marker();
  void say(std::string place, std::string text, bool failed = false);  // what came of a press, shown at `place`
  void stop_picture();
  std::shared_ptr<Card> active_;
  std::shared_ptr<Card> pending_;
  struct Button { RECT rect; std::string action; };
  std::vector<Button> buttons_;
  RECT picture_rect_{};
  bool expanded_ = false, preview_ = false, reviewing_ = false, sharing_ = false, busy_ = false;
  bool preparing_post_ = false;
  bool pad_active_ = false;
  std::atomic<bool> expanded_atomic_{false};
  size_t focus_index_ = 0;
  size_t index_ = 0, destination_ = 0;
  int minutes_ = 60;
  uint64_t generation_ = 0;
  bool feedback_failed_ = false;
  std::string feedback_, feedback_for_, pressed_, hovered_, share_job_;
  Json channels_;
  HWND previous_focus_ = nullptr;
  uint32_t expand_at_ = 0;
  int compact_height_ = 0;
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
#endif
};

}  // namespace bx
