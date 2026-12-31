#include "ui_host.h"
#include <dcomp.h>

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cfloat>
#include <cstring>

#include "../../shared/files.h"
#include "../../shared/log.h"
#include "../audio_meter.h"
#include "../hotkey_chord.h"
#include "../platform.h"
#include "../screenshot.h"
#include "../toast.h"
#include "ui_pad_nav.h"
#include "ui_present_math.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "../link_math.h"
#include "../log_policy.h"
#include "../loop_wait.h"
#include "../update_math.h"
#include "../update_policy.h"
#include "ui_anim.h"
#include "ui_icons.h"
#include "ui_library_math.h"
#include "ui_parts.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include "ui_window_math.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

namespace bx::ui {

namespace {

// The timer that keeps the engine's heartbeat going while a panel is dragged or resized.
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif
constexpr UINT_PTR kModalHeartbeatTimer = 0xB0F1;
constexpr UINT kEditorLeaving = WM_APP + 0x425;
constexpr UINT kEditorExpand = WM_APP + 0x426;  // the shell's parent_expand sends the same number
constexpr UINT kEditorFullscreen = WM_APP + 0x427;  // the shell's preview_fullscreen sends it: wparam 1 is on
// An editor that is alive but has not put its window inside the panel within this long is not coming: the panel would
// stay on "LOADING EDITOR" with every control disabled, close included. It is let go of and asked to close, and ended
// after the grace period if it still runs.
constexpr uint32_t kEditorLoadTimeoutMs = 6000;
constexpr uint32_t kEditorKillGraceMs = 2000;

const wchar_t* kPanelClass = L"BuffrXPanel";
const wchar_t* kTrayClass = L"BuffrXTrayPanel";
// The child that carries the picture (DirectComposition target). The editor and the clip page are other children of the
// panel and sit over it, which they cannot do over a target on the panel's own window.
const wchar_t* kSurfaceClass = L"BuffrXSurface";
// BUFFRX_NO_PACING=1 gives the old loop back (a 20 ms sleep, no vertical-blank wait, no wake-ups): the A side of a
// frame-pacing measurement (tools/ui-frame-probe.ps1), not a setting.
// Diagnostic switches for the cursor-lag hunt (docs/measurement.md), not settings: BUFFRX_UI_BLT=1 gives the windows the old blt-model
// swap chain with a redirection bitmap (the compositor draws them like any other window, no flip model), BUFFRX_UI_HTCLIENT=1 answers
// every hit test with the client area (no drag header, no resize edges).
bool diag_flag(const char* name) {
  char value[8] = {};
  return GetEnvironmentVariableA(name, value, sizeof(value)) > 0 && value[0] != '0';
}

bool pacing_off() {
  static const bool off = [] {
    char value[8] = {};
    return GetEnvironmentVariableA("BUFFRX_NO_PACING", value, sizeof(value)) > 0 && value[0] != '0';
  }();
  return off;
}

template <typename T>
void release(T*& object) {
  if (object) {
    object->Release();
    object = nullptr;
  }
}

UINT window_dpi(HWND hwnd) {
  using GetDpi = UINT(WINAPI*)(HWND);
  static GetDpi get = reinterpret_cast<GetDpi>(
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("user32.dll"), "GetDpiForWindow")));
  const UINT dpi = get && hwnd ? get(hwnd) : 96;
  return dpi ? dpi : 96;
}

UINT system_dpi() {
  HDC screen = GetDC(nullptr);
  const int dpi = GetDeviceCaps(screen, LOGPIXELSX);
  ReleaseDC(nullptr, screen);
  return dpi > 0 ? static_cast<UINT>(dpi) : 96;
}

RECT work_area_of(HMONITOR monitor) {
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (monitor && GetMonitorInfoW(monitor, &info)) return info.rcWork;
  // A monitor that has just gone: the primary screen is a place, an empty rectangle is not.
  return RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

RECT work_area_for(HWND hwnd) {
  return work_area_of(hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                           : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
}

RECT monitor_rect(HMONITOR monitor) {
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (monitor && GetMonitorInfoW(monitor, &info)) return info.rcMonitor;
  return RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

RECT monitor_bounds(HWND hwnd) {
  return monitor_rect(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
}

bool rect_on_screen(const RECT& rect) {
  POINT corner{rect.left + 40, rect.top + 20};
  return MonitorFromPoint(corner, MONITOR_DEFAULTTONULL) != nullptr;
}

// A rectangle made to fit a work area: never larger than it, and never past its edges. A window wider and
// taller than the screen (the design panel is 2016x1296 physical pixels at 150%) comes back the size of
// the work area at its top left; one whose monitor went away comes back inside the one in use.
RECT fit_to_work(RECT rect, const RECT& work) {
  const LONG work_w = work.right - work.left, work_h = work.bottom - work.top;
  if (work_w <= 0 || work_h <= 0) return rect;
  const LONG width = std::min(rect.right - rect.left, work_w);
  const LONG height = std::min(rect.bottom - rect.top, work_h);
  const LONG x = std::clamp(rect.left, work.left, work.right - width);
  const LONG y = std::clamp(rect.top, work.top, work.bottom - height);
  return RECT{x, y, x + width, y + height};
}

// The panel's place: the stored one when it is still reachable, else centred on the work area, both inside the
// panel's own limits and fitted to it - and its first size never larger than the
// work area it has to live in, at any scale.
RECT panel_place(const RECT& work, float scale, const RECT& stored, bool restore, bool editor = false) {
  const LONG work_w = work.right - work.left, work_h = work.bottom - work.top;
  if (restore) {
    const RECT fitted = fit_to_work(stored, work);
    const PanelSize size = panel_clamp(fitted.right - fitted.left, fitted.bottom - fitted.top,
                                       panel_limits(scale, work_w, work_h, editor));
    const LONG x = std::clamp(fitted.left, work.left, work.right - size.width);
    const LONG y = std::clamp(fitted.top, work.top, work.bottom - size.height);
    return RECT{x, y, x + size.width, y + size.height};
  }
  const PanelSize size = panel_size_for(kPanelWidth, kPanelHeight, scale, work_w, work_h);
  const LONG x = work.left + (work_w - size.width) / 2, y = work.top + (work_h - size.height) / 2;
  return RECT{x, y, x + size.width, y + size.height};
}

// The quick panel's place: by the tray at the bottom right of the work area (a taskbar along the top or the
// left is already taken out of it, so the tray's corner is right on every layout), or where the user dragged
// it. Either way inside the work area. Its size is the user's own (design units, kept in ui.json) inside the limits
// ui_window_math.h sets - 600 design units are 1440 pixels at 200%, more than a laptop's work area, so the limits
// give way to the screen.
RECT tray_place(const RECT& work, float scale, POINT stored, bool moved, float design_width, float design_height) {
  const LONG work_w = work.right - work.left, work_h = work.bottom - work.top;
  const QuickSize size = quick_size_for(design_width, design_height, scale, work_w, work_h);
  const LONG width = size.width, height = size.height;
  const LONG margin = static_cast<LONG>(12 * scale);
  if (moved) return fit_to_work(RECT{stored.x, stored.y, stored.x + width, stored.y + height}, work);
  return fit_to_work(RECT{work.right - width - margin, work.bottom - height - margin, work.right - margin, work.bottom - margin},
                     work);
}

void round_corners(HWND hwnd, bool rounded = true) {
  // DWMWA_WINDOW_CORNER_PREFERENCE (Windows 11): rounded, like every other window there; square when a preview fills the monitor.
  const DWORD attribute = 33;
  const int preference = rounded ? 2 : 1;
  DwmSetWindowAttribute(hwnd, attribute, &preference, sizeof(preference));
  // A one-pixel frame keeps the system shadow on a frameless window.
  MARGINS margins{0, 0, rounded ? 1 : 0, 0};
  DwmExtendFrameIntoClientArea(hwnd, &margins);
}

bool in_rect(const ImVec2& point, const ImVec2& min, const ImVec2& max) {
  return point.x >= min.x && point.x < max.x && point.y >= min.y && point.y < max.y;
}

}  // namespace

struct UiWindow : UiSurface {
  HWND hwnd = nullptr;
  IDXGISwapChain1* swap = nullptr;
  // The swap chain is handed to DirectComposition (see make_window): the compositor draws it as a visual, like Chromium's windows.
  HWND surface = nullptr;  // the child window the DirectComposition target is made on
  IDCompositionDevice* dcomp_device = nullptr;
  IDCompositionTarget* dcomp_target = nullptr;
  IDCompositionVisual* dcomp_visual = nullptr;
  ID3D11RenderTargetView* target = nullptr;
  uint32_t last_message_pulse_ms = 0;
  bool backends = false;
  // Pacing to the display. `pace` is the swap chain's frame-latency waitable object: signalled when the display can
  // take another frame. Null when the machine refuses it, and the window then draws as fast as it is asked to.
  UINT swap_flags = 0;
  HANDLE pace = nullptr;
  bool pace_ready = false;  // the signal was taken and no frame has used it yet
  // A frame that did not reach the display (busy, covered, a target that could not be made) asks again on its own deadline; while that
  // retry is owed, the ordinary causes wait for it (ui_present_math.h).
  PresentRetry retry;
  bool resize_pending = false;  // a size arrived during a drag and was skipped; applied when the drag ends
  int resize_interval_us = 8000;  // sampled from the window's monitor when a resize starts
};

namespace {
// The swap chain holds one frame in flight: the picture on screen is at most one refresh behind the one being drawn.
void bind_pace(UiWindow& window) {
  if (window.pace) CloseHandle(window.pace);
  window.pace = nullptr;
  window.pace_ready = false;
  if (!(window.swap_flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) || !window.swap) return;
  IDXGISwapChain2* swap2 = nullptr;
  if (SUCCEEDED(window.swap->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&swap2))) && swap2) {
    swap2->SetMaximumFrameLatency(1);
    window.pace = swap2->GetFrameLatencyWaitableObject();
    swap2->Release();
  }
}
}  // namespace

// The page the clip player runs (ui/dist, which holds index.html): beside the engine's folder in the package
// (<stage>\ui\dist), and in the repository when the engine runs from build\ or runtime\bin\64bit\. BUFFRX_WEB_ROOT names another.
static std::string web_root_folder() {
  if (const char* forced = std::getenv("BUFFRX_WEB_ROOT"); forced && *forced) return forced;
  const std::string dir = executable_directory();
  for (const char* up : {"\\..\\ui\\dist", "\\..\\..\\ui\\dist", "\\..\\..\\..\\ui\\dist"}) {
    const std::string folder = dir + up;
    if (GetFileAttributesA((folder + fs::kSep + "index.html").c_str()) != INVALID_FILE_ATTRIBUTES) return folder;
  }
  return dir + fs::kSep + ".." + fs::kSep + "ui" + fs::kSep + "dist";  // missing: the clip picture says it could not be shown
}

void UiHost::bind_notifications(Toast& toast) {
  notice_clip_.configure(web_root_folder(), data_root_ + fs::kSep + "webview2", data_root_);
  notice_clip_.on_close([&toast] { toast.back(); });
  notice_clip_.on_change([this, &toast] { if (notice_clip_.failed()) toast.preview_failed(); });
  bind_toast(toast);
  toast.picture = [this](HWND parent, RECT rect, const std::string& file) {
    if (!parent) { notice_clip_.release(); return; }
    const auto& config = store_.config;
    const std::string clips = config["clips_dir"].as_string();
    auto recordings = config["recordings_dir"].as_string();
    if (recordings.empty()) recordings = clips;
    notice_clip_.show(parent, file, rect, false, {clips, config["screenshots_dir"].as_string(), recordings},
                      config["theme"].as_string(), false);
  };
  toast.picture_control = [this](const std::string& command) {
    notice_clip_.send_control(command);
  };
}

UiHost::UiHost() {
  wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  // Test-only faults for the native probe (ui_present_math.h). Read once here; off unless a probe sets the variable.
  test_present_fault_ = parse_present_fault(std::getenv("BUFFRX_UI_TEST_PRESENT"));
  test_target_fault_ = parse_target_fault(std::getenv("BUFFRX_UI_TEST_TARGET"));
}

UiHost::~UiHost() {
  web_clip_.release();  // before the panel's window goes: the page is a child of it
  stop();
  if (wake_event_) CloseHandle(wake_event_);
}

bool UiHost::start(UiBridge::Handler handler, const std::string& data_root, const std::string& font_dir, int ui_scale_percent) {
  data_root_ = data_root;
  font_dir_ = font_dir;
  ui_scale_percent_ = std::clamp(ui_scale_percent, 75, 150);
  web_clip_.configure(web_root_folder(), data_root + fs::kSep + "webview2", data_root);
  // The page's Escape leaves full screen first, then closes the clip the way the panel's own Escape does; a state change draws the picture's new state.
  web_clip_.on_close([this] {
    if (panel_.preview_fullscreen) {
      panel_.preview_fullscreen = false;
      if (main_) main_->dirty = true;
      wake();
      return;
    }
    panel_.preview_open = false;
    if (panel_.preview_from_compact) {  // a preview opened from the quick panel goes back to it
      panel_.preview_from_compact = false;
      request("compact");
    }
  });
  web_clip_.on_fullscreen([this] {
    if (panel_.preview_open) set_preview_fullscreen(!panel_.preview_fullscreen);
  });
  web_clip_.on_change([this] {
    if (main_) main_->dirty = true;
    wake();
  });
  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(window_class);
  window_class.style = CS_HREDRAW | CS_VREDRAW;
  window_class.lpfnWndProc = &UiHost::window_proc;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
  window_class.hIcon = LoadIcon(GetModuleHandleW(nullptr), MAKEINTRESOURCE(1));
  window_class.lpszClassName = kPanelClass;
  RegisterClassExW(&window_class);
  window_class.lpszClassName = kTrayClass;
  window_class.style |= CS_DROPSHADOW;
  RegisterClassExW(&window_class);
  {
    WNDCLASSEXW surface_class{};
    surface_class.cbSize = sizeof(surface_class);
    surface_class.lpfnWndProc = [](HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) -> LRESULT {
      if (message == WM_NCHITTEST) return HTTRANSPARENT;  // every mouse message belongs to the panel under it
      if (message == WM_ERASEBKGND) return 1;
      return DefWindowProcW(hwnd, message, wparam, lparam);
    };
    surface_class.hInstance = GetModuleHandleW(nullptr);
    surface_class.lpszClassName = kSurfaceClass;
    RegisterClassExW(&surface_class);
  }
  load_layout();
  // An interrupted download was never verified and must not survive a restart.
  DeleteFileA((data_root_ + fs::kSep + "update" + fs::kSep + "BuffrX-Setup.exe.partial").c_str());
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
  release_device();
  images_.stop();
  bridge_.stop();
}

// ---------------------------------------------------------------- device and windows

bool UiHost::ensure_device() {
  if (device_) return true;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                     3, D3D11_SDK_VERSION, &device_, nullptr, &context_);
  if (FAILED(result)) {
    // A machine without a usable GPU still gets its interface, drawn by WARP.
    result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                               D3D11_SDK_VERSION, &device_, nullptr, &context_);
  }
  if (FAILED(result)) {
    BX_LOG_WARN("the interface could not create its graphics device (0x%08lx)", static_cast<unsigned long>(result));
    return false;
  }
  // The mark's edges as the page's browser draws them: one sampled bitmap, tinted by whichever theme is on when the
  // titlebar draws it (ui_widgets draw_app_icon). Triangles alone stair-step at the titlebar's 18 units.
  constexpr int kMarkSize = 128;
  const std::vector<uint8_t> coverage = mark_coverage(kMarkSize);
  // The mark is drawn at about 22 pixels from a 96-pixel bitmap, so a single level would alias again however it is
  // filtered: the chain is box-filtered here and the sampler picks the level that matches the size on screen.
  std::vector<std::vector<uint32_t>> mip_levels;
  std::vector<uint32_t> base(coverage.size(), 0);
  for (size_t i = 0; i < coverage.size(); ++i) base[i] = (static_cast<uint32_t>(coverage[i]) << 24) | 0x00FFFFFFu;
  mip_levels.push_back(std::move(base));
  for (int side = kMarkSize; side > 1; side /= 2) {
    const std::vector<uint32_t>& from = mip_levels.back();
    const int half = side / 2;
    std::vector<uint32_t> to(static_cast<size_t>(half) * static_cast<size_t>(half), 0);
    for (int y = 0; y < half; ++y) {
      for (int x = 0; x < half; ++x) {
        uint32_t sum = 0;
        for (int dy = 0; dy < 2; ++dy) {
          for (int dx = 0; dx < 2; ++dx) {
            sum += from[static_cast<size_t>(y * 2 + dy) * static_cast<size_t>(side) + static_cast<size_t>(x * 2 + dx)] >> 24;
          }
        }
        to[static_cast<size_t>(y) * static_cast<size_t>(half) + static_cast<size_t>(x)] = ((sum / 4) << 24) | 0x00FFFFFFu;
      }
    }
    mip_levels.push_back(std::move(to));
  }
  std::vector<D3D11_SUBRESOURCE_DATA> mark_data;
  mark_data.reserve(mip_levels.size());
  for (size_t level = 0; level < mip_levels.size(); ++level) {
    const int side = kMarkSize >> level;
    mark_data.push_back({mip_levels[level].data(), static_cast<UINT>(side * 4), 0});
  }
  D3D11_TEXTURE2D_DESC mark_description{};
  mark_description.Width = kMarkSize;
  mark_description.Height = kMarkSize;
  mark_description.MipLevels = static_cast<UINT>(mip_levels.size());
  mark_description.ArraySize = 1;
  mark_description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  mark_description.SampleDesc.Count = 1;
  mark_description.Usage = D3D11_USAGE_IMMUTABLE;
  mark_description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  ID3D11Texture2D* mark_surface = nullptr;
  ID3D11ShaderResourceView* mark_view = nullptr;
  if (SUCCEEDED(device_->CreateTexture2D(&mark_description, mark_data.data(), &mark_surface))) {
    device_->CreateShaderResourceView(mark_surface, nullptr, &mark_view);
  }
  release(mark_surface);
  mark_texture_ = static_cast<ImTextureID>(reinterpret_cast<intptr_t>(mark_view));
  set_mark_texture(mark_texture_);
  return true;
}

