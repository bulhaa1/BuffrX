// Hearing one program on Linux: the sound server records each of its streams by itself, and they are put together at the time each was
// heard (stream_mixer.h). No virtual device is made and no program's sound is moved.
#include "../../engine/process_audio_worker.h"

#include <obs.h>
#include <pthread.h>
#include <util/platform.h>

#include <algorithm>
#include <map>
#include <thread>
#include <vector>

#include "../../engine/child_process.h"
#include "../../engine/stream_mixer.h"
#include "../../shared/fs.h"
#include "processes.h"
#include "pulse_streams.h"

namespace bx {
namespace {

// A piece is given on this long after it was heard, so that a slower stream of the same program still finds its place in it.
constexpr uint64_t kHoldNs = 60000000;

// `pid` or one of those that started it.
bool in_tree(uint32_t root, uint32_t pid) {
  for (int step = 0; step < 32 && pid > 1; ++step) {
    if (pid == root) return true;
    AutoProcessNode node;
    if (!process_node(pid, node)) return false;
    pid = node.parent_pid;
  }
  return false;
}

class Worker final : public ProcessAudioWorker {
 public:
  Worker(obs_source* source, const ProcessAudioTarget& target, std::shared_ptr<ProcessAudioStatus> status, pa_mainloop* loop)
      : source_(source), target_(target), status_(std::move(status)), loop_(loop) {
    obs_audio_info info{};
    if (obs_get_audio_info(&info) && info.samples_per_sec >= 8000 && get_audio_channels(info.speakers) > 0) {
      speakers_ = info.speakers;
      format_.rate = info.samples_per_sec;
      format_.channels = static_cast<uint8_t>(get_audio_channels(info.speakers));
    }
    thread_ = std::thread([this] { run(); });
  }
  ~Worker() override {
    stop_ = true;
    pa_mainloop_wakeup(loop_);
    thread_.join();
    pa_mainloop_free(loop_);
    status_->mark_stopped();
  }

 private:
  struct Heard {
    Worker* worker;
    uint32_t index;
    pa_stream* recording;
    std::string sink;
  };

  void run() {
    pthread_setname_np(pthread_self(), "buffrx-app-sound");
    int attempt = 0;
    while (!stop_) {
      const bool came_up = serve();
      if (stop_ || gone_) break;
      attempt = came_up ? 1 : attempt + 1;
      status_->mark_stopped();
      if (attempt >= 3) {
        status_->mark_failed("PipeWire or PulseAudio is not running");
        break;
      }
      for (int i = 0; i < 8 * attempt && !stop_; ++i) sleep_ms(50);
    }
    if (gone_ && !stop_) status_->mark_failed("the process exited", true);
  }

  bool serve() {
    pa_context* context = pa_context_new(pa_mainloop_get_api(loop_), "BuffrX");
    if (!context) return false;
    PlayingStreams* list = nullptr;
    PlayingStreams streams([&] { follow(context, list->streams()); });
    list = &streams;
    pa_context_set_subscribe_callback(
        context, [](pa_context* from, pa_subscription_event_type_t, uint32_t, void* data) { static_cast<PlayingStreams*>(data)->ask(from); },
        &streams);
    StreamMixer mixer(format_.rate, format_.channels);
    mixer_ = &mixer;
    bool asked = false;
    uint64_t checked = uptime_ms();
    if (pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0) {
      while (!stop_) {
        const pa_context_state_t state = pa_context_get_state(context);
        if (!PA_CONTEXT_IS_GOOD(state)) break;
        if (state == PA_CONTEXT_READY && !asked) {
          asked = true;
          const auto wanted = static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SINK_INPUT);
          if (pa_operation* operation = pa_context_subscribe(context, wanted, nullptr, nullptr)) pa_operation_unref(operation);
          streams.ask(context);
        }
        const uint64_t now = uptime_ms();
        if (!target_.exclude && now - checked >= 500) {
          checked = now;
          if (wait_process_exit(target_.pid, 0)) {
            gone_ = true;
            break;
          }
        }
        give_on();
        if (pa_mainloop_prepare(loop_, heard_.empty() ? 500000 : 10000) < 0 || pa_mainloop_poll(loop_) < 0 || pa_mainloop_dispatch(loop_) < 0) break;
      }
    }
    while (!heard_.empty()) stop_hearing(heard_.begin());
    mixer_ = nullptr;
    pa_context_set_subscribe_callback(context, nullptr, nullptr);
    pa_context_disconnect(context);
    pa_context_unref(context);
    return streams.answered();
  }

  // Hears every stream of the target that plays now, and no other.
  void follow(pa_context* context, const std::vector<PlayingStream>& streams) {
    for (auto known = heard_.begin(); known != heard_.end();) {
      const auto still = std::find_if(streams.begin(), streams.end(), [&](const PlayingStream& s) { return s.index == known->first; });
      const auto next = std::next(known);
      // One that moved to another output is heard from there.
      if (still == streams.end() || still->sink != known->second->sink || !PA_STREAM_IS_GOOD(pa_stream_get_state(known->second->recording)))
        stop_hearing(known);
      known = next;
    }
    for (const PlayingStream& stream : streams) {
      if (heard_.count(stream.index) || stream.pid == 0 || in_tree(target_.pid, stream.pid) == target_.exclude) continue;
      hear(context, stream);
    }
    status_->mark_ready();
  }

