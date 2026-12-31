#include "../../engine/pad_reader.h"

#include <windows.h>

#include <cfgmgr32.h>
#include <hidsdi.h>
#include <initguid.h>
#include <hidclass.h>

#include <algorithm>
#include <string>
#include <vector>

#include "../../shared/log.h"
#include "../../shared/fs.h"
#include "pad_hid.h"

namespace bx {
namespace {

// XInput's own layouts. Declared here so the poller needs no xinput header and loads whichever
// version the machine has.
struct XInputGamepad {
  uint16_t buttons;
  uint8_t left_trigger;
  uint8_t right_trigger;
  int16_t thumb_lx;
  int16_t thumb_ly;
  int16_t thumb_rx;
  int16_t thumb_ry;
};

struct XInputState {
  uint32_t packet;
  XInputGamepad pad;
};

using XInputGetStateFn = DWORD(WINAPI*)(DWORD index, XInputState* state);

XInputGetStateFn load_xinput() {
  const char* const names[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
  for (const char* name : names) {
    HMODULE module = LoadLibraryA(name);
    if (!module) continue;
    FARPROC address = GetProcAddress(module, "XInputGetState");
    if (address) return reinterpret_cast<XInputGetStateFn>(address);
    FreeLibrary(module);
  }
  return nullptr;
}

// A controller read straight from its HID device. Reading takes nothing from a game: every program gets every report. Nothing is ever
// written to it, which would switch some of them to another kind of report under a game.
class HidPad {
 public:
  ~HidPad() { close(); }

  bool open(const std::wstring& path, PadModel model) {
    close();
    file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return false;
    PHIDP_PREPARSED_DATA described = nullptr;
    HIDP_CAPS caps{};
    if (HidD_GetPreparsedData(file_, &described)) {
      HidP_GetCaps(described, &caps);
      HidD_FreePreparsedData(described);
    }
    wait_.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!wait_.hEvent || caps.UsagePage != 1 || (caps.Usage != 4 && caps.Usage != 5) || caps.InputReportByteLength < 10) {
      close();
      return false;
    }
    report_.assign(caps.InputReportByteLength, 0);
    path_ = path;
    model_ = model;
    cable_ = caps.InputReportByteLength == 64;
    state_ = PadReading{};
    return true;
  }

  // Everything that came since the last look. False once it is gone.
  bool drain() {
    if (!is_open()) return false;
    for (int i = 0; i < 64; ++i) {
      DWORD got = 0;
      if (!waiting_) {
        ResetEvent(wait_.hEvent);
        if (!ReadFile(file_, report_.data(), static_cast<DWORD>(report_.size()), nullptr, &wait_) && GetLastError() != ERROR_IO_PENDING) return false;
        waiting_ = true;
      }
      if (!GetOverlappedResult(file_, &wait_, &got, FALSE)) {
        if (GetLastError() == ERROR_IO_INCOMPLETE) break;
        waiting_ = false;
        return false;
      }
      waiting_ = false;
      if (pad_report(model_, cable_, report_.data(), got, state_)) spoken_ = true;
    }
    return true;
  }

  void close() {
    if (file_ != INVALID_HANDLE_VALUE) {
      if (waiting_) {  // the system still writes into report_ until this is over
        DWORD got = 0;
        CancelIoEx(file_, &wait_);
        GetOverlappedResult(file_, &wait_, &got, TRUE);
      }
      CloseHandle(file_);
    }
    if (wait_.hEvent) CloseHandle(wait_.hEvent);
    file_ = INVALID_HANDLE_VALUE;
    wait_ = OVERLAPPED{};
    waiting_ = spoken_ = false;
    path_.clear();
  }

  bool is_open() const { return file_ != INVALID_HANDLE_VALUE; }
  bool spoken() const { return spoken_; }
  const std::wstring& path() const { return path_; }
  const PadReading& state() const { return state_; }

 private:
  HANDLE file_ = INVALID_HANDLE_VALUE;
  OVERLAPPED wait_{};
  std::vector<uint8_t> report_;
  std::wstring path_;
  PadModel model_ = PadModel::none;
  PadReading state_;
  bool cable_ = false, waiting_ = false, spoken_ = false;
};

// XInput's four, then the pads XInput does not know.
class WindowsPads final : public PadReader {
 public:
  explicit WindowsPads(XInputGetStateFn get_state) : get_state_(get_state) {}

  bool read(size_t index, PadReading& out) override {
    if (index < kXInputPads) {
      XInputState state = {};
      if (!get_state_ || get_state_(static_cast<DWORD>(index), &state) != ERROR_SUCCESS) return false;
      out = PadReading{state.packet, state.pad.buttons, state.pad.left_trigger, state.pad.right_trigger,
                       state.pad.thumb_lx, state.pad.thumb_ly, state.pad.thumb_rx, state.pad.thumb_ry};
      return true;
    }
    if (index == kXInputPads) look();
    HidPad& pad = hid_[index - kXInputPads];
    if (!pad.is_open()) return false;
    if (!pad.drain()) {
      pad.close();
      refused_ = true;  // back within two seconds, the list is as long as it was
      return false;
    }
    out = pad.state();
    return pad.spoken();
  }

 private:
  static constexpr size_t kXInputPads = 4;

  // Every two seconds, as for an empty XInput place. The list itself is read only when its length says a device came or went, or while
  // a known pad could not be opened yet.
  void look() {
    const uint64_t now = uptime_ms();
    if (looked_ && now - looked_ < 2000) return;
    looked_ = now;
    GUID hid = GUID_DEVINTERFACE_HID;
    ULONG size = 0;
    if (CM_Get_Device_Interface_List_SizeW(&size, &hid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || size < 2) return;
    if (size == listed_ && !refused_) return;
    listed_ = size;
    refused_ = false;
    std::vector<wchar_t> list(size + 64);
    if (CM_Get_Device_Interface_ListW(&hid, nullptr, list.data(), static_cast<ULONG>(list.size()), CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
      refused_ = true;  // it grew in between
      return;
    }
    for (const wchar_t* at = list.data(); *at; at += wcslen(at) + 1) {
      const std::wstring path(at);
      const PadModel model = pad_model(narrow(path));
      if (model == PadModel::none) continue;
      if (std::any_of(std::begin(hid_), std::end(hid_), [&](const HidPad& pad) { return pad.path() == path; })) continue;
      const auto free = std::find_if(std::begin(hid_), std::end(hid_), [](const HidPad& pad) { return !pad.is_open(); });
      if (free == std::end(hid_)) return;
      if (free->open(path, model)) BX_LOG_INFO("a controller that XInput does not know is read directly");
      else if (GetLastError() != ERROR_FILE_NOT_FOUND) refused_ = true;
    }
  }

  static std::string narrow(const std::wstring& path) {
    std::string text;
    for (const wchar_t c : path) text += c < 128 ? static_cast<char>(c) : '?';
    return text;
  }

  XInputGetStateFn get_state_;
  HidPad hid_[kPads - kXInputPads];
  ULONG listed_ = 0;
  bool refused_ = false;
  uint64_t looked_ = 0;
};

}  // namespace

std::unique_ptr<PadReader> open_pad_reader() {
  return std::make_unique<WindowsPads>(load_xinput());
}

}  // namespace bx