void UiHost::release_device() {
  if (main_ || tray_) save_layout();
  destroy_window(tray_);
  destroy_window(main_);
  images_.clear([](ImTextureID texture) {
    reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<intptr_t>(texture))->Release();
  });
  ID3D11ShaderResourceView* mark_view =
      reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<intptr_t>(mark_texture_));
  release(mark_view);
  mark_texture_ = 0;
  set_mark_texture(0);
  release(context_);
  release(device_);
  release_font_files();  // every atlas went with its window
  store_.active = false;
  hidden_since_ = 0;
}

UiWindow* UiHost::open_window(bool tray) {
  open_t0_us_ = now_us();
  if (!ensure_device()) return nullptr;
  open_marks_[0] = static_cast<double>(now_us() - open_t0_us_) / 1000.0;
  auto window = std::make_unique<UiWindow>();
  window->tray = tray;
  const RECT initial_work = work_area_for(nullptr);
  const float requested_scale = window_scale(tray, system_dpi(), ui_scale_percent_);
  const float dpi_scale = tray ? requested_scale : panel_scale_to_fit(requested_scale, initial_work.right - initial_work.left,
                                                                      initial_work.bottom - initial_work.top);
  window->scale = dpi_scale;  // the first messages (WM_GETMINMAXINFO) arrive before it can be read from the window
  RECT rect{};
  DWORD style = 0, ex_style = 0;
  if (tray) {
    const RECT work = work_area_for(nullptr);
    const QuickSize size = quick_size_for(quick_w_, quick_h_, dpi_scale, work.right - work.left, work.bottom - work.top);
    const int width = static_cast<int>(size.width), height = static_cast<int>(size.height);
    const int margin = static_cast<int>(12 * dpi_scale);
    rect = RECT{work.right - width - margin, work.bottom - height - margin, work.right - margin, work.bottom - margin};
    // A thick frame is what lets Windows size a window from its edges; WM_NCCALCSIZE gives the whole window to the client, so
    // none of it is seen. No maximize box: the quick panel has no full-screen state and no edge snap.
    style = WS_POPUP | WS_THICKFRAME;
    ex_style = WS_EX_TOOLWINDOW | (diag_flag("BUFFRX_UI_BLT") ? 0 : WS_EX_NOREDIRECTIONBITMAP) | (quick_pinned_ ? WS_EX_TOPMOST : 0);
  } else {
    if (panel_rect_.right > panel_rect_.left && rect_on_screen(panel_rect_)) {
      rect = panel_rect_;
    } else {
      const RECT work = work_area_for(nullptr);
      const PanelSize size = panel_size_for(kPanelWidth, kPanelHeight, dpi_scale, work.right - work.left, work.bottom - work.top);
      const LONG width = size.width, height = size.height;
      const int x = work.left + (work.right - work.left - width) / 2, y = work.top + (work.bottom - work.top - height) / 2;
      rect = RECT{x, y, x + width, y + height};
    }
    // No maximize box: the panel has its own size ceiling, not a full-screen state.
    style = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX;
    // No GDI copy of the window: the swap chain is the only surface, so a drag moves one surface instead of two.
    ex_style = WS_EX_APPWINDOW | (diag_flag("BUFFRX_UI_BLT") ? 0 : WS_EX_NOREDIRECTIONBITMAP);
  }
  window->hwnd = CreateWindowExW(ex_style, tray ? kTrayClass : kPanelClass, L"BuffrX", style, rect.left, rect.top,
                                 rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                 GetModuleHandleW(nullptr), this);
  if (!window->hwnd) {
    // The tray icon and the hotkey both come here, and a window that never appears with nothing in the
    // log is the one failure the person cannot report: name the Win32 error instead.
    BX_LOG_WARN("the %s window could not be created (error %lu)", tray ? "quick panel" : "panel",
                static_cast<unsigned long>(GetLastError()));
    return nullptr;
  }
  SetWindowLongPtrW(window->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window.get()));
  round_corners(window->hwnd);
  {
    // Windows' own "show animations" switch: with it off, nothing in the interface glides, it just changes.
    BOOL animations = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0);
    anim_enable(animations != FALSE);
  }
  // Recompute the frame now that WM_NCCALCSIZE answers with the whole window as client area.
  SetWindowPos(window->hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  const RECT own_work = work_area_for(window->hwnd);
  const float own_scale = window_scale(tray, window_dpi(window->hwnd), ui_scale_percent_);
  window->scale = tray ? own_scale : panel_scale_to_fit(own_scale, own_work.right - own_work.left, own_work.bottom - own_work.top);
  // Placed and fitted once its own monitor and DPI are known: the stored place decides which monitor it
  // opens on, and that monitor's work area decides whether the design size fits (a 1120x720 design window
  // is 2016x1296 physical pixels at 150%, which no longer fits a 1366x768 laptop). A place saved on a
  // monitor that is gone is not one: the panel centres on the primary work area instead.
  {
    const RECT work = work_area_for(window->hwnd);
    const bool restore = !tray && panel_rect_.right > panel_rect_.left && panel_rect_.bottom > panel_rect_.top &&
                         rect_on_screen(panel_rect_);
    const RECT placed = tray ? tray_place(work, window->scale, quick_pos_, quick_moved_, quick_w_, quick_h_)
                             : panel_place(work, window->scale, panel_rect_, restore);
    SetWindowPos(window->hwnd, nullptr, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    if (!tray) panel_rect_ = placed;
  }

  open_marks_[1] = static_cast<double>(now_us() - open_t0_us_) / 1000.0;  // the window and its placement are made
  IDXGIDevice* dxgi_device = nullptr;
  IDXGIAdapter* adapter = nullptr;
  IDXGIFactory2* factory = nullptr;
  device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_device));
  if (dxgi_device) dxgi_device->GetAdapter(&adapter);
  if (adapter) adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
  if (factory) {
    DXGI_SWAP_CHAIN_DESC1 description{};
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = diag_flag("BUFFRX_UI_BLT") ? 1 : 2;
    description.SwapEffect = diag_flag("BUFFRX_UI_BLT") ? DXGI_SWAP_EFFECT_DISCARD : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    // Paced to the display (see UiWindow::pace); a machine that refuses the flag gets the plain swap chain.
    description.Flags = pacing_off() || diag_flag("BUFFRX_UI_BLT") ? 0 : DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    // A composition swap chain, as Chromium (Electron, the earlier product) presents: the compositor draws the window as a visual and
    // never promotes it to a direct-flip plane, so a focused panel does not make the display follow its sparse presents (variable
    // refresh dropping to its floor made the whole desktop cursor sluggish while the panel had focus). BUFFRX_UI_NO_DCOMP=1 or a
    // machine without DirectComposition gets the window swap chain below.
    if (!diag_flag("BUFFRX_UI_BLT") && !diag_flag("BUFFRX_UI_NO_DCOMP")) {
      description.Scaling = DXGI_SCALING_STRETCH;
      description.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
      RECT client{};
      GetClientRect(window->hwnd, &client);  // no window to size the buffers from: a composition swap chain needs its own size
      description.Width = static_cast<UINT>(std::max<LONG>(1, client.right - client.left));
      description.Height = static_cast<UINT>(std::max<LONG>(1, client.bottom - client.top));
      auto build = [&]() -> bool {
        // Keep the opaque panel under its sibling windows. Clipping the composition surface to a
        // WebView's bounds exposed the desktop while the browser was creating its first frame.
        window->surface = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kSurfaceClass, L"", WS_CHILD | WS_VISIBLE, 0, 0,
                                          static_cast<int>(description.Width), static_cast<int>(description.Height), window->hwnd,
                                          nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!window->surface) return BX_LOG_WARN("surface window: error %lu", static_cast<unsigned long>(GetLastError())), false;
        SetWindowPos(window->surface, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        HRESULT hr = DCompositionCreateDevice(dxgi_device, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&window->dcomp_device));
        if (FAILED(hr) || !window->dcomp_device) return BX_LOG_WARN("DirectComposition device: 0x%08lx", static_cast<unsigned long>(hr)), false;
        hr = factory->CreateSwapChainForComposition(device_, &description, nullptr, &window->swap);
        if (FAILED(hr) || !window->swap) return BX_LOG_WARN("composition swap chain: 0x%08lx", static_cast<unsigned long>(hr)), false;
        hr = window->dcomp_device->CreateTargetForHwnd(window->surface, TRUE, &window->dcomp_target);
        if (SUCCEEDED(hr)) hr = window->dcomp_device->CreateVisual(&window->dcomp_visual);
        if (SUCCEEDED(hr)) hr = window->dcomp_visual->SetContent(window->swap);
        if (SUCCEEDED(hr)) hr = window->dcomp_target->SetRoot(window->dcomp_visual);
        if (SUCCEEDED(hr)) hr = window->dcomp_device->Commit();
        if (FAILED(hr)) return BX_LOG_WARN("DirectComposition tree: 0x%08lx", static_cast<unsigned long>(hr)), false;
        return true;
      };
      if (!build()) {
        BX_LOG_WARN("the interface could not use DirectComposition; using a window swap chain");
        release(window->dcomp_visual);
        release(window->dcomp_target);
        release(window->dcomp_device);
        release(window->swap);
        if (window->surface) DestroyWindow(window->surface);
        window->surface = nullptr;
        description.Scaling = DXGI_SCALING_STRETCH;
        description.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        description.Width = description.Height = 0;
      }
    }
    if (!window->swap &&
        (FAILED(factory->CreateSwapChainForHwnd(device_, window->hwnd, &description, nullptr, nullptr, &window->swap)) || !window->swap)) {
      release(window->swap);
      description.Flags = 0;
      factory->CreateSwapChainForHwnd(device_, window->hwnd, &description, nullptr, nullptr, &window->swap);
    }
    window->swap_flags = description.Flags;
    bind_pace(*window);
    factory->MakeWindowAssociation(window->hwnd, DXGI_MWA_NO_ALT_ENTER);
  }
  release(factory);
  release(adapter);
  release(dxgi_device);
  if (!window->swap) {
    BX_LOG_WARN("the interface window could not get a swap chain");
    DestroyWindow(window->hwnd);
    return nullptr;
  }
  // A target that cannot be made now is retried by the frame pass, not left null for the life of the window.
  if (const HRESULT made = make_target(*window); FAILED(made)) note_frame_failure(*window, PresentOutcome::no_target, made);

  open_marks_[2] = static_cast<double>(now_us() - open_t0_us_) / 1000.0;  // the swap chain and its target are made
  ImGuiContext* previous = ImGui::GetCurrentContext();
  window->imgui = ImGui::CreateContext();
  ImGui::SetCurrentContext(window->imgui);
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
  io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
  io.ConfigNavCursorVisibleAuto = true;
  io.KeyRepeatDelay = 0.26f;
  io.KeyRepeatRate = 0.08f;
  ImGui_ImplWin32_Init(window->hwnd);
  ImGui_ImplDX11_Init(device_, context_);
  window->backends = true;
  open_marks_[3] = static_cast<double>(now_us() - open_t0_us_) / 1000.0;  // the interface's context and backends are up
  if (previous) ImGui::SetCurrentContext(previous);

  UiWindow* raw = window.get();
  if (tray) tray_ = std::move(window);
  else main_ = std::move(window);
  return raw;
}

void UiHost::destroy_window(std::unique_ptr<UiWindow>& window) {
  if (!window) return;
  if (window.get() == main_.get()) {
    // The page is a child of this window. A preview does not outlive the window it was opened in: when the panel shows
    // again (the quick panel closes it, or it was hidden), the library is what it shows.
    // A panel destroyed while the hotkey recorder held the keys would leave every global hotkey suspended.
    cancel_recorder();
    web_clip_.release();
    panel_.preview_open = false;
    panel_.preview_fullscreen = false;
    editor_fullscreen_ = false;
    preview_fullscreen_ = false;
    preview_normal_style_ = 0;
    preview_normal_rect_ = RECT{0, 0, 0, 0};
  }
  if (window->imgui) {
    ImGuiContext* context = window->imgui;
    ImGui::SetCurrentContext(context);
    if (window->backends) {
      ImGui_ImplDX11_Shutdown();
      ImGui_ImplWin32_Shutdown();
    }
    ImGui::DestroyContext(context);
    ImGui::SetCurrentContext(nullptr);
    // The motion maps are keyed by the context's address, which the next window may be given: its entries must not
    // outlive it, or the new window inherits tweens that never arrived.
    anim_purge_context(context);
  }
  release(window->target);
  release(window->swap);
  release(window->dcomp_visual);
  release(window->dcomp_target);
  release(window->dcomp_device);
  window->surface = nullptr;  // a child: it goes with the window
  if (window->pace) CloseHandle(window->pace);
  window->pace = nullptr;
  if (window->hwnd) {
    SetWindowLongPtrW(window->hwnd, GWLP_USERDATA, 0);
    DestroyWindow(window->hwnd);
  }
  if (drawing_ == window.get()) drawing_ = nullptr;
  if (paced_window_ == window.get()) paced_window_ = nullptr;
  window.reset();
}

