// The sound server's own events -> a session list. See audio_watch.h for the contract; "session" is one playing stream here.
#include "../../engine/audio_watch.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "pulse_streams.h"

namespace bx {
namespace {

// The loudest sample since the last look, from a recording the server itself thins out to a few numbers a second.
struct Meter {
  pa_stream* recording = nullptr;
  float peak = 0.0f;
};

std::string key_of(uint32_t index) { return "stream:" + std::to_string(index); }

}  // namespace

struct AudioSessionWatcher::Impl {
  mutable std::mutex mutex;
  std::condition_variable bound;
  std::map<std::string, WatchedSession> entries;
  std::set<std::string> metered;
  AudibleTracker audible;
  std::string error;
  bool ready = false, finished = false;

  Wake wake;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> generation{0};
  pa_mainloop* loop = nullptr;  // made before the thread and freed after it: a wake-up may come at any time
  std::thread thread;

  // The worker's alone.
  std::map<uint32_t, std::unique_ptr<Meter>> meters;

  void run();
  bool serve();  // one connection, for as long as it lasts. False when it never came up.
  void update(const std::vector<PlayingStream>& streams);
  void sample(pa_context* context, const std::vector<PlayingStream>& streams);
  void drop_meters();
};

void AudioSessionWatcher::Impl::run() {
  bool said = false;
  while (!stop) {
    const bool served = serve();
    drop_meters();
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (served) said = false;
      if (!stop) error = "PipeWire or PulseAudio is not running";
      entries.clear();
    }
    ++generation;
    if (!stop && !said) {
      BX_LOG_WARN("PipeWire or PulseAudio is not running; BuffrX looks again every two seconds");
      said = true;
    }
    {
      // Whoever waited for the first answer has it now: there is none.
      std::lock_guard<std::mutex> lock(mutex);
      finished = true;
    }
    bound.notify_all();
    for (int i = 0; i < 40 && !stop; ++i) sleep_ms(50);
  }
}

bool AudioSessionWatcher::Impl::serve() {
  pa_context* context = pa_context_new(pa_mainloop_get_api(loop), "BuffrX");
  if (!context) return false;
  PlayingStreams* list = nullptr;
  PlayingStreams streams([&] { update(list->streams()); });
  list = &streams;
  pa_context_set_subscribe_callback(
      context, [](pa_context* from, pa_subscription_event_type_t, uint32_t, void* data) { static_cast<PlayingStreams*>(data)->ask(from); },
      &streams);
  bool asked = false;
  uint64_t sampled = 0;
  if (pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0) {
    while (!stop) {
      const pa_context_state_t state = pa_context_get_state(context);
      if (!PA_CONTEXT_IS_GOOD(state)) break;
      if (state == PA_CONTEXT_READY && !asked) {
        asked = true;
        const auto wanted = static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SINK_INPUT | PA_SUBSCRIPTION_MASK_SINK);
        if (pa_operation* operation = pa_context_subscribe(context, wanted, nullptr, nullptr)) pa_operation_unref(operation);
        streams.ask(context);
      }
      const uint64_t now = uptime_ms();
      if (streams.answered() && now - sampled >= kSamplePeriodMs) {
        sampled = now;
        sample(context, streams.streams());
      }
      // Asleep until the server says something; with a meter open, until the next sample.
      if (pa_mainloop_prepare(loop, meters.empty() ? -1 : 50000) < 0 || pa_mainloop_poll(loop) < 0 || pa_mainloop_dispatch(loop) < 0) break;
    }
  }
  const bool came_up = streams.answered();
  drop_meters();
  pa_context_set_subscribe_callback(context, nullptr, nullptr);
  pa_context_disconnect(context);
  pa_context_unref(context);
  return came_up;
}

void AudioSessionWatcher::Impl::update(const std::vector<PlayingStream>& streams) {
  const uint64_t now = uptime_ms();
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    std::set<std::string> here;
    for (const PlayingStream& stream : streams) {
      const std::string key = key_of(stream.index);
      here.insert(key);
      const auto known = entries.find(key);
      if (known != entries.end() && known->second.active == stream.active && known->second.pid == stream.pid &&
          known->second.endpoint_id == stream.sink)
        continue;
      WatchedSession entry;
      entry.key = key;
      entry.pid = stream.pid;
      entry.exe = stream.exe;
      entry.system_sounds = stream.event_sound;
      entry.active = stream.active;
      entry.changed_ms = now;
      entry.endpoint_id = stream.sink;
      entries[key] = std::move(entry);
      changed = true;
    }
    for (auto entry = entries.begin(); entry != entries.end();) {
      if (here.count(entry->first)) {
        ++entry;
        continue;
      }
      audible.forget(entry->first);
      entry = entries.erase(entry);
      changed = true;
    }
    error.clear();
    ready = finished = true;
  }
  bound.notify_all();
  if (!changed) return;
  ++generation;
  if (wake) wake();
}

