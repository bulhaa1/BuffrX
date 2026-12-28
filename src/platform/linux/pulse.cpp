#include "pulse.h"

#include <sys/time.h>

#include <atomic>
#include <mutex>
#include <utility>

#include "../../shared/fs.h"

namespace bx {
namespace {

class PulseWatch {
 public:
  void start() {
    std::lock_guard<std::mutex> life(lifecycle_);
    if (running_) return;
    loop_ = pa_threaded_mainloop_new();
    if (!loop_) return;
    if (pa_threaded_mainloop_start(loop_) < 0) {
      pa_threaded_mainloop_free(loop_);
      loop_ = nullptr;
      return;
    }
    running_ = true;
    stopping_ = false;
    reconnect_scheduled_ = false;
    had_ready_ = false;
    down_since_ready_ = false;
    pa_threaded_mainloop_lock(loop_);
    connect_context_locked();
    pa_threaded_mainloop_unlock(loop_);
  }

  void stop() {
    std::lock_guard<std::mutex> life(lifecycle_);
    if (!running_) return;
    pa_threaded_mainloop_lock(loop_);
    stopping_ = true;
    if (reconnect_timer_) {
      pa_threaded_mainloop_get_api(loop_)->time_free(reconnect_timer_);
      reconnect_timer_ = nullptr;
    }
    drop_context_locked();
    pa_threaded_mainloop_unlock(loop_);
    pa_threaded_mainloop_stop(loop_);
    pa_threaded_mainloop_free(loop_);
    loop_ = nullptr;
    running_ = false;
    {
      std::lock_guard<std::mutex> lock(defaults_mutex_);
      defaults_known_ = false;
      default_sink_.clear();
      default_source_.clear();
    }
  }

  bool running() const {
    std::lock_guard<std::mutex> life(lifecycle_);
    return running_;
  }
  uint64_t generation() const { return generation_.load(std::memory_order_acquire); }
  uint64_t restarts() const { return restarts_.load(std::memory_order_acquire); }

  bool has_defaults() const {
    std::lock_guard<std::mutex> lock(defaults_mutex_);
    return defaults_known_;
  }

  bool defaults(std::string& sink, std::string& source) const {
    std::lock_guard<std::mutex> lock(defaults_mutex_);
    if (!defaults_known_) return false;
    sink = default_sink_;
    source = default_source_;
    return true;
  }

 private:
  static void on_context_state(pa_context* context, void* data) {
    static_cast<PulseWatch*>(data)->handle_context_state(context);
  }

  static void on_subscription(pa_context* context, pa_subscription_event_type_t type, uint32_t index, void* data) {
    (void)index;
    auto* self = static_cast<PulseWatch*>(data);
    if (self->stopping_ || context != self->context_) return;
    if ((type & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SERVER) self->request_server_info_locked();
  }

  static void on_subscribe_done(pa_context*, int success, void*) { (void)success; }

  static void on_server_info(pa_context* context, const pa_server_info* info, void* data) {
    auto* self = static_cast<PulseWatch*>(data);
    if (self->stopping_ || context != self->context_) return;
    if (!info) {
      {
        std::lock_guard<std::mutex> lock(self->defaults_mutex_);
        self->defaults_known_ = false;
        self->default_sink_.clear();
        self->default_source_.clear();
      }
      if (self->had_ready_) self->down_since_ready_ = true;
      self->schedule_reconnect_locked();
      return;
    }
    const std::string sink = info->default_sink_name ? info->default_sink_name : "";
    const std::string source = info->default_source_name ? info->default_source_name : "";
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(self->defaults_mutex_);
      changed = !self->defaults_known_ || sink != self->default_sink_ || source != self->default_source_;
      self->default_sink_ = sink;
      self->default_source_ = source;
      self->defaults_known_ = true;
    }
    if (changed) self->generation_.fetch_add(1, std::memory_order_acq_rel);
  }

  static void on_reconnect_timer(pa_mainloop_api*, pa_time_event*, const struct timeval*, void* data) {
    auto* self = static_cast<PulseWatch*>(data);
    self->reconnect_scheduled_ = false;
    if (self->stopping_) return;
    self->drop_context_locked();
    self->connect_context_locked();
  }

  void handle_context_state(pa_context* context) {
    if (stopping_ || context != context_) return;
    switch (pa_context_get_state(context)) {
      case PA_CONTEXT_READY: {
        const bool reconnect = had_ready_ && down_since_ready_;
        had_ready_ = true;
        down_since_ready_ = false;
        if (reconnect) {
          {
            std::lock_guard<std::mutex> lock(defaults_mutex_);
            defaults_known_ = false;
            default_sink_.clear();
            default_source_.clear();
          }
          restarts_.fetch_add(1, std::memory_order_acq_rel);
          generation_.fetch_add(1, std::memory_order_acq_rel);
        }
        reconnect_scheduled_ = false;
        pa_context_set_subscribe_callback(context, &PulseWatch::on_subscription, this);
        const pa_subscription_mask_t mask = static_cast<pa_subscription_mask_t>(
            PA_SUBSCRIPTION_MASK_SERVER | PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE);
        if (pa_operation* subscribe = pa_context_subscribe(context, mask, &PulseWatch::on_subscribe_done, this))
          pa_operation_unref(subscribe);
        request_server_info_locked();
        break;
      }
      case PA_CONTEXT_FAILED:
      case PA_CONTEXT_TERMINATED:
        if (had_ready_) down_since_ready_ = true;
        schedule_reconnect_locked();
        break;
      default:
        break;
    }
  }

