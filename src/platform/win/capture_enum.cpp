#include "../../engine/capture_enum.h"

#include "../../engine/app_paths.h"
#include "../../engine/fullscreen_math.h"
#include "../../engine/game_watch.h"
#include "../../engine/process_cache.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <vector>

namespace bx {
namespace {

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

bool equal_ci(const std::string& a, const std::string& b) { return lower(a) == lower(b); }

std::string utf8(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
  std::string out(bytes, '\0');
  if (bytes > 0) {
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), bytes, nullptr, nullptr);
  }
  return out;
}

std::string process_image_name(DWORD pid) {
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return std::string();
  wchar_t path[MAX_PATH * 2] = {0};
  DWORD length = static_cast<DWORD>(std::size(path));
  std::string name;
  if (QueryFullProcessImageNameW(process, 0, path, &length) && length > 0) {
    const std::wstring full(path, length);
    const size_t slash = full.find_last_of(L"\\/");
    name = utf8(slash == std::wstring::npos ? full : full.substr(slash + 1));
    app_path_remember(name, utf8(full));
  }
  CloseHandle(process);
  return name;
}

// The foreground is sampled every tick and the capture target is checked every 2 s over every capturable window, and
// OpenProcess + QueryFullProcessImageName per look is most of what either costs. The process behind a window does not change,
// so it is read once per (window, process): process_cache.h.
std::string cached_process_image_name(HWND window) {
  static ProcessNameCache cache;
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  return cache.get(reinterpret_cast<uintptr_t>(window), pid, [](uint32_t id) { return process_image_name(id); });
}

bool window_identity(HWND window, WindowIdentity& out) {
  wchar_t title[1024] = {0};
  wchar_t window_class[256] = {0};
  // InternalGetWindowText, never GetWindowText: for a window of this process GetWindowText *sends*
  // WM_GETTEXT to the thread that owns it. These run on a pipe worker that holds the engine lock, the
  // engine's own panel and toast are top-level windows, and their thread is the one that waits for that
  // lock every tick - so the two waited on each other and the engine answered nobody again. This reads
  // the caption Windows stores and sends nothing.
  InternalGetWindowText(window, title, sizeof(title) / sizeof(wchar_t));
  GetClassNameW(window, window_class, sizeof(window_class) / sizeof(wchar_t));
  if (title[0] == L'\0' && window_class[0] == L'\0') return false;
  out.title = utf8(title);
  out.window_class = utf8(window_class);

  out.exe = cached_process_image_name(window);
  if (out.exe.empty()) out.exe = "unknown";
  return true;
}

// The same validity rules the capture list applies: a hidden, tool or child window is not something the
// user could have picked from it. A minimised window is still one of the user's open apps - seven of them
// sat in the taskbar while the picker offered three windows - so the list keeps it and marks it. Game
// detection does not: a minimised window is not in front of the player.
bool window_capturable(HWND window, bool allow_minimized = false) {
  if (!IsWindowVisible(window)) return false;
  if (!allow_minimized && IsIconic(window)) return false;
  if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return false;
  if ((GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD) != 0) return false;
  return true;
}

int window_rating(HWND window, const WindowIdentity& wanted) {
  WindowIdentity current;
  if (!window_identity(window, current)) return -1;
  return window_match_rating(current, wanted);
}

HWND best_window_match(const WindowIdentity& wanted) {
  struct Lookup {
    const WindowIdentity* wanted = nullptr;
    HWND best = nullptr;
    int best_rating = 0x7FFFFFFF;
  } lookup{&wanted, nullptr, 0x7FFFFFFF};
  EnumWindows(
      [](HWND window, LPARAM parameter) -> BOOL {
        auto* lookup = reinterpret_cast<Lookup*>(parameter);
        if (!window_capturable(window, true)) return TRUE;
        const int rating = window_rating(window, *lookup->wanted);
        if (rating < 0 || rating >= lookup->best_rating) return TRUE;
        lookup->best_rating = rating;
        lookup->best = window;
        return rating == 0 ? FALSE : TRUE;
      },
      reinterpret_cast<LPARAM>(&lookup));
  return lookup.best;
}

