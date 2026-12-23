// Feasibility spike for Windows process-loopback EXCLUDE mode and per-session peak meters.
// Test-only, never packaged. It captures real system audio for a few seconds and prints only measurements
// (no samples are written anywhere). The activation and capture loop mirror process_audio_source.cpp.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>

#include <audioclient.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

// The values and layout of AUDIOCLIENT_ACTIVATION_PARAMS / PROCESS_LOOPBACK_MODE (Windows 10 2004+).
constexpr wchar_t kProcessLoopbackDevice[] = L"VAD\\Process_Loopback";
constexpr int32_t kActivationProcessLoopback = 1;
constexpr int32_t kLoopbackIncludeTree = 0;
constexpr int32_t kLoopbackExcludeTree = 1;

struct ProcessLoopbackParams {
  DWORD target_pid;
  int32_t mode;
};
struct ActivationParams {
  int32_t type;
  ProcessLoopbackParams loopback;
};
static_assert(sizeof(ActivationParams) == 12, "AUDIOCLIENT_ACTIVATION_PARAMS is two 32-bit words and a DWORD");

constexpr GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kIidAgileObject = {0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};

// MinGW's endpointvolume.h carries only a forward declaration of this interface (same as audio_sessions.cpp).
struct IAudioMeterInformation : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetPeakValue(float* peak) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetMeteringChannelCount(UINT* count) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetChannelsPeakValues(UINT count, float* peaks) = 0;
  virtual HRESULT STDMETHODCALLTYPE QueryHardwareSupport(DWORD* mask) = 0;
};
const GUID kIidAudioMeter = {0xC02216F6, 0x8C67, 0x4B5B, {0x9D, 0x00, 0xD0, 0x08, 0xE7, 0x3E, 0x00, 0x64}};

constexpr REFERENCE_TIME kBufferDuration = 0;
constexpr DWORD kActivationTimeoutMs = 5000;
constexpr DWORD kCaptureTickMs = 10;
constexpr uint32_t kSampleRate = 48000;
constexpr uint32_t kChannels = 2;
constexpr size_t kWindowFrames = kSampleRate / 4;  // 250 ms
constexpr double kFloorDb = -120.0;
constexpr double kTwoPi = 6.283185307179586;

std::string wide_to_utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr,
                                        nullptr);
  if (bytes <= 0) return std::string();
  std::string out(static_cast<size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), bytes, nullptr, nullptr);
  return out;
}

std::wstring utf8_to_wide(const std::string& text) {
  if (text.empty()) return std::wstring();
  const int chars = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (chars <= 0) return std::wstring();
  std::wstring out(static_cast<size_t>(chars), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), chars);
  return out;
}

struct ActivationState {
  HANDLE done = nullptr;
  std::mutex mutex;
  HRESULT result = E_PENDING;
  IAudioClient* client = nullptr;

  ~ActivationState() {
    if (client) client->Release();
    if (done) CloseHandle(done);
  }
};

// Completion runs on a Windows thread-pool thread. It only fills the shared state and signals.
class ActivationHandler final : public IActivateAudioInterfaceCompletionHandler {
 public:
  explicit ActivationHandler(std::shared_ptr<ActivationState> activation) : activation_(std::move(activation)) {}

  STDMETHODIMP QueryInterface(REFIID riid, void** object) override {
    if (!object) return E_POINTER;
    if (riid == __uuidof(IActivateAudioInterfaceCompletionHandler) || riid == __uuidof(IUnknown)) {
      *object = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
      AddRef();
      return S_OK;
    }
    if (riid == kIidAgileObject) {
      *object = static_cast<IUnknown*>(static_cast<IActivateAudioInterfaceCompletionHandler*>(this));
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG left = --refs_;
    if (left == 0) delete this;
    return left;
  }

  STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
    IUnknown* unknown = nullptr;
    HRESULT activated = E_FAIL;
    HRESULT hr = operation ? operation->GetActivateResult(&activated, &unknown) : E_POINTER;
    if (SUCCEEDED(hr)) hr = activated;
    if (SUCCEEDED(hr) && !unknown) hr = E_NOINTERFACE;
    {
      std::lock_guard<std::mutex> lock(activation_->mutex);
      if (activation_->client) activation_->client->Release();
      activation_->client = SUCCEEDED(hr) ? static_cast<IAudioClient*>(unknown) : nullptr;
      activation_->result = hr;
    }
    if (activation_->done) SetEvent(activation_->done);
    return S_OK;
  }