  void connect_context_locked() {
    if (stopping_ || !loop_) return;
    context_ = pa_context_new(pa_threaded_mainloop_get_api(loop_), "BuffrX audio watch");
    if (!context_) {
      schedule_reconnect_locked();
      return;
    }
    pa_context_set_state_callback(context_, &PulseWatch::on_context_state, this);
    if (pa_context_connect(context_, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
      drop_context_locked();
      schedule_reconnect_locked();
    }
  }

  void drop_context_locked() {
    if (server_info_op_) {
      pa_operation_unref(server_info_op_);
      server_info_op_ = nullptr;
    }
    if (!context_) return;
    pa_context_set_state_callback(context_, nullptr, nullptr);
    pa_context_set_subscribe_callback(context_, nullptr, nullptr);
    pa_context_disconnect(context_);
    pa_context_unref(context_);
    context_ = nullptr;
  }

  void request_server_info_locked() {
    if (stopping_ || !context_ || pa_context_get_state(context_) != PA_CONTEXT_READY) return;
    if (server_info_op_) {
      pa_operation_unref(server_info_op_);
      server_info_op_ = nullptr;
    }
    server_info_op_ = pa_context_get_server_info(context_, &PulseWatch::on_server_info, this);
  }

  void schedule_reconnect_locked() {
    if (stopping_ || reconnect_scheduled_ || !loop_) return;
    struct timeval when {};
    gettimeofday(&when, nullptr);
    when.tv_sec += 1;
    when.tv_usec += 500000;
    if (when.tv_usec >= 1000000) {
      when.tv_sec += 1;
      when.tv_usec -= 1000000;
    }
    pa_mainloop_api* api = pa_threaded_mainloop_get_api(loop_);
    if (!reconnect_timer_) {
      reconnect_timer_ = api->time_new(api, &when, &PulseWatch::on_reconnect_timer, this);
      if (!reconnect_timer_) return;
    } else {
      api->time_restart(reconnect_timer_, &when);
    }
    reconnect_scheduled_ = true;
  }

  mutable std::mutex lifecycle_;
  mutable std::mutex defaults_mutex_;
  pa_threaded_mainloop* loop_ = nullptr;
  pa_context* context_ = nullptr;
  pa_operation* server_info_op_ = nullptr;
  pa_time_event* reconnect_timer_ = nullptr;
  bool running_ = false;
  bool stopping_ = false;
  bool had_ready_ = false;
  bool down_since_ready_ = false;
  bool reconnect_scheduled_ = false;
  bool defaults_known_ = false;
  std::string default_sink_;
  std::string default_source_;
  std::atomic<uint64_t> generation_{0};
  std::atomic<uint64_t> restarts_{0};
};

PulseWatch& pulse_watcher() {
  static PulseWatch watcher;
  return watcher;
}

}  // namespace

bool pulse_ask(const std::vector<PulseQuestion>& questions, unsigned timeout_ms) {
  pa_mainloop* loop = pa_mainloop_new();
  pa_context* context = loop ? pa_context_new(pa_mainloop_get_api(loop), "BuffrX") : nullptr;
  std::vector<pa_operation*> asked;
  bool answered = false;
  if (context && pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0) {
    const uint64_t until = uptime_ms() + timeout_ms;
    while (!answered && uptime_ms() < until) {
      const pa_context_state_t state = pa_context_get_state(context);
      if (!PA_CONTEXT_IS_GOOD(state)) break;
      if (state == PA_CONTEXT_READY) {
        if (asked.empty()) {
          for (const PulseQuestion& question : questions) asked.push_back(question(context));
        }
        answered = true;
        for (pa_operation* operation : asked) {
          if (operation && pa_operation_get_state(operation) == PA_OPERATION_RUNNING) answered = false;
        }
        if (answered) break;
      }
      if (pa_mainloop_prepare(loop, 100000) < 0 || pa_mainloop_poll(loop) < 0 || pa_mainloop_dispatch(loop) < 0) break;
    }
    for (pa_operation* operation : asked) {
      if (operation) pa_operation_unref(operation);
    }
    pa_context_disconnect(context);
  }
  if (context) pa_context_unref(context);
  if (loop) pa_mainloop_free(loop);
  return answered;
}

void pulse_watch_start() { pulse_watcher().start(); }
void pulse_watch_stop() { pulse_watcher().stop(); }
bool pulse_watch_running() { return pulse_watcher().running(); }
uint64_t pulse_watch_generation() { return pulse_watcher().generation(); }
uint64_t pulse_watch_restarts() { return pulse_watcher().restarts(); }
bool pulse_watch_has_defaults() { return pulse_watcher().has_defaults(); }
bool pulse_watch_defaults(std::string& out_sink, std::string& out_source) {
  return pulse_watcher().defaults(out_sink, out_source);
}

}  // namespace bx
