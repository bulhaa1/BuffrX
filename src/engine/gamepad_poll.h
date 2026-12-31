// Polls the controllers (pad_reader.h) for their hotkeys. One thread, only while a pad binding exists or the recorder
// is capturing: 16 ms while a pad is connected, 2 s while none is. It never takes the engine lock and
// never touches the window thread; an action goes to the same queue the window's hotkeys use.
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gamepad.h"

namespace bx {

struct PadBinding {
  std::string action;
  uint32_t combo = 0;
};

class PadPoller {
 public:
  using ActionSink = std::function<void(const std::string& action)>;
  // The buttons held while recording, or empty once all are let go.
  using CaptureSink = std::function<void(const std::string& chord)>;
  // Button edges for the interface's own navigation: the buttons that went down, or kPadChordUsed, and the ones that came up.
  using NavSink = std::function<void(uint32_t pressed, uint32_t released)>;
  // Continuous 2D scroll/scrub from the right stick while navigating (positive y = up, positive x = right).
  using ScrollSink = std::function<void(float delta_x, float delta_y)>;
  // The whole pad, each time it changes, for a page that asked (watch).
  using FrameSink = std::function<void(const PadFrame64& frame)>;

  ~PadPoller();

  void set_action_sink(ActionSink sink);
  void set_capture_sink(CaptureSink sink);
  void set_nav_sink(NavSink sink);
  void set_scroll_sink(ScrollSink sink);
  void set_frame_sink(FrameSink sink);
  // The interface is on screen and one of its windows has the focus: the pads move it, whether or not a
  // hotkey is bound.
  void set_navigating(bool navigating);
  // An expanded notification card is taking controller input over the game.
  void set_notice_navigating(bool navigating);
  // A page wants the pad for the next `ms` milliseconds; it asks again while it does, so one that died is not
  // read for. 0 ends it.
  void watch(uint32_t ms);
  // Every configured pad binding, unbound ones left out. The thread starts on the first one and is
  // joined when the last one goes: an engine with no controller hotkey costs nothing.
  void set_bindings(std::vector<PadBinding> bindings);
  // While capturing the poller fires no action and reports the buttons held instead.
  void set_capturing(bool capturing);
  // Session locked or otherwise not wanted: the pads are not read at all.
  void set_paused(bool paused);

  int connected() const { return connected_.load(); }
  bool available() const { return available_.load(); }

  void shutdown();

 private:
  void ensure_started();
  void stop_if_idle();
  void end_thread();  // lifecycle_mutex_ held
  void rest(uint32_t ms);
  void run();

  mutable std::mutex mutex_;  // bindings_, capturing_, paused_, sinks
  std::vector<PadBinding> bindings_;
  ActionSink action_sink_;
  CaptureSink capture_sink_;
  NavSink nav_sink_;
  ScrollSink scroll_sink_;
  FrameSink frame_sink_;
  bool capturing_ = false;
  bool paused_ = false;
  bool navigating_ = false;
  bool notice_navigating_ = false;
  uint64_t watch_until_ms_ = 0;
  bool watch_new_ = false;  // a page that has just come hears how the pad is now
  // The buttons (plus left-stick directions) each pad held at its last read, so navigation sees edges.
  uint32_t nav_last_[kPads] = {};
  uint32_t nav_stick_last_[kPads] = {};
  float scroll_last_x_[kPads] = {};
  float scroll_last_y_[kPads] = {};

  std::mutex lifecycle_mutex_;
  std::thread thread_;
  std::atomic<bool> quit_{false};
  std::condition_variable wake_;  // with mutex_: ends a wait at once
  std::atomic<int> connected_{0};
  std::atomic<bool> available_{false};
};

}  // namespace bx