 private:
  ~ActivationHandler() = default;
  std::atomic<ULONG> refs_{1};
  std::shared_ptr<ActivationState> activation_;
};

using ActivateAudioInterfaceAsyncFn = HRESULT(STDAPICALLTYPE*)(LPCWSTR, REFIID, PROPVARIANT*,
                                                               IActivateAudioInterfaceCompletionHandler*,
                                                               IActivateAudioInterfaceAsyncOperation**);

ActivateAudioInterfaceAsyncFn activate_audio_interface_async() {
  static ActivateAudioInterfaceAsyncFn fn = [] {
    HMODULE module = GetModuleHandleW(L"Mmdevapi.dll");
    if (!module) module = LoadLibraryW(L"Mmdevapi.dll");
    return module ? reinterpret_cast<ActivateAudioInterfaceAsyncFn>(GetProcAddress(module, "ActivateAudioInterfaceAsync"))
                  : nullptr;
  }();
  return fn;
}

HRESULT activate_process_client(uint32_t pid, int32_t mode, IAudioClient** client) {
  *client = nullptr;
  const ActivateAudioInterfaceAsyncFn activate = activate_audio_interface_async();
  if (!activate) return E_NOTIMPL;

  auto activation = std::make_shared<ActivationState>();
  activation->done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!activation->done) return HRESULT_FROM_WIN32(GetLastError());

  ActivationParams params{};
  params.type = kActivationProcessLoopback;
  params.loopback.target_pid = pid;
  params.loopback.mode = mode;
  PROPVARIANT activate_params{};
  activate_params.vt = VT_BLOB;
  activate_params.blob.cbSize = sizeof(params);
  activate_params.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

  ActivationHandler* handler = new ActivationHandler(activation);
  IActivateAudioInterfaceAsyncOperation* operation = nullptr;
  const HRESULT started = activate(kProcessLoopbackDevice, __uuidof(IAudioClient), &activate_params, handler,
                                   &operation);
  handler->Release();
  if (FAILED(started)) {
    if (operation) operation->Release();
    return started;
  }

  const DWORD waited = WaitForSingleObject(activation->done, kActivationTimeoutMs);
  if (operation) operation->Release();
  if (waited != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);

  std::lock_guard<std::mutex> lock(activation->mutex);
  if (FAILED(activation->result) || !activation->client) {
    return FAILED(activation->result) ? activation->result : E_NOINTERFACE;
  }
  *client = activation->client;
  activation->client = nullptr;
  return S_OK;
}

double process_cpu_ms() {
  FILETIME creation{}, exit_time{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user)) return 0.0;
  ULARGE_INTEGER k{}, u{};
  k.LowPart = kernel.dwLowDateTime;
  k.HighPart = kernel.dwHighDateTime;
  u.LowPart = user.dwLowDateTime;
  u.HighPart = user.dwHighDateTime;
  return static_cast<double>((k.QuadPart + u.QuadPart) / 10000ULL);
}

double goertzel_db(const std::vector<float>& samples, double frequency) {
  if (samples.empty()) return kFloorDb;
  const double coeff = 2.0 * std::cos(kTwoPi * frequency / static_cast<double>(kSampleRate));
  double s1 = 0.0;
  double s2 = 0.0;
  for (float sample : samples) {
    const double s = static_cast<double>(sample) + coeff * s1 - s2;
    s2 = s1;
    s1 = s;
  }
  double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
  if (power < 0.0) power = 0.0;
  const double amplitude = 2.0 * std::sqrt(power) / static_cast<double>(samples.size());
  if (amplitude <= 0.0) return kFloorDb;
  const double db = 20.0 * std::log10(amplitude);
  return db < kFloorDb ? kFloorDb : db;
}

double linear_to_db(double value) {
  if (value <= 0.0) return kFloorDb;
  const double db = 20.0 * std::log10(value);
  return db < kFloorDb ? kFloorDb : db;
}

