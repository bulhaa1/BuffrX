#include "ui_host.h"

#include <SDL3/SDL.h>
#include <X11/Xlib.h>
#include <glib-unix.h>
#include <wayland-client-core.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../../engine/loop_wait.h"
#include "../../engine/platform.h"
#include "../../engine/screenshot.h"
#include "../../engine/toast.h"
#include "../../engine/ui/ui_anim.h"
#include "../../engine/ui/ui_icons.h"
#include "../../engine/ui/ui_theme.h"
#include "../../engine/ui/ui_widgets.h"
#include "../../engine/ui/ui_window_math.h"
#include "../../engine/audio_meter.h"
#include "../../shared/files.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "app_wait.h"
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlrenderer3.h"
#include "desktop_bus.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "sdl_keys.h"

#undef None  // Xlib's, in the way of everybody's enums

namespace bx::ui {
namespace {

SDL_Texture* texture_from(SDL_Renderer* renderer, const uint8_t* bgra, int width, int height) {
  SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_BGRA32, SDL_TEXTUREACCESS_STATIC, width, height);
  if (!texture) return nullptr;
  SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
  if (!SDL_UpdateTexture(texture, nullptr, bgra, width * 4)) {
    SDL_DestroyTexture(texture);
    return nullptr;
  }
  return texture;
}

void destroy_texture(ImTextureID texture) { SDL_DestroyTexture(reinterpret_cast<SDL_Texture*>(static_cast<intptr_t>(texture))); }

bool within(const std::vector<std::pair<ImVec2, ImVec2>>& areas, float x, float y) {
  return std::any_of(areas.begin(), areas.end(), [&](const auto& area) {
    return x >= area.first.x && x < area.second.x && y >= area.first.y && y < area.second.y;
  });
}

// Where the window is grabbed: its edges size it, the parts the views name move it. The desktop does both itself.
SDL_HitTestResult hit_test(SDL_Window*, const SDL_Point* point, void* data) {
  const UiWindow& window = *static_cast<UiWindow*>(data);
  if (SDL_GetWindowFlags(window.sdl) & SDL_WINDOW_FULLSCREEN) return SDL_HITTEST_NORMAL;
  int width = 0, height = 0;
  SDL_GetWindowSize(window.sdl, &width, &height);
  const int edge = 6;  // the desktop's points
  const bool left = point->x < edge, right = point->x >= width - edge, top = point->y < edge, bottom = point->y >= height - edge;
  if (top && left) return SDL_HITTEST_RESIZE_TOPLEFT;
  if (top && right) return SDL_HITTEST_RESIZE_TOPRIGHT;
  if (bottom && left) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
  if (bottom && right) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
  if (left) return SDL_HITTEST_RESIZE_LEFT;
  if (right) return SDL_HITTEST_RESIZE_RIGHT;
  if (bottom) return SDL_HITTEST_RESIZE_BOTTOM;
  const float x = static_cast<float>(point->x) * window.density, y = static_cast<float>(point->y) * window.density;
  if (top && !within(window.no_drag, x, y)) return SDL_HITTEST_RESIZE_TOP;
  return within(window.drag, x, y) && !within(window.no_drag, x, y) ? SDL_HITTEST_DRAGGABLE : SDL_HITTEST_NORMAL;
}

}  // namespace

UiWindow::~UiWindow() {
  if (imgui) {
    ImGui::SetCurrentContext(imgui);
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(imgui);
    ImGui::SetCurrentContext(nullptr);
    anim_purge_context(imgui);  // the next context may be given the same address
  }
  if (renderer) SDL_DestroyRenderer(renderer);
  if (sdl) SDL_DestroyWindow(sdl);
}

UiHost::UiHost() = default;
UiHost::~UiHost() { stop(); }

bool UiHost::start(UiBridge::Handler handler, const std::string& data_root, const std::string& font_dir, int ui_scale_percent) {
  data_root_ = data_root;
  font_dir_ = font_dir;
  ui_scale_percent_ = std::clamp(ui_scale_percent, 75, 150);
  Json layout;
  if (read_layout(layout)) {
    // The places in it are Windows' to use: a Wayland desktop puts a window where it wants.
    panel_w_ = static_cast<int>(layout["panel"]["width"].as_int());
    panel_h_ = static_cast<int>(layout["panel"]["height"].as_int());
    const int64_t quick_width = layout["quick"]["width"].as_int(0), quick_height = layout["quick"]["height"].as_int(0);
    if (quick_width > 0 && quick_height > 0) {
      quick_w_ = quick_stored_width(static_cast<float>(quick_width));
      quick_h_ = static_cast<float>(quick_height);
    }
    quick_pinned_ = layout["quick"]["pinned"].as_bool();
    layout_from(layout);
  }
  bridge_.set_wake([this] { wake(); });
  bridge_.start(std::move(handler));
  images_.start();
  store_.initialise();
  started_ = true;
  return true;
}

