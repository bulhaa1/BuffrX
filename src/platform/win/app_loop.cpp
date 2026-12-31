// The engine's main thread on Windows.
#include "../../engine/app_loop.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstring>

#include "../../engine/log_policy.h"
#include "../../engine/machine_facts.h"
#include "../../engine/process_tuning.h"
#include "../../shared/fs.h"
#include "../../shared/l10n.h"
#include "../../shared/log.h"

namespace bx {
namespace {

std::string environment(const char* name) {
  char buffer[1024] = {0};
  const size_t length = read_env(name, buffer, sizeof(buffer));
  return length > 0 && length < sizeof(buffer) ? std::string(buffer, length) : std::string();
}

// A display that powers off and back on without a sleep does not send PBT_APMRESUME*, so the sleep handler
// never sees it. A message-only window subscribes to the two display power GUIDs; its handler only says that the
// displays woke, never rebuilding anything on the window thread.
std::function<void()> g_displays_woke;

const GUID kConsoleDisplayState = {0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x28, 0xc2, 0x4d, 0x24, 0x7c, 0x6f, 0xd9}};
const GUID kMonitorPowerOn = {0x02731015, 0x4510, 0x4526, {0x99, 0xe6, 0xe5, 0xa1, 0x7e, 0xbd, 0xae, 0x1a}};

LRESULT CALLBACK display_power_wndproc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == WM_POWERBROADCAST && wparam == PBT_POWERSETTINGCHANGE && lparam) {
    const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
    const bool watched = InlineIsEqualGUID(setting->PowerSetting, kConsoleDisplayState) ||
                         InlineIsEqualGUID(setting->PowerSetting, kMonitorPowerOn);
    // Windows also sends the current state on registration. Only an off-to-on transition is a wake.
    static bool was_off = false;
    if (!watched || setting->DataLength < sizeof(DWORD)) return TRUE;
    const DWORD state = setting->Data[0];
    if (state == 0) was_off = true;
    if (state == 1 && was_off) {
      was_off = false;
      if (g_displays_woke) g_displays_woke();
    }
    return TRUE;
  }
  return DefWindowProcA(hwnd, message, wparam, lparam);
}

}  // namespace

// Per-monitor DPI awareness before anything touches D3D or a window. DXGI desktop duplication
// (DuplicateOutput1) refuses a process that is not DPI aware with DXGI_ERROR_UNSUPPORTED, which left
// display capture with no frames at all; OBS declares the same awareness in its manifest.
// Resolved at run time: the SDK level this builds against does not declare it (Windows 10 1703+).
void prepare_main_thread() {
  using SetDpiContext = BOOL(WINAPI*)(HANDLE);
  if (auto set_dpi = reinterpret_cast<SetDpiContext>(
          reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext")))) {
    set_dpi(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)));  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
  }
}

std::vector<std::string> program_arguments(int, char**) {
  std::vector<std::string> args;
  int wide_count = 0;
  if (LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &wide_count)) {
    for (int a = 0; a < wide_count; ++a) {
      const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide[a], -1, nullptr, 0, nullptr, nullptr);
      std::string arg(static_cast<size_t>(std::max(0, bytes - 1)), '\0');
      if (bytes > 1) WideCharToMultiByte(CP_UTF8, 0, wide[a], -1, arg.data(), bytes, nullptr, nullptr);
      args.push_back(arg);
    }
    LocalFree(wide);
  }
  return args;
}

std::vector<std::pair<std::string, std::string>> private_words() {
  std::vector<std::pair<std::string, std::string>> words;
  std::string profile = environment("USERPROFILE");
  while (profile.size() > 3 && (profile.back() == '\\' || profile.back() == '/')) profile.pop_back();
  if (profile.size() > 3) {
    words.emplace_back(profile, "%USERPROFILE%");
    std::string slashed = profile;
    std::replace(slashed.begin(), slashed.end(), '\\', '/');
    words.emplace_back(slashed, "%USERPROFILE%");
  }
  const std::string machine = environment("COMPUTERNAME");
  if (machine.size() >= 3) words.emplace_back(machine, "<this pc>");
  return words;
}

std::string system_line() {
  const int build = windows_build();
  return "Windows build " + (build ? std::to_string(build) : std::string("unknown"));
}

unsigned long current_thread_number() { return GetCurrentThreadId(); }

// Not PROCESS_MODE_BACKGROUND_BEGIN: it also hard-caps the working set at 32 MB, and an HDR->SDR export
// (16-bit RGB frames) then spent most of its time in page faults, 50 s instead of 7 s for a 6 s clip.
void yield_to_the_game() {
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  buffrx::set_thread_background(true);  // the reads and writes run here
}

double process_cpu_seconds() {
  FILETIME creation_time{}, exit_time{}, kernel_time{}, user_time{};
  GetProcessTimes(GetCurrentProcess(), &creation_time, &exit_time, &kernel_time, &user_time);
  auto filetime_seconds = [](const FILETIME& time) {
    ULARGE_INTEGER value;
    value.HighPart = time.dwHighDateTime;
    value.LowPart = time.dwLowDateTime;
    return static_cast<double>(value.QuadPart) / 10000000.0;
  };
  return filetime_seconds(kernel_time) + filetime_seconds(user_time);
}

void restart_after_crash() { RegisterApplicationRestart(L"--restarted", 0); }

void let_others_take_focus() { AllowSetForegroundWindow(ASFW_ANY); }

void ask_before_quit(std::function<void()> quit) {
  if (MessageBoxA(nullptr, tr("BuffrX is still writing.\n\nStop it and quit?"), "BuffrX",
                     MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST) == IDYES)
    quit();
}

bool watch_display_power(std::function<void()> woke) {
  g_displays_woke = std::move(woke);
  if (!g_displays_woke) return true;
  WNDCLASSA klass{};
  klass.lpfnWndProc = display_power_wndproc;
  klass.hInstance = GetModuleHandle(nullptr);
  klass.lpszClassName = "BuffrX display power";
  if (!RegisterClassA(&klass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  HWND window = CreateWindowA(klass.lpszClassName, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, klass.hInstance, nullptr);
  if (!window) return false;
  const bool console = RegisterPowerSettingNotification(window, &kConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE) != nullptr;
  const bool monitor = RegisterPowerSettingNotification(window, &kMonitorPowerOn, DEVICE_NOTIFY_WINDOW_HANDLE) != nullptr;
  return console || monitor;
}

LoopPass run_messages() {
  LoopPass pass;
  MSG message;
  // Wide messages: the interface's text fields take any language as typed.
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
    if (message.message == WM_QUIT) {
      pass.quit = true;
      break;
    }
    ++pass.messages;
    TranslateMessage(&message);
    const uint32_t dispatched = bx::tick_ms();
    DispatchMessageW(&message);
    pass.last_message = static_cast<uint32_t>(message.message);
    // One message that holds the thread names itself: a drag or resize loop, the tray menu, a hotkey
    // action. The window part of a stall line is the sum of these and the frame.
    const uint32_t took = bx::tick_ms() - dispatched;
    if (took > 100) {
      // A caption drag or a size loop is Windows running its own loop for the person's hand; a stuck message is a fault.
      if (is_modal_loop_message(static_cast<uint32_t>(message.message))) {
        BX_LOG_INFO("the window thread spent %u ms in message 0x%04x", took, static_cast<unsigned>(message.message));
      } else {
        BX_LOG_WARN("the window thread spent %u ms in message 0x%04x", took, static_cast<unsigned>(message.message));
      }
    }
  }
  return pass;
}

void quit_app() { PostQuitMessage(0); }

}  // namespace bx