int cmd_capture(const wchar_t* mode_text, uint32_t pid, double seconds) {
  int32_t mode = kLoopbackIncludeTree;
  if (std::wcscmp(mode_text, L"include") == 0) {
    mode = kLoopbackIncludeTree;
  } else if (std::wcscmp(mode_text, L"exclude") == 0) {
    mode = kLoopbackExcludeTree;
  } else {
    std::fprintf(stderr, "usage: audio_exclude_spike capture <include|exclude> <pid> <seconds>\n");
    return 2;
  }
  if (mode == kLoopbackExcludeTree && pid == 0) pid = GetCurrentProcessId();

  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(com)) {
    std::fprintf(stderr, "COM init failed 0x%08lX\n", static_cast<unsigned long>(com));
    return 2;
  }

  HRESULT activation_hr = S_OK;
  IAudioClient* client = nullptr;
  activation_hr = activate_process_client(pid, mode, &client);
  if (FAILED(activation_hr) || !client) {
    std::fprintf(stderr, "process loopback activation failed 0x%08lX\n",
                 static_cast<unsigned long>(activation_hr));
    std::printf("summary max_peak_db=%.1f max_g440_db=%.1f max_g880_db=%.1f cpu_ms=%.0f activation_hr=0x%08lX\n",
                kFloorDb, kFloorDb, kFloorDb, process_cpu_ms(), static_cast<unsigned long>(activation_hr));
    std::fflush(stdout);
    CoUninitialize();
    return 1;
  }

  WAVEFORMATEXTENSIBLE format{};
  format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  format.Format.nChannels = kChannels;
  format.Format.nSamplesPerSec = kSampleRate;
  format.Format.wBitsPerSample = 32;
  format.Format.nBlockAlign = static_cast<WORD>(kChannels * sizeof(float));
  format.Format.nAvgBytesPerSec = kSampleRate * format.Format.nBlockAlign;
  format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  format.Samples.wValidBitsPerSample = 32;
  format.dwChannelMask = 0x3;
  format.SubFormat = kSubtypeFloat;

  const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
  HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kBufferDuration, 0, &format.Format, nullptr);
  if (FAILED(hr)) {
    std::fprintf(stderr, "Initialize failed 0x%08lX\n", static_cast<unsigned long>(hr));
    client->Release();
    CoUninitialize();
    return 1;
  }

  HANDLE capture_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  IAudioCaptureClient* capture = nullptr;
  if (capture_event) {
    hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&capture));
    if (SUCCEEDED(hr) && capture) hr = client->SetEventHandle(capture_event);
    if (SUCCEEDED(hr) && capture) hr = client->Start();
  }
  if (!capture_event || FAILED(hr) || !capture) {
    std::fprintf(stderr, "capture start failed 0x%08lX\n", static_cast<unsigned long>(hr));
    if (capture) capture->Release();
    if (client) client->Release();
    if (capture_event) CloseHandle(capture_event);
    CoUninitialize();
    return 1;
  }

  const uint64_t target_frames = static_cast<uint64_t>(seconds * kSampleRate + 0.5);
  const ULONGLONG start = GetTickCount64();
  const ULONGLONG hard_deadline = static_cast<ULONGLONG>(seconds * 1000.0) + 3000ULL;
  std::vector<float> window;
  window.reserve(kWindowFrames);
  uint64_t captured_frames = 0;
  uint64_t windows = 0;
  double window_peak = 0.0;
  double max_peak = kFloorDb;
  double max_440 = kFloorDb;
  double max_880 = kFloorDb;
  bool broken = false;

  auto flush_window = [&]() {
    const double peak_db = linear_to_db(window_peak);
    const double g440 = goertzel_db(window, 440.0);
    const double g880 = goertzel_db(window, 880.0);
    ++windows;
    const unsigned long long t_ms = static_cast<unsigned long long>(windows * 250ULL);
    std::printf("t=%llu peak_db=%.1f g440_db=%.1f g880_db=%.1f\n", t_ms, peak_db, g440, g880);
    std::fflush(stdout);
    if (peak_db > max_peak) max_peak = peak_db;
    if (g440 > max_440) max_440 = g440;
    if (g880 > max_880) max_880 = g880;
    window_peak = 0.0;
    window.clear();
  };

  while (captured_frames < target_frames && GetTickCount64() - start < hard_deadline && !broken) {
    WaitForSingleObject(capture_event, kCaptureTickMs);
    UINT32 next = 0;
    if (FAILED(capture->GetNextPacketSize(&next))) break;
    while (next > 0) {
      BYTE* buffer = nullptr;
      UINT32 frames = 0;
      DWORD packet_flags = 0;
      UINT64 device_position = 0;
      UINT64 timestamp = 0;
      hr = capture->GetBuffer(&buffer, &frames, &packet_flags, &device_position, &timestamp);
      if (FAILED(hr)) {
        broken = true;
        break;
      }
      const bool silent = (packet_flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
      const float* samples = (silent || !buffer) ? nullptr : reinterpret_cast<const float*>(buffer);
      for (UINT32 frame = 0; frame < frames && captured_frames < target_frames; ++frame) {
        const float left = samples ? samples[frame * kChannels] : 0.0f;
        const float right = samples ? samples[frame * kChannels + 1] : 0.0f;
        const double abs_l = std::fabs(static_cast<double>(left));
        const double abs_r = std::fabs(static_cast<double>(right));
        const double abs_peak = abs_l > abs_r ? abs_l : abs_r;
        if (abs_peak > window_peak) window_peak = abs_peak;
        window.push_back((left + right) * 0.5f);
        ++captured_frames;
        if (window.size() == kWindowFrames) flush_window();
      }
      capture->ReleaseBuffer(frames);
      if (captured_frames >= target_frames) break;
      if (FAILED(capture->GetNextPacketSize(&next))) {
        broken = true;
        break;
      }
    }
  }

  if (!window.empty()) flush_window();
  std::printf("summary max_peak_db=%.1f max_g440_db=%.1f max_g880_db=%.1f cpu_ms=%.0f activation_hr=0x%08lX\n",
              max_peak, max_440, max_880, process_cpu_ms(), static_cast<unsigned long>(activation_hr));
  std::fflush(stdout);

  client->Stop();
  capture->Release();
  client->Release();
  CloseHandle(capture_event);
  CoUninitialize();
  return broken ? 1 : 0;
}

