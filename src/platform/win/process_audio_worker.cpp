// Hearing one Windows process tree: a WASAPI process-loopback client, which needs no window and no hook.
#include "../../engine/process_audio_worker.h"

#include <windows.h>

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cstdio>
#include <thread>
#include <vector>

#include <obs.h>
#include <util/platform.h>

#include "../../engine/audio_stall.h"
#include "../../shared/log.h"

namespace bx {
namespace {

// The values and layout of AUDIOCLIENT_ACTIVATION_PARAMS / PROCESS_LOOPBACK_MODE (Windows 10 2004+).
// The toolchain's MinGW headers do not carry audioclientactivationparams.h, and pulling the MSVC SDK's
// copy into a MinGW build mixes two header sets; the ABI is three integers either way.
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

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, spelled here so no ksmedia.h is needed.
constexpr GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

// IAgileObject: ActivateAudioInterfaceAsync refuses a completion handler that does not answer this
// marker interface with E_ILLEGAL_METHOD_CALL. It has no methods; answering is the whole promise.
constexpr GUID kIidAgileObject = {0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};

// The buffer WASAPI is asked for. Process loopback's documented sample asks for the engine's own
// default (0); OBS asks for five seconds. Zero is the documented path, so it is the one used here.
constexpr REFERENCE_TIME kBufferDuration = 0;
constexpr DWORD kActivationTimeoutMs = 5000;
constexpr DWORD kCaptureTickMs = 10;  // a loopback event does not always fire; 10 ms is OBS's own timer
constexpr int kTransientAttempts = 3;

std::string hresult_text(HRESULT hr) {
  char text[64];
  std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
  return text;
}

ProcessIdentity query_process_identity(HANDLE process) {
  ProcessIdentity out;
  std::vector<wchar_t> path(32768);
  DWORD size = static_cast<DWORD>(path.size());
  if (QueryFullProcessImageNameW(process, 0, path.data(), &size) && size > 0) {
    const std::wstring full(path.data(), size);
    const size_t slash = full.find_last_of(L"\\/");
    const std::wstring leaf = slash == std::wstring::npos ? full : full.substr(slash + 1);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, leaf.data(), static_cast<int>(leaf.size()), nullptr, 0,
                                          nullptr, nullptr);
    if (bytes > 0) {
      out.exe.resize(static_cast<size_t>(bytes));
      WideCharToMultiByte(CP_UTF8, 0, leaf.data(), static_cast<int>(leaf.size()), out.exe.data(), bytes,
                          nullptr, nullptr);
    }
  }
  FILETIME creation{}, exit{}, kernel{}, user{};
  if (GetProcessTimes(process, &creation, &exit, &kernel, &user)) {
    ULARGE_INTEGER ticks{};
    ticks.LowPart = creation.dwLowDateTime;
    ticks.HighPart = creation.dwHighDateTime;
    out.created_ms = ticks.QuadPart / 10000ULL;
  }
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

// Completion runs on a Windows thread-pool thread. It only fills the shared state and signals; every
// COM release happens in the destructor or on the source's own worker.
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
    if (!module) module = LoadLibraryW(L"Mmdevapi.dll");  // never freed: the process owns it
    return module ? reinterpret_cast<ActivateAudioInterfaceAsyncFn>(GetProcAddress(module, "ActivateAudioInterfaceAsync"))
                  : nullptr;
  }();
  return fn;
}

DWORD channel_mask_for(speaker_layout speakers, uint32_t channels) {
  if (speakers == SPEAKERS_STEREO) return 0x3;  // KSAUDIO_SPEAKER_STEREO
  if (channels >= 31) return 0;
  return (1u << channels) - 1u;
}

