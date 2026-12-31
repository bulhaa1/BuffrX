// The half of the interface's host that is the same on every system: what other threads ask of it, the store's events, the pad, the
// remembered layout and what goes into a frame. The windows, the graphics device and the pacing are the system's: ui_host.cpp on
// Windows, platform/linux/ui_host.cpp on Linux.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ui_bridge.h"
#include "ui_frame_stats.h"
#include "ui_images.h"
#include "ui_store.h"
#include "ui_theme.h"
#include "ui_views.h"
#include "ui_window_math.h"

struct ImGuiContext;
namespace bx { class Toast; }

namespace bx::ui {

int64_t now_us();  // microseconds on a steady clock: what the frame numbers and the pacing use

// How long an input for a window that is not on screen yet waits for it: long enough for ui.show and a click in one
// breath, short enough that it never lands on a picture the caller was not looking at.
inline constexpr uint32_t kInputQueueMs = 2000;
// How long the device and the windows are kept after the last one hides: a quick re-open is instant,
// a closed interface gives everything back.
inline constexpr uint32_t kReleaseAfterMs = 10000;

// A digest of what a frame would draw, so an identical one is not presented.
uint64_t draw_digest(const ImDrawData* data, const float clear[4]);

// What a window of the interface is, whatever system it is on.
struct UiSurface {
  bool tray = false;
  ImGuiContext* imgui = nullptr;
  Fonts fonts;
  std::vector<ImWchar> glyph_ranges;
  float scale = 1.0f;
  std::string theme;
  bool visible = false;
  bool dirty = true;
  bool fonts_stale = true;
  uint32_t language = 0;  // l10n::version() the fonts were built for
  // A DPI change marks the fonts due: the atlas is rebuilt by the frame that follows, never inside the DPI message
  // (a cross-DPI drag used to spend 300-640 ms rebuilding it in the message, with the window frozen).
  bool fonts_due = false;
  int64_t settle_us = 0;  // a settle frame is due at this time (0: none): one frame after the last input, for a tooltip to finish
  std::vector<std::pair<ImVec2, ImVec2>> drag, no_drag;
  int64_t last_present_us = 0;
  bool spinning = false;         // a spinner was drawn: the next frame is due in ~33 ms
  bool pointer_only = false;     // the last input was the pointer moving, no button held: an unfocused window's frames come at most ~60 a second
  bool focused = false;          // this window is the foreground window: the user is operating it (set by the frame that draws it)
  // V2 (D6): a hide fades the content out over the exit token; a show during the fade cancels it. `retire_on_hide`: destroyed once hidden.
  bool closing = false;
  int64_t closing_us = 0;
  bool retire_on_hide = false;
  uint64_t digest = 0;           // the draw data of the last presented frame (draw_digest), so an identical one is not presented
  bool digest_valid = false;     // false after a show, a resize or a capture, and after any frame that did not reach the display
  // Deliberate input since the last frame drawn (a click, a key, the wheel, a pad press, an activation, ui.input's click or keys): it
  // draws at once. A pointer move or a focus change is not deliberate, so a moving pointer cannot renew a spent window's rebuilds.
  bool input_fresh = false;
  // Motion. `opening`: just shown, its first frame starts the fade-in from the ground. `moving`: the last frame left
  // something that has not arrived (a hover, a slide, a scroll), so the next one is asked for at the display's rate.
  bool opening = false;
  bool moving = false;
  int64_t update_badge_redraw_us = 0;
  int64_t shown_us = 0;
};

class UiCore : public UiShell {
public:
  UiCore() : store_(bridge_) {}

  // From any thread: "main", "compact" (the quick panel), "tray" (toggle it), "toggle" (the
  // toggle-UI hotkey), "hide".
  void request(const std::string& view);
  void push_event(const std::string& frame) {
    if (started_) bridge_.push_event(frame);  // before start (smoke tests, benchmarks) nothing drains it
  }
  // From any thread: the loop has work.
  virtual void wake() = 0;
  // From any thread: draws `view` ("main" | "tray" | "compact" | "settings:<section>", or "current" for
  // what is on screen, untouched) and writes it as a
  // PNG. Opens the window if it is closed. Waits for the main loop to do it.
  bool capture(const std::string& view, const std::string& png_path, std::string& error);
  virtual bool any_visible() const = 0;
  // From any thread: a BuffrX window (the panel or the tray panel) is visible, not minimized and is the window the
  // user is looking at right now. Only then is a desktop card redundant: a panel that is merely open - minimized,
  // behind a game - used to count as "in front" through any_visible() and swallowed the card and the chime.
  virtual bool foreground_is_ours() const = 0;
  void set_audio_levels(float desktop, float mic);
  // Called by the window-thread status tick, including while no window is visible.
  void set_buffer_active(bool active) { buffer_active_.store(active, std::memory_order_relaxed); }
  // From any thread: input handed straight to a window's ImGui queue, never to the system cursor, so a
  // probe can click and type in the interface while someone uses the machine. `args`:
  // {"window":"main"|"tray", "click":[x,y]} | {"keys":["Escape",…]} | {"chord":"Alt+4"} | {"text":"…"}
  bool input(const Json& args, std::string& error);
  // From another thread: controller button edges for the interface's own navigation.
  void pad_event(uint32_t pressed, uint32_t released);
  // From another thread: right-stick 2D scroll/scrub delta while navigating.
  void pad_scroll(float delta_x, float delta_y);
  void refresh_hotkeys() { if (store_.connected) store_.refresh_hotkeys(); }