std::wstring device_friendly_name(IMMDevice* device) {
  if (!device) return std::wstring();
  IPropertyStore* store = nullptr;
  if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || !store) return std::wstring();
  PROPVARIANT value{};
  std::wstring out;
  if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
    out = value.pwszVal;
  }
  PropVariantClear(&value);
  store->Release();
  return out;
}

std::wstring device_id(IMMDevice* device) {
  if (!device) return std::wstring();
  LPWSTR id = nullptr;
  std::wstring out;
  if (SUCCEEDED(device->GetId(&id)) && id) {
    out = id;
    CoTaskMemFree(id);
  }
  return out;
}

std::string process_name(DWORD pid) {
  if (pid == 0) return "system";
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return "unknown";
  wchar_t path[32768]{};
  DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
  std::string name = "unknown";
  if (QueryFullProcessImageNameW(process, 0, path, &size) && size > 0) {
    const std::wstring wide(path, size);
    const size_t slash = wide.find_last_of(L"\\/");
    const std::wstring leaf = slash == std::wstring::npos ? wide : wide.substr(slash + 1);
    name = wide_to_utf8(leaf);
  }
  CloseHandle(process);
  return name;
}

struct EndpointHandle {
  IMMDevice* device = nullptr;
  std::wstring name;
  bool is_default = false;
};

std::vector<EndpointHandle> list_active_endpoints() {
  std::vector<EndpointHandle> out;
  IMMDeviceEnumerator* enumerator = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                              __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) ||
      !enumerator) {
    return out;
  }
  IMMDevice* def = nullptr;
  std::wstring default_id;
  if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def) {
    default_id = device_id(def);
    def->Release();
  }
  IMMDeviceCollection* collection = nullptr;
  if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) && collection) {
    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
      IMMDevice* device = nullptr;
      if (FAILED(collection->Item(i, &device)) || !device) continue;
      EndpointHandle handle;
      handle.device = device;
      handle.name = device_friendly_name(device);
      const std::wstring id = device_id(device);
      handle.is_default = !default_id.empty() && id == default_id;
      out.push_back(std::move(handle));
    }
    collection->Release();
  }
  enumerator->Release();
  return out;
}