void UiHost::stop() {
  if (!started_) return;
  started_ = false;
  save_layout();
  answer_capture(false, "the interface is closing");
  close_down();
  images_.stop();
  bridge_.stop();
}

void UiHost::wake() { wake_app(); }

void UiHost::request_editor(const std::vector<std::string>& files) {
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    editor_files_ = files;
    requests_.push_back("editor");
  }
  wake();
}

// ---------------------------------------------------------------- the window

bool UiHost::open_window(bool tray) {
  if (!started_sdl_) {
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");        // ending the session is platform_window.cpp's
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    SDL_SetAppMetadata("BuffrX", nullptr, kDesktopId);    // how the desktop finds the icon and the name
    if (!SDL_Init(SDL_INIT_VIDEO)) {
      BX_LOG_WARN("the interface could not open the desktop: %s", SDL_GetError());
      return false;
    }
    started_sdl_ = true;
    display_ended_ = false;
  }
  auto window = std::make_unique<UiWindow>();
  window->tray = tray;
  const SDL_WindowFlags flags = SDL_WINDOW_BORDERLESS | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                (tray && quick_pinned_ ? SDL_WINDOW_ALWAYS_ON_TOP : 0);
  window->sdl = SDL_CreateWindow("BuffrX", 640, 480, flags);
  if (window->sdl) window->renderer = SDL_CreateRenderer(window->sdl, nullptr);
  if (!window->renderer) {
    BX_LOG_WARN("the interface could not open a window: %s", SDL_GetError());
    return false;
  }
  SDL_SetRenderVSync(window->renderer, 0);  // frame() keeps the display's pace: a wait here would hold the tray and the hotkeys
  SDL_SetWindowHitTest(window->sdl, hit_test, window.get());
  if (!display_watch_) {
    // The desktop's events wake the main loop through the connection's own descriptor, so nothing polls for them.
    const SDL_PropertiesID facts = SDL_GetWindowProperties(window->sdl);
    int descriptor = -1;
    if (void* wayland = SDL_GetPointerProperty(facts, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr))
      descriptor = wl_display_get_fd(static_cast<wl_display*>(wayland));
    else if (void* x11 = SDL_GetPointerProperty(facts, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr))
      descriptor = ConnectionNumber(static_cast<Display*>(x11));
    if (descriptor >= 0) {
      display_watch_ = g_unix_fd_add(
          descriptor, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
          [](gint, GIOCondition condition, gpointer data) -> gboolean {
            if (!(condition & (G_IO_HUP | G_IO_ERR))) return G_SOURCE_CONTINUE;  // frame() reads it: this only ended the wait
            auto& self = *static_cast<UiHost*>(data);
            self.display_ended_ = true;
            self.display_watch_ = 0;
            return G_SOURCE_REMOVE;
          },
          this);
    }
  }
  window->imgui = ImGui::CreateContext();
  ImGui::SetCurrentContext(window->imgui);
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  ImGui_ImplSDL3_InitForSDLRenderer(window->sdl, window->renderer);
  ImGui_ImplSDLRenderer3_Init(window->renderer);
  ImGui::SetCurrentContext(nullptr);
  window_ = std::move(window);
  apply_scale(true);
  BX_LOG_NOTE("the interface opened on %s, drawn by %s", SDL_GetCurrentVideoDriver(), SDL_GetRendererName(window_->renderer));
  return true;
}

void UiHost::destroy_window() {
  if (!window_) return;
  if (!window_->tray) {
    cancel_recorder();  // a panel destroyed while the recorder held the keys would leave every global hotkey suspended
    panel_.preview_open = false;
    panel_.preview_fullscreen = false;
    fullscreen_ = false;
  }
  images_.clear(destroy_texture);  // textures belong to the renderer that goes with the window
  set_mark_texture(0);
  if (mark_) SDL_DestroyTexture(mark_);
  mark_ = nullptr;
  drawing_ = nullptr;
  window_.reset();
}

