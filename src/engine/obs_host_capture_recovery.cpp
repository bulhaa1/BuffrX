#include "obs_host.h"
#include "displays.h"
#include "libobs_guard.h"
#include "../shared/log.h"

#include <obs.h>
#include <algorithm>
#include <cstring>

namespace bx {
namespace {
const char* recovery_message() {
  // A Wayland desktop asks the person itself, and there is no picture until they answer.
  return captures_window_by_id() ? "Capture is unavailable. Check the selected display or window, then turn the buffer off and on."
                : "Choose what to record in the window your desktop opened. If it is closed, turn the buffer off and on.";
}

bool supports_wgc(const char* id) {
  obs_properties_t* props = obs_get_source_properties(id);
  if (!props) return false;
  obs_property_t* method = obs_properties_get(props, "method");
  bool supported = false;
  if (method && obs_property_get_type(method) == OBS_PROPERTY_LIST &&
      obs_property_list_format(method) == OBS_COMBO_FORMAT_INT) {
    for (size_t i = 0; i < obs_property_list_item_count(method); ++i) {
      if (obs_property_list_item_int(method, i) == 2 && !obs_property_list_item_disabled(method, i)) supported = true;
    }
  }
  obs_properties_destroy(props);
  return supported;
}
}

void ObsHost::initialize_capture_recovery() {
  capture_topology_ = display_topology();
  monitor_wgc_ = supports_wgc("monitor_capture");
  window_wgc_ = supports_wgc("window_capture");
  char root[2] = {}, test[16] = {};
  if (read_env("BUFFRX_DATA_ROOT", root, sizeof(root)) &&
      read_env("BUFFRX_TEST_CAPTURE_UNREADY_METHOD", test, sizeof(test))) {
    if (std::strcmp(test, "auto") == 0) capture_unready_test_ = 1;
    else if (std::strcmp(test, "all") == 0) capture_unready_test_ = 2;
  }
}

CaptureRecoveryFacts ObsHost::capture_recovery_facts() const {
  CaptureRecoveryFacts f;
  const auto& s = capture_recovery_status_;
  f.target = s.target_revision;
  f.topology = capture_topology_revision_;
  f.generation = s.generation;
  f.method = s.requested_method;
  f.window = s.source_id == "window_capture";
  f.native_hook = s.source_id != "window_capture" && s.source_id != "monitor_capture";
  f.wanted = initialized_ && capture_wanted();
  f.awake = !deep_idle_ && !recovery_paused();
  f.rebuilding = rebuild_gate_.busy();
  const uint32_t now = tick_ms();
  f.driver_backoff = !buffrx::video_init_allowed(video_backoff_, now) || capture_device_recovering();
  f.available = capture_item_ != nullptr;
  f.ready = f.available && capture_item_ready();
  if (capture_unready_test_ && now - capture_created_ms_ >= 1000 &&
      (capture_unready_test_ == 2 || s.attempted_method == 0)) f.ready = false;
  f.wgc = f.window ? window_wgc_ : monitor_wgc_;
  f.dxgi = device_outputs_known_ && device_outputs_have(device_outputs_, capture_display_device_);
  return f;
}

bool ObsHost::take_capture_topology_dirty() {
  if (!capture_topology_dirty_) return false;
  const auto facts = capture_recovery_facts();
  return facts.wanted && facts.awake && !facts.driver_backoff && capture_topology_dirty_.exchange(false);
}

CaptureRecoveryStatus ObsHost::capture_recovery_status() const {
  auto status = capture_recovery_status_;
  const auto f = capture_recovery_facts();
  status.retries = capture_recovery_.attempts();
  status.pending = capture_recovery_.pending();
  status.current_ready = f.ready;
  status.exhausted = f.wanted && f.awake && f.available && !f.native_hook && !f.ready && capture_recovery_.exhausted(f);
  if (status.exhausted) status.message = recovery_message();
  return status;
}

void ObsHost::observe_capture_recovery() {
  const auto f = capture_recovery_facts();
  if (capture_unready_test_ && !capture_simulated_noticed_ && f.available && !f.ready && capture_item_ready()) {
    capture_simulated_noticed_ = true;
    BX_LOG_NOTE("SIMULATED capture recovery readiness failure");
  }
  const auto ticket = capture_recovery_.offer(f, uptime_ms());
  if (ticket.valid) { capture_recovery_ticket_ = ticket; capture_recovery_due_ = true; }
  if (!capture_recovery_.pending()) capture_recovery_due_ = false;
  const auto status = capture_recovery_status();
  // Counted from the last picture as well: a game that closes takes its picture away a moment before the display takes over.
  if (f.ready) capture_seen_ms_ = tick_ms();
  if (status.exhausted && tick_ms() - capture_created_ms_ >= 5000 && tick_ms() - capture_seen_ms_ >= 5000 && !capture_recovery_noticed_) {
    capture_recovery_noticed_ = true;
    if (last_error_.empty()) last_error_ = recovery_message();
    if (on_notice) on_notice(captures_window_by_id() ? "Capture unavailable" : "What should BuffrX record?", recovery_message());
  }
  if (f.ready) {
    if (last_error_ == recovery_message()) last_error_.clear();
    capture_recovery_noticed_ = false;
  }
  // "Buffer starting" for ten minutes left nothing in the log that said why (issue #38).
  const uint32_t without = capture_without_picture_ms();
  if (without < 10000) {
    capture_wait_logged_ms_ = 0;
  } else if (capture_wait_logged_ms_ == 0 || without - capture_wait_logged_ms_ >= 30000) {
    capture_wait_logged_ms_ = without;
    BX_LOG_NOTE("no picture for %u s: mode %s, source %s, %s, %d attempts", without / 1000, capture_mode_now().c_str(),
                f.available ? capture_recovery_status_.source_id.c_str() : "none",
                capture_session_locked_        ? "the PC is locked"
                : capture_sleeping_            ? "the PC is asleep"
                : capture_device_recovering()  ? "the graphics device is recovering"
                : f.driver_backoff             ? "waiting after a driver fault"
                : f.rebuilding                 ? "a rebuild is running"
                : f.window && !window_id_available(capture_recovery_status_.window_target) ? "the window is closed or hidden"
                : f.native_hook                ? "the game's hook sends nothing"
                                               : "the source sends nothing",
                capture_recovery_.attempts());
  }
}

uint32_t ObsHost::capture_without_picture_ms() const {
  if (!initialized_ || !capture_wanted() || deep_idle_ || !capture_item_ || capture_source_ready()) return 0;
  const uint32_t now = tick_ms();
  return std::min(now - capture_created_ms_, now - capture_seen_ms_);
}

CaptureRecoveryTicket ObsHost::take_capture_recovery_due() {
  if (!capture_recovery_due_) return {};
  capture_recovery_due_ = false;
  return capture_recovery_ticket_;
}

void ObsHost::capture_recovery_queue_refused(CaptureRecoveryTicket ticket) {
  capture_recovery_.refused(ticket);
}

bool ObsHost::recover_capture_source(CaptureRecoveryTicket ticket, std::string& error) {
  if (!ticket.valid || !capture_recovery_.pending() || ticket.serial != capture_recovery_ticket_.serial ||
      ticket.generation != capture_recovery_ticket_.generation) return false;
  auto f = capture_recovery_facts();
  if (!f.wanted || !f.awake || f.rebuilding || f.driver_backoff || f.native_hook || f.ready) {
    capture_recovery_.refused(ticket);
    capture_recovery_.observe(f, uptime_ms());
    return false;
  }
  if (f.window && !window_id_available(capture_recovery_status_.window_target)) {
    f.available = false;
    capture_recovery_.observe(f, uptime_ms());
    return false;
  }
  if (!f.window && !f.native_hook && stitched_signature_.empty()) {
    const auto display = pick_display(displays(), config_.display_id, config_.display_name);
    if (!display.found || display.device != capture_display_device_) {
      f.available = false;
      capture_recovery_.observe(f, uptime_ms());
      return false;
    }
  }
  if (!capture_recovery_.begin(ticket, f, uptime_ms())) return false;
  BX_LOG_NOTE("capture source recovery attempt=%d method=%d generation=%llu", capture_recovery_.attempts(),
              ticket.method, static_cast<unsigned long long>(f.generation));
  RebuildGuard guard(rebuild_gate_);
  const int old_override = capture_display_method_override_;
  struct RestoreOverride {
    int& value;
    int previous;
    bool committed = false;
    ~RestoreOverride() { if (!committed) value = previous; }
  } restore{capture_display_method_override_, old_override};
  if (!f.window && f.method == 0) capture_display_method_override_ = ticket.method;
  if (!configure_capture(config_, error, game_fallback_, true)) {
    return false;
  }
  capture_recovery_.adopt_generation(capture_recovery_status_.generation);
  restore.committed = true;
  return true;
}
}
