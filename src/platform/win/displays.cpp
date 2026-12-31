#include "../../engine/displays.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <obs.h>

#include "../../shared/files.h"

namespace bx {

std::vector<Screen> screens() {
  std::vector<Screen> list;
  EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR monitor, HDC, LPRECT, LPARAM parameter) -> BOOL {
        MONITORINFOEXA info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoA(monitor, &info)) return TRUE;
        Screen screen;
        screen.device = info.szDevice;
        screen.x = info.rcMonitor.left;
        screen.y = info.rcMonitor.top;
        screen.width = info.rcMonitor.right - info.rcMonitor.left;
        screen.height = info.rcMonitor.bottom - info.rcMonitor.top;
        screen.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
        DEVMODEA mode{};
        mode.dmSize = sizeof(mode);
        if (EnumDisplaySettingsA(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) {
          DEVMODEA desk{};
          desk.dmSize = sizeof(desk);
          if (EnumDisplaySettingsA(info.szDevice, ENUM_REGISTRY_SETTINGS, &desk)) {
            screen.desk_width = desk.dmPelsWidth;
            screen.desk_height = desk.dmPelsHeight;
          }
          screen.mode_width = mode.dmPelsWidth;
          screen.mode_height = mode.dmPelsHeight;
          screen.hz = mode.dmDisplayFrequency > 1 ? static_cast<int>(mode.dmDisplayFrequency) : 0;
        }
        reinterpret_cast<std::vector<Screen>*>(parameter)->push_back(screen);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&list));
  return list;
}

std::string foreground_screen() {
  MONITORINFOEXA info{};
  info.cbSize = sizeof(info);
  const HWND foreground = GetForegroundWindow();
  if (!foreground || !GetMonitorInfoA(MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST), &info)) return std::string();
  return info.szDevice;
}

bool device_screens(std::vector<std::string>& out) {
  struct Search {
    std::vector<std::string>* found;
    bool ok = true;
  } search{&out};
  out.clear();
  if (!gs_get_device_obj()) return false;
  const BOOL enumerated = EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR monitor, HDC, LPRECT, LPARAM parameter) -> BOOL {
        auto* search = reinterpret_cast<Search*>(parameter);
        MONITORINFOEXA info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoA(monitor, &info)) {
          search->ok = false;
          return TRUE;
        }
        if (gs_duplicator_get_monitor_index(monitor) >= 0) search->found->emplace_back(info.szDevice);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&search));
  return enumerated && search.ok;
}

std::string default_audio_endpoint_id(bool input) {
  const bool started = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
  std::string out;
  IMMDeviceEnumerator* enumerator = nullptr;
  if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                 __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) &&
      enumerator) {
    IMMDevice* device = nullptr;
    const EDataFlow flow = input ? eCapture : eRender;
    const ERole role = input ? eCommunications : eConsole;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, role, &device)) && device) {
      LPWSTR raw = nullptr;
      if (SUCCEEDED(device->GetId(&raw)) && raw) {
        out = wide_to_utf8(raw);
        CoTaskMemFree(raw);
      }
      device->Release();
    }
    enumerator->Release();
  }
  if (started) CoUninitialize();
  return out;
}

const char* source_type(const char* name) { return name; }
obs_source* create_source(const char* type, const char* name, obs_data* settings) {
  return obs_source_create(type, name, settings, nullptr);
}

obs_source* create_all_screens_source(bool, const std::string&) { return nullptr; }

bool captures_window_by_id() { return true; }
void begin_picked_screens(const std::string&) {}
void pick_screens_again(bool) {}
PickedScreens picked_screens_now(bool) { return PickedScreens::fine; }
void end_picked_screens() {}

}  // namespace bx