void UiHost::close_down() {
  destroy_window();
  if (!started_sdl_) return;
  if (display_watch_) g_source_remove(display_watch_);
  display_watch_ = 0;
  SDL_Quit();
  started_sdl_ = false;
  release_font_files();
}

// The window's scale from its display's and the person's setting, and its size and limits with it.
void UiHost::apply_scale(bool first) {
  UiWindow& window = *window_;
  const float density = std::max(0.5f, SDL_GetWindowPixelDensity(window.sdl));
  const float display = std::max(0.5f, SDL_GetWindowDisplayScale(window.sdl));  // the density, and on X11 the desktop's text scale
  const SDL_DisplayID screen = SDL_GetDisplayForWindow(window.sdl);
  if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(screen); mode && mode->refresh_rate >= 24.0f)
    window.frame_us = static_cast<int64_t>(1e6f / mode->refresh_rate);
  SDL_Rect work{0, 0, 1920, 1080};
  SDL_GetDisplayUsableBounds(screen, &work);
  // Wayland does not say how much of the screen the desktop's bars and title bars take: some is left for them.
  const float room = std::strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0 ? 0.9f : 1.0f;
  const long work_w = std::lround(work.w * density * room), work_h = std::lround(work.h * density * room);
  const float wanted = window_scale(window.tray, static_cast<unsigned>(std::lround(96.0f * display)), ui_scale_percent_);
  const float scale = window.tray ? wanted : panel_scale_to_fit(wanted, work_w, work_h);
  if (!first && std::fabs(scale - window.scale) < 0.0001f && density == window.density) return;
  int width = 0, height = 0;
  SDL_GetWindowSizeInPixels(window.sdl, &width, &height);
  const float ratio = window.scale > 0 ? scale / window.scale : 1.0f;
  window.scale = scale;
  window.density = density;
  window.fonts_stale = window.dirty = true;
  window.digest_valid = false;
  panel_.deck_pad = 0;
  panel_.deck_pad_seen = -1;
  panel_.deck_fill_ready = false;
  if (fullscreen_) return;  // full screen owns its display: only the fonts change
  long min_w, min_h, max_w, max_h, w, h;
  if (window.tray) {
    const QuickLimits limits = quick_limits(scale, work_w, work_h);
    const QuickSize size = quick_size_for(quick_w_, quick_h_, scale, work_w, work_h);
    min_w = limits.min_width, min_h = limits.min_height, max_w = limits.max_width, max_h = limits.max_height;
    w = size.width, h = size.height;
  } else {
    const PanelLimits limits = panel_limits(scale, work_w, work_h);
    PanelSize size = panel_size_for(kPanelWidth, kPanelHeight, scale, work_w, work_h);
    if (first && panel_w_ > 0 && panel_h_ > 0) size = panel_clamp(panel_w_, panel_h_, limits);
    if (!first) size = panel_clamp(std::lround(width * ratio), std::lround(height * ratio), limits);
    min_w = limits.min_width, min_h = limits.min_height, max_w = limits.max_width, max_h = limits.max_height;
    w = size.width, h = size.height;
  }
  const auto points = [density](long pixels) { return std::max(1, static_cast<int>(std::lround(pixels / density))); };
  SDL_SetWindowMinimumSize(window.sdl, 1, 1);  // the old floor may be over the new ceiling
  SDL_SetWindowMaximumSize(window.sdl, points(max_w), points(max_h));
  window.least_w = points(min_w), window.least_h = points(min_h);
  if (!window.placing) SDL_SetWindowMinimumSize(window.sdl, window.least_w, window.least_h);
  SDL_SetWindowSize(window.sdl, points(w), points(h));
  // By the tray's corner, or in the middle, where the desktop lets a window say so (X11).
  if (first && window.tray) SDL_SetWindowPosition(window.sdl, work.x + work.w - points(w) - 12, work.y + work.h - points(h) - 12);
  else if (first) SDL_SetWindowPosition(window.sdl, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

void UiHost::show_window(bool tray) {
  if (window_ && window_->tray != tray) {  // one window at a time
    save_layout();
    destroy_window();
  }
  if (!window_ && !open_window(tray)) return;
  if (tray) panel_.keys_open = panel_.keybinds_open = false;  // the quick panel has no such sheets
  if (window_->visible && window_->closing) {
    window_->closing = false;  // a show during the fade takes it back
  } else if (!window_->visible) {
    window_->opening = true;
    window_->digest_valid = false;
    std::lock_guard<std::mutex> lock(stats_mutex_);
    frame_stats_.opened(now_us());
  }
  if (!window_->visible && !fullscreen_) {
    // Some Wayland desktops give a new window a size of their own and centre that, but none goes under a window's smallest size: it opens
    // with the size it wants as its smallest.
    int width = 0, height = 0;
    SDL_GetWindowSize(window_->sdl, &width, &height);
    SDL_SetWindowMinimumSize(window_->sdl, width, height);
    window_->placing = 10;
  }
  SDL_ShowWindow(window_->sdl);
  if (SDL_GetWindowFlags(window_->sdl) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(window_->sdl);
  SDL_RaiseWindow(window_->sdl);
  window_->visible = window_->dirty = true;
  retire_ = false;
  store_.active = true;
  store_.refresh_library(0);
  if (!tray) store_.refresh_hotkeys();
}

void UiHost::begin_hide(bool retire) {
  UiWindow& window = *window_;
  if (!window.tray) cancel_recorder();
  if (!window.visible || window.closing) return;
  save_layout();
  if (!window.tray) panel_.preview_open = panel_.preview_fullscreen = panel_.keys_open = panel_.keybinds_open = false;
  window.closing = true;
  // Without motion the fade is over before it began.
  window.closing_us = anim_enabled() ? now_us() : now_us() - static_cast<int64_t>(kDurFast * 1e6f);
  window.retire_on_hide = retire;
  window.dirty = true;
  wake();
}

void UiHost::process_requests() {
  std::vector<std::string> requests;
  std::vector<std::string> files;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    requests.swap(requests_);
  }
  for (const std::string& view : requests) {
    if (view == "editor") {
      {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        files.swap(editor_files_);
      }
      unsigned long pid = 0;
      if (!launch_editor(files, data_root_, pid)) store_.toast(UiToast::error, "The editor did not open", "Try opening the editor again.");
    } else if (view == "main") {
      show_window(false);
    } else if (view == "compact") {
      show_window(true);
    } else if (view == "confirm_buffer_stop") {
      show_window(!showing(false));
      panel_.buffer_stop_open = true;
      store_.dirty = true;
    } else if (view == "tray") {
      if (showing(true) && !window_->closing) begin_hide(false);
      else show_window(true);
    } else if (view == "hide") {
      close_window();
    } else if (view == "toggle") {
      if (window_ && window_->visible && !window_->closing && !(SDL_GetWindowFlags(window_->sdl) & SDL_WINDOW_MINIMIZED)) begin_hide(false);
      else show_window(window_ && window_->visible && window_->tray);
    }
  }
}

void UiHost::close_window() {
  panel_.buffer_stop_open = false;
  if (window_) begin_hide(true);
}

void UiHost::minimise() {
  if (window_ && !window_->tray) SDL_MinimizeWindow(window_->sdl);
}

// X11 keeps a window above the others; Wayland leaves that to the person (the window's own menu).
void UiHost::set_pinned(bool pinned) {
  quick_pinned_ = pinned;
  if (showing(true)) {
    SDL_SetWindowAlwaysOnTop(window_->sdl, pinned);
    window_->dirty = true;
  }
  save_layout();
}

void UiHost::set_preview_fullscreen(bool on) {
  if (on && !panel_.preview_open) on = false;
  if (panel_.preview_fullscreen == on) return;
  panel_.preview_fullscreen = on;
  if (window_) window_->dirty = true;
  wake();
}

void UiHost::sync_fullscreen() {
  if (!panel_.preview_open) panel_.preview_fullscreen = false;
  const bool want = showing(false) && panel_.preview_fullscreen;
  if (!window_ || want == fullscreen_) return;
  if (want) {
    save_layout();
    SDL_SetWindowMaximumSize(window_->sdl, 0, 0);  // the panel's ceiling would hold it back
  }
  fullscreen_ = want;
  SDL_SetWindowFullscreen(window_->sdl, want);
  if (!want) {
    window_->scale = 0;  // the limits and the size again
    apply_scale(true);
  }
  window_->dirty = true;
  window_->digest_valid = false;
}

bool UiHost::audio_meter_visible() const {
  const bool visible = showing(false);
  const bool minimized = visible && (SDL_GetWindowFlags(window_->sdl) & SDL_WINDOW_MINIMIZED);
  const bool view = !panel_.preview_open && !panel_.share_open && (panel_.settings.empty() || panel_.settings == "audio");
  return audio_meter_wanted(visible, minimized, view, visible && window_->closing);
}

void UiHost::save_layout() {
  if (window_ && !fullscreen_) {
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(window_->sdl, &width, &height);
    if (window_->tray) {
      quick_w_ = quick_design(width, window_->scale);
      quick_h_ = quick_design(height, window_->scale);
    } else {
      panel_w_ = width;
      panel_h_ = height;
    }
  }
  Json layout = Json::object(), panel = Json::object(), quick = Json::object();
  panel.set("width", Json(static_cast<int64_t>(panel_w_)));
  panel.set("height", Json(static_cast<int64_t>(panel_h_)));
  layout.set("panel", panel);
  quick.set("pinned", Json(quick_pinned_));
  quick.set("width", Json(static_cast<int64_t>(std::lround(quick_w_))));
  quick.set("height", Json(static_cast<int64_t>(std::lround(quick_h_))));
  layout.set("quick", quick);
  layout_into(layout);
  write_file_atomic(data_root_ + fs::kSep + "ui.json", layout.dump(2));
}

// ---------------------------------------------------------------- what arrives

// Only while a window is open: Wayland tells no program about a clipboard it is not looking at.
void UiHost::check_clipboard_for_link() {
  if (!clipboard_changed_) return;
  clipboard_changed_ = false;
  if (!SDL_HasClipboardText()) return;
  char* text = SDL_GetClipboardText();
  if (text && std::strlen(text) < 2048) offer_link(text);  // a link is a few hundred characters
  SDL_free(text);
}

void UiHost::pump() {
  if (!started_sdl_) return;
  SDL_Event event;
  while (SDL_PollEvent(&event)) handle(event);
}

void UiHost::handle(SDL_Event& event) {
  if (event.type == SDL_EVENT_CLIPBOARD_UPDATE) {
    clipboard_changed_ = !event.clipboard.owner;
    return;
  }
  if (!window_) return;
  UiWindow& window = *window_;
  InputKind kind = InputKind::pointer;
  bool input = false, deliberate = false;
  const auto to_pixels = [&](float& x, float& y) {
    x *= window.density;
    y *= window.density;
  };
  switch (event.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      close_window();
      return;
    case SDL_EVENT_RENDER_DEVICE_LOST: {
      BX_LOG_WARN("the interface lost its graphics device; opening it again");
      const bool visible = window.visible, tray = window.tray;
      destroy_window();
      if (visible) request(tray ? "compact" : "main");
      return;
    }
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      apply_scale(false);
      [[fallthrough]];
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_RENDER_TARGETS_RESET:
      window.dirty = true;
      window.digest_valid = false;
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      window.dirty = true;
      break;
    case SDL_EVENT_MOUSE_MOTION:
      input = true;
      to_pixels(event.motion.x, event.motion.y);
      deliberate = event.motion.state != 0;
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      input = deliberate = true;
      kind = InputKind::click;
      to_pixels(event.button.x, event.button.y);
      break;
    case SDL_EVENT_MOUSE_WHEEL:
      input = deliberate = true;
      kind = InputKind::wheel;
      break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
      input = deliberate = true;
      kind = InputKind::key;
      if (capturing_keys_) {
        // The state the event carries includes a modifier that is this key itself, going down or already up.
        const SDL_Keymod held = event.key.mod;
        keys_.push_back(Key{(held & SDL_KMOD_CTRL) != 0, (held & SDL_KMOD_ALT) != 0, (held & SDL_KMOD_SHIFT) != 0, (held & SDL_KMOD_GUI) != 0,
                            key_of_sdl(event.key.key), event.key.down});
      }
      break;
    case SDL_EVENT_TEXT_INPUT:
      input = deliberate = true;
      kind = InputKind::key;
      break;
    default:
      break;
  }
  if (!(capturing_keys_ && kind == InputKind::key)) {
    ImGui::SetCurrentContext(window.imgui);
    ImGui_ImplSDL3_ProcessEvent(&event);
    ImGui::SetCurrentContext(nullptr);
  }
  if (!input) return;
  window.pointer_only = !deliberate;
  if (!pointer_move_wakes(window.pointer_only, window.focused)) return;
  window.dirty = true;
  window.settle_us = now_us() + kSettleUs;
  if (deliberate) window.input_fresh = true;
  note_input(kind);
}

void UiHost::apply_inputs() {
  std::vector<InputRequest> inputs, waiting;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    inputs.swap(inputs_);
  }
  const uint32_t now = tick_ms();
  for (InputRequest& request : inputs) {
    if (showing(request.args["window"].as_string("main") == "tray")) feed_input(*window_, request.args);
    else if (now - request.queued_ms <= kInputQueueMs) waiting.push_back(request);  // its window is still opening
  }
  if (waiting.empty()) return;
  std::lock_guard<std::mutex> lock(requests_mutex_);
  inputs_.insert(inputs_.begin(), waiting.begin(), waiting.end());
}