// ---------------------------------------------------------------- showing and hiding

void UiHost::check_clipboard_for_link() {
  // A link copied in a chat is offered whether or not a window is open: the quick panel opens for it. Only a clipboard
  // another program holds is backed off (below), so the poll is not an open every pass.
  // A clipboard another program holds is not opened again on every pass (~165 a second): it is tried again later.
  const uint32_t at = GetTickCount();
  if (clipboard_retry_at_ && static_cast<int32_t>(at - clipboard_retry_at_) < 0) return;
  HWND owner = main_ ? main_->hwnd : (tray_ ? tray_->hwnd : nullptr);
  const DWORD sequence = GetClipboardSequenceNumber();
  // The first read of a session only learns where the clipboard stands: a link left there from before BuffrX started
  // was copied for somebody else, and offering it again on every launch is the popup nobody asked for.
  if (clipboard_seq_ == 0) {
    clipboard_seq_ = sequence;
    return;
  }
  if (sequence == clipboard_seq_ || !IsClipboardFormatAvailable(CF_UNICODETEXT)) {
    clipboard_seq_ = sequence;
    return;
  }
  if (!OpenClipboard(owner)) {
    clipboard_retry_at_ = at + 1000;  // another program holds it: try again in a second, not on every pass
    return;
  }
  clipboard_retry_at_ = 0;
  clipboard_seq_ = sequence;
  std::string text;
  if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
    if (const wchar_t* wide = static_cast<const wchar_t*>(GlobalLock(data))) {
      const size_t length = wcsnlen(wide, 2048);
      if (length < 2048) {  // a link is a few hundred characters; anything longer is not one
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
        text.assign(static_cast<size_t>(std::max(0, bytes)), '\0');
        if (bytes > 0) WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(length), text.data(), bytes, nullptr, nullptr);
      }
      GlobalUnlock(data);
    }
  }
  CloseClipboard();
  offer_link(text);
}

// The clip the panel's preview plays: the page sits on the picture of the main window only (the quick panel's clips
// open there, as screenshots do). The folders the page may read are the library's own.
ClipPicture UiHost::clip_picture(const std::string& file, const PixelRect& place, bool covered) {
  const RECT rect{place.left, place.top, place.right, place.bottom};
  if (editor_mode_) return ClipPicture::playing;
  if (!main_ || !main_->hwnd) return ClipPicture::off;
  const std::string clips = store_.config["clips_dir"].as_string();
  // Recordings live in their own list: their base folder is mapped so a recording outside the clips
  // folder plays, whether it is a single file or a session chunk.
  std::string recordings = store_.config["recordings_dir"].as_string();
  if (recordings.empty()) recordings = clips;
  const std::vector<std::string> roots{clips, store_.config["screenshots_dir"].as_string(), recordings};
  // The page wears the panel's own theme: the same id the engine stores, which themes.css keys by.
  return web_clip_.show(main_->hwnd, file, rect, covered, roots, store_.config["theme"].as_string(), panel_.preview_fullscreen);
}

void UiHost::clip_picture_control(const std::string& command) { web_clip_.send_control(command); }

void UiHost::clip_picture_close() { web_clip_.release(); }

void UiHost::wake() {
  if (wake_event_) SetEvent(wake_event_);
}

uint32_t UiHost::hidden_deadline_ms() {
  const uint32_t now = GetTickCount();
  uint32_t ms = store_.next_due_ms(now);
  // The device and its textures go 10 s after the last window hides; the pass that first sees them hidden starts that clock.
  if (device_) ms = std::min(ms, hidden_since_ ? ms_until(now, hidden_since_, kReleaseAfterMs) + 1 : 20u);
  return ms;
}

void UiHost::wait(uint32_t idle_ms) {
  passes_.fetch_add(1, std::memory_order_relaxed);
  bool capture_pending = false;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    capture_pending = capture_.pending;
  }
  // A capture being taken is polled every 20 ms; a window on screen waits for its own next deadline (wait_hint_ms_, set by frame(),
  // at most 250 ms): a quiet panel used to wake 60 times a second for nothing. A message, a request, a reply or an event wakes it.
  // With nothing on screen the loop sleeps to its earliest deadline.
  idle_ms = any_visible() || capture_pending ? std::min<uint32_t>(std::min<uint32_t>(idle_ms, capture_pending ? 20u : 250u), wait_hint_ms_)
                                              : loop_sleep_ms(idle_ms, hidden_deadline_ms());
  if (pacing_off()) {
    Sleep(std::min<uint32_t>(idle_ms, 20));
    return;
  }
  UiWindow* window = paced_window_;
  if (window && window->pace) {
    // The wait is the pacing: the display signals once per frame it takes, and the next pass draws into that slot. Messages
    // that arrive meanwhile are read on the next pass (at most one refresh later), which keeps a fast mouse from spinning
    // the loop faster than the screen. The bound keeps the tick coming round if the signal never does.
    // The wake event is waited on too: a pad edge must not sit until the display's next slot, which is what made the
    // controller feel late while the window was paced.
    if (!window->pace_ready) {
      // The system sends WM_SETCURSOR and WM_NCHITTEST to the window and waits for the reply, so sent messages are answered here,
      // as they arrive (PeekMessage runs them). Posted input (WM_MOUSEMOVE) is left for the next pass, so the pass runs once per
      // vertical blank and not once per mouse move (that was up to 1000 passes a second).
      HANDLE handles[2] = {window->pace, wake_event_};
      const DWORD count = wake_event_ ? 2 : 1;
      for (;;) {
        const DWORD woke = MsgWaitForMultipleObjectsEx(count, handles, 20, QS_SENDMESSAGE, 0);
        if (woke == WAIT_OBJECT_0) {
          window->pace_ready = true;
          break;
        }
        if (woke != WAIT_OBJECT_0 + count) break;  // the wake event or the bound
        MSG answered;
        PeekMessageW(&answered, nullptr, 0, 0, PM_NOREMOVE);
      }
    }
    return;
  }
  if (!wake_event_) {
    Sleep(idle_ms);
    return;
  }
  // Mouse movement wakes the loop only while a window is focused. Left in for every window, a move over a window nobody works in
  // woke the loop once per move: 77 passes a second with the quick panel under a 125 Hz sweep, 18 with this mask (measured with
  // tools/unfocused-panel-probe.ps1). Clicks, keys, the wheel, posted messages and sent messages (WM_SETCURSOR, WM_NCHITTEST,
  // WM_ACTIVATE) still wake it. The wheel is queued with the buttons (QS_MOUSEBUTTON); the SDK has no QS_MOUSEWHEEL flag.
  DWORD wake_mask = QS_KEY | QS_MOUSEBUTTON | QS_POSTMESSAGE | QS_SENDMESSAGE | QS_PAINT | QS_TIMER | QS_HOTKEY;
  if (focused_.load(std::memory_order_relaxed)) wake_mask |= QS_MOUSEMOVE;
  MsgWaitForMultipleObjectsEx(1, &wake_event_, idle_ms, wake_mask, MWMO_INPUTAVAILABLE);
}

bool UiHost::display_ready(UiWindow& window, bool strict) {
  if (!window.pace_ready && window.pace && WaitForSingleObject(window.pace, 0) == WAIT_OBJECT_0) window.pace_ready = true;
  if (strict) return frame_allowed_strict(window.pace != nullptr, window.pace_ready);
  return frame_allowed(window.pace != nullptr, window.pace_ready, now_us() - window.last_present_us);
}

// Why a frame is being drawn, for `ui.frame_stats`: every true flag counts once, so a window that draws with nothing visible
// changing shows which one keeps asking.
void UiHost::note_reasons(bool forced, bool store, bool dirty, bool moving, bool settle, const char* animation, bool images, bool retry) {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  if (forced) frame_stats_.reason("forced");
  if (store) frame_stats_.reason("store");
  if (dirty) frame_stats_.reason("dirty");
  if (moving) frame_stats_.reason("moving");
  if (settle) frame_stats_.reason("settle");
  if (animation) frame_stats_.reason(std::string("anim:") + animation);
  if (images) frame_stats_.reason("images");
  if (retry) frame_stats_.reason("retry");
}

HRESULT UiHost::make_target(UiWindow& window) {
  release(window.target);
  if (!window.swap || !device_) return E_FAIL;
  // Test-only (BUFFRX_UI_TEST_TARGET): this call fails as if the buffer could not be made. Nothing is reset.
  if (target_fault_applies(test_target_fault_, ++test_target_calls_)) {
    BX_LOG_NOTE("test fault: target call %d refused at %lld us", test_target_calls_, static_cast<long long>(now_us()));
    return E_FAIL;
  }
  ID3D11Texture2D* back = nullptr;
  HRESULT made = window.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
  if (SUCCEEDED(made) && back) made = device_->CreateRenderTargetView(back, nullptr, &window.target);
  else if (SUCCEEDED(made)) made = E_FAIL;  // a buffer that came back empty is no target either
  release(back);
  return made;
}

void UiHost::note_frame_failure(UiWindow& window, PresentOutcome outcome, HRESULT hr) {
  const int64_t now = now_us();
  window.retry = next_retry(window.retry, outcome, now);
  window.digest_valid = false;  // what was not shown is not a repeat: the next frame that gets through is presented
  window.dirty = false;         // the retry, not the dirty flag, asks for the next frame: a flag left set would spin the loop
  // A target that cannot be made is named once, with the device's own reason, so a report says which fault it was.
  if (window.retry.misses == 1) {
    const HRESULT removed = device_ ? device_->GetDeviceRemovedReason() : S_OK;
    BX_LOG_WARN("the %s window's frame did not present (0x%08lx, device 0x%08lx): retrying",
                window.tray ? "quick panel" : "panel", static_cast<unsigned long>(hr), static_cast<unsigned long>(removed));
  }
  // The episode asks for a rebuild once, at the attempt that spends it. Its slow re-arms do not ask again.
  if (retry_gave_up_now(window.retry) && escalates(outcome)) {
    if (may_rebuild(resource_rebuilds_)) {
      ++resource_rebuilds_;
      device_lost_ = true;  // the frame pass rebuilds the device, its swap chains and the atlases, as it does after a lost device
      BX_LOG_WARN("the interface gave up on its frame (0x%08lx); rebuilding its graphics device (%d of %d)",
                  static_cast<unsigned long>(hr), resource_rebuilds_, kResourceRebuilds);
      wake();
    } else {
      // Not rebuilt without limit: the re-arms go on for a minute, then only a deliberate input draws again.
      BX_LOG_ERROR("the interface could not draw after %d device rebuilds (0x%08lx); it retries once a second, then on the next input",
                   kResourceRebuilds, static_cast<unsigned long>(hr));
    }
  }
}

void UiHost::note_pass(double ms, uint32_t message) {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  if (ms > 12.0) ++hitches_over_12_;
  if (ms > 500.0) {
    ++hitches_over_500_;
    BX_LOG_WARN("the window thread held %.0f ms in one pass (last message %s): %s", ms, window_message_name(message).c_str(),
                stall_where(frame_report_).c_str());
    // A stall is when the lines just before it explain the most.
    if (ms > 3000.0) Log::instance().dump_recent("a window stall");
  }
  if (ms > worst_pass_ms_) {
    worst_pass_ms_ = ms;
    worst_message_ = message;
    worst_report_ = frame_report_;
  }
}

Json UiHost::frame_stats(bool reset) {
  FrameSummary summary;
  Json reasons = Json::object();
  int64_t presented = 0, skipped = 0, build_avg_us = 0, build_max_us = 0;
  int64_t digest_avg_us = 0, draw_avg_us = 0, present_avg_us = 0;
  double open_ms = 0;
  Json by_kind = Json::object();
  int hitches_12 = 0, hitches_500 = 0;
  double worst_ms = 0;
  uint32_t worst_msg = 0;
  std::string worst_text;
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    summary = frame_stats_.summary();
    for (int k = 0; k < kInputKinds; ++k) {
      const FrameSummary kind = frame_stats_.summary(static_cast<InputKind>(k));
      Json entry = Json::object();
      entry.set("inputs", Json(kind.inputs));
      entry.set("avg_ms", Json(kind.latency_avg_ms));
      entry.set("p95_ms", Json(kind.latency_p95_ms));
      entry.set("max_ms", Json(kind.latency_max_ms));
      by_kind.set(input_kind_name(static_cast<InputKind>(k)), entry);
    }
    presented = frame_stats_.presented();
    skipped = frame_stats_.skipped_frames();
    hitches_12 = hitches_over_12_;
    hitches_500 = hitches_over_500_;
    worst_ms = worst_pass_ms_;
    worst_msg = worst_message_;
    worst_text = worst_report_;
    if (reset) {
      hitches_over_12_ = hitches_over_500_ = 0;
      worst_pass_ms_ = 0;
      worst_message_ = 0;
      worst_report_.clear();
    }
    build_avg_us = frame_stats_.build_avg_us();
    digest_avg_us = frame_stats_.digest_avg_us();
    draw_avg_us = frame_stats_.draw_avg_us();
    present_avg_us = frame_stats_.present_avg_us();
    build_max_us = frame_stats_.build_max_us();
    open_ms = frame_stats_.open_ms();
    for (const auto& entry : frame_stats_.reasons()) reasons.set(entry.first, Json(entry.second));
    if (reset) frame_stats_.reset();
  }
  const int64_t passes = reset ? passes_.exchange(0, std::memory_order_relaxed) : passes_.load(std::memory_order_relaxed);
  Json out = Json::object();
  out.set("passes", Json(passes));
  out.set("paced", Json(paced_.load(std::memory_order_relaxed)));
  out.set("focused", Json(focused_.load(std::memory_order_relaxed)));
  out.set("game_running", Json(game_flag_.load(std::memory_order_relaxed)));
  out.set("frames", Json(summary.frames));
  out.set("presented", Json(presented));
  out.set("skipped", Json(skipped));
  out.set("build_avg_us", Json(build_avg_us));
  out.set("build_max_us", Json(build_max_us));
  out.set("digest_avg_us", Json(digest_avg_us));
  out.set("draw_avg_us", Json(draw_avg_us));
  out.set("present_avg_us", Json(present_avg_us));
  out.set("open_ms", Json(open_ms));
  out.set("reasons", reasons);
  out.set("gap_avg_ms", Json(summary.avg_ms));
  out.set("gap_p95_ms", Json(summary.p95_ms));
  out.set("gap_max_ms", Json(summary.max_ms));
  out.set("inputs", Json(summary.inputs));
  out.set("latency_avg_ms", Json(summary.latency_avg_ms));
  out.set("latency_p95_ms", Json(summary.latency_p95_ms));
  out.set("latency_max_ms", Json(summary.latency_max_ms));
  out.set("latency_by_kind", by_kind);
  // Phase 0.3 hitches (passes of the window thread) and the worst one, with its last message and frame report.
  Json hitches = Json::object();
  hitches.set("over_12_ms", Json(hitches_12));
  hitches.set("over_500_ms", Json(hitches_500));
  out.set("hitches", hitches);
  Json worst = Json::object();
  worst.set("ms", Json(worst_ms));
  worst.set("message", Json(static_cast<int64_t>(worst_msg)));
  worst.set("report", Json(worst_text));
  out.set("worst", worst);
  // Phase 0.1: the last window open, by phase (device, window, swap chain and target, interface backends), in ms.
  Json opened_in = Json::object();
  opened_in.set("device_ms", Json(open_marks_[0]));
  opened_in.set("window_ms", Json(open_marks_[1] - open_marks_[0]));
  opened_in.set("swap_ms", Json(open_marks_[2] - open_marks_[1]));
  opened_in.set("interface_ms", Json(open_marks_[3] - open_marks_[2]));
  opened_in.set("total_ms", Json(open_marks_[3]));
  out.set("open_breakdown", opened_in);
  return out;
}

