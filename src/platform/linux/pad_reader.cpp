// Controllers from the kernel's input devices. The desktop gives the person at the machine the right to read a controller, and only
// that. A device that is not a controller is closed again without a single event read from it.
#include "../../engine/pad_reader.h"

#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fstream>
#include <string>
#include <vector>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "pad_events.h"

namespace bx {
namespace {

constexpr uint64_t kScanMs = 2000;
constexpr size_t kLongBits = sizeof(unsigned long) * 8;
std::atomic<bool> g_permission_hint{false};

template <size_t N>
bool has(const unsigned long (&bits)[N], size_t bit) {
  return (bits[bit / kLongBits] >> (bit % kLongBits)) & 1;
}

std::string keys_of(const std::string& device) {
  std::string line;
  std::ifstream in("/sys/class/input/" + device + "/device/capabilities/key");
  std::getline(in, line);
  return line;
}

struct Pad {
  int file = -1;
  std::string path;
  bool steam = false;  // the copy Steam Input makes of a pad it has taken over
  PadEvents events;
};

class EventReader final : public PadReader {
 public:
  ~EventReader() override {
    for (Pad& pad : pads_) close_pad(pad);
  }

  bool read(size_t index, PadReading& out) override {
    if (index == 0) {
      const uint64_t now = uptime_ms();
      if (scanned_ == 0 || now - scanned_ >= kScanMs) {
        scanned_ = now;
        scan();
      }
    }
    Pad& pad = pads_[index];
    if (pad.file < 0) return false;
    input_event event;
    ssize_t got;
    while ((got = ::read(pad.file, &event, sizeof(event))) == sizeof(event)) {
      if (event.type == EV_KEY) pad.events.button(event.code, event.value != 0);
      else if (event.type == EV_ABS) pad.events.axis(event.code, event.value);
      else if (event.type == EV_SYN && event.code == SYN_DROPPED) now_held(pad);
    }
    if (got < 0 && errno != EAGAIN && errno != EINTR) {  // unplugged
      close_pad(pad);
      return false;
    }
    // Steam shows a pad it has taken over twice, and one press must not count twice.
    if (pad.steam && std::any_of(std::begin(pads_), std::end(pads_), [](const Pad& other) { return other.file >= 0 && !other.steam; })) return false;
    out = pad.events.reading();
    return true;
  }

 private:
  static void close_pad(Pad& pad) {
    if (pad.file >= 0) ::close(pad.file);
    pad = Pad();
  }

  void scan() {
    std::vector<fs::Entry> entries;
    fs::list("/dev/input", entries);
    for (const fs::Entry& entry : entries) {
      if (entry.name.rfind("event", 0) != 0) continue;
      const std::string path = "/dev/input/" + entry.name;
      if (std::any_of(std::begin(pads_), std::end(pads_), [&](const Pad& pad) { return pad.path == path; })) continue;
      Pad* slot = std::find_if(std::begin(pads_), std::end(pads_), [](const Pad& pad) { return pad.file < 0; });
      if (slot == std::end(pads_)) return;
      open_pad(path, *slot);
    }
  }

  static void open_pad(const std::string& path, Pad& pad) {
    const int file = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);  // refused for everything that is not ours to read
    if (file < 0) {
      // Keyboards and mice are refused too, as they should be: only a controller is worth a word.
      if ((errno == EACCES || errno == EPERM) &&
          listed_key(keys_of(path.substr(path.rfind('/') + 1)), BTN_GAMEPAD) &&
          !g_permission_hint.exchange(true))
        BX_LOG_WARN("the controller at %s cannot be read: the system gives this user no right to it (a udev rule with uaccess does, such as "
                    "the ones of the steam-devices package)", path.c_str());
      return;
    }
    unsigned long keys[KEY_CNT / kLongBits + 1] = {}, axes[ABS_CNT / kLongBits + 1] = {};
    input_id id{};
    if (::ioctl(file, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0 || !has(keys, BTN_GAMEPAD)) {
      ::close(file);
      return;
    }
    ::ioctl(file, EVIOCGBIT(EV_ABS, sizeof(axes)), axes);
    ::ioctl(file, EVIOCGID, &id);
    pad.file = file;
    pad.path = path;
    pad.steam = id.vendor == 0x28de && id.product == 0x11ff;
    pad.events = PadEvents(id.vendor);
    if (has(axes, ABS_GAS) && has(axes, ABS_BRAKE)) pad.events.has_gas_and_brake();
    now_held(pad);
  }

  // What is held at this moment, asked for instead of followed: at the start, and when the kernel had to drop events.
  static void now_held(Pad& pad) {
    unsigned long keys[KEY_CNT / kLongBits + 1] = {}, axes[ABS_CNT / kLongBits + 1] = {};
    ::ioctl(pad.file, EVIOCGBIT(EV_ABS, sizeof(axes)), axes);
    for (uint16_t axis = 0; axis < 32; ++axis) {
      input_absinfo range{};
      if (!has(axes, axis) || ::ioctl(pad.file, EVIOCGABS(axis), &range) < 0) continue;
      pad.events.set_range(axis, range.minimum, range.maximum);
      pad.events.axis(axis, range.value);
    }
    if (::ioctl(pad.file, EVIOCGKEY(sizeof(keys)), keys) < 0) return;
    for (uint16_t code = BTN_GAMEPAD; code <= BTN_THUMBR; ++code) pad.events.button(code, has(keys, code));
    if (!has(axes, ABS_HAT0X)) {
      for (uint16_t code = BTN_DPAD_UP; code <= BTN_DPAD_RIGHT; ++code) pad.events.button(code, has(keys, code));
    }
  }

  Pad pads_[kPads];
  uint64_t scanned_ = 0;
};

}  // namespace

std::unique_ptr<PadReader> open_pad_reader() { return std::make_unique<EventReader>(); }

}  // namespace bx