  // UiShell
  void no_drag(ImVec2 min, ImVec2 max) override;
  void drag_area(ImVec2 min, ImVec2 max) override;
  void capture_keys(bool on) override;
  bool take_key(bool& ctrl, bool& alt, bool& shift, bool& win, unsigned& virtual_key, bool& down) override;
  void check_update(bool force) override;
  void install_update() override;
  bool pinned() const override { return quick_pinned_; }

protected:
  // What the shared half asks of the system's.
  virtual void show_panel() = 0;
  virtual void process_requests() = 0;
  // A BuffrX link a friend sent, copied to the clipboard: the panel offers to open it.
  virtual void check_clipboard_for_link() = 0;
  virtual bool editor_open() const = 0;

  // What a notification asks of the interface, whatever draws it: commands, stars and a save's picture.
  void bind_toast(Toast& toast);
  void cancel_recorder();
  // Whether the pad moves the interface now: tells the poller, and drops presses that were not meant for it.
  void sync_pad_nav();
  // The pad's buttons as the keys they stand for, queued into ImGui before the frame is built.
  void inject_pad_nav();
  // ui.share (the editor's preview): the panel comes forward with the Share sheet open on that file.
  void open_share_for(const std::string& file);
  // `text` came from the clipboard: offered when it is a link somebody else made, once.
  void offer_link(const std::string& text);
  // An input reached a window: the time it waits for a frame is what `ui.frame_stats` calls latency, kept under its kind.
  void note_input(InputKind kind);
  // Replies, events, the store's timers, the daily update check and a clip a friend sent. True when a window has something new to draw.
  bool service_store(uint32_t now);
  // The library's characters decide the font atlas. True when one came that the atlas does not have.
  bool collect_library_glyphs();
  // Puts what a capture asks for on screen: `open` brings up the panel (false) or the quick panel (true).
  void prepare_capture(const std::string& view, const std::function<void(bool tray)>& open);
  void answer_capture(bool ok, const std::string& error);
  // ui.input for one window: its ImGui queue and its flags.
  void feed_input(UiSurface& window, const Json& args);
  // Everything between ImGui::NewFrame and ImGui::Render for a window: the view, its popups, the fades.
  void build_view(UiSurface& window, const Palette& palette, int display_w, int display_h, bool for_capture);
  bool read_layout(Json& layout) const;       // ui.json
  void layout_from(const Json& layout);       // everything in it that is not a window's place
  void layout_into(Json& layout) const;

  std::atomic<bool> buffer_active_{false};
  UiBridge bridge_;
  UiStore store_;
  ImageCache images_;
  PanelState panel_;
  bool update_resume_checked_ = false;
  std::string data_root_, font_dir_;
  std::atomic<bool> started_{false};
  UiSurface* drawing_ = nullptr;  // the window a view is drawing into right now
  std::string offered_link_;
  std::vector<std::string> received_preview_;  // the panel opens on these once a listing has the first
  uint32_t received_preview_until_ = 0;  // a received clip that never reaches a listing is dropped, not latched
  bool editor_return_quick_ = false;
  bool editor_loading_ = false;
  mutable std::mutex stats_mutex_;
  FrameStats frame_stats_;
  std::set<ImWchar> glyphs_;     // characters the library needs beyond the base set
  int glyphs_library_version_ = -1;
  std::string glyphs_target_;
  bool quick_pinned_ = false;  // above every other window; off by default (2026-10-31)
  float rise_ = 0.0f;  // V1: how far the content of the frame just built still has to rise

  // Cross-thread requests.
  mutable std::mutex requests_mutex_;
  std::vector<std::string> requests_;
  struct Capture {
    std::string view, path, error;
    bool pending = false, done = false, ok = false;
  };
  Capture capture_;
  std::condition_variable capture_done_;
  // An input carries the time it was asked for: one for a window that is not up yet waits a moment instead of being
  // dropped (a probe's ui.show and its click in one breath), and never so long that it fires at a stale picture.
  struct InputRequest {
    Json args;
    uint32_t queued_ms = 0;
  };
  std::vector<InputRequest> inputs_;

  // The hotkey recorder's keys.
  bool capturing_keys_ = false;
  struct Key {
    bool ctrl, alt, shift, win;
    unsigned vk;
    bool down;
  };
  std::vector<Key> keys_;
  // Controller navigation: edges from the poller's thread, held buttons, and the held direction's repeat.
  std::mutex pad_mutex_;
  std::vector<std::pair<uint32_t, uint32_t>> pad_events_;
  float pad_scroll_x_ = 0.0f;
  float pad_scroll_y_ = 0.0f;
  // A pad edge arrived and no frame has drawn it yet: the next pass draws at once instead of waiting
  // for something else to change. Without it a press sat until an unrelated repaint, which read as lag.
  std::atomic<bool> pad_pending_{false};
  // When the last pad edge arrived, so a press that reaches the picture late can name itself in the log.
  std::atomic<int64_t> pad_edge_ms_{0};
  int64_t pad_log_ms_ = 0;
  bool pad_nav_on_ = false;
  bool pad_nav_acted_ = false;
  bool kb_nav_acted_ = false;
  bool nav_moved_ = false;   // the frame just built answered a key or a pad press, or moved the focus
  bool nav_queued_ = false;  // it queued a focus move that only the next frame can show
  uint32_t pad_nav_held_ = 0;
  uint32_t pad_nav_lost_ = 0;  // held when it stopped moving the interface: let go in the next frame
  uint32_t pad_nav_dir_ = 0;
  bool pad_view_held_ = false;
  bool pad_view_dirty_ = false;
  int64_t pad_nav_first_ms_ = 0;
  int64_t pad_nav_last_ms_ = 0;
  // Set by an injected wheel and cleared after the frame it applies to, so ui.input can scroll the
  // panel (which otherwise ignores the mouse wheel by design) for exactly the frames that ask.
  bool wheel_this_frame_ = false;
};

}  // namespace bx::ui
