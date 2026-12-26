// The interface's place in the Linux engine. The windows come with milestone M4; until then the engine runs without them, and its
// commands, notices and saves work as they do on Windows with every window closed.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "../../engine/ui/ui_bridge.h"
#include "../../shared/json.h"

namespace bx::ui {

class UiHost {
public:
  bool start(UiBridge::Handler handler, const std::string& data_root, const std::string& font_dir, int ui_scale_percent);
  void stop() {}
  void request(const std::string& view);
  void request_editor(const std::vector<std::string>& files);
  void push_event(const std::string&) {}
  void frame() {}
  void wait(uint32_t idle_ms);
  void wake();
  Json frame_stats(bool) { return Json::object(); }
  void note_pass(double, uint32_t) {}
  const std::string& last_frame_report() const { return nothing_; }
  void set_modal_heartbeat(std::function<void()>) {}
  uint32_t take_modal_ms() { return 0; }
  bool capture(const std::string&, const std::string&, std::string& error);
  bool any_visible() const { return false; }
  bool audio_meter_visible() const { return false; }
  void set_audio_levels(float, float) {}
  void set_buffer_active(bool) {}
  bool foreground_is_ours() const { return false; }
  bool input(const Json&, std::string& error);
  void pad_event(uint32_t, uint32_t) {}

private:
  std::string data_root_, nothing_;
};

}  // namespace bx::ui