// ---------------------------------------------------------------- the frame

bool UiHost::on_screen() const {
  return window_ && window_->visible && !(SDL_GetWindowFlags(window_->sdl) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED));
}

void UiHost::frame() {
  if (!started_) return;
  if (display_ended_) {  // the desktop went away under the window (its compositor restarted)
    display_ended_ = false;
    BX_LOG_WARN("the desktop closed the interface's window");
    close_down();
  }
  if (panel_.link_offer.empty()) offered_link_.clear();  // answered: the same link may be offered when it is copied again
  const uint32_t now = tick_ms();
  wait_hint_ms_ = 250;
  pump();
  process_requests();
  if (window_ && window_->closing && now_us() - window_->closing_us >= static_cast<int64_t>(kDurFast * 1e6f)) {
    window_->closing = window_->visible = false;
    SDL_HideWindow(window_->sdl);
    retire_ = window_->retire_on_hide;
  }
  apply_inputs();
  const bool pad_urgent = pad_pending_.exchange(false);
  if (pad_urgent && window_) window_->dirty = true;

  // A capture opens what it needs and waits for the images on it to load (or a second and a half).
  Capture capture;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    capture = capture_;
  }
  if (!capture.pending) capture_started_ = 0;
  if (capture.pending && !capture_started_) {
    capture_started_ = std::max(1u, now);
    prepare_capture(capture.view, [this](bool tray) {
      if (!showing(tray)) show_window(tray);
    });
  }

  const bool changed = service_store(now);
  sync_fullscreen();
  bool pictures = false;
  if (window_) {
    pictures = images_.upload(4, [this](const uint8_t* bgra, int width, int height) {
      return static_cast<ImTextureID>(reinterpret_cast<intptr_t>(texture_from(window_->renderer, bgra, width, height)));
    });
    images_.trim([&pictures](ImTextureID texture) {
      destroy_texture(texture);
      pictures = true;
    }, 256u * 1024u * 1024u);
    if (pictures) window_->digest_valid = false;  // a freed handle can come back for another picture
    if (collect_library_glyphs()) window_->fonts_stale = true;
    const int percent = std::clamp(static_cast<int>(store_.config["ui_scale_percent"].as_int(ui_scale_percent_)), 75, 150);
    if (percent != ui_scale_percent_) {
      ui_scale_percent_ = percent;
      apply_scale(false);
    }
  }

  visible_.store(window_ && window_->visible, std::memory_order_relaxed);
  if (window_) window_->focused = (SDL_GetWindowFlags(window_->sdl) & SDL_WINDOW_INPUT_FOCUS) != 0;
  focused_.store(on_screen() && window_->focused, std::memory_order_relaxed);
  const bool wanted_capture = capture.pending && window_ && window_->visible;
  if (on_screen() || (wanted_capture && !window_->digest_valid)) {
    UiWindow& window = *window_;
    const int64_t current = now_us(), since = current - window.last_present_us;
    const Animation animation = animation_reason(ViewEnv{store_, images_, *this, panel_, now});
    const bool loading = images_.loading();
    const bool urgent = wanted_capture || store_.dirty || changed || pictures || window.dirty || window.moving;
    // The window a person works in follows its display; one they only see draws at most 30 times a second.
    const int64_t gap = window.focused ? window.frame_us - 500 : kUnfocusedGapUs;
    const bool ambient = (animation.name && animation_frame_due(animation.period_ms, animation.aligned, current, window.last_present_us)) ||
                         (window.spinning && animation_frame_due(kSpinnerMs, false, current, window.last_present_us)) ||
                         settle_due(window.settle_us, current) || (loading && since >= kUnfocusedGapUs) ||
                         (window.update_badge_redraw_us != 0 && current >= window.update_badge_redraw_us);
    const auto wait_us = [this](int64_t left) {
      wait_hint_ms_ = std::min(wait_hint_ms_, static_cast<uint32_t>(std::max<int64_t>(1, (left + 999) / 1000)));
    };
    if ((urgent && (since >= gap || pad_urgent || window.input_fresh)) || ambient) {
      if (settle_due(window.settle_us, current)) window.settle_us = 0;
      std::string error;
      render(false, error);
      window.input_fresh = false;
      if (window.moving) wait_us(window.frame_us);
    } else if (urgent) {
      window.dirty = true;  // store_.dirty is cleared below
      wait_us(gap - since);
    }
    if (animation.name) wait_us(std::max<int64_t>(animation.period_ms, 16) * 1000);
    if (window.spinning || loading) wait_us(kSpinnerMs * 1000);
    if (window.settle_us != 0) wait_us(window.settle_us - current);
    if (window.update_badge_redraw_us != 0) wait_us(window.update_badge_redraw_us - now_us());
  }
  store_.dirty = false;
  if (window_ && window_->closing) wait_hint_ms_ = std::min(wait_hint_ms_, 16u);

  if (capture.pending && capture_started_) {
    const uint32_t waited = now - capture_started_;
    if (window_ && window_->visible && (waited > 1500 || (waited > 400 && !images_.loading()))) {
      std::string error;
      const bool ok = render(true, error);
      answer_capture(ok, error);
      capture_started_ = 0;
    } else if (waited > 3000) {
      answer_capture(false, capture.view == "current" ? "no window is open" : "the window could not be opened");
      capture_started_ = 0;
    }
  }

  if (retire_) {
    retire_ = false;
    destroy_window();
    visible_.store(false, std::memory_order_relaxed);
  }
  if (started_sdl_ && !any_visible() && !capture.pending) {
    if (!hidden_since_) hidden_since_ = std::max(1u, now);
    store_.active = false;
    if (now - hidden_since_ > kReleaseAfterMs) close_down();
  } else {
    hidden_since_ = 0;
  }
}