// Builds the format the source produces: libobs's own mix format, which is float (WASAPI process
// loopback is float only) at the audio output's rate and speaker layout.
WAVEFORMATEXTENSIBLE capture_format(speaker_layout& speakers, uint32_t& rate, uint32_t& channels) {
  obs_audio_info info{};
  if (obs_get_audio_info(&info) && info.samples_per_sec >= 8000) {
    speakers = info.speakers;
    rate = info.samples_per_sec;
  } else {
    speakers = SPEAKERS_STEREO;
    rate = 48000;
  }
  channels = get_audio_channels(speakers);
  if (channels == 0) {
    speakers = SPEAKERS_STEREO;
    channels = 2;
  }

  WAVEFORMATEXTENSIBLE format{};
  format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  format.Format.nChannels = static_cast<WORD>(channels);
  format.Format.nSamplesPerSec = rate;
  format.Format.wBitsPerSample = 32;
  format.Format.nBlockAlign = static_cast<WORD>(channels * sizeof(float));
  format.Format.nAvgBytesPerSec = rate * format.Format.nBlockAlign;
  format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  format.Samples.wValidBitsPerSample = 32;
  format.dwChannelMask = channel_mask_for(speakers, channels);
  format.SubFormat = kSubtypeFloat;
  return format;
}

enum class CaptureResult { stopped, process_exited, transient, permanent };

struct CaptureContext {
  obs_source* source;
  ProcessAudioStatus* status;
  HANDLE process;
  uint32_t pid;
  bool exclude;
};

// A retry is only for a device that may come back; an unsupported activation is reported at once so the
// host can say why and the user can choose desktop audio explicitly instead.
constexpr HRESULT kIllegalMethodCall = static_cast<HRESULT>(0x8000000Eu);  // E_ILLEGAL_METHOD_CALL

bool activation_is_permanent(HRESULT hr) {
  switch (hr) {
    case E_NOTIMPL:
    case E_NOINTERFACE:
    case E_ACCESSDENIED:
    case E_INVALIDARG:
    case E_POINTER:
    case kIllegalMethodCall:
      return true;
    default:
      return false;
  }
}

HRESULT activate_process_client(uint32_t pid, int32_t mode, HANDLE stop, IAudioClient** client) {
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

  // A destroy must not wait for an activation that never answers: the stop event ends this wait, the
  // handler keeps the shared state alive, and whatever it receives later is released by it. The
  // operation stays referenced until the wait ends, as its documented lifetime ties the handler to it.
  const HANDLE waits[] = {stop, activation->done};
  const DWORD waited = WaitForMultipleObjects(2, waits, FALSE, kActivationTimeoutMs);
  if (operation) operation->Release();
  if (waited == WAIT_OBJECT_0) return E_ABORT;
  if (waited != WAIT_OBJECT_0 + 1) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);

  std::lock_guard<std::mutex> lock(activation->mutex);
  if (FAILED(activation->result) || !activation->client) {
    return FAILED(activation->result) ? activation->result : E_NOINTERFACE;
  }
  *client = activation->client;
  activation->client = nullptr;
  return S_OK;
}