int cmd_endpoints() {
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(com)) return 2;
  const std::vector<EndpointHandle> endpoints = list_active_endpoints();
  for (size_t i = 0; i < endpoints.size(); ++i) {
    const std::string name = wide_to_utf8(endpoints[i].name);
    std::printf("%zu \"%s\" default=%d\n", i, name.c_str(), endpoints[i].is_default ? 1 : 0);
  }
  std::fflush(stdout);
  for (const EndpointHandle& handle : endpoints) {
    if (handle.device) handle.device->Release();
  }
  CoUninitialize();
  return 0;
}

int cmd_sessions() {
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(com)) return 2;
  const std::vector<EndpointHandle> endpoints = list_active_endpoints();
  for (const EndpointHandle& handle : endpoints) {
    const std::string endpoint_name = wide_to_utf8(handle.name);
    std::printf("endpoint \"%s\" default=%d\n", endpoint_name.c_str(), handle.is_default ? 1 : 0);
    IAudioSessionManager2* manager = nullptr;
    if (SUCCEEDED(handle.device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr,
                                          reinterpret_cast<void**>(&manager))) &&
        manager) {
      IAudioSessionEnumerator* sessions = nullptr;
      if (SUCCEEDED(manager->GetSessionEnumerator(&sessions)) && sessions) {
        int count = 0;
        sessions->GetCount(&count);
        for (int index = 0; index < count; ++index) {
          IAudioSessionControl* control = nullptr;
          if (FAILED(sessions->GetSession(index, &control)) || !control) continue;
          AudioSessionState state = AudioSessionStateInactive;
          control->GetState(&state);
          DWORD pid = 0;
          bool system_sounds = false;
          IAudioSessionControl2* control2 = nullptr;
          if (SUCCEEDED(control->QueryInterface(__uuidof(IAudioSessionControl2),
                                                reinterpret_cast<void**>(&control2))) &&
              control2) {
            control2->GetProcessId(&pid);
            system_sounds = control2->IsSystemSoundsSession() == S_OK;
            control2->Release();
          }
          float peak = 0.0f;
          IAudioMeterInformation* meter = nullptr;
          if (SUCCEEDED(control->QueryInterface(kIidAudioMeter, reinterpret_cast<void**>(&meter))) && meter) {
            meter->GetPeakValue(&peak);
            meter->Release();
          }
          const char* state_text = state == AudioSessionStateActive
                                       ? "active"
                                       : (state == AudioSessionStateInactive ? "inactive" : "expired");
          const std::string exe = process_name(pid);
          std::printf("  pid=%lu exe=%s state=%s peak=%.3f system=%d\n", static_cast<unsigned long>(pid),
                      exe.c_str(), state_text, static_cast<double>(peak), system_sounds ? 1 : 0);
          control->Release();
        }
        sessions->Release();
      }
      manager->Release();
    }
    std::fflush(stdout);
  }
  for (const EndpointHandle& handle : endpoints) {
    if (handle.device) handle.device->Release();
  }
  CoUninitialize();
  return 0;
}

void usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  audio_exclude_spike capture <include|exclude> <pid> <seconds>\n"
               "  audio_exclude_spike sessions\n"
               "  audio_exclude_spike endpoints\n");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  if (std::strcmp(argv[1], "capture") == 0) {
    if (argc < 5) {
      usage();
      return 2;
    }
    const std::wstring mode = utf8_to_wide(argv[2]);
    const uint32_t pid = static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10));
    const double seconds = std::atof(argv[4]);
    if (seconds <= 0.0) {
      usage();
      return 2;
    }
    return cmd_capture(mode.c_str(), pid, seconds);
  }
  if (std::strcmp(argv[1], "sessions") == 0) return cmd_sessions();
  if (std::strcmp(argv[1], "endpoints") == 0) return cmd_endpoints();
  usage();
  return 2;
}
