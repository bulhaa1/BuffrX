#include "../../engine/pad_reader.h"

#include <windows.h>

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

class XInputReader final : public PadReader {
 public:
  explicit XInputReader(XInputGetStateFn get_state) : get_state_(get_state) {}
  bool read(size_t index, PadReading& out) override {
    XInputState state = {};
    if (get_state_(static_cast<DWORD>(index), &state) != ERROR_SUCCESS) return false;
    out = PadReading{state.packet, state.pad.buttons, state.pad.left_trigger, state.pad.right_trigger};
    return true;
  }

 private:
  XInputGetStateFn get_state_;
};

}  // namespace

std::unique_ptr<PadReader> open_pad_reader() {
  const XInputGetStateFn get_state = load_xinput();
  return get_state ? std::make_unique<XInputReader>(get_state) : nullptr;
}

}  // namespace bx