CaptureResult capture_once(CaptureContext& context, HANDLE stop, bool& ran) {
  ProcessAudioStatus& status = *context.status;

  IAudioClient* client = nullptr;
  HRESULT hr = activate_process_client(context.pid, context.exclude ? kLoopbackExcludeTree : kLoopbackIncludeTree, stop,
                                       &client);
  if (hr == E_ABORT) return CaptureResult::stopped;
  if (FAILED(hr)) {
    status.set_error("process audio activation failed (" + hresult_text(hr) + ")");
    return activation_is_permanent(hr) ? CaptureResult::permanent : CaptureResult::transient;
  }

  speaker_layout speakers = SPEAKERS_STEREO;
  uint32_t rate = 48000;
  uint32_t channels = 2;
  const WAVEFORMATEXTENSIBLE format = capture_format(speakers, rate, channels);

  const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
  hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kBufferDuration, 0, &format.Format, nullptr);
  if (FAILED(hr)) {
    client->Release();
    status.set_error("the process audio client refused the format (" + hresult_text(hr) + ")");
    return CaptureResult::transient;
  }

  HANDLE capture_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!capture_event) {
    client->Release();
    status.set_error("the audio wake event could not be created");
    return CaptureResult::transient;
  }

  IAudioCaptureClient* capture = nullptr;
  hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&capture));
  if (SUCCEEDED(hr) && capture) hr = client->SetEventHandle(capture_event);
  if (SUCCEEDED(hr) && capture) hr = client->Start();
  if (FAILED(hr) || !capture) {
    if (capture) capture->Release();
    client->Release();
    CloseHandle(capture_event);
    status.set_error("the process audio capture could not start (" + hresult_text(hr) + ")");
    return CaptureResult::transient;
  }

  status.mark_ready();
  ran = true;
  std::vector<float> silence;
  CaptureResult result = CaptureResult::transient;

  const HANDLE waits[] = {stop, context.process, capture_event};
  for (;;) {
    const DWORD waited = WaitForMultipleObjects(3, waits, FALSE, kCaptureTickMs);
    if (waited == WAIT_OBJECT_0) {
      result = CaptureResult::stopped;
      break;
    }
    if (waited == WAIT_OBJECT_0 + 1) {
      status.set_error("the process exited");
      result = CaptureResult::process_exited;
      break;
    }
    if (waited == WAIT_FAILED) {
      status.set_error("waiting for process audio failed (" + hresult_text(HRESULT_FROM_WIN32(GetLastError())) + ")");
      result = CaptureResult::transient;
      break;
    }

    UINT32 next = 0;
    hr = capture->GetNextPacketSize(&next);
    if (FAILED(hr)) {
      status.set_error("reading process audio failed (" + hresult_text(hr) + ")");
      result = CaptureResult::transient;
      break;
    }

    bool broken = false;
    while (next > 0) {
      BYTE* buffer = nullptr;
      UINT32 frames = 0;
      DWORD packet_flags = 0;
      UINT64 device_position = 0;
      UINT64 timestamp = 0;
      hr = capture->GetBuffer(&buffer, &frames, &packet_flags, &device_position, &timestamp);
      if (FAILED(hr)) {
        status.set_error("reading a process audio packet failed (" + hresult_text(hr) + ")");
        broken = true;
        break;
      }

      if (packet_flags & AUDCLNT_BUFFERFLAGS_SILENT) {
        const size_t samples = static_cast<size_t>(frames) * channels;
        if (silence.size() < samples) silence.resize(samples);
        std::fill(silence.begin(), silence.begin() + static_cast<std::ptrdiff_t>(samples), 0.0f);
        buffer = reinterpret_cast<BYTE*>(silence.data());
      } else {
        const float* samples = reinterpret_cast<const float*>(buffer);
        if (std::any_of(samples, samples + static_cast<size_t>(frames) * channels, [](float s) { return s != 0.0f; }))
          status.last_sound_ms.store(GetTickCount64(), std::memory_order_relaxed);
      }

      obs_source_audio audio{};
      audio.data[0] = buffer;
      audio.frames = frames;
      audio.speakers = speakers;
      audio.samples_per_sec = rate;
      audio.format = AUDIO_FORMAT_FLOAT;
      // WASAPI reports 100-nanosecond units. A discontinuity is a gap the timestamp already names;
      // libobs places the packet by it, so no packet is dropped or repeated here.
      audio.timestamp = loopback_packet_ns((packet_flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0, timestamp,
                                           os_gettime_ns(), frames, rate);
      obs_source_output_audio(context.source, &audio);

      capture->ReleaseBuffer(frames);
      if (FAILED(capture->GetNextPacketSize(&next))) {
        status.set_error("reading process audio failed");
        broken = true;
        break;
      }
    }
    if (broken) {
      result = CaptureResult::transient;
      break;
    }
  }

  status.mark_stopped();
  client->Stop();
  capture->Release();
  client->Release();
  CloseHandle(capture_event);
  return result;
}