void UiHost::process_requests() {
  std::vector<std::string> requests;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    requests.swap(requests_);
  }
  for (const std::string& view : requests) {
    if (view == "editor") start_editor();
    else if (view == "main") show_panel();
    else if (view == "compact") show_tray();
    else if (view == "confirm_buffer_stop") {
      if (main_ && main_->visible) show_panel();
      else show_tray();
      panel_.buffer_stop_open = true;
      store_.dirty = true;
    }
    else if (view == "tray") toggle_tray();
    else if (view == "hide") close_window();
    else if (view == "toggle") {
      if (tray_ && tray_->visible) {
        toggle_tray();  // the quick panel stays open when another app has the focus, so the hotkey is how it goes away
      } else if (main_ && main_->visible && main_->closing) {  // a toggle during the fade reverses it (D6)
        main_->closing = false;
        main_->dirty = true;
      } else if (main_ && main_->visible && !IsIconic(main_->hwnd)) {
        save_layout();
        begin_hide(*main_, false);
      } else {
        show_panel();
      }
    }
  }
}

void UiHost::request_editor(const std::vector<std::string>& files) {
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    editor_files_ = files;
    requests_.push_back("editor");
  }
  wake();
}

void UiHost::size_editor() {
  if (!editor_process_ || !main_ || !editor_mode_) return;
  RECT client{};
  GetClientRect(main_->hwnd, &client);
  const long inset = IsZoomed(main_->hwnd) || preview_fullscreen_ ? 0 : editor_resize_inset(main_->scale, client.right, client.bottom);
  for (HWND child = GetWindow(main_->hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(child, &pid);
    if (pid == editor_pid_) {
      if (editor_loading_ && IsWindowVisible(child)) {
        editor_loading_ = false;
        editor_loading_since_ = 0;
        main_->dirty = true;
      }
      RECT old{};
      GetWindowRect(child, &old);
      MapWindowPoints(nullptr, main_->hwnd, reinterpret_cast<POINT*>(&old), 2);
      if (old.left != inset || old.top != inset || old.right != client.right - inset || old.bottom != client.bottom - inset)
        SetWindowPos(child, HWND_TOP, inset, inset, client.right - 2 * inset, client.bottom - 2 * inset,
                     SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
      break;
    }
  }
}

void UiHost::start_editor() {
  if (editor_process_) return;
  std::vector<std::string> files;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    files.swap(editor_files_);
  }
  editor_return_quick_ = tray_ && tray_->visible;
  // Opening the editor leaves the panel's preview, full screen included: the editor takes the window in its panel form.
  panel_.preview_open = false;
  panel_.preview_fullscreen = false;
  editor_fullscreen_ = false;
  sync_preview_fullscreen();
  show_panel();
  if (!main_) return;
  GetWindowRect(main_->hwnd, &editor_return_rect_);
  editor_mode_ = true;
  editor_loading_ = true;
  editor_loading_since_ = GetTickCount();
  editor_returning_ = false;
  main_->dirty = true;
  web_clip_.release();
  if (!launch_editor(files, data_root_, editor_pid_, false, main_->hwnd)) {
    finish_editor();
    store_.toast(UiToast::error, tr("The editor did not open"), tr("Try opening the editor again."));
    return;
  }
  editor_process_ = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, editor_pid_);
  if (!editor_process_) {
    finish_editor();
    store_.toast(UiToast::error, tr("The editor did not open"), tr("Its process could not be monitored."));
  }
}

