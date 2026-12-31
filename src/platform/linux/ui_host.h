// The interface's windows on Linux: SDL3 opens them (Wayland or X11) and Dear ImGui draws into them through SDL's renderer. What the
// interface does is ui_core.h's and the views', the same as on Windows. One window exists at a time, and SDL itself is started with
// the first one and let go some seconds after the last one hides, so a closed interface costs nothing.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../../engine/ui/ui_core.h"

struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;
union SDL_Event;

namespace bx::ui {

struct ClipUi;

struct UiWindow : UiSurface {
  ~UiWindow();
  SDL_Window* sdl = nullptr;
  SDL_Renderer* renderer = nullptr;
  float density = 1.0f;     // the window's pixels for one of the desktop's points: 1 on X11, the scale on Wayland
  int64_t frame_us = 16667;  // the display's refresh
  int64_t paced_us = 0;      // the last frame's place on that beat (next_frame_slot)
  int least_w = 1, least_h = 1;  // the smallest the person may make it, in points
  int placing = 0;               // frames until that holds: see show_window
};

class UiHost final : public UiCore {
public:
  UiHost();
  ~UiHost() override;

  bool start(UiBridge::Handler handler, const std::string& data_root, const std::string& font_dir, int ui_scale_percent);
  void stop();
  void request_editor(const std::vector<std::string>& files);
  void frame();
  void wait(uint32_t idle_ms);
  void wake() override;
  Json frame_stats(bool reset);
  void note_pass(double, uint32_t) {}
  const std::string& last_frame_report() const { return frame_report_; }
  void set_modal_heartbeat(std::function<void()>) {}  // the desktop moves and sizes a window without holding this thread
  uint32_t take_modal_ms() { return 0; }
  bool any_visible() const override { return visible_.load(std::memory_order_relaxed); }
  bool audio_meter_visible() const;
  bool foreground_is_ours() const override { return focused_.load(std::memory_order_relaxed); }

  // UiShell
  void minimise() override;
  void close_window() override;
  void show(const std::string& view) override { request(view); }
  void save_layout() override;
  void set_preview_fullscreen(bool on) override;
  bool can_pin() const override;
  void set_pinned(bool pinned) override;
  bool clip_owns_arrows() const override { return true; }
  ClipPicture clip_picture(const std::string& file, const PixelRect& place, bool covered) override;
  void clip_picture_control(const std::string& command) override;
  void clip_picture_close() override;
  void bind_notifications(Toast& toast);

private:
  void show_panel() override { show_window(false); }
  void process_requests() override;
  void check_clipboard_for_link() override;
  bool editor_open() const override { return false; }  // the editor is a window of its own here

  void show_window(bool tray);
  bool open_window(bool tray);
  void close_down();  // the window, its textures and SDL
  void destroy_window();
  void begin_hide(bool retire);
  void apply_scale(bool first);
  void sync_fullscreen();
  void pump();
  void handle(SDL_Event& event);
  void apply_inputs();
  bool render(bool for_capture, std::string& error);
  bool on_screen() const;  // visible, not minimised, not covered
  bool showing(bool tray) const { return window_ && window_->visible && window_->tray == tray; }

  std::unique_ptr<UiWindow> window_;
  std::unique_ptr<ClipUi> clip_ui_;
  bool started_sdl_ = false;
  unsigned display_watch_ = 0;  // the desktop connection's descriptor in the main loop
  bool display_ended_ = false;
  SDL_Texture* mark_ = nullptr;
  bool clipboard_changed_ = false;
  bool fullscreen_ = false;
  bool retire_ = false;
  bool pad_urgent_ = false;
  std::vector<std::string> editor_files_;
  int panel_w_ = 0, panel_h_ = 0;  // pixels; 0 is the design size
  float quick_w_ = kQuickWidth, quick_h_ = kQuickHeight;
  int ui_scale_percent_ = 100;
  uint32_t hidden_since_ = 0;
  uint32_t capture_started_ = 0;
  uint32_t wait_hint_ms_ = 250;
  std::string frame_report_;
  std::atomic<bool> visible_{false}, focused_{false};
};

}  // namespace bx::ui