// The facts the fullscreen rules need (fullscreen_math.h), read without blocking: rectangles and styles for every window,
// and the shell's D3D state for the foreground window only. The display modes are read lazily (classify_fullscreen_lazy):
// a window that fills its monitor reads none, and the desktop's own mode (a registry read) only when the window could
// still be an exclusive window at another resolution.
FullscreenVerdict fullscreen_verdict(HWND window, bool* capturable = nullptr) {
  const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  RECT client{};
  RECT frame{};
  if (!monitor || !GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO*>(&info)) || !GetClientRect(window, &client) ||
      !GetWindowRect(window, &frame)) {
    return FullscreenVerdict{};
  }
  FullscreenFacts facts;
  facts.client_w = client.right - client.left;
  facts.client_h = client.bottom - client.top;
  facts.win_x = frame.left;
  facts.win_y = frame.top;
  facts.win_w = frame.right - frame.left;
  facts.win_h = frame.bottom - frame.top;
  facts.mon_left = info.rcMonitor.left;
  facts.mon_top = info.rcMonitor.top;
  facts.mon_w = info.rcMonitor.right - info.rcMonitor.left;
  facts.mon_h = info.rcMonitor.bottom - info.rcMonitor.top;
  const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
  facts.has_caption = (style & WS_CAPTION) == WS_CAPTION;
  facts.has_thick_frame = (style & WS_THICKFRAME) != 0;
  facts.zoomed = IsZoomed(window) != FALSE;
  facts.capturable = window_capturable(window);
  if (capturable) *capturable = facts.capturable;
  facts.foreground = window == GetForegroundWindow();
  if (facts.foreground) {
    // Presentation mode and QUNS_BUSY are deliberately not treated as exclusive Direct3D.
    QUERY_USER_NOTIFICATION_STATE state{};
    facts.qun_exclusive = SUCCEEDED(SHQueryUserNotificationState(&state)) && state == QUNS_RUNNING_D3D_FULL_SCREEN;
  }
  return classify_fullscreen_lazy(
      facts,
      [&](FullscreenFacts& f) {
        // The current mode: a game that switched it differs from the desktop's own mode, read only when that can matter.
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) {
          f.mode_w = static_cast<int>(mode.dmPelsWidth);
          f.mode_h = static_cast<int>(mode.dmPelsHeight);
        }
      },
      [&](FullscreenFacts& f) {
        DEVMODEW desktop{};
        desktop.dmSize = sizeof(desktop);
        if (EnumDisplaySettingsW(info.szDevice, ENUM_REGISTRY_SETTINGS, &desktop)) {
          f.native_w = static_cast<int>(desktop.dmPelsWidth);
          f.native_h = static_cast<int>(desktop.dmPelsHeight);
        }
      });
}

bool window_is_fullscreen(HWND window) { return fullscreen_verdict(window).fullscreen; }

std::vector<WindowInfo> enumerate(bool games_only, const std::vector<std::string>* included = nullptr) {
  std::vector<WindowInfo> out;
  struct EnumState {
    bool games_only;
    const std::vector<std::string>* included;
    std::vector<WindowInfo>* out;
  } state{games_only, included, &out};
  EnumWindows(
      [](HWND window, LPARAM parameter) -> BOOL {
        auto* state = reinterpret_cast<EnumState*>(parameter);
        const bool games_only = state->games_only;
        auto* out = state->out;
        if (!window_capturable(window, !games_only)) return TRUE;
        bool fullscreen = false;
        if (games_only) {
          // OBS synthesizes this window for some sources; never a real capture target.
          wchar_t title[64] = {0};
          InternalGetWindowText(window, title, 64);  // sends nothing; see window_identity
          if (equal_ci(utf8(title), "d3dproxywindow")) return TRUE;
          fullscreen = window_is_fullscreen(window);
          if (!fullscreen && !state->included) return TRUE;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        WindowIdentity identity;
        if (!window_identity(window, identity)) return TRUE;
        if (identity.title.empty()) return TRUE;
        if (games_only) {
          if (pid == 0) return TRUE;
          // One denylist for the whole engine (game_watch.cpp). This file used to carry a second copy that had
          // drifted: it lacked the product's own process names, so a maximised BuffrX panel was offered as a game.
          if (fullscreen ? game_process_excluded(identity.exe)
                         : !game_windowed_eligible(identity.exe, *state->included, {})) return TRUE;
        }
        WindowInfo info;
        info.title = make_window_id(identity.title, identity.window_class, identity.exe);
        info.label = identity.title;
        info.exe = identity.exe;
        info.minimized = IsIconic(window) != FALSE;
        info.included_windowed = games_only && !fullscreen;
        info.hwnd = reinterpret_cast<uintptr_t>(window);
        out->push_back(info);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&state));
  return out;
}

}  // namespace

uint32_t window_pid(uintptr_t hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(reinterpret_cast<HWND>(hwnd), &pid);
  return pid;
}

bool window_left_screen(uintptr_t hwnd) {
  if (!window_still_exists(hwnd)) return false;
  const HWND window = reinterpret_cast<HWND>(hwnd);
  return IsIconic(window) != FALSE || IsWindowVisible(window) == FALSE;
}

// SW_RESTORE also activates, which is what a minimized game needs; SetForegroundWindow is the belt for one that only hid.
bool put_window_back(uintptr_t hwnd) {
  if (!window_left_screen(hwnd)) return false;
  const HWND window = reinterpret_cast<HWND>(hwnd);
  ShowWindow(window, SW_RESTORE);
  SetForegroundWindow(window);
  return true;
}