bool UiHost::render(bool for_capture, std::string& error) {
  UiWindow& window = *window_;
  ImGui::SetCurrentContext(window.imgui);
  drawing_ = &window;
  ImGuiIO& io = ImGui::GetIO();
  const std::string theme = store_.theme();
  if (window.fonts_stale) {
    ImGui_ImplSDLRenderer3_DestroyDeviceObjects();
    if (!build_fonts(io.Fonts, font_dir_, window.scale, glyphs_, window.glyph_ranges, window.fonts)) {
      BX_LOG_WARN("the interface fonts were not found in %s; using ImGui's own", font_dir_.c_str());
      io.Fonts->Clear();
      ImFont* fallback = io.Fonts->AddFontDefault();
      window.fonts = Fonts{fallback, fallback, fallback, fallback, fallback, fallback, fallback, fallback, fallback, fallback};
    }
    ImGui_ImplSDLRenderer3_CreateDeviceObjects();
    capitalise_glyphs(io.Fonts, window.fonts.reading != window.fonts.body ? window.fonts.reading : nullptr);
    // The mark at the size it is drawn, so nothing has to be scaled on the way to the screen.
    if (mark_) SDL_DestroyTexture(mark_);
    const int side = std::clamp(static_cast<int>(std::lround(22.0f * window.scale)), 16, 256);
    const std::vector<uint8_t> coverage = mark_coverage(side);
    std::vector<uint8_t> white(coverage.size() * 4, 0xFF);
    for (size_t i = 0; i < coverage.size(); ++i) white[i * 4 + 3] = coverage[i];
    mark_ = texture_from(window.renderer, white.data(), side, side);
    set_mark_texture(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(mark_)));
  }
  const Palette palette = palette_for(theme);
  if (window.fonts_stale || window.theme != theme) apply_style(palette, window.scale);
  window.theme = theme;
  window.fonts_stale = window.fonts_due = false;
  set_theme(&palette, &window.fonts, window.scale);
  window.drag.clear();
  window.no_drag.clear();

  const int64_t started = now_us();
  inject_pad_nav();
  ImGui_ImplSDLRenderer3_NewFrame();
  ImGui_ImplSDL3_NewFrame();
  // The views lay out in pixels on every system; the pointer's place is turned into them in handle().
  int width = 0, height = 0;
  SDL_GetWindowSizeInPixels(window.sdl, &width, &height);
  io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
  io.DisplayFramebufferScale = ImVec2(1, 1);
  ImGui::NewFrame();
  int display_w = 0, display_h = 0;
  if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window.sdl))) {
    display_w = static_cast<int>(std::lround(mode->w * mode->pixel_density));
    display_h = static_cast<int>(std::lround(mode->h * mode->pixel_density));
  }
  const bool just_opened = window.opening;
  build_view(window, palette, display_w, display_h, for_capture);
  shift_draw_data(ImGui::GetDrawData(), 0.0f, rise_);
  const int64_t built = now_us();

  const ImVec4 ground = to_vec(palette.canvas);
  const float clear[4] = {ground.x, ground.y, ground.z, 1.0f};
  const uint64_t digest = draw_digest(ImGui::GetDrawData(), clear);
  const bool same = !for_capture && frame_is_repeat(window.digest_valid, digest, window.digest, just_opened, false, window.moving);
  bool ok = true;
  if (!same) {
    SDL_SetRenderDrawColorFloat(window.renderer, clear[0], clear[1], clear[2], 1.0f);
    SDL_RenderClear(window.renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), window.renderer);
    if (for_capture) {
      std::string path;
      {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        path = capture_.path;
      }
      SDL_Surface* read = SDL_RenderReadPixels(window.renderer, nullptr);
      SDL_Surface* picture = read ? SDL_ConvertSurface(read, SDL_PIXELFORMAT_BGRA32) : nullptr;
      ok = false;
      if (picture) {
        std::vector<uint8_t> pixels(static_cast<size_t>(picture->w) * picture->h * 4);
        for (int y = 0; y < picture->h; ++y)
          std::memcpy(pixels.data() + static_cast<size_t>(y) * picture->w * 4, static_cast<const uint8_t*>(picture->pixels) + static_cast<size_t>(y) * picture->pitch,
                      static_cast<size_t>(picture->w) * 4);
        for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 0xFF;
        ok = encode_image(pixels.data(), picture->w, picture->h, path, false, error);
      } else {
        error = std::string("the frame could not be read back: ") + SDL_GetError();
      }
      SDL_DestroySurface(picture);
      SDL_DestroySurface(read);
    }
    SDL_RenderPresent(window.renderer);
    if (window.placing && !--window.placing) SDL_SetWindowMinimumSize(window.sdl, window.least_w, window.least_h);
  }
  window.digest = digest;
  window.digest_valid = !for_capture;
  wheel_this_frame_ = false;
  window.dirty = false;
  window.last_present_us = now_us();
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    if (!for_capture) frame_stats_.built(built - started);
    if (same) frame_stats_.skipped(window.last_present_us);
    else if (!for_capture) frame_stats_.present(window.last_present_us);
  }
  drawing_ = nullptr;
  ImGui::SetCurrentContext(nullptr);
  return ok;
}