  void hear(pa_context* context, const PlayingStream& stream) {
    pa_channel_map map;
    if (!pa_channel_map_init_auto(&map, format_.channels, PA_CHANNEL_MAP_WAVEEX)) pa_channel_map_init_extend(&map, format_.channels, PA_CHANNEL_MAP_WAVEEX);
    pa_stream* recording = pa_stream_new(context, "clip", &format_, &map);
    if (!recording) return;
    auto heard = std::make_unique<Heard>(Heard{this, stream.index, recording, stream.sink});
    pa_stream_set_read_callback(
        recording, [](pa_stream*, size_t, void* data) { static_cast<Heard*>(data)->worker->read(*static_cast<Heard*>(data)); }, heard.get());
    pa_buffer_attr attributes{};
    attributes.maxlength = static_cast<uint32_t>(-1);
    attributes.fragsize = static_cast<uint32_t>(pa_usec_to_bytes(10000, &format_));
    const auto flags = static_cast<pa_stream_flags_t>(PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_INTERPOLATE_TIMING |
                                                      PA_STREAM_DONT_MOVE);
    if (!hear_stream(recording, stream, &attributes, flags)) {
      pa_stream_unref(recording);
      return;
    }
    heard_[stream.index] = std::move(heard);
  }

  void stop_hearing(std::map<uint32_t, std::unique_ptr<Heard>>::iterator entry) {
    pa_stream_set_read_callback(entry->second->recording, nullptr, nullptr);
    pa_stream_disconnect(entry->second->recording);
    pa_stream_unref(entry->second->recording);
    if (mixer_) mixer_->forget(entry->first);
    heard_.erase(entry);
  }

  void read(const Heard& heard) {
    const size_t frame = pa_frame_size(&format_);
    while (pa_stream_readable_size(heard.recording) > 0) {
      const void* piece = nullptr;
      size_t bytes = 0;
      // How long ago the next frame to be read was heard.
      pa_usec_t age = 0;
      int before = 0;
      if (pa_stream_get_latency(heard.recording, &age, &before) < 0) age = pa_bytes_to_usec(pa_stream_readable_size(heard.recording), &format_);
      else if (before) age = 0;
      // For a stream that has just begun the server may report a delay of most of a second. libobs believes a time that old and
      // holds back all sound by as much, for good. No frame is older than what waits here and a few of the server's periods.
      age = std::min<pa_usec_t>(age, pa_bytes_to_usec(pa_stream_readable_size(heard.recording), &format_) + 100000);
      if (pa_stream_peek(heard.recording, &piece, &bytes) < 0 || bytes == 0) return;
      if (piece) {  // null is a hole: the time that follows says how long
        const auto* samples = static_cast<const float*>(piece);
        const size_t count = bytes / sizeof(float);
        if (std::any_of(samples, samples + count, [](float s) { return s != 0.0f; }))
          status_->last_sound_ms.store(uptime_ms(), std::memory_order_relaxed);
        mixer_->feed(heard.index, samples, bytes / frame, os_gettime_ns() - age * 1000);
      }
      pa_stream_drop(heard.recording);
    }
  }

  void give_on() {
    uint64_t first_ns = 0;
    while (mixer_->take(os_gettime_ns() - kHoldNs, mixed_, first_ns)) {
      obs_source_audio audio{};
      audio.data[0] = reinterpret_cast<const uint8_t*>(mixed_.data());
      audio.frames = static_cast<uint32_t>(mixed_.size() / format_.channels);
      audio.speakers = speakers_;
      audio.samples_per_sec = format_.rate;
      audio.format = AUDIO_FORMAT_FLOAT;
      audio.timestamp = first_ns;
      obs_source_output_audio(source_, &audio);
    }
  }

  obs_source* source_;
  const ProcessAudioTarget target_;
  std::shared_ptr<ProcessAudioStatus> status_;
  pa_mainloop* loop_;
  speaker_layout speakers_ = SPEAKERS_STEREO;
  pa_sample_spec format_{PA_SAMPLE_FLOAT32NE, 48000, 2};
  std::atomic<bool> stop_{false};
  // The thread's alone.
  bool gone_ = false;
  StreamMixer* mixer_ = nullptr;
  std::map<uint32_t, std::unique_ptr<Heard>> heard_;
  std::vector<float> mixed_;
  std::thread thread_;
};

}  // namespace

std::unique_ptr<ProcessAudioWorker> start_process_audio(obs_source* source, const ProcessAudioTarget& target,
                                                        const std::shared_ptr<ProcessAudioStatus>& status) {
  AutoProcessNode node;
  if (!process_node(target.pid, node)) {
    status->mark_failed("the process has exited", true);
    return nullptr;
  }
  std::string refused;
  if (!target.exclude && !process_audio_target_allowed(target, ProcessIdentity{node.exe, node.created_ms}, refused)) {
    status->mark_failed(std::move(refused), true);
    return nullptr;
  }
  pa_mainloop* loop = pa_mainloop_new();
  if (!loop) {
    status->mark_failed("PipeWire/PulseAudio could not be connected");
    return nullptr;
  }
  try {
    return std::make_unique<Worker>(source, target, status, loop);
  } catch (...) {
    pa_mainloop_free(loop);
    status->mark_failed("the process audio thread could not be started");
    return nullptr;
  }
}

}  // namespace bx