void capture_main(obs_source* source, const std::shared_ptr<ProcessAudioStatus>& status, uint32_t pid, bool exclude, HANDLE stop, HANDLE process) {
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(com)) {
    status->mark_failed("COM could not be started for process audio (" + hresult_text(com) + ")");
    CloseHandle(process);
    return;
  }

  DWORD code = 0;
  if (!GetExitCodeProcess(process, &code) || code != STILL_ACTIVE) {
    status->mark_failed("the process has exited", true);
    CloseHandle(process);
    CoUninitialize();
    return;
  }

  CaptureContext context{source, status.get(), process, pid, exclude};
  // A game that fills every core must not starve the sound: Windows schedules this thread with other audio work. A machine
  // that refuses keeps the normal priority.
  DWORD task = 0;
  const HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &task);
  int attempt = 0;
  for (;;) {
    bool ran = false;
    const CaptureResult result = capture_once(context, stop, ran);
    // A capture that ran and then failed is a fresh failure: three unplugs over hours must not add up to "failed".
    if (ran) attempt = 0;
    if (result == CaptureResult::stopped || result == CaptureResult::process_exited ||
        result == CaptureResult::permanent) {
      if (result == CaptureResult::process_exited) status->mark_failed("the process exited", true);
      if (result == CaptureResult::permanent) {
        status->mark_failed(status->get_error().empty() ? "process audio is not supported"
                                                                   : status->get_error(), true);
      }
      break;
    }
    if (++attempt >= kTransientAttempts) {
      status->mark_failed(status->get_error().empty() ? "process audio kept failing"
                                                                 : status->get_error());
      break;
    }
    const HANDLE waits[] = {stop, process};
    const DWORD waited = WaitForMultipleObjects(2, waits, FALSE, 400u * static_cast<DWORD>(attempt));
    if (waited == WAIT_OBJECT_0) break;
    if (waited == WAIT_OBJECT_0 + 1) {
      status->mark_failed("the process exited", true);
      break;
    }
  }

  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
  CloseHandle(process);
  CoUninitialize();
}

class Worker final : public ProcessAudioWorker {
 public:
  Worker(obs_source* source, const ProcessAudioTarget& target, std::shared_ptr<ProcessAudioStatus> status, HANDLE stop, HANDLE process)
      : status_(std::move(status)), stop_(stop) {
    thread_ = std::thread([source, status = status_, target, stop, process] {
      capture_main(source, status, target.pid, target.exclude, stop, process);
    });
  }
  ~Worker() override {
    SetEvent(stop_);
    thread_.join();
    CloseHandle(stop_);
    status_->mark_stopped();
  }

 private:
  std::shared_ptr<ProcessAudioStatus> status_;
  HANDLE stop_;
  std::thread thread_;
};

}  // namespace

std::unique_ptr<ProcessAudioWorker> start_process_audio(obs_source* source, const ProcessAudioTarget& target,
                                                        const std::shared_ptr<ProcessAudioStatus>& status) {
  HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target.pid);
  if (!process) {
    status->mark_failed("the process could not be opened (" + hresult_text(HRESULT_FROM_WIN32(GetLastError())) + ")", true);
    return nullptr;
  }
  std::string identity_error;
  if (!target.exclude && !process_audio_target_allowed(target, query_process_identity(process), identity_error)) {
    CloseHandle(process);
    status->mark_failed(std::move(identity_error), true);
    return nullptr;
  }
  HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!stop) {
    CloseHandle(process);
    status->mark_failed("the process audio stop event could not be created");
    return nullptr;
  }
  try {
    return std::make_unique<Worker>(source, target, status, stop, process);
  } catch (...) {
    CloseHandle(process);
    CloseHandle(stop);
    status->mark_failed("the process audio thread could not be started");
    return nullptr;
  }
}

}  // namespace bx
