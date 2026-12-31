// The native interface's windows, inside the engine process: the panel (frameless, dragged by its
// titlebar, close hides it to the tray) and the tray panel by the tray icon, which is also the one
// small interface: the quick panel the tray icon and the panel's quick button open.
// The interface has its own small D3D11 device, separate from libobs's: it is created the first time a
// window opens and let go a few seconds after the last one closes, so a closed interface costs no GPU
// work and no texture memory (AGENTS.md: nothing drawn while no window is open).
#pragma once

#ifndef _WIN32
#include "../../platform/linux/ui_host.h"
#else

#include <windows.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "ui_bridge.h"
#include "ui_core.h"
#include "ui_frame_stats.h"
#include "ui_images.h"
#include "ui_present_math.h"
#include "ui_store.h"
#include "ui_views.h"
#include "web_clip.h"
#include "ui_window_math.h"

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace bx { class Toast; }
namespace bx::ui {

struct UiWindow;

class UiHost : public UiCore {
public:
  UiHost();
  void bind_notifications(Toast& toast);
  ~UiHost() override;

  // `handler` is Protocol::handle; `font_dir` holds the TTF faces; `data_root` keeps ui.json.
  bool start(UiBridge::Handler handler, const std::string& data_root, const std::string& font_dir, int ui_scale_percent);
  void stop();

  void request_editor(const std::vector<std::string>& files);
  // The main loop, every pass: windows draw only when visible and something changed or moves.
  void frame();
  // The main loop's wait between passes, in place of a fixed sleep. A window with frames still to draw is paced by the
  // display: the loop waits for the swap chain's next free frame (one vertical blank), so the picture follows the
  // monitor's refresh rate. Otherwise it sleeps up to `idle_ms` and wakes the moment a message, a request from another
  // thread or a reply arrives, so a click is not left waiting for the next pass.
  // `idle_ms` is the longest the loop may sleep (the caller's earliest deadline): a window on screen keeps the 20 ms pass,
  // with nothing on screen the interface adds only its own timers.
  void wait(uint32_t idle_ms);
  // From any thread: the loop has work.
  void wake() override;
  // From any thread: how steadily the windows draw, since the last reset (`ui.frame_stats`).
  Json frame_stats(bool reset);
  // Phase 0.3: one pass of the window thread (messages and frame) took `ms`; `message` is the last one it dispatched.
  void note_pass(double ms, uint32_t message);
  // The parts of the last frame that took noticeable time, for the window thread's stall log.
  const std::string& last_frame_report() const { return frame_report_; }
  // Called every 100 ms while Windows runs its own loop for a dragged or resized panel, when the
  // engine's main loop cannot come round: the tick and the status keep going.
  void set_modal_heartbeat(std::function<void()> beat) { modal_heartbeat_ = std::move(beat); }
  // From the window thread: the time spent in modal drag/size loops since the last call, which the stall check takes off the
  // pass that contained them (the heartbeat kept the tick running through them).
  uint32_t take_modal_ms() { return modal_ms_.exchange(0); }
  bool any_visible() const override;
  // Window thread only: the deck or Settings > Audio is visible and needs live levels.
  bool audio_meter_visible() const;
  bool foreground_is_ours() const override;

  // UiShell
  void minimise() override;
  void close_window() override;
  void show(const std::string& view) override;
  void save_layout() override;
  void set_preview_fullscreen(bool on) override;
  void set_pinned(bool pinned) override;
  ClipPicture clip_picture(const std::string& file, const PixelRect& place, bool covered) override;
  void clip_picture_control(const std::string& command) override;
  void clip_picture_close() override;

  static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

private:
  bool ensure_device();
  void release_device();
  UiWindow* open_window(bool tray);
  void destroy_window(std::unique_ptr<UiWindow>& window);
  void show_panel() override;
  bool editor_open() const override { return editor_mode_; }
  void show_tray();
  void toggle_tray();
  void begin_hide(UiWindow& window, bool retire);
  void finish_hides();
  void render(UiWindow& window, bool for_capture, bool vsync = true);
  // The window's back buffer as its render target. Returns the HRESULT of the call that failed (S_OK when made).
  HRESULT make_target(UiWindow& window);
  // A frame that did not reach the display, or a target that could not be made: schedules the retry (ui_present_math.h), and when the
  // fast attempts are spent asks once for the device rebuild (at most kResourceRebuilds times per run of failures). Logs the first miss.
  void note_frame_failure(UiWindow& window, PresentOutcome outcome, HRESULT hr);
  // Device rebuilds made in the current run of failures. A frame that shows starts the count over; a deliberate input on a window whose
  // rebuilds are spent grants one more (grant_rebuild), at most once per kInputRebuildGapUs. Nothing else resets it: a reset in a
  // rebuild path would remove the cap.
  int resource_rebuilds_ = 0;
  int64_t last_rebuild_grant_us_ = 0;  // when the last grant was made (0: never)
  // Test-only faults for the native probe (BUFFRX_UI_TEST_PRESENT, BUFFRX_UI_TEST_TARGET), read once. Counted per host, so a rebuilt
  // window does not restart them. Off unless the variables are set.
  PresentFault test_present_fault_ = PresentFault::none;
  TargetFault test_target_fault_ = TargetFault::none;
  int test_present_attempts_ = 0;
  int test_target_calls_ = 0;
  // Whether the display can take this window's next frame (always, for a window that is not paced).
  bool display_ready(UiWindow& window, bool strict = false);
  // With no window on screen: the sooner of the store's timers and the device's release.
  uint32_t hidden_deadline_ms();
  void note_reasons(bool forced, bool store, bool dirty, bool moving, bool settle, const char* animation, bool images, bool retry);
  void process_requests() override;
  // A BuffrX link a friend sent, copied to the clipboard: the panel offers to open it. Read only while
  // the panel is on screen, and only when the clipboard's sequence number says something new is there.
  void check_clipboard_for_link() override;
  unsigned long clipboard_seq_ = 0;
  // A clipboard another program held is not opened again on every pass: it is tried again after this time.
  uint32_t clipboard_retry_at_ = 0;
  std::vector<std::string> editor_files_;
  HANDLE editor_process_ = nullptr;
  DWORD editor_pid_ = 0;
  RECT editor_return_rect_{};
  bool editor_mode_ = false;
  bool editor_returning_ = false;
  bool editor_expanded_ = false;  // maximised from the editor's titlebar
  bool editor_fullscreen_ = false;  // the editor's picture asked for the whole monitor
  // An editor that is alive but has not put its window inside the panel by this time is not coming: the panel is let
  // go of it, and the process is ended after a grace period if it still runs (frame() does both, never this thread).
  uint32_t editor_loading_since_ = 0;
  HANDLE editor_end_process_ = nullptr;
  uint32_t editor_end_at_ = 0;
  void start_editor();
  void return_from_editor();
  void finish_editor();
  void size_editor();
  void request_editor_close();
  void load_layout();
  // The preview's full screen state on the main window: windowed panel place restored when it leaves.
  void sync_preview_fullscreen();
  LRESULT handle(UiWindow& window, UINT message, WPARAM wparam, LPARAM lparam);