void AudioSessionWatcher::Impl::sample(pa_context* context, const std::vector<PlayingStream>& streams) {
  std::set<std::string> wanted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    wanted = metered;
  }
  std::set<uint32_t> open;
  const uint64_t now = uptime_ms();
  for (const PlayingStream& stream : streams) {
    const std::string key = key_of(stream.index);
    if (!wanted.count(key)) continue;
    open.insert(stream.index);
    std::unique_ptr<Meter>& meter = meters[stream.index];
    if (!meter) {
      meter = std::make_unique<Meter>();
      pa_sample_spec format{PA_SAMPLE_FLOAT32NE, 40, 1};
      meter->recording = pa_stream_new(context, "level", &format, nullptr);
      if (!meter->recording) continue;
      pa_stream_set_read_callback(
          meter->recording,
          [](pa_stream* recording, size_t, void* data) {
            const void* piece = nullptr;
            size_t bytes = 0;
            while (pa_stream_readable_size(recording) > 0 && pa_stream_peek(recording, &piece, &bytes) == 0 && bytes > 0) {
              const auto* values = static_cast<const float*>(piece);
              for (size_t i = 0; values && i < bytes / sizeof(float); ++i)
                static_cast<Meter*>(data)->peak = std::max(static_cast<Meter*>(data)->peak, std::fabs(values[i]));
              pa_stream_drop(recording);
            }
          },
          meter.get());
      pa_buffer_attr small{};
      small.maxlength = static_cast<uint32_t>(-1);
      small.fragsize = sizeof(float);
      if (!hear_stream(meter->recording, stream, &small,
                       static_cast<pa_stream_flags_t>(PA_STREAM_DONT_MOVE | PA_STREAM_PEAK_DETECT | PA_STREAM_ADJUST_LATENCY))) {
        pa_stream_set_read_callback(meter->recording, nullptr, nullptr);
        pa_stream_unref(meter->recording);
        meters.erase(stream.index);  // refused: the next sample asks again
      }
      continue;
    }
    const float peak = std::exchange(meter->peak, 0.0f);
    std::lock_guard<std::mutex> lock(mutex);
    audible.feed(key, stream.pid, stream.exe, stream.event_sound, stream.active ? peak : 0.0f, now, stream.turned_down);
  }
  for (auto meter = meters.begin(); meter != meters.end();) {
    if (open.count(meter->first)) {
      ++meter;
      continue;
    }
    if (meter->second->recording) {
      pa_stream_set_read_callback(meter->second->recording, nullptr, nullptr);
      pa_stream_disconnect(meter->second->recording);
      pa_stream_unref(meter->second->recording);
    }
    meter = meters.erase(meter);
  }
}

void AudioSessionWatcher::Impl::drop_meters() {
  for (auto& [index, meter] : meters) {
    if (!meter->recording) continue;
    pa_stream_set_read_callback(meter->recording, nullptr, nullptr);
    pa_stream_disconnect(meter->recording);
    pa_stream_unref(meter->recording);
  }
  meters.clear();
}

AudioSessionWatcher::AudioSessionWatcher() = default;
AudioSessionWatcher::~AudioSessionWatcher() { stop(); }

bool AudioSessionWatcher::begin(Wake wake) {
  if (running()) return true;
  auto impl = std::make_shared<Impl>();
  impl->wake = std::move(wake);
  impl->loop = pa_mainloop_new();
  if (!impl->loop) return false;
  impl_ = impl;
  try {
    impl->thread = std::thread([worker = impl.get()] { worker->run(); });
  } catch (...) {
    pa_mainloop_free(impl->loop);
    impl_.reset();
    return false;
  }
  return true;
}

bool AudioSessionWatcher::start(Wake wake) {
  if (!begin(std::move(wake))) return false;
  const std::shared_ptr<Impl> impl = impl_;
  std::unique_lock<std::mutex> lock(impl->mutex);
  impl->bound.wait_for(lock, std::chrono::seconds(5), [&] { return impl->finished; });
  return impl->ready;
}

bool AudioSessionWatcher::ready() const {
  if (!impl_) return false;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->ready;
}

void AudioSessionWatcher::stop() {
  const std::shared_ptr<Impl> impl = std::move(impl_);
  impl_.reset();
  if (!impl) return;
  impl->stop = true;
  pa_mainloop_wakeup(impl->loop);
  if (impl->thread.joinable()) impl->thread.join();
  pa_mainloop_free(impl->loop);
}

bool AudioSessionWatcher::running() const { return impl_ != nullptr; }

std::vector<WatchedSession> AudioSessionWatcher::sessions(uint64_t now_ms, uint32_t grace_ms) const {
  std::vector<WatchedSession> out;
  if (!impl_) return out;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  for (const auto& [key, entry] : impl_->entries) {
    if (watched_session_visible(entry.active, entry.changed_ms, now_ms, grace_ms)) out.push_back(entry);
  }
  return out;
}

bool AudioSessionWatcher::set_metered(std::vector<std::string> keys) {
  if (!impl_) return false;
  std::set<std::string> next(keys.begin(), keys.end());
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (next == impl_->metered) return false;
    for (const std::string& key : impl_->metered) {
      if (!next.count(key)) impl_->audible.forget(key);
    }
    impl_->metered = std::move(next);
  }
  pa_mainloop_wakeup(impl_->loop);
  return true;
}

std::vector<AudibleSpan> AudioSessionWatcher::take_audible_spans(uint64_t now_ms) {
  if (!impl_) return {};
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->audible.take(now_ms);
}

uint64_t AudioSessionWatcher::generation() const { return impl_ ? impl_->generation.load() : 0; }

std::string AudioSessionWatcher::error() const {
  if (!impl_) return std::string();
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->error;
}

}  // namespace bx
