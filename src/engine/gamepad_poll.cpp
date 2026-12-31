#include "gamepad_poll.h"

#include <chrono>
#include <cmath>
#include <utility>

#include "../shared/log.h"
#include "pad_reader.h"

namespace bx {
namespace {

constexpr uint32_t kConnectedWaitMs = 16;
// While the pad drives the interface, poll at 500 Hz (2 ms) so button edges feel instant.
constexpr uint32_t kNavWaitMs = 2;
constexpr uint32_t kScanWaitMs = 2000;
constexpr uint32_t kPausedWaitMs = 250;

uint64_t now_ms() {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

}  // namespace

PadPoller::~PadPoller() { shutdown(); }

void PadPoller::set_action_sink(ActionSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  action_sink_ = std::move(sink);
}

void PadPoller::set_capture_sink(CaptureSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  capture_sink_ = std::move(sink);
}

void PadPoller::set_nav_sink(NavSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  nav_sink_ = std::move(sink);
}

void PadPoller::set_scroll_sink(ScrollSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  scroll_sink_ = std::move(sink);
}

void PadPoller::set_frame_sink(FrameSink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  frame_sink_ = std::move(sink);
}

void PadPoller::watch(uint32_t ms) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t now = now_ms();
    if (ms) watch_new_ = true;  // a second page has seen no frame yet
    watch_until_ms_ = ms ? now + ms : 0;
  }
  ensure_started();
  stop_if_idle();
}

void PadPoller::set_navigating(bool navigating) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    navigating_ = navigating;
  }
  ensure_started();
  stop_if_idle();
}

void PadPoller::set_notice_navigating(bool navigating) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    notice_navigating_ = navigating;
  }
  ensure_started();
  stop_if_idle();
}

void PadPoller::set_bindings(std::vector<PadBinding> bindings) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    bindings_ = std::move(bindings);
  }
  ensure_started();
  stop_if_idle();
}

void PadPoller::set_capturing(bool capturing) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    capturing_ = capturing;
  }
  ensure_started();
  stop_if_idle();
}

void PadPoller::set_paused(bool paused) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    paused_ = paused;
  }
  wake_.notify_all();
}

void PadPoller::shutdown() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  end_thread();
}

void PadPoller::end_thread() {
  if (!thread_.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);  // or the thread could look at quit_ just before this and sleep just after
    quit_ = true;
  }
  wake_.notify_all();
  thread_.join();
  quit_ = false;
}

void PadPoller::rest(uint32_t ms) {
  std::unique_lock<std::mutex> lock(mutex_);
  const bool paused = paused_;
  wake_.wait_for(lock, std::chrono::milliseconds(ms), [this, paused] { return quit_.load() || paused_ != paused; });
}

void PadPoller::ensure_started() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (bindings_.empty() && !capturing_ && !navigating_ && !notice_navigating_ && !watch_until_ms_) return;
  }
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (thread_.joinable()) return;
  quit_ = false;
  thread_ = std::thread([this] { run(); });
}

void PadPoller::stop_if_idle() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!bindings_.empty() || capturing_ || navigating_ || notice_navigating_ || watch_until_ms_) return;
  }
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  end_thread();
}