  // The clip the panel plays (WebView2, on demand); released when the clip closes or the panel hides.
  WebClip web_clip_;
  WebClip notice_clip_;
  // The sampled mark, made with the device and freed with it.
  ImTextureID mark_texture_ = 0;
  // any_visible() from the window thread's own view of `main_` and `tray_`, published for other
  // threads: the notification card asks whether the interface is already in front of the user, and it
  // runs on the save's worker. The window pointers are the window thread's alone.
  std::atomic<bool> windows_visible_{false};
  // The handles of the visible panel and tray panel, published with windows_visible_ for foreground_is_ours().
  std::atomic<HWND> published_main_{nullptr};
  std::atomic<HWND> published_tray_{nullptr};

  ID3D11Device* device_ = nullptr;
  ID3D11DeviceContext* context_ = nullptr;
  // A present or a resize found the graphics device gone (a driver reset, a TDR): the next pass rebuilds it, its swap
  // chains and the atlases instead of drawing into a device that no longer answers.
  bool device_lost_ = false;
  std::unique_ptr<UiWindow> main_, tray_;
  // The visible window that still has frames to draw and is paced by the display: wait() waits for its next frame.
  UiWindow* paced_window_ = nullptr;
  bool game_running_ = false;  // a fullscreen game runs while a window is open: frames are capped, not display-paced
  uint32_t game_checked_ms_ = 0;
  std::atomic<bool> game_flag_{false};  // game_running_, for ui.frame_stats
  HANDLE wake_event_ = nullptr;  // set by wake(); what the loop's idle wait listens to besides messages
  std::atomic<bool> paced_{false};  // a visible window has a display-paced swap chain (for ui.frame_stats)
  std::atomic<bool> focused_{false};  // a visible window of ours is the foreground window: the pointer frames follow the display (ui.frame_stats)
  std::atomic<int64_t> passes_{0};  // main-loop passes since the last ui.frame_stats reset: a busy wait would show here
  // Phase 0.3 hitches: passes over 12 ms and over 500 ms, and the worst pass with its message and frame report.
  int hitches_over_12_ = 0, hitches_over_500_ = 0;
  double worst_pass_ms_ = 0;
  uint32_t worst_message_ = 0;
  std::string worst_report_;
  // Phase 0.1: where the last window open spent its time, from the call to the end of the backend setup (ms).
  double open_marks_[4] = {0, 0, 0, 0};
  int64_t open_t0_us_ = 0;
  uint32_t hidden_since_ = 0;
  uint32_t wait_hint_ms_ = 20;  // the sooner the next pass wants (a capped frame's remaining wait), set by frame()
  // Where the last frame's time went, for the stall log: "fonts 640 ms, open 120 ms, upload 3 ms".
  std::string frame_report_;
  uint32_t size_move_started_ = 0;
  std::atomic<uint32_t> modal_ms_{0};
  int64_t move_t0_us_ = 0, last_move_us_ = 0;
  std::array<int, 16> move_counts_{};
  std::array<int64_t, 16> move_worst_us_{};
  uint32_t beat_worst_ms_ = 0;  // the slowest modal heartbeat of the current drag: each one holds the drag still while it runs
  std::function<void()> modal_heartbeat_;

  // Placement, remembered in ui.json.
  RECT panel_rect_{0, 0, 0, 0};
  // A preview owns the monitor while full screen: the windowed style and place to put back, and whether it is applied.
  bool preview_fullscreen_ = false;
  LONG_PTR preview_normal_style_ = 0;
  RECT preview_normal_rect_{0, 0, 0, 0};
  int ui_scale_percent_ = 100;
  // The quick panel's own place, once the user has dragged it: after that it opens where they left it
  // instead of at the tray.
  POINT quick_pos_{-1, -1};
  bool quick_moved_ = false;
  // Its size, in design units (ui_window_math.h gives the default and the limits): kept when the user sizes it and
  // across restarts and monitors.
  float quick_w_ = kQuickWidth, quick_h_ = kQuickHeight;
  bool quick_aside_ = false;   // pinned, but stepped aside for a fullscreen game
  uint32_t pinned_checked_ms_ = 0;
  // Windows that are closed but not yet destroyed: a window may not be destroyed while it draws.
  bool retire_main_ = false, retire_tray_ = false;

  void apply_inputs();
};

}  // namespace bx::ui

#endif  // _WIN32