bool uncover_window(uint32_t pid) {
  struct Search {
    DWORD pid;
    HWND found = nullptr;
  } search{pid};
  EnumWindows(
      [](HWND window, LPARAM param) -> BOOL {
        auto& state = *reinterpret_cast<Search*>(param);
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        if (owner != state.pid || !IsWindowVisible(window) || GetWindow(window, GW_OWNER) ||
            (GetWindowLongPtrW(window, GWL_EXSTYLE) & (WS_EX_TOPMOST | WS_EX_TOOLWINDOW)) != 0) {
          return TRUE;
        }
        state.found = window;
        return FALSE;
      },
      reinterpret_cast<LPARAM>(&search));
  if (!search.found || search.found == GetForegroundWindow()) return false;
  if (IsIconic(search.found)) ShowWindowAsync(search.found, SW_RESTORE);
  return SetForegroundWindow(search.found) != FALSE;  // refused: the caller closes it, as it always did
}

std::string process_image_path(uint32_t pid) {
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return std::string();
  char path[MAX_PATH * 2] = {0};
  DWORD length = sizeof(path);
  std::string out;
  if (QueryFullProcessImageNameA(process, 0, path, &length) && length > 0) out.assign(path, length);
  CloseHandle(process);
  return out;
}

uint32_t foreground_pid() {
  DWORD pid = 0;
  if (const HWND front = GetForegroundWindow()) GetWindowThreadProcessId(front, &pid);
  return pid;
}

bool window_still_exists(uintptr_t hwnd) { return hwnd != 0 && IsWindow(reinterpret_cast<HWND>(hwnd)) != FALSE; }

bool foreground_window(ForegroundWindow& out) {
  out = ForegroundWindow{};
  const HWND window = GetForegroundWindow();
  if (!window) return false;
  WindowIdentity identity;
  {
    // Same reads as window_identity, with the process name from the cache.
    wchar_t title[1024] = {0};
    wchar_t window_class[256] = {0};
    InternalGetWindowText(window, title, sizeof(title) / sizeof(wchar_t));  // sends nothing; see window_identity
    GetClassNameW(window, window_class, sizeof(window_class) / sizeof(wchar_t));
    if (title[0] == L'\0' && window_class[0] == L'\0') return false;
    identity.title = utf8(title);
    identity.window_class = utf8(window_class);
    identity.exe = cached_process_image_name(window);
    if (identity.exe.empty()) identity.exe = "unknown";
  }
  out.hwnd = reinterpret_cast<uintptr_t>(window);
  // The id is built exactly the way the window lists build theirs, so game capture can resolve it:
  // a bare title has no class, and game capture then waits for a window that never matches.
  out.id = make_window_id(identity.title, identity.window_class, identity.exe);
  out.title = identity.title;
  out.exe = identity.exe == "unknown" ? "" : identity.exe;
  // One verdict for both flags, so exclusive is only ever set on a window the rules accept as fullscreen.
  const FullscreenVerdict verdict = fullscreen_verdict(window, &out.capturable);
  out.capturable = out.capturable && !out.title.empty() && !equal_ci(out.title, "d3dproxywindow");
  out.fullscreen = verdict.fullscreen;
  out.exclusive = verdict.exclusive;
  return true;
}

std::vector<WindowInfo> enumerate_windows() { return enumerate(false); }

std::vector<WindowInfo> enumerate_game_windows() { return enumerate(true); }

std::vector<WindowInfo> enumerate_game_windows(const std::vector<std::string>& included) {
  return enumerate(true, &included);
}

bool window_id_exists(const std::string& id) {
  WindowIdentity wanted;
  if (!split_window_key(id, wanted)) return false;
  return best_window_match(wanted) != nullptr;
}

bool window_id_available(const std::string& id) {
  WindowIdentity wanted;
  if (!split_window_key(id, wanted)) return false;
  const HWND window = best_window_match(wanted);
  return window && IsWindowVisible(window) && !IsIconic(window);
}

bool window_id_is_own_process(const std::string& id) {
  WindowIdentity wanted;
  if (!split_window_key(id, wanted)) return false;
  const HWND window = best_window_match(wanted);
  if (!window) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  return pid != 0 && pid == GetCurrentProcessId();
}

bool find_window_size(const std::string& wanted_id, int& width, int& height) {
  WindowIdentity wanted;
  if (!split_window_key(wanted_id, wanted)) return false;
  const HWND window = best_window_match(wanted);
  if (!window) return false;
  RECT rect{};
  if (!GetClientRect(window, &rect)) return false;
  width = rect.right - rect.left;
  height = rect.bottom - rect.top;
  return width > 0 && height > 0;
}

// The monitor a configured window sits on, as its GDI device name. Read for the log alone: which card a window
// capture's picture has to travel from is the first question a black picture raises, and nothing else answers it.
bool window_monitor_device(const std::string& wanted_id, std::string& device) {
  device.clear();
  WindowIdentity wanted;
  if (!split_window_key(wanted_id, wanted)) return false;
  const HWND window = best_window_match(wanted);
  if (!window) return false;
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), reinterpret_cast<MONITORINFO*>(&info))) return false;
  device = utf8(info.szDevice);
  return !device.empty();
}

}  // namespace bx