void UiHost::request_editor_close() {
  if (!main_) return;
  for (HWND child = GetWindow(main_->hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(child, &pid);
    if (pid == editor_pid_) { PostMessageW(child, WM_CLOSE, 0, 0); return; }
  }
}

void UiHost::return_from_editor() {
  editor_fullscreen_ = false;
  sync_preview_fullscreen();  // while it is still the editor's window: its own place and limits come back first
  editor_mode_ = false;
  editor_loading_ = false;
  editor_loading_since_ = 0;
  const bool expanded = editor_expanded_;
  editor_expanded_ = false;
  if (main_ && editor_return_rect_.right > editor_return_rect_.left) {
    if (expanded) {
      // Restoring through the window's placement lets Windows animate it down to where the panel was.
      WINDOWPLACEMENT placement{};
      placement.length = sizeof(placement);
      GetWindowPlacement(main_->hwnd, &placement);
      placement.flags = 0;
      placement.showCmd = IsIconic(main_->hwnd) ? SW_SHOWMINNOACTIVE : SW_SHOWNORMAL;
      placement.rcNormalPosition = editor_return_rect_;
      MONITORINFO monitor{};
      monitor.cbSize = sizeof(monitor);
      if (GetMonitorInfoW(MonitorFromRect(&editor_return_rect_, MONITOR_DEFAULTTONEAREST), &monitor))  // workspace coordinates
        OffsetRect(&placement.rcNormalPosition, monitor.rcMonitor.left - monitor.rcWork.left, monitor.rcMonitor.top - monitor.rcWork.top);
      SetWindowPlacement(main_->hwnd, &placement);
    } else {
      SetWindowPos(main_->hwnd, nullptr, editor_return_rect_.left, editor_return_rect_.top,
                   editor_return_rect_.right - editor_return_rect_.left, editor_return_rect_.bottom - editor_return_rect_.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
    }
    main_->dirty = true;
  }
}

void UiHost::finish_editor() {
  if (editor_process_) CloseHandle(editor_process_);
  editor_process_ = nullptr;
  editor_pid_ = 0;
  if (editor_mode_) return_from_editor();
  if (editor_return_quick_) show_tray();
  editor_return_quick_ = false;
  editor_returning_ = false;
}

void UiHost::show(const std::string& view) { request(view); }

void UiHost::show_panel() {
  if (!main_ && !open_window(false)) return;
  // SW_RESTORE would shrink an expanded editor: it only lifts a minimised window.
  if (editor_mode_) { ShowWindow(main_->hwnd, IsIconic(main_->hwnd) ? SW_RESTORE : SW_SHOW); SetForegroundWindow(main_->hwnd); return; }
  if (main_->visible && main_->closing) {  // a show during the fade cancels it (D6)
    main_->closing = false;
    main_->dirty = true;
    SetForegroundWindow(main_->hwnd);
    return;
  }
  // Only one window at a time: the quick panel goes away, with its swapchain, its context and its
  // font atlas. Two small windows on the screen at once is the duplicate this replaces.
  if (tray_) {
    save_layout();  // its size is remembered before the window that holds it goes
    destroy_window(tray_);
  }
  // A panel hidden while the display changed (a resolution, a scale, a monitor undocked) is fitted to its
  // work area and its own limits before it appears again, so it can never come back larger than allowed.
  if (IsZoomed(main_->hwnd)) ShowWindow(main_->hwnd, SW_RESTORE);
  // A full screen preview already fills its monitor: showing the panel keeps that place until the preview leaves.
  if (!preview_fullscreen_) {
    RECT current{};
    GetWindowRect(main_->hwnd, &current);
    const RECT placed = panel_place(work_area_for(main_->hwnd), main_->scale, current, true);
    if (!EqualRect(&placed, &current)) {
      SetWindowPos(main_->hwnd, nullptr, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      panel_rect_ = placed;
    }
  }
  if (!main_->visible) {
    main_->opening = true;
    std::lock_guard<std::mutex> lock(stats_mutex_);
    frame_stats_.opened(now_us());
  }
  ShowWindow(main_->hwnd, IsIconic(main_->hwnd) ? SW_RESTORE : SW_SHOW);
  // The first ShowWindow a window ever gets takes the STARTUPINFO's value instead of its argument -
  // Windows' rule - and the launcher starts the engine with CREATE_NO_WINDOW, so the panel would
  // stay hidden forever. SetWindowPos is not affected by that rule.
  SetWindowPos(main_->hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
  SetForegroundWindow(main_->hwnd);
  main_->visible = true;
  main_->dirty = true;
  store_.active = true;
  store_.refresh_library(0);
  store_.refresh_hotkeys();
}

// The quick panel: the tray panel, opened without the tray icon. The one small interface.
void UiHost::show_tray() {
  if (editor_mode_) { show_panel(); return; }
  if (!tray_ && !open_window(true)) return;
  if (tray_->visible && tray_->closing) {  // a show during the fade cancels it (D6)
    tray_->closing = false;
    tray_->dirty = true;
    SetForegroundWindow(tray_->hwnd);
    return;
  }
  // The big panel goes away with the same reason: one window at a time, one set of resources.
  if (main_) {
    save_layout();
    destroy_window(main_);
  }
  // The quick panel has no Help or keybinds sheet: switching to compact closes them with the main window.
  panel_.keys_open = false;
  panel_.keybinds_open = false;
  const RECT work = work_area_for(nullptr);
  const float scale = tray_->scale;
  const QuickSize size = quick_size_for(quick_w_, quick_h_, scale, work.right - work.left, work.bottom - work.top);
  const int width = static_cast<int>(size.width), height = static_cast<int>(size.height);
  const int margin = static_cast<int>(12 * scale);
  // Placed at the tray each time it has never been moved; after the user drags it, it stays where
  // they put it, at the size they gave it. The place is always fitted to the monitor it lands on, so 200% scaling (600
  // design units are 1440 physical pixels) and a taskbar along the top or the left cannot push it off-screen.
  int x = work.right - width - margin;
  int y = work.bottom - height - margin;
  if (quick_moved_ && quick_pos_.x >= 0) {
    x = quick_pos_.x;
    y = quick_pos_.y;
  }
  // A place on a monitor that has gone since (a laptop undocked) falls back to the primary one.
  const HMONITOR monitor = MonitorFromPoint(POINT{x, y}, MONITOR_DEFAULTTOPRIMARY);
  const RECT placed = tray_place(work_area_of(monitor), scale, POINT{x, y}, true, quick_w_, quick_h_);
  SetWindowPos(tray_->hwnd, quick_pinned_ ? HWND_TOPMOST : HWND_TOP, placed.left, placed.top, placed.right - placed.left,
               placed.bottom - placed.top, SWP_SHOWWINDOW);
  SetForegroundWindow(tray_->hwnd);
  if (!tray_->visible) {
    tray_->opening = true;
    std::lock_guard<std::mutex> lock(stats_mutex_);
    frame_stats_.opened(now_us());
  }
  tray_->visible = true;
  tray_->dirty = true;
  store_.active = true;
  store_.refresh_library(0);
}

// True when another window lies over some part of the quick panel, which is what happens once it is not pinned and
// something else is clicked.
static bool covered_by_another(HWND hwnd) {
  RECT rect{};
  if (!GetWindowRect(hwnd, &rect)) return false;
  const LONG w = rect.right - rect.left, h = rect.bottom - rect.top;
  const POINT points[5] = {{rect.left + w / 2, rect.top + h / 2}, {rect.left + w / 4, rect.top + h / 4}, {rect.left + 3 * w / 4, rect.top + h / 4},
                           {rect.left + w / 4, rect.top + 3 * h / 4}, {rect.left + 3 * w / 4, rect.top + 3 * h / 4}};
  for (const POINT& point : points) {
    const HWND at = GetAncestor(WindowFromPoint(point), GA_ROOT);
    if (at && at != hwnd) return true;
  }
  return false;
}

void UiHost::toggle_tray() {
  if (tray_ && tray_->visible && tray_->closing) {  // a second toggle during the fade reverses it (D6)
    tray_->closing = false;
    tray_->dirty = true;
    return;
  }
  if (tray_ && tray_->visible) {
    // Not pinned, it can be under another window: the tray icon then brings it forward instead of hiding it.
    if (!quick_pinned_ && !IsIconic(tray_->hwnd) && covered_by_another(tray_->hwnd)) {
      SetWindowPos(tray_->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
      SetForegroundWindow(tray_->hwnd);
      tray_->dirty = true;
      return;
    }
    begin_hide(*tray_, false);
    return;
  }
  show_tray();
}

void UiHost::set_pinned(bool pinned) {
  quick_pinned_ = pinned;
  quick_aside_ = false;
  if (tray_ && tray_->hwnd) {
    SetWindowPos(tray_->hwnd, pinned ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    tray_->dirty = true;
  }
  save_layout();
}

bool UiHost::any_visible() const { return windows_visible_.load(std::memory_order_relaxed); }

bool UiHost::audio_meter_visible() const {
  const bool visible = main_ && main_->visible;
  const bool minimized = visible && IsIconic(main_->hwnd);
  const bool view = !editor_mode_ && !panel_.preview_open && !panel_.share_open &&
                    (panel_.settings.empty() || panel_.settings == "audio");
  return audio_meter_wanted(visible, minimized, view, visible && main_->closing);
}

bool UiHost::foreground_is_ours() const {
  const HWND foreground = GetForegroundWindow();
  if (!foreground) return false;
  for (const HWND ours : {published_main_.load(std::memory_order_relaxed), published_tray_.load(std::memory_order_relaxed)}) {
    if (ours && ours == foreground && !IsIconic(ours)) return true;
  }
  return false;
}

// ---------------------------------------------------------------- UiShell

void UiHost::minimise() {
  if (drawing_ && !drawing_->tray) ShowWindow(static_cast<UiWindow*>(drawing_)->hwnd, SW_MINIMIZE);
}

// V2 (D6): the content fades out over kDurFast, then the window hides. A hide does not wait on anything else: the hotkey and the
// tray answer at once, and a second show during the fade cancels it (see show_tray and show_panel).
void UiHost::begin_hide(UiWindow& window, bool retire) {
  // Hiding the panel mid-rebind gives the hotkeys back: nothing else would, and the keyboard stays swallowed.
  if (!window.tray) cancel_recorder();
  if (editor_mode_ && !window.tray) { request_editor_close(); return; }
  if (!window.visible || window.closing) return;
  // A hidden panel plays nothing: the page and its browser go with the window's picture, and the preview with them.
  if (main_ && &window == main_.get()) {
    web_clip_.release();
    panel_.preview_open = false;
    panel_.preview_fullscreen = false;
    panel_.keys_open = false;
    panel_.keybinds_open = false;
  }
  if (!anim_enabled()) {
    ShowWindow(window.hwnd, SW_HIDE);
    window.visible = false;
    if (retire) (window.tray ? retire_tray_ : retire_main_) = true;
    return;
  }
  window.closing = true;
  window.closing_us = now_us();
  window.retire_on_hide = retire;
  window.dirty = true;
  wake();
}

void UiHost::finish_hides() {
  const int64_t now = now_us();
  for (UiWindow* window : {main_.get(), tray_.get()}) {
    if (!window || !window->closing || now - window->closing_us < static_cast<int64_t>(kDurFast * 1e6f)) continue;
    window->closing = false;
    ShowWindow(window->hwnd, SW_HIDE);
    window->visible = false;
    // Destroyed after the frame that draws it: a window cannot be destroyed while it draws.
    if (window->retire_on_hide) (window->tray ? retire_tray_ : retire_main_) = true;
    window->retire_on_hide = false;
  }
}

void UiHost::close_window() {
  panel_.buffer_stop_open = false;
  // Only one window exists at a time; the frame's own draw target wins, else whichever window is up.
  UiWindow* target = drawing_ ? static_cast<UiWindow*>(drawing_) : (main_ ? main_.get() : tray_.get());
  if (!target) return;
  if (!target->tray) cancel_recorder();
  // Remember the size before hiding either window: a snap or keyboard resize has no WM_EXITSIZEMOVE.
  save_layout();
  begin_hide(*target, true);
}

// ---------------------------------------------------------------- layout file

void UiHost::load_layout() {
  Json layout;
  if (!read_layout(layout)) return;
  const Json& panel = layout["panel"];
  panel_rect_ = RECT{static_cast<LONG>(panel["x"].as_int()), static_cast<LONG>(panel["y"].as_int()),
                     static_cast<LONG>(panel["x"].as_int() + panel["width"].as_int()),
                     static_cast<LONG>(panel["y"].as_int() + panel["height"].as_int())};
  // A place saved in physical pixels is only a place while its monitor is there: a laptop undocked, a
  // display unplugged or a resolution changed leaves a rectangle on no monitor at all. That one is
  // dropped (the panel opens centred on the primary work area); a reachable one is fitted to the work
  // area it is on, so a saved window larger than the screen cannot open that way.
  if (panel_rect_.right <= panel_rect_.left || panel_rect_.bottom <= panel_rect_.top || !rect_on_screen(panel_rect_)) {
    panel_rect_ = RECT{0, 0, 0, 0};
  } else {
    panel_rect_ = fit_to_work(panel_rect_, work_area_of(MonitorFromRect(&panel_rect_, MONITOR_DEFAULTTONEAREST)));
  }
  quick_pos_ = POINT{static_cast<LONG>(layout["quick"]["x"].as_int(-1)), static_cast<LONG>(layout["quick"]["y"].as_int(-1))};
  quick_moved_ = layout["quick"]["moved"].as_bool();
  quick_pinned_ = layout["quick"]["pinned"].as_bool();
  // The size is kept in design units, so a monitor with another scale gives the same panel; a file with none, or one from
  // before it could be sized, opens at the default. The limits are applied when a window is placed.
  const int64_t quick_width = layout["quick"]["width"].as_int(0), quick_height = layout["quick"]["height"].as_int(0);
  if (quick_width > 0 && quick_height > 0) {
    quick_w_ = quick_stored_width(static_cast<float>(quick_width));
    quick_h_ = static_cast<float>(quick_height);
  }
  // The quick panel's own place, on a monitor that has gone since: it opens by the tray again.
  if (quick_moved_ && (quick_pos_.x < 0 || MonitorFromPoint(quick_pos_, MONITOR_DEFAULTTONULL) == nullptr)) quick_moved_ = false;
  layout_from(layout);
}

void UiHost::set_preview_fullscreen(bool on) {
  if (on && !panel_.preview_open) on = false;
  if (panel_.preview_fullscreen == on) return;
  panel_.preview_fullscreen = on;
  if (main_) main_->dirty = true;
  wake();
}

void UiHost::sync_preview_fullscreen() {
  const bool want = main_ && main_->hwnd && (editor_mode_ ? editor_fullscreen_ : panel_.preview_open && panel_.preview_fullscreen);
  if (want && !preview_fullscreen_) {
    RECT current{};
    GetWindowRect(main_->hwnd, &current);
    preview_normal_rect_ = current;
    preview_normal_style_ = GetWindowLongPtrW(main_->hwnd, GWL_STYLE);
    preview_fullscreen_ = true;
    if (!editor_mode_) panel_rect_ = current;  // the editor's size is never the panel's
    round_corners(main_->hwnd, false);
    SetWindowLongPtrW(main_->hwnd, GWL_STYLE, (preview_normal_style_ & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
    const RECT monitor = monitor_bounds(main_->hwnd);
    SetWindowPos(main_->hwnd, HWND_TOP, monitor.left, monitor.top, monitor.right - monitor.left,
                 monitor.bottom - monitor.top, SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    main_->dirty = true;
    main_->digest_valid = false;
  } else if (!want && preview_fullscreen_) {
    preview_fullscreen_ = false;
    if (main_ && main_->hwnd) {
      if (preview_normal_style_) SetWindowLongPtrW(main_->hwnd, GWL_STYLE, preview_normal_style_);
      round_corners(main_->hwnd, true);
      const RECT work = work_area_for(main_->hwnd);
      const bool has_place = preview_normal_rect_.right > preview_normal_rect_.left &&
                             preview_normal_rect_.bottom > preview_normal_rect_.top;
      // An expanded editor goes back to the work area it filled; the editor's own limits would shrink it.
      const RECT placed = editor_mode_ && editor_expanded_
                              ? work
                              : panel_place(work, main_->scale, has_place ? preview_normal_rect_ : panel_rect_, has_place, editor_mode_);
      SetWindowPos(main_->hwnd, nullptr, placed.left, placed.top, placed.right - placed.left,
                   placed.bottom - placed.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
      if (!editor_mode_) panel_rect_ = placed;
      main_->dirty = true;
      main_->digest_valid = false;
    }
    preview_normal_style_ = 0;
    preview_normal_rect_ = RECT{0, 0, 0, 0};
  }
  if (!panel_.preview_open && panel_.preview_fullscreen) panel_.preview_fullscreen = false;
}

void UiHost::save_layout() {
  if (main_ && main_->hwnd && !editor_mode_ && !preview_fullscreen_ && !panel_.preview_fullscreen) {
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    GetWindowPlacement(main_->hwnd, &placement);
    panel_rect_ = placement.rcNormalPosition;
  }
  if (tray_ && tray_->hwnd) {
    // The quick panel keeps its size in design units so another monitor's scale keeps it; reading the
    // live rect catches a snap or keyboard resize that never sent WM_EXITSIZEMOVE.
    RECT quick{};
    GetWindowRect(tray_->hwnd, &quick);
    quick_w_ = quick_design(quick.right - quick.left, tray_->scale);
    quick_h_ = quick_design(quick.bottom - quick.top, tray_->scale);
  }
  Json layout = Json::object();
  Json panel = Json::object();
  panel.set("x", Json(static_cast<int64_t>(panel_rect_.left)));
  panel.set("y", Json(static_cast<int64_t>(panel_rect_.top)));
  panel.set("width", Json(static_cast<int64_t>(panel_rect_.right - panel_rect_.left)));
  panel.set("height", Json(static_cast<int64_t>(panel_rect_.bottom - panel_rect_.top)));
  layout.set("panel", panel);
  Json quick = Json::object();
  quick.set("x", Json(static_cast<int64_t>(quick_pos_.x)));
  quick.set("y", Json(static_cast<int64_t>(quick_pos_.y)));
  quick.set("moved", Json(quick_moved_));
  quick.set("pinned", Json(quick_pinned_));
  quick.set("width", Json(static_cast<int64_t>(std::lround(quick_w_))));
  quick.set("height", Json(static_cast<int64_t>(std::lround(quick_h_))));
  layout.set("quick", quick);
  layout_into(layout);
  const std::string path = data_root_ + fs::kSep + "ui.json";
  write_file_atomic(path, layout.dump(2));
}

// ---------------------------------------------------------------- the frame

void UiHost::apply_inputs() {
  std::vector<InputRequest> inputs;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    inputs.swap(inputs_);
  }
  const uint32_t now = GetTickCount();
  std::vector<InputRequest> waiting;
  for (InputRequest& request : inputs) {
    const Json& args = request.args;
    UiWindow* window = args["window"].as_string("main") == "tray" ? tray_.get() : main_.get();
    if (!window || !window->visible || !window->imgui) {
      // The window it is for is not on screen yet (ui.show and the click in one breath): keep it for a moment instead
      // of dropping it, and never so long that it fires at a picture the caller was not looking at.
      if (now - request.queued_ms <= kInputQueueMs) waiting.push_back(request);
      continue;
    }
    feed_input(*window, args);
    if (window->input_fresh && test_present_fault_ != PresentFault::none)
      BX_LOG_NOTE("test fault: deliberate input at %lld us", static_cast<long long>(now_us()));
  }
  if (!waiting.empty()) {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    inputs_.insert(inputs_.begin(), waiting.begin(), waiting.end());  // still first in line
  }
}

namespace {
// Adds "name N ms" to a frame report when a part of the frame took long enough to matter.
void time_part(std::string& report, const char* name, uint32_t started) {
  const uint32_t took = GetTickCount() - started;
  if (took < 20) return;
  if (!report.empty()) report += ", ";
  report += std::string(name) + " " + std::to_string(took) + " ms";
}
}  // namespace

void UiHost::frame() {
  if (!started_) return;
  // The graphics device went away under us (a driver reset, a TDR): every swap chain and texture went with it. The
  // device, the windows and their atlases are rebuilt by this pass rather than drawn into every frame.
  if (device_lost_) {
    device_lost_ = false;
    const bool had_main = main_ && main_->visible, had_tray = tray_ && tray_->visible;
    BX_LOG_WARN("the interface lost its graphics device; rebuilding it");
    // An embedded editor's child window died with the panel. Leave editor mode first, or the rebuilt panel would
    // draw nothing and its close button would post to a window that no longer exists. The editor gets the same
    // grace period as one whose window never arrived.
    if (editor_mode_ && editor_process_) {
      // One already given up on is ended now, not orphaned by this one taking the slot.
      if (editor_end_process_) {
        TerminateProcess(editor_end_process_, 0);
        CloseHandle(editor_end_process_);
        editor_end_process_ = nullptr;
      }
      editor_end_process_ = editor_process_;
      editor_process_ = nullptr;
      editor_end_at_ = GetTickCount() + kEditorKillGraceMs;
      request_editor_close();
      finish_editor();
    }
    release_device();
    if (had_main) show_panel();
    else if (had_tray) show_tray();
  }
  // An editor that was given up on is ended once its grace period is over, unless it went by itself.
  if (editor_end_process_) {
    const bool gone = WaitForSingleObject(editor_end_process_, 0) == WAIT_OBJECT_0;
    if (gone || static_cast<int32_t>(GetTickCount() - editor_end_at_) >= 0) {
      if (!gone) {
        BX_LOG_WARN("the editor did not close after its loading timeout; ending it");
        TerminateProcess(editor_end_process_, 0);
      }
      CloseHandle(editor_end_process_);
      editor_end_process_ = nullptr;
    }
  }
  if (editor_process_) {
    if (WaitForSingleObject(editor_process_, 0) == WAIT_OBJECT_0) {
      DWORD code = 0;
      GetExitCodeProcess(editor_process_, &code);
      const bool returning = editor_returning_;
      finish_editor();
      if (code != 0 && !returning) store_.toast(UiToast::error, tr("The editor closed unexpectedly"), tr("Open the editor again to continue."));
    }
    else {
      size_editor();
      // Alive but its window never arrived: the panel would stay on "LOADING EDITOR" with every control disabled,
      // close included. Let go of it, ask it to close, and end it after the grace period if it does not.
      const uint32_t at = GetTickCount();
      if (editor_loading_ && !editor_loading_since_) editor_loading_since_ = at;
      if (editor_loading_ && at - editor_loading_since_ > kEditorLoadTimeoutMs) {
        editor_loading_since_ = 0;
        editor_end_process_ = editor_process_;
        editor_process_ = nullptr;
        editor_end_at_ = at + kEditorKillGraceMs;
        request_editor_close();
        finish_editor();
        store_.toast(UiToast::error, tr("The editor did not open"), tr("Try opening the editor again."));
      }
    }
  }
  // The offer was answered or dismissed: the same clipboard text may be offered again if it is copied
  // again (the clipboard sequence changes), instead of staying muted for the rest of the run.
  if (panel_.link_offer.empty() && !offered_link_.empty()) offered_link_.clear();
  const uint32_t now = GetTickCount();
  frame_report_.clear();
  uint32_t part = GetTickCount();
  process_requests();
  time_part(frame_report_, "opening windows", part);
  finish_hides();  // a hide whose fade is over hides its window now (V2)
  // Windows can mark a quiet, covered panel as not responding even while this loop continues to run.
  // A queued message to the window clears that state. Post from this thread, so a genuinely blocked
  // window thread cannot keep itself looking responsive. No messages are posted while windows are hidden.
  for (UiWindow* window : {main_.get(), tray_.get()}) {
    if (window && window->visible && now - window->last_message_pulse_ms >= 1000) {
      window->last_message_pulse_ms = now;
      if (!IsIconic(window->hwnd)) PostMessageW(window->hwnd, WM_NULL, 0, 0);
    }
  }
  // A pinned quick panel steps aside while a fullscreen game runs: a topmost window over it can cost the game its direct flip (and
  // its focus). It comes back on top when the game is gone.
  if (tray_ && tray_->visible && quick_pinned_ && now - pinned_checked_ms_ > 500) {
    pinned_checked_ms_ = now;
    const bool aside = GetForegroundWindow() != tray_->hwnd && fullscreen_app_running();
    if (aside != quick_aside_) {
      quick_aside_ = aside;
      SetWindowPos(tray_->hwnd, aside ? HWND_NOTOPMOST : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
  }
  apply_inputs();
  sync_pad_nav();
  // A pad press is input like a keystroke: the pass that wakes for it draws it, instead of the edge waiting
  // for some unrelated repaint. While a direction is held, keep waking for its repeat cadence.
  const int64_t pad_now_ms = static_cast<int64_t>(GetTickCount64());
  const bool pad_repeat = pad_nav_on_ && pad_nav_dir_ != 0 &&
                          pad_nav_repeat_due(pad_now_ms, pad_nav_first_ms_, pad_nav_last_ms_);
  const bool pad_urgent = pad_pending_.exchange(false) || pad_repeat;
  if (pad_urgent) {
    if (main_ && main_->visible) main_->dirty = true;
    if (tray_ && tray_->visible) tray_->dirty = true;
  }

  // A capture opens what it needs and waits for the images on it to load (or a second and a half).
  static uint32_t capture_started = 0;
  Capture capture;
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    capture = capture_;
  }
  UiWindow* capture_window = nullptr;
  if (!capture.pending) capture_started = 0;  // a capture that timed out leaves nothing behind
  const bool small_view = capture.view == "tray" || capture.view == "compact";
  if (capture.pending) {
    if (!capture_started) {
      capture_started = now;
      prepare_capture(capture.view, [this](bool small) {
        if (!small) show_panel();
        else if (!tray_ || !tray_->visible) show_tray();
      });
    }
    if (capture.view == "current") capture_window = tray_ && tray_->visible ? tray_.get() : main_.get();
    else capture_window = small_view ? tray_.get() : main_.get();
    if (capture_window && !capture_window->visible) capture_window = nullptr;
  }

  wait_hint_ms_ = 250;  // a quiet window's next deadline: the game and pinned checks (500 ms) run on a pass at least every 250 ms
  part = GetTickCount();
  bool changed = service_store(now);
  time_part(frame_report_, "replies and events", part);
  sync_preview_fullscreen();
  part = GetTickCount();
  if (device_) {
    // A few textures a frame, not every decoded image at once: a library that scrolls into view
    // used to create dozens of textures in one frame on the window thread.
    const bool uploaded = images_.upload(4, [this](const uint8_t* bgra, int width, int height) -> ImTextureID {
      D3D11_TEXTURE2D_DESC description{};
      description.Width = static_cast<UINT>(width);
      description.Height = static_cast<UINT>(height);
      description.MipLevels = 1;
      description.ArraySize = 1;
      description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      description.SampleDesc.Count = 1;
      description.Usage = D3D11_USAGE_IMMUTABLE;
      description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA data{bgra, static_cast<UINT>(width * 4), 0};
      ID3D11Texture2D* texture = nullptr;
      ID3D11ShaderResourceView* view = nullptr;
      if (SUCCEEDED(device_->CreateTexture2D(&description, &data, &texture))) {
        device_->CreateShaderResourceView(texture, nullptr, &view);
      }
      release(texture);
      return static_cast<ImTextureID>(reinterpret_cast<intptr_t>(view));
    });
    bool released = false;
    // 256 MiB of BGRA textures: a count of 96 entries said nothing about their size, and browsing 4K/8K screenshots
    // at 100% zoom could hold gigabytes in the cache.
    images_.trim([&released](ImTextureID texture) {
      reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<intptr_t>(texture))->Release();
      released = true;
    }, 256u * 1024u * 1024u);
    changed = uploaded || changed;
    // The digest sees texture handles, not pixels, and a freed handle can come back for another picture: the next frame goes out.
    if (uploaded || released) {
      for (UiWindow* window : {main_.get(), tray_.get()}) {
        if (window) window->digest_valid = false;
      }
    }
  }
  time_part(frame_report_, "image uploads", part);

  // The library's characters decide the font atlas: a new one (a game folder in Japanese) rebuilds it.
  // Read only when a list arrives or the capture target changes, never on every pass.
  const bool grew = collect_library_glyphs();
  if (grew) {
    if (main_) main_->fonts_stale = true;
    if (tray_) tray_->fonts_stale = true;
  }

  const int scale_percent = std::clamp(static_cast<int>(store_.config["ui_scale_percent"].as_int(ui_scale_percent_)), 75, 150);
  ui_scale_percent_ = scale_percent;
  for (UiWindow* window : {main_.get(), tray_.get()}) {
    if (!window || !window->hwnd) continue;
    const RECT work = work_area_for(window->hwnd);
    const float requested = window_scale(window->tray, window_dpi(window->hwnd), ui_scale_percent_);
    const float next = window->tray ? requested : panel_scale_to_fit(requested, work.right - work.left, work.bottom - work.top);
    if (std::fabs(next - window->scale) < 0.0001f) continue;
    if (!window->tray && preview_fullscreen_) {
      // Full screen owns its monitor: a scale change rebuilds the fonts, never the window's place or size.
      window->scale = next;
      window->fonts_stale = true;
      window->dirty = true;
      changed = true;
      continue;
    }
    const float ratio = window->scale > 0 ? next / window->scale : 1.0f;
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    const bool minimized = IsIconic(window->hwnd) && GetWindowPlacement(window->hwnd, &placement);
    RECT rect{};
    if (minimized) rect = placement.rcNormalPosition;
    else GetWindowRect(window->hwnd, &rect);
    rect.right = rect.left + static_cast<LONG>(std::lround((rect.right - rect.left) * ratio));
    rect.bottom = rect.top + static_cast<LONG>(std::lround((rect.bottom - rect.top) * ratio));
    window->scale = next;
    window->fonts_stale = true;
    window->dirty = true;
    panel_.deck_pad = 0;
    panel_.deck_pad_seen = -1;
    panel_.deck_fill_ready = false;
    const RECT placed = window->tray ? tray_place(work, next, quick_pos_, quick_moved_, quick_w_, quick_h_)
                                     : panel_place(work, next, rect, true, editor_mode_);
    if (minimized) {
      placement.rcNormalPosition = placed;
      SetWindowPlacement(window->hwnd, &placement);
    } else {
      SetWindowPos(window->hwnd, nullptr, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (!window->tray) panel_rect_ = placed;
    changed = true;
  }

  windows_visible_.store((main_ && main_->visible) || (tray_ && tray_->visible), std::memory_order_relaxed);
  published_main_.store(main_ && main_->visible ? main_->hwnd : nullptr, std::memory_order_relaxed);
  published_tray_.store(tray_ && tray_->visible ? tray_->hwnd : nullptr, std::memory_order_relaxed);
  const bool store_changed = store_.dirty || changed;
  UiWindow* paced = nullptr;
  // A fullscreen game running while a window is open (it sits on another screen): the interface stops following the display.
  if ((main_ && main_->visible) || (tray_ && tray_->visible)) {
    if (now - game_checked_ms_ > 500) {
      game_checked_ms_ = now;
      game_running_ = fullscreen_app_running();
    }
  } else {
    game_running_ = false;
  }
  game_flag_.store(game_running_, std::memory_order_relaxed);
  for (UiWindow* window : {main_.get(), tray_.get()}) {
    if (!window) continue;
    // A hidden or minimized window keeps no pending present: it does no GPU work, and its restore (WM_SIZE, WM_ACTIVATE) asks for a frame.
    if (!window->visible || IsIconic(window->hwnd)) {
      window->retry = retry_while_shown(window->retry, false);
      window->input_fresh = false;
      continue;
    }
    // The picture's surface stays under every other child (the clip page, the editor): a new child or an activation can raise it.
    if (window->surface && GetWindow(window->surface, GW_HWNDNEXT))
      SetWindowPos(window->surface, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    const bool forced = window == capture_window;
    ViewEnv env{store_, images_, *this, panel_, now};
    const Animation animation = animation_reason(env);
    const bool images_busy = images_.loading();
    // What is on screen may need a frame by its own period (a blink on the half second, a spinner at ~30 a second); thumbnails
    // still loading keep the old 62 a second.
    const int64_t current_us = now_us();
    const bool animation_due = animation.name && animation_frame_due(animation.period_ms, animation.aligned, current_us, window->last_present_us);
    const bool spinning = window->spinning && animation_frame_due(kSpinnerMs, false, current_us, window->last_present_us);
    const int64_t since_present = current_us - window->last_present_us;
    window->focused = GetForegroundWindow() == window->hwnd;
    // A frame the display did not take (busy, covered, a target that could not be made) is owed until it shows, or until its attempts
    // are spent and its slow re-arms are too. While it is owed, the ordinary causes below wait for it. Deliberate input, a capture and
    // a pad press draw at once (`fresh`), and a spent window that gets one starts a new episode and is granted one rebuild.
    const bool fresh = forced || pad_urgent || window->input_fresh;
    if (fresh && window->retry.gave_up) {
      window->retry = PresentRetry{};
      if (may_grant_rebuild(resource_rebuilds_, current_us, last_rebuild_grant_us_)) {
        resource_rebuilds_ = grant_rebuild(resource_rebuilds_);
        last_rebuild_grant_us_ = current_us;
      }
    }
    const bool retry = retry_due(window->retry, current_us, true);
    const bool held = retry_holds(window->retry, retry, fresh);
    // Something asked for this frame (an input, new data), or something moves slowly and is due again.
    // `urgent` follows the display; the settle frame after an input (a tooltip finishing) and the slow animations do not.
    const bool pending = forced || store_changed || window->dirty || window->moving;
    // Held content stays pending: store_.dirty is cleared below, so the frame at the retry's deadline finds the flag here.
    if (held && pending) window->dirty = true;
    const bool urgent = pending && !held;
    const bool settle = settle_due(window->settle_us, current_us);
    // A game holds a frame like a slow one only while it runs and this window is not the one the user operates (Phase 1.3).
    const bool game_holds = game_running_ && !window->focused;
    const bool urgent_due =
        (urgent && window_frame_due(window->focused, forced, game_holds, since_present)) ||
        ((pad_urgent || window->input_fresh) && !held);
    // The loop wakes for the gap's end rather than polling at the 20 ms pass.
    if (urgent && !urgent_due) {
      const int64_t gap = window->focused ? kSlowFrameGapUs : kUnfocusedGapUs;
      wait_hint_ms_ = std::min<uint32_t>(wait_hint_ms_, static_cast<uint32_t>((gap - since_present) / 1000 + 1));
    }
    const bool images_due = images_busy && slow_frame_due(since_present) && (window->focused || since_present >= kUnfocusedGapUs);
    const bool badge_due = window->update_badge_redraw_us != 0 && current_us >= window->update_badge_redraw_us;
    const bool ambient_due = !held && (images_due || settle || animation_due || spinning || badge_due);
    // What is still pending sets the next pass: an animation's period, a spinner's 33 ms, thumbnails still loading, a settle frame.
    // A held window sets none of these: it draws at its retry's deadline, and a wake per animation period would be the poll it avoids.
    if (!held) {
      if (animation.name) wait_hint_ms_ = std::min<uint32_t>(wait_hint_ms_, std::max<uint32_t>(animation.period_ms, 20u));
      if (window->spinning || window->moving || images_busy) wait_hint_ms_ = std::min<uint32_t>(wait_hint_ms_, window->spinning ? 33u : 20u);
      if (window->settle_us != 0)
        wait_hint_ms_ = std::min<uint32_t>(wait_hint_ms_, static_cast<uint32_t>(std::max<int64_t>(4, (window->settle_us - current_us) / 1000 + 1)));
    }
    if (window->retry.due_us != 0) wait_hint_ms_ = std::min<uint32_t>(wait_hint_ms_, retry_wait_ms(window->retry, current_us));
    if (urgent_due || ambient_due || retry) {
      // A pad or keyboard input draws at once: waiting for the display's next slot adds a full frame of lag.
      if (forced || pad_urgent || window->input_fresh || display_ready(*window, game_holds)) {
        part = GetTickCount();
        note_reasons(forced, store_changed, window->dirty, window->moving, settle,
                     badge_due ? "update_badge" : animation.name, images_busy, retry);
        if (badge_due) window->update_badge_redraw_us = 0;
        render(*window, false, !game_holds);
        if (!window->dirty) window->input_fresh = false;  // keep input_fresh when ImGui queued an immediate nav follow-up frame
        if (settle) window->settle_us = 0;  // drawn: the frame that follows the input is answered
        // A render that returned without an attempt (no context or swap chain) leaves a due retry due: move it on, or the loop polls at 4 ms.
        if (retry && retry_pending(window->retry) && window->retry.due_us <= current_us) window->retry = retry_later(window->retry, current_us);
        time_part(frame_report_, window->tray ? "drawing the tray panel" : "drawing the panel", part);
      } else {
        // Held back for the display: a due retry asks again on the busy deadline. No attempt was made, so none is counted against
        // the episode, and a strict-game window costs one pass per deadline, not a poll.
        if (retry) window->retry = retry_later(window->retry, current_us);
        if (urgent) window->dirty = true;  // the store's flag is cleared below, this one is not
        if (badge_due) window->update_badge_redraw_us = current_us + kSpinnerMs * 1000;
      }
      // An asked-for frame may be followed by more: the loop waits for the display's next frame instead of sleeping. A window
      // without a target has nothing to wait for: its frame failed and is retried on the deadline.
      if (urgent_due && window->pace && window->target && !game_holds) paced = window;
    } else if (urgent) {
      window->dirty = true;  // capped while a game runs: the next pass draws it
    }
    if (pad_nav_on_ && pad_nav_dir_ != 0) wait_hint_ms_ = std::min<uint32_t>(wait_hint_ms_, 8u);
    if (window->dirty && window->input_fresh) wait_hint_ms_ = 0u;
  if (!held && window->update_badge_redraw_us != 0) {
      const auto wait_ms = static_cast<uint32_t>(std::max<int64_t>(1, (window->update_badge_redraw_us - now_us() + 999) / 1000));
      wait_hint_ms_ = std::min(wait_hint_ms_, wait_ms);
    }
  }
  store_.dirty = false;

  // Windows that were closed are destroyed here, after the frame that drew them: a closed window
  // gives its swapchain, its ImGui context and its font atlas back.
  if (retire_main_) {
    retire_main_ = false;
    destroy_window(main_);
  }
  if (retire_tray_) {
    retire_tray_ = false;
    destroy_window(tray_);
  }
  paced_window_ = (paced && (paced == main_.get() || paced == tray_.get())) ? paced : nullptr;
  paced_.store((main_ && main_->visible && main_->pace) || (tray_ && tray_->visible && tray_->pace), std::memory_order_relaxed);
  focused_.store((main_ && main_->visible && main_->focused) || (tray_ && tray_->visible && tray_->focused), std::memory_order_relaxed);

  if (capture.pending && capture_window && capture_started &&
      (now - capture_started > 1500 || (now - capture_started > 400 && !images_.loading()))) {
    capture_started = 0;
    render(*capture_window, true);
  } else if (capture.pending && !capture_window && capture_started && now - capture_started > 3000) {
    capture_started = 0;
    std::lock_guard<std::mutex> lock(requests_mutex_);
    // "current" opens nothing: with nothing on screen there is nothing it could have captured, and
    // telling the caller a window could not be opened names the wrong fault.
    capture_.error = capture.view == "current" ? "no window is open" : "the window could not be opened";
    capture_.done = true;
    capture_.pending = false;
    capture_done_.notify_all();
  }

  // Nothing open: let the device, the windows and every texture go after a while.
  if (device_ && !any_visible() && !capture.pending) {
    if (!hidden_since_) hidden_since_ = now;
    store_.active = false;
    if (now - hidden_since_ > kReleaseAfterMs) release_device();
  } else {
    hidden_since_ = 0;
  }
}

void UiHost::render(UiWindow& window, bool for_capture, bool vsync) {
  // No context or swap chain: nothing to draw with (the device is rebuilt by its own path).
  if (!window.imgui || !window.swap) return;
  // No render target (a resize that could not make one, or a failed attempt): make it now. A target that still cannot be made
  // is retried on the frame pass's deadline; nothing is presented that was never drawn.
  if (!window.target) {
    if (const HRESULT made = make_target(window); FAILED(made)) {
      if (!for_capture) {
        note_frame_failure(window, PresentOutcome::no_target, made);
      } else {
        // A capture must answer, or its caller waits for a frame that will never come.
        std::lock_guard<std::mutex> lock(requests_mutex_);
        capture_.ok = false;
        capture_.error = "the window has no frame";
        capture_.done = true;
        capture_.pending = false;
        capture_done_.notify_all();
      }
      return;
    }
  }
  ImGui::SetCurrentContext(window.imgui);
  drawing_ = &window;
  const std::string theme = store_.theme();
  if (window.language != l10n::version()) window.fonts_stale = true;
  window.language = l10n::version();
  if (window.fonts_stale || window.theme != theme) {
    const float scale = window.scale;
    if (window.fonts_stale || scale != window.scale) {
      const uint32_t fonts_started = GetTickCount();
      window.scale = scale;
      ImGui_ImplDX11_InvalidateDeviceObjects();
      if (!build_fonts(ImGui::GetIO().Fonts, font_dir_, window.scale, glyphs_, window.glyph_ranges, window.fonts)) {
        BX_LOG_WARN("the interface fonts were not found in %s; using ImGui's own", font_dir_.c_str());
        ImGui::GetIO().Fonts->Clear();
        ImFont* fallback = ImGui::GetIO().Fonts->AddFontDefault();
        window.fonts = Fonts{fallback, fallback, fallback, fallback, fallback, fallback, fallback, fallback, fallback, fallback};
      }
      ImGui_ImplDX11_CreateDeviceObjects();
      capitalise_glyphs(ImGui::GetIO().Fonts, window.fonts.reading != window.fonts.body ? window.fonts.reading : nullptr);
      window.fonts_stale = false;
      time_part(frame_report_, "building the fonts", fonts_started);
    }
    window.theme = theme;
    apply_style(palette_for(theme), window.scale);
  }
  window.fonts_due = false;  // the atlas is rebuilt before anything is drawn with it
  const Palette palette = palette_for(theme);
  set_theme(&palette, &window.fonts, window.scale);

  const float clear[4] = {to_vec(palette.canvas).x, to_vec(palette.canvas).y, to_vec(palette.canvas).z, 1.0f};
  int64_t digest_us = 0;
  bool nav_followup = false;
  // Two-pass CPU nav resolution: ImGui evaluates keyboard/controller NavMove requests at EndFrame(),
  // so the moved focus highlight renders on the next frame. When Pass 0 produces an identical frame
  // while queuing a nav move, immediately run Pass 1 (~0.25 ms CPU, zero GPU work) so the new focus
  // presents on THIS exact wake cycle with 0 ms extra delay for both keyboard and controller!
  for (int nav_pass = 0; nav_pass < 2; ++nav_pass) {
    window.drag.clear();
    window.no_drag.clear();
    const int64_t build_started_us = now_us();
    if (nav_pass == 0) inject_pad_nav();
    else panel_.pad = PadFrame{};
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    const bool just_opened = window.opening;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    int display_w = 0, display_h = 0;
    if (GetMonitorInfoW(MonitorFromWindow(window.hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
      display_w = static_cast<int>(monitor.rcMonitor.right - monitor.rcMonitor.left);
      display_h = static_cast<int>(monitor.rcMonitor.bottom - monitor.rcMonitor.top);
    }
    build_view(window, palette, display_w, display_h, for_capture);
    shift_draw_data(ImGui::GetDrawData(), 0.0f, rise_);
    if (!for_capture) {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      frame_stats_.built(now_us() - build_started_us);
    }

    if (!for_capture) {
      const int64_t digest_t0 = now_us();
      const uint64_t digest = draw_digest(ImGui::GetDrawData(), clear);
      digest_us = now_us() - digest_t0;
      const bool same = frame_is_repeat(window.digest_valid, digest, window.digest, just_opened, size_move_started_, window.moving);
      window.digest = digest;
      window.digest_valid = true;
      if (same) {
        if (nav_pass == 0 && nav_moved_) continue;  // immediately run Pass 1 to paint the resolved focus move!
        wheel_this_frame_ = false;
        window.dirty = false;
        window.last_present_us = now_us();
        std::lock_guard<std::mutex> lock(stats_mutex_);
        frame_stats_.skipped(window.last_present_us);
        drawing_ = nullptr;
        return;
      }
      // If Pass 0 changed something AND also queued a nav move (e.g. switched tab + moved focus), schedule 1 crisp follow-up.
      nav_followup = nav_pass == 0 && nav_queued_;
      break;
    } else {
      window.digest_valid = false;
      break;
    }
  }
  const int64_t draw_t0 = now_us();
  context_->OMSetRenderTargets(1, &window.target, nullptr);
  context_->ClearRenderTargetView(window.target, clear);
  ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
  const int64_t draw_us = now_us() - draw_t0;
  wheel_this_frame_ = false;  // the wheel lifted NoScrollWithMouse for this frame only

  if (for_capture) {
    std::string error;
    bool ok = false;
    ID3D11Texture2D* back = nullptr;
    window.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
    if (back) {
      D3D11_TEXTURE2D_DESC description{};
      back->GetDesc(&description);
      description.Usage = D3D11_USAGE_STAGING;
      description.BindFlags = 0;
      description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      description.MiscFlags = 0;
      ID3D11Texture2D* staging = nullptr;
      if (SUCCEEDED(device_->CreateTexture2D(&description, nullptr, &staging))) {
        context_->CopyResource(staging, back);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
          std::vector<uint8_t> pixels(static_cast<size_t>(description.Width) * description.Height * 4);
          for (UINT row = 0; row < description.Height; ++row) {
            std::memcpy(pixels.data() + static_cast<size_t>(row) * description.Width * 4,
                        static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(row) * mapped.RowPitch,
                        static_cast<size_t>(description.Width) * 4);
          }
          context_->Unmap(staging, 0);
          for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 0xFF;  // opaque, whatever DWM left
          std::string path;
          {
            std::lock_guard<std::mutex> lock(requests_mutex_);
            path = capture_.path;
          }
          ok = encode_image(pixels.data(), static_cast<int>(description.Width), static_cast<int>(description.Height), path,
                                false, error);
        } else {
          error = "the frame could not be read back";
        }
        release(staging);
      } else {
        error = "no staging texture";
      }
      release(back);
    } else {
      error = "the window has no frame";
    }
    std::lock_guard<std::mutex> lock(requests_mutex_);
    capture_.ok = ok;
    capture_.error = error;
    capture_.done = true;
    capture_.pending = false;
    capture_done_.notify_all();
  }

  const uint32_t present_started = GetTickCount();
  // Waiting for the vertical blank lines the picture up with the display; the frame was drawn into the slot the
  // loop waited for, so this does not block. A capture, and a resize (which the system paces itself), do not wait.
  const int64_t present_t0 = now_us();
  const UINT sync = window.pace && vsync && !for_capture ? 1 : 0;
  // A sync interval of 1 waits for the vertical blank. A sleeping display, a covered window (DWM stops taking frames
  // while another window is in front) or a stalled driver can leave that wait without an answer, which hangs the window
  // thread; DO_NOT_WAIT turns it into a skipped frame instead, for an unpaced present too.
  // Test-only (BUFFRX_UI_TEST_PRESENT): this attempt's return is replaced and the display is not asked, so the GPU does no work for it.
  HRESULT presented = S_OK;
  if (!for_capture && test_present_fault_ != PresentFault::none && present_fault_applies(test_present_fault_, ++test_present_attempts_)) {
    presented = static_cast<HRESULT>(present_fault_hresult(test_present_fault_));
    BX_LOG_NOTE("test fault: present attempt %d returns 0x%08lx at %lld us", test_present_attempts_, static_cast<unsigned long>(presented),
                static_cast<long long>(present_t0));
  } else {
    presented = window.swap->Present(sync, DXGI_PRESENT_DO_NOT_WAIT);
  }
  const PresentOutcome outcome = classify_present(static_cast<uint32_t>(presented));
  // A frame that did not reach the display was not seen: the same picture is offered again (the digest stays invalid until a
  // frame really shows), and the retry below asks for it on its own deadline.
  if (outcome != PresentOutcome::shown) window.digest_valid = false;
  const int64_t present_us = now_us() - present_t0;
  if (outcome == PresentOutcome::lost) {
    // A driver reset (a TDR) took the device and every resource with it: the next pass rebuilds the device, the swap chains and the
    // atlases instead of drawing into a device that no longer answers. Bounded like a missing target: a device that fails its first
    // present again is rebuilt at most kResourceRebuilds times in a run, then waits for a deliberate input.
    if (may_rebuild(resource_rebuilds_)) {
      ++resource_rebuilds_;
      window.retry = PresentRetry{};
      device_lost_ = true;
      wake();
      BX_LOG_WARN("the interface's present failed (0x%08lx): its device will be rebuilt (%d of %d)", static_cast<unsigned long>(presented),
                  resource_rebuilds_, kResourceRebuilds);
    } else {
      if (!window.retry.gave_up)
        BX_LOG_ERROR("the interface's present failed again (0x%08lx) after %d device rebuilds; it waits for a deliberate input",
                     static_cast<unsigned long>(presented), kResourceRebuilds);
      window.retry = retry_spent();  // held: no rebuild and no retry until a deliberate input
    }
  } else if (!for_capture) {
    if (outcome == PresentOutcome::shown) {
      window.retry = PresentRetry{};
      resource_rebuilds_ = 0;  // a frame got through: a later failure starts a new run
    } else {
      note_frame_failure(window, outcome, presented);
    }
  }
  if (!for_capture) {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    frame_stats_.drawn(digest_us, draw_us, present_us);
  }
  time_part(frame_report_, "presenting", present_started);
  // A Present that holds the window thread this long names itself in the log, with what the window was doing (the thread also
  // pumps the tray and the hotkeys).
  if (GetTickCount() - present_started > 200) {
    BX_LOG_WARN("slow present: %u ms (%s window, paced %d, signal taken %d, %lld us since the last one, foreground %d)",
                GetTickCount() - present_started, window.tray ? "tray" : "panel", window.pace && vsync && !for_capture ? 1 : 0,
                window.pace_ready ? 1 : 0, static_cast<long long>(now_us() - window.last_present_us), GetForegroundWindow() == window.hwnd ? 1 : 0);
  }
  window.pace_ready = false;
  window.last_present_us = now_us();  // the attempt's time: pacing follows attempts, the retry has its own deadline
  if (!for_capture && outcome == PresentOutcome::shown) {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    frame_stats_.present(window.last_present_us);
  }
  if (nav_followup) {
    window.dirty = true;
    window.input_fresh = true;
    wake();
  } else {
    window.dirty = false;
  }
  drawing_ = nullptr;
}

// ---------------------------------------------------------------- messages

namespace {
// The kind of a window message that counts as input for `ui.frame_stats`: the pointer's moves (and anything else that is not a
// click, a wheel notch or a key), so a focus or leave message is counted as the pointer it comes with.
InputKind message_kind(UINT message) {
  switch (message) {
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
      return InputKind::wheel;
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_CHAR:
    case WM_SYSCHAR:
      return InputKind::key;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
      return InputKind::click;
    default:
      return InputKind::pointer;
  }
}
}  // namespace

LRESULT CALLBACK UiHost::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == WM_NCCREATE) {
    auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
    SetPropW(hwnd, L"BuffrXHost", create->lpCreateParams);
    return DefWindowProcW(hwnd, message, wparam, lparam);
  }
  auto* host = static_cast<UiHost*>(GetPropW(hwnd, L"BuffrXHost"));
  auto* window = reinterpret_cast<UiWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (message == WM_NCDESTROY) RemovePropW(hwnd, L"BuffrXHost");
  if (!host || !window) {
    // Before the window is fully set up: the whole window is client area from the start.
    if (message == WM_NCCALCSIZE && wparam) return 0;
    return DefWindowProcW(hwnd, message, wparam, lparam);
  }
  return host->handle(*window, message, wparam, lparam);
}

LRESULT UiHost::handle(UiWindow& window, UINT message, WPARAM wparam, LPARAM lparam) {
  HWND hwnd = window.hwnd;
  const uint32_t now = GetTickCount();
  switch (message) {
    case kEditorLeaving:
      if (editor_process_ && editor_mode_) {
        editor_returning_ = true;
        return_from_editor();
      }
      return 0;
    case kEditorExpand:
      if (editor_mode_ && !window.tray && !preview_fullscreen_) {
        editor_expanded_ = !IsZoomed(hwnd);
        ShowWindow(hwnd, editor_expanded_ ? SW_MAXIMIZE : SW_RESTORE);
      }
      return 0;
    case kEditorFullscreen:
      if (editor_mode_ && !window.tray && !editor_returning_) {
        editor_fullscreen_ = wparam != 0;
        sync_preview_fullscreen();
      }
      return 0;
    case WM_NCCALCSIZE:
      // The whole window is client area. Only an expanded editor is maximised, to exactly the work area
      // (WM_GETMINMAXINFO), so there is no special rectangle to apply here.
      if (wparam) return 0;
      break;
    case WM_NCACTIVATE:
      return TRUE;  // no frame to repaint
    case WM_NCHITTEST: {
      POINT point{static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam))};
      ScreenToClient(hwnd, &point);
      RECT client{};
      GetClientRect(hwnd, &client);
      // A full screen preview has no resize border or draggable header: the whole window is the picture and its controls.
      if (!window.tray && preview_fullscreen_) return HTCLIENT;
      if (!IsZoomed(hwnd)) {
        const int border = static_cast<int>(6 * window.scale);
        const bool left = point.x < border, right = point.x >= client.right - border;
        const bool top = point.y < border, bottom = point.y >= client.bottom - border;
      if (top && left) return HTTOPLEFT;
      if (top && right) return HTTOPRIGHT;
      if (bottom && left) return HTBOTTOMLEFT;
      if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
      if (top) return HTTOP;
      if (bottom) return HTBOTTOM;
      }
      const ImVec2 at(static_cast<float>(point.x), static_cast<float>(point.y));
      for (const auto& area : window.no_drag) {
        if (in_rect(at, area.first, area.second)) return HTCLIENT;
      }
      if (!diag_flag("BUFFRX_UI_HTCLIENT")) {
        for (const auto& area : window.drag) {
          if (in_rect(at, area.first, area.second)) return HTCAPTION;
        }
      }
      return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      if (window.tray) {
        // About 30% either side of the default, never past the work area: the quick panel cannot be made full screen,
        // by a drag, a double click on an edge or a snap (WM_WINDOWPOSCHANGING holds the same limits for those).
        const RECT work = work_area_for(hwnd);
        const QuickLimits limits = quick_limits(window.scale, work.right - work.left, work.bottom - work.top);
        info->ptMinTrackSize = POINT{limits.min_width, limits.min_height};
        info->ptMaxTrackSize = POINT{limits.max_width, limits.max_height};
        info->ptMaxSize = info->ptMaxTrackSize;
        return 0;
      }
      if (preview_fullscreen_) {
        // Full screen preview owns the monitor: no panel ceiling may shrink the window back.
        const RECT monitor = monitor_bounds(hwnd);
        const LONG width = monitor.right - monitor.left, height = monitor.bottom - monitor.top;
        info->ptMinTrackSize = POINT{width, height};
        info->ptMaxTrackSize = POINT{width, height};
        info->ptMaxSize = POINT{width, height};
        return 0;
      }
      const float scale = window.scale;
      // The panel resizes within its own limits; the editor keeps its vertical resize range, or the work area when expanded.
      // The work area wins when it is smaller: there the panel is the work area and its own panes scroll.
      const RECT work = work_area_for(hwnd);
      const PanelLimits limits = panel_limits(scale, work.right - work.left, work.bottom - work.top, editor_mode_, editor_expanded_);
      info->ptMinTrackSize = POINT{limits.min_width, limits.min_height};
      info->ptMaxTrackSize = POINT{limits.max_width, limits.max_height};
      // No maximise: a maximise request lands on the ceiling, not on the screen.
      info->ptMaxSize = info->ptMaxTrackSize;
      MONITORINFO monitor{};
      monitor.cbSize = sizeof(monitor);
      if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
        info->ptMaxPosition.x = monitor.rcWork.left - monitor.rcMonitor.left;
        info->ptMaxPosition.y = monitor.rcWork.top - monitor.rcMonitor.top;
      }
      return 0;
    }
    case WM_WINDOWPOSCHANGING:
      // Whatever asks for a size - a drag, a snap, a programmatic move - gets one inside the limits.
      {
        auto* position = reinterpret_cast<WINDOWPOS*>(lparam);
        if (!(position->flags & SWP_NOSIZE) && !(!window.tray && preview_fullscreen_)) {
          const RECT work = work_area_for(hwnd);
          if (window.tray) {
            const QuickSize fitted =
                quick_clamp(position->cx, position->cy, quick_limits(window.scale, work.right - work.left, work.bottom - work.top));
            position->cx = static_cast<int>(fitted.width);
            position->cy = static_cast<int>(fitted.height);
          } else {
            const PanelSize fitted = panel_clamp(
                position->cx, position->cy,
                panel_limits(window.scale, work.right - work.left, work.bottom - work.top, editor_mode_, editor_expanded_));
            position->cx = static_cast<int>(fitted.width);
            position->cy = static_cast<int>(fitted.height);
          }
        }
      }
      break;
    case WM_NCLBUTTONDBLCLK:
      // A double click on an edge or the header would maximize the panel. It may only be resized by dragging.
      return 0;
    case WM_SIZE:
      // A drag on the titlebar restores a maximised window: the panel's limits come back with it.
      if (!window.tray && wparam == SIZE_RESTORED && !IsZoomed(hwnd)) editor_expanded_ = false;
      if (editor_mode_ && !window.tray) size_editor();
      if (window.surface && wparam != SIZE_MINIMIZED) {
        RECT whole{};
        GetClientRect(window.hwnd, &whole);
        SetWindowPos(window.surface, nullptr, 0, 0, whole.right, whole.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
      }
      if (!window.tray) {
        // A new size measures the panes afresh: the fill is measured once from the natural layout, so
        // clear both and let the next frame take it.
        panel_.deck_pad = 0;
        panel_.deck_pad_seen = -1;
        panel_.deck_fill_ready = false;
      }
      if (window.swap && wparam != SIZE_MINIMIZED) {
        // A drag on an edge sends a size per mouse step, far more than frames can follow, and each one resizes the buffers
        // and draws the whole panel: the backlog is what made it slow. Between frames the old picture is stretched to the
        // new size by the system; the last size is applied when the drag ends.
        if (size_move_started_ && window.target && now_us() - window.last_present_us < window.resize_interval_us) {
          window.resize_pending = true;
          return 0;
        }
        window.resize_pending = false;
        release(window.target);
        // A window swap chain follows its window when given 0 x 0; a composition one has no window to read, so it is told.
        RECT client{};
        if (window.dcomp_visual) GetClientRect(window.hwnd, &client);
        const HRESULT resized = window.swap->ResizeBuffers(0, static_cast<UINT>(std::max<LONG>(0, client.right - client.left)),
                                                           static_cast<UINT>(std::max<LONG>(0, client.bottom - client.top)), DXGI_FORMAT_UNKNOWN, window.swap_flags);
        bind_pace(window);  // the frame-latency setting and its handle are re-made with the buffers
        window.digest_valid = false;  // the new buffers are blank: the next frame is presented
        if (FAILED(resized)) {
          // There is no target to draw into, and a lost device will not take new buffers: rebuild the device rather
          // than wait for a resize the user may never make.
          device_lost_ = true;
          return 0;
        }
        if (const HRESULT made = make_target(window); FAILED(made)) {
          // The frame pass retries the target on its own deadline (and rebuilds the device once that is spent); nothing draws now.
          note_frame_failure(window, PresentOutcome::no_target, made);
          return 0;
        }
        window.dirty = true;
        // Resizing runs a modal loop that starves the main loop: draw from here so the panel keeps up. Not while the fonts
        // are due: a DPI change is followed by this message, and rebuilding the atlas inside it froze a cross-DPI drag.
        if (window.visible && window.target && !drawing_ && !window.fonts_due) render(window, false, false);
      }
      return 0;
    case WM_MOVING:
    case WM_MOVE:
      if (size_move_started_) {
        // What the drag looked like from in here: moves per half second and the longest wait between two. Even from the
        // start means this thread keeps up and the lag is the compositor's.
        const int64_t at = now_us();
        const size_t bucket = static_cast<size_t>((at - move_t0_us_) / 500000);
        if (bucket < move_counts_.size()) move_counts_[bucket]++;
        if (last_move_us_ && bucket < move_worst_us_.size()) move_worst_us_[bucket] = std::max<int64_t>(move_worst_us_[bucket], at - last_move_us_);
        last_move_us_ = at;
      }
      // A drag runs Windows' own loop and nothing presents in it (a resize draws from WM_SIZE; a move sends none), which leaves
      // the display or the compositor waiting on a window that went quiet. A frame per move, no more than one in ~6 ms and
      // without waiting for the display, keeps it fed.
      if (size_move_started_ && window.visible && window.target && !drawing_ && !window.fonts_due &&
          now_us() - window.last_present_us > 6000) {
        render(window, false, false);
      }
      break;
    case WM_ENTERSIZEMOVE:
      size_move_started_ = now;
      {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        const bool known = GetMonitorInfoW(monitor, &info) &&
                           EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode);
        window.resize_interval_us = resize_frame_interval_us(known ? static_cast<int>(mode.dmDisplayFrequency) : 0);
      }
      beat_worst_ms_ = 0;
      move_t0_us_ = now_us();
      last_move_us_ = 0;
      move_counts_.fill(0);
      move_worst_us_.fill(0);
      // Windows' move/size loop has the thread now; a timer is the one thing it still dispatches.
      SetTimer(hwnd, kModalHeartbeatTimer, 100, nullptr);
      break;
    case WM_TIMER:
      if (wparam == kModalHeartbeatTimer) {
        if (modal_heartbeat_) {
          const uint32_t beat_started = GetTickCount();
          modal_heartbeat_();
          const uint32_t beat_ms = GetTickCount() - beat_started;
          if (beat_ms > beat_worst_ms_) beat_worst_ms_ = beat_ms;
        }
        return 0;
      }
      break;
    case WM_EXITSIZEMOVE:
      if (window.resize_pending) {
        const uint32_t kept = size_move_started_;
        size_move_started_ = 0;
        handle(window, WM_SIZE, SIZE_RESTORED, 0);
        size_move_started_ = kept;
      }
      KillTimer(hwnd, kModalHeartbeatTimer);
      if (!window.tray) {
        save_layout();
      } else {
        // The quick panel keeps the place the user dragged it to, and the size they gave it.
        RECT moved{};
        GetWindowRect(hwnd, &moved);
        quick_pos_ = POINT{moved.left, moved.top};
        quick_moved_ = true;
        quick_w_ = quick_design(moved.right - moved.left, window.scale);
        quick_h_ = quick_design(moved.bottom - moved.top, window.scale);
        save_layout();
      }
      // Windows runs its own loop while a window is dragged or resized; the engine's loop waits for it. A drag is the person's
      // hand, not a fault: the numbers go to the console at info, and the stall check takes the time off the pass.
      if (size_move_started_) modal_ms_ += now - size_move_started_;
      if (size_move_started_ && now - size_move_started_ > 250) {
        BX_LOG_INFO("the panel was dragged or resized for %u ms (the longest heartbeat in it took %u ms)", now - size_move_started_,
                    beat_worst_ms_);
        std::string moves;
        for (size_t i = 0; i < move_counts_.size() && i * 500 < now - size_move_started_; ++i) {
          moves += " " + std::to_string(move_counts_[i]) + "/" + std::to_string(move_worst_us_[i] / 1000) + "ms";
        }
        BX_LOG_INFO("moves per half second / longest wait between two:%s", moves.c_str());
      }
      size_move_started_ = 0;
      break;
    case WM_DPICHANGED: {
      const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
      // The interface is drawn larger on top of the monitor's DPI (window_scale), and the window's size follows
      // that: the scale is set here so the minimum size, the resize border and the hit test are right
      // before the next frame; the fonts and the style are rebuilt by the frame itself.
      const UINT dpi = LOWORD(wparam);  // the new DPI, which is what the message is about
      const RECT proposed_work = work_area_of(MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST));
      const float requested = window_scale(window.tray, dpi ? dpi : window_dpi(hwnd), ui_scale_percent_);
      window.scale = window.tray ? requested : panel_scale_to_fit(requested, proposed_work.right - proposed_work.left,
                                                                  proposed_work.bottom - proposed_work.top);
      window.fonts_stale = true;
      // The atlas is rebuilt by the frame that follows, not by the WM_SIZE this message sends: doing it here held the
      // window thread for 300-640 ms inside the DPI message, which froze a cross-DPI drag.
      window.fonts_due = true;
      window.dirty = true;
      window.settle_us = now_us() + kSettleUs;
      if (!window.tray && preview_fullscreen_) {
        // Full screen follows its monitor: the suggested place of a windowed panel is not used.
        const RECT monitor = monitor_rect(MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST));
        SetWindowPos(hwnd, nullptr, monitor.left, monitor.top, monitor.right - monitor.left, monitor.bottom - monitor.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
      }
      if (!IsZoomed(hwnd)) {
        // Windows' suggested rectangle keeps the window's place and size in the new scale. It can still be
        // larger than the monitor it landed on (a 5K display to a 1080p one), so it is fitted to that
        // monitor's work area - which is also what keeps the panel from opening wider than the screen.
        const RECT proposed = *suggested;
        RECT placed = window.tray ? fit_to_work(proposed, proposed_work)
                                  : panel_place(proposed_work, window.scale, proposed, true, editor_mode_);
        if (window.tray) {
          // The quick panel keeps its design size on the new monitor, inside that monitor's limits.
          const QuickSize size = quick_size_for(quick_w_, quick_h_, window.scale, proposed_work.right - proposed_work.left,
                                                proposed_work.bottom - proposed_work.top);
          placed = fit_to_work(RECT{proposed.left, proposed.top, proposed.left + static_cast<LONG>(size.width),
                                    proposed.top + static_cast<LONG>(size.height)},
                               proposed_work);
        }
        SetWindowPos(hwnd, nullptr, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (window.tray) {
          if (quick_moved_) {
            quick_pos_ = POINT{placed.left, placed.top};
            save_layout();
          }
        } else {
          panel_rect_ = placed;
        }
      }
      return 0;
    }
    case WM_DISPLAYCHANGE: {
      // A monitor was unplugged or a resolution changed while a window is open. A window on the monitor
      // that went away is brought back to one that exists; one now larger than its work area is fitted to
      // it. A maximised window is left alone: Windows re-places that one itself, and the work area it
      // covers is read again by WM_NCCALCSIZE.
      window.fonts_stale = true;
      window.dirty = true;
      if (!window.tray && preview_fullscreen_) {
        // A full screen preview keeps covering the monitor it lands on when a display changes or goes away.
        const RECT monitor = monitor_bounds(hwnd);
        SetWindowPos(hwnd, nullptr, monitor.left, monitor.top, monitor.right - monitor.left, monitor.bottom - monitor.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
      } else if (!IsZoomed(hwnd)) {
        RECT current{};
        GetWindowRect(hwnd, &current);
        const bool lost = MonitorFromRect(&current, MONITOR_DEFAULTTONULL) == nullptr;
        const RECT work = lost ? work_area_for(nullptr) : work_area_for(hwnd);
        RECT fitted = current;
        if (window.tray) {
          // A resolution change moves the limits: the size the user gave it is brought inside the new ones.
          const QuickSize size = quick_clamp(current.right - current.left, current.bottom - current.top,
                                             quick_limits(window.scale, work.right - work.left, work.bottom - work.top));
          fitted.right = fitted.left + static_cast<LONG>(size.width);
          fitted.bottom = fitted.top + static_cast<LONG>(size.height);
        } else {
          // The panel's own ceiling follows the new work area and the active view's limits.
          const PanelSize size = panel_clamp(current.right - current.left, current.bottom - current.top,
                                             panel_limits(window.scale, work.right - work.left, work.bottom - work.top, editor_mode_));
          fitted.right = fitted.left + static_cast<LONG>(size.width);
          fitted.bottom = fitted.top + static_cast<LONG>(size.height);
        }
        const RECT placed = fit_to_work(fitted, work);
        if (!EqualRect(&placed, &current)) {
          SetWindowPos(hwnd, nullptr, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                       SWP_NOZORDER | SWP_NOACTIVATE);
          if (window.tray) {
            quick_pos_ = POINT{placed.left, placed.top};
            quick_moved_ = !lost;
          } else {
            panel_rect_ = placed;
          }
        }
      }
      break;  // the ImGui backend and DefWindowProc still want it
    }
    case WM_CLOSE:
      if (!window.tray) {
        cancel_recorder();
        save_layout();
      }
      // Fades out over the exit token, then hides and is destroyed after a frame (finish_hides): the window may be the one drawing.
      begin_hide(window, true);
      return 0;
    case WM_ACTIVATE:
      // The quick panel stays where it is when another app takes the focus: it is a floating widget, closed by
      // its own button, Esc or the tray icon. The panel is never on top; the quick panel always is.
      window.dirty = true;
      if (LOWORD(wparam) != WA_INACTIVE) window.input_fresh = true;  // an activation draws at once, even a spent window's
      break;
    case WM_SYSCOMMAND:
      if ((wparam & 0xFFF0) == SC_KEYMENU) return 0;  // no menu: Alt must never steal focus
      // The panel is resized only by dragging an edge; a maximise from the system menu, Win+Up or the
      // taskbar lands on its ceiling (WM_GETMINMAXINFO) instead of the screen.
      if ((wparam & 0xFFF0) == SC_MAXIMIZE) return 0;
      if (window.tray && (wparam & 0xFFF0) == SC_MINIMIZE) return 0;  // a widget, not a window
      break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
      if (capturing_keys_) {
        keys_.push_back(Key{GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_MENU) < 0, GetKeyState(VK_SHIFT) < 0,
                            GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0, static_cast<unsigned>(wparam), true});
        window.dirty = true;
        window.input_fresh = true;
        window.settle_us = now_us() + kSettleUs;
        return 0;
      }
      break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
      if (capturing_keys_) {
        // The release matters too: the recorder draws Ctrl or Alt the moment it goes down and drops it
        // again if the combination is abandoned.
        keys_.push_back(Key{GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_MENU) < 0, GetKeyState(VK_SHIFT) < 0,
                            GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0, static_cast<unsigned>(wparam), false});
        window.dirty = true;
        window.input_fresh = true;
        window.settle_us = now_us() + kSettleUs;
        return 0;
      }
      break;
    case WM_SYSCHAR:
    case WM_CHAR:
      if (capturing_keys_) return 0;
      break;
    case WM_ERASEBKGND:
      return 1;
    default:
      break;
  }
  if (window.imgui) {
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(window.imgui);
    const LRESULT handled = ImGui_ImplWin32_WndProcHandler(hwnd, message, wparam, lparam);
    ImGui::SetCurrentContext(previous);
    if ((message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) || (message >= WM_KEYFIRST && message <= WM_KEYLAST) ||
        message == WM_MOUSELEAVE || message == WM_SETFOCUS || message == WM_KILLFOCUS) {
      // A move on its own (no button held, no wheel, no key) wakes only the window the user operates (pointer_move_wakes); a click,
      // a drag, the wheel or a key always wakes it.
      window.pointer_only = message == WM_MOUSEMOVE && (wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0;
      if (pointer_move_wakes(window.pointer_only, window.focused)) {
        window.dirty = true;
        window.settle_us = now_us() + kSettleUs;
        // A click, a key or the wheel is deliberate. A move on its own or a focus change is an ordinary cause, so it cannot renew a rebuild.
        if (!window.pointer_only && message != WM_MOUSELEAVE && message != WM_SETFOCUS && message != WM_KILLFOCUS) {
          window.input_fresh = true;
          if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
            panel_.kb_active = true;
            panel_.pad_active = false;
            kb_nav_acted_ = true;
            wake();
          } else if (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) {
            panel_.pad_active = false;
            panel_.kb_active = false;
          }
        }
        note_input(message_kind(message));
      }
    }
    if (handled) return handled;
  }
  return DefWindowProcW(hwnd, message, wparam, lparam);
}

}  // namespace bx::ui
