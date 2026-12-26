// Reading the machine on Windows: the registry and the sound endpoints.
#include "../../engine/machine_facts.h"

#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>

#include <cstdlib>

namespace bx {

std::string system_name() { return std::string(); }

int windows_build() {
  char text[32] = {0};
  DWORD size = sizeof(text);
  if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuildNumber", RRF_RT_REG_SZ, nullptr,
                   text, &size) != ERROR_SUCCESS) {
    return 0;
  }
  return std::atoi(text);
}

std::string encode_driver_advice_here(const std::string&) { return std::string(); }

std::string hags_state() {
  DWORD mode = 0;
  DWORD size = sizeof(mode);
  if (RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", "HwSchMode", RRF_RT_REG_DWORD, nullptr, &mode,
                   &size) != ERROR_SUCCESS) {
    return "unknown";
  }
  return mode == 2 ? "on" : mode == 1 ? "off" : "unknown";
}

std::string processor_name() {
  char cpu[128] = {0};
  DWORD size = sizeof(cpu);
  RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", RRF_RT_REG_SZ,
               nullptr, cpu, &size);
  return cpu;
}

std::string sound_device_formats() {
  std::string text;
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IMMDeviceEnumerator* devices = nullptr;
  if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                 reinterpret_cast<void**>(&devices))) &&
      devices) {
    for (const EDataFlow flow : {eRender, eCapture}) {
      IMMDevice* preferred = nullptr;
      LPWSTR preferred_id = nullptr;
      if (SUCCEEDED(devices->GetDefaultAudioEndpoint(flow, eConsole, &preferred)) && preferred) preferred->GetId(&preferred_id);
      IMMDeviceCollection* list = nullptr;
      UINT count = 0;
      if (SUCCEEDED(devices->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &list)) && list) list->GetCount(&count);
      for (UINT i = 0; i < count; ++i) {
        IMMDevice* device = nullptr;
        if (FAILED(list->Item(i, &device)) || !device) continue;
        LPWSTR id = nullptr;
        device->GetId(&id);
        IAudioClient* client = nullptr;
        WAVEFORMATEX* format = nullptr;
        if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) && client &&
            SUCCEEDED(client->GetMixFormat(&format)) && format) {
          text += std::string(flow == eRender ? "output" : "input") + (id && preferred_id && !wcscmp(id, preferred_id) ? " (default)" : "") +
                  ": " + std::to_string(format->nChannels) + " channels, " + std::to_string(format->nSamplesPerSec) + " Hz\n";
        }
        CoTaskMemFree(format);
        if (client) client->Release();
        CoTaskMemFree(id);
        device->Release();
      }
      if (list) list->Release();
      CoTaskMemFree(preferred_id);
      if (preferred) preferred->Release();
    }
    devices->Release();
  }
  if (SUCCEEDED(com)) CoUninitialize();
  return text.empty() ? std::string("sound devices could not be listed\n") : text;
}

}  // namespace bx