void UiHost::wait(uint32_t idle_ms) {
  bool capture_pending = false;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    capture_pending = capture_.pending;
  }
  if (any_visible() || capture_pending) {
    idle_ms = std::min({idle_ms, wait_hint_ms_, capture_pending ? 20u : 250u});
  } else {
    const uint32_t now = tick_ms();
    uint32_t due = store_.next_due_ms(now);
    if (started_sdl_) due = std::min(due, hidden_since_ ? ms_until(now, hidden_since_, kReleaseAfterMs) + 1 : 20u);
    idle_ms = loop_sleep_ms(idle_ms, due);
  }
  // What the last frame's own questions already read from the desktop is in SDL's queue, not on the descriptor.
  if (started_sdl_) {
    SDL_PumpEvents();
    if (SDL_HasEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST)) return;
  }
  wait_for_messages(idle_ms);
}

Json UiHost::frame_stats(bool reset) {
  Json out = Json::object(), reasons = Json::object();
  std::lock_guard<std::mutex> lock(stats_mutex_);
  const FrameSummary summary = frame_stats_.summary();
  out.set("focused", Json(focused_.load(std::memory_order_relaxed)));
  out.set("frames", Json(summary.frames));
  out.set("build_avg_us", Json(frame_stats_.build_avg_us()));
  out.set("build_max_us", Json(frame_stats_.build_max_us()));
  out.set("open_ms", Json(frame_stats_.open_ms()));
  out.set("gap_avg_ms", Json(summary.avg_ms));
  out.set("gap_p95_ms", Json(summary.p95_ms));
  out.set("gap_max_ms", Json(summary.max_ms));
  out.set("latency_avg_ms", Json(summary.latency_avg_ms));
  out.set("latency_p95_ms", Json(summary.latency_p95_ms));
  if (reset) frame_stats_.reset();
  return out;
}

}  // namespace bx::ui