void PadPoller::run() {
  const std::unique_ptr<PadReader> reader = open_pad_reader();
  available_ = reader != nullptr;
  if (!reader) BX_LOG_WARN("controller hotkeys are unavailable: no controller reader could be opened");

  PadRouter router;
  bool pad_connected[kPads] = {};
  uint32_t packet[kPads] = {};
  uint64_t next_scan[kPads] = {};
  uint32_t last_capture = 0;
  bool was_capturing = false;
  uint32_t capture_ignore[kPads] = {};
  int connected = 0;

  uint64_t last_scroll_ms = 0;
  PadReading latest[kPads];
  PadFrame64 last_frame;
  uint64_t last_frame_ms = 0;
  const auto nav_held = [this] {
    uint32_t held = 0;
    for (const uint32_t mask : nav_last_) held |= mask;
    return held;
  };

  while (!quit_) {
    std::vector<PadBinding> bindings;
    bool capturing = false;
    bool paused = false;
    bool navigating = false;
    bool watching = false;
    bool watch_new = false;
    ActionSink action_sink;
    CaptureSink capture_sink;
    NavSink nav_sink;
    ScrollSink scroll_sink;
    FrameSink frame_sink;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      bindings = bindings_;
      capturing = capturing_;
      paused = paused_;
      navigating = navigating_ || notice_navigating_;
      watching = watch_until_ms_ && now_ms() < watch_until_ms_;
      watch_new = std::exchange(watch_new_, false);
      frame_sink = frame_sink_;
      action_sink = action_sink_;
      capture_sink = capture_sink_;
      nav_sink = nav_sink_;
      scroll_sink = scroll_sink_;
    }

    if (paused || (bindings.empty() && !capturing && !navigating && !watching)) {
      if (connected || router.captured()) {
        router.reset();
        for (size_t i = 0; i < kPads; ++i) {
          pad_connected[i] = false;
          packet[i] = 0;
          next_scan[i] = 0;
        }
        connected = 0;
        connected_ = 0;
      }
      // No edges from a stale hold: the interface lets go of what it held when it turns navigation off.
      for (size_t i = 0; i < kPads; ++i) {
        nav_last_[i] = 0;
        nav_stick_last_[i] = 0;
        scroll_last_x_[i] = 0.0f;
        scroll_last_y_[i] = 0.0f;
      }
      last_capture = 0;
      was_capturing = false;
      for (size_t i = 0; i < kPads; ++i) capture_ignore[i] = 0;
      rest(kPausedWaitMs);
      continue;
    }
    if (capturing != was_capturing) {
      was_capturing = capturing;
      last_capture = 0;
      if (capturing) {
        // Ignore any button already held when the recorder opens (e.g. A pressed to open it)
        // until it is released, so only deliberate fresh presses get captured.
        for (size_t i = 0; i < kPads; ++i) {
          capture_ignore[i] = router.pads[i].held;
          router.pads[i].peak = 0;
        }
      } else {
        for (size_t i = 0; i < kPads; ++i) capture_ignore[i] = 0;
      }
    }

    std::vector<uint32_t> combos;
    combos.reserve(bindings.size());
    for (const PadBinding& binding : bindings) combos.push_back(binding.combo);

    const uint64_t now = now_ms();
    bool any_connected = connected > 0;
    float scroll_sum_x = 0.0f;
    float scroll_sum_y = 0.0f;
    if (reader) {
      for (size_t index = 0; index < kPads; ++index) {
        if (!pad_connected[index] && any_connected && now < next_scan[index]) continue;

        PadReading state;
        if (reader->read(index, state)) {
          if (!pad_connected[index]) {
            pad_connected[index] = true;
            packet[index] = state.packet;
            ++connected;
            connected_ = connected;
            any_connected = true;
            BX_LOG_INFO("controller %u connected", static_cast<unsigned>(index + 1));
            // The press that woke it, or a button held through a locked screen, is not a press here.
            const uint32_t mask = pad_mask_from_xinput(state.buttons, state.left_trigger, state.right_trigger, 0);
            router.meet(index, mask, combos);
            if (capturing) capture_ignore[index] = mask;
            nav_stick_last_[index] = pad_stick_nav_mask(state.thumb_lx, state.thumb_ly, 0);
            nav_last_[index] = mask | nav_stick_last_[index];
          }
          latest[index] = state;
          if (state.packet != packet[index]) {
            packet[index] = state.packet;
            const uint32_t mask = pad_mask_from_xinput(state.buttons, state.left_trigger,
                                                        state.right_trigger, router.pads[index].held);
            const uint32_t stick = pad_stick_nav_mask(state.thumb_lx, state.thumb_ly, nav_stick_last_[index]);
            nav_stick_last_[index] = stick;
            scroll_last_x_[index] = pad_stick_scroll(state.thumb_rx);
            scroll_last_y_[index] = pad_stick_scroll(state.thumb_ry);
            const uint32_t nav_mask = mask | stick;
            // One logical pad: a program that shows a controller a second time must not press everything twice.
            const uint32_t before = nav_held();
            nav_last_[index] = nav_mask;
            const uint32_t pressed = nav_held() & ~before;
            const uint32_t released = before & ~nav_held();
            // Tracked even while navigation is off, so a button already held when the panel takes focus
            // is not read as a fresh press.
            // Drop ignored bits once released so the user can still re-press that button deliberately.
            if (capturing) capture_ignore[index] &= mask;
            const uint32_t capture_mask = capturing ? (mask & ~capture_ignore[index]) : mask;
            const std::vector<PadFire> fired = router.update(index, capture_mask, combos, capturing, now);
            const bool chord_fired = !capturing && !fired.empty();
            if (navigating && nav_sink && (pressed || released)) nav_sink(chord_fired ? kPadChordUsed : pressed, released);
            if (!capturing) {
              for (const PadFire& fire : fired) {
                if (fire.index < bindings.size() && action_sink) {
                  const std::string action = bindings[fire.index].action;
                  BX_LOG_INFO("controller hotkey: %s", action.c_str());
                  action_sink(action);
                }
              }
            }
          }
          if (std::abs(scroll_last_x_[index]) > std::abs(scroll_sum_x)) scroll_sum_x = scroll_last_x_[index];
          if (std::abs(scroll_last_y_[index]) > std::abs(scroll_sum_y)) scroll_sum_y = scroll_last_y_[index];
        } else if (pad_connected[index]) {
          pad_connected[index] = false;
          packet[index] = 0;
          next_scan[index] = now + kScanWaitMs;
          if (connected > 0) --connected;
          connected_ = connected;
          BX_LOG_INFO("controller %u disconnected", static_cast<unsigned>(index + 1));
          const uint32_t before = nav_held();
          nav_last_[index] = 0;
          if (before != nav_held() && nav_sink) nav_sink(0, before & ~nav_held());
          nav_stick_last_[index] = 0;
          scroll_last_x_[index] = 0.0f;
          scroll_last_y_[index] = 0.0f;
          router.update(index, 0, combos, capturing, now);
        } else {
          next_scan[index] = now + kScanWaitMs;
        }
      }
    }

    if (navigating && !capturing && scroll_sink && (scroll_sum_x != 0.0f || scroll_sum_y != 0.0f) &&
        now - last_scroll_ms >= 8) {
      last_scroll_ms = now;
      scroll_sink(scroll_sum_x * 0.65f, scroll_sum_y * 0.65f);
    }

    if (watching && !capturing && frame_sink) {
      PadFrame64 frame;
      for (size_t i = 0; i < kPads; ++i) {
        if (pad_connected[i]) pad_frame_add(frame, router.pads[i].held, latest[i]);
      }
      // A button at once; a stick no faster than a screen shows it.
      const bool pressed = frame.buttons != last_frame.buttons || frame.pads != last_frame.pads;
      if (watch_new || pressed || (!(frame == last_frame) && now - last_frame_ms >= 12)) {
        last_frame = frame;
        last_frame_ms = now;
        frame_sink(frame);
      }
    }

    if (capturing) {
      const uint32_t held = router.captured();
      if (held != last_capture) {
        last_capture = held;
        if (capture_sink) capture_sink(held ? format_pad_chord(held) : std::string());
      }
    } else {
      last_capture = 0;
    }

    // With the panel in front, a pad is looked for often enough that plugging one in feels immediate.
    const uint32_t wait_ms = any_connected ? (navigating || watching ? kNavWaitMs : kConnectedWaitMs)
                                        : (navigating || watching ? kPausedWaitMs : kScanWaitMs);
    rest(wait_ms);
  }

  connected_ = 0;
  router.reset();
}

}  // namespace bx
