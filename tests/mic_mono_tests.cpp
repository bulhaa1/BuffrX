// #29 source-only synthetic channel test: the microphone Force Mono flag in a private libobs session.
//
// One synthetic push-audio source carries the test signal and a second stereo source is the unrelated
// reference in the same mix. The output is read after libobs has mixed both sources, through
// audio_output_connect on the main audio output. No live microphone, playback device, desktop audio,
// application audio, capture source, media file, engine or network is used.
//
// The only extra libobs setup is a tiny video canvas reset before the one audio reset: libobs fills the
// audio mix from the main canvas's channels, and that mix exists only after the canvas has been reset.
// A private libobs session keeps the test away from the engine and the owner's data.
#include <windows.h>

#include <obs.h>
#include <util/platform.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#ifndef BUFFRX_MIC_MONO_WIRING_OK
#define BUFFRX_MIC_MONO_WIRING_OK 0
#endif

namespace {

constexpr uint32_t kRate = 48000;
constexpr uint32_t kBlockFrames = 1024;
constexpr uint64_t kBlockNs = static_cast<uint64_t>(kBlockFrames) * 1000000000ULL / kRate;
constexpr uint64_t kFeedLeadNs = 250000000ULL;
constexpr size_t kHistoryFrames = 8192;
constexpr size_t kSteadyFrames = 4096;
constexpr float kLevelTolerance = 1e-5f;
constexpr const char* kSyntheticSourceId = "buffrx_mic_mono_synthetic";
// A source flag unrelated to mono; apply_mic_filters must preserve it when it toggles FORCE_MONO.
constexpr uint32_t kUnrelatedSourceFlags = OBS_SOURCE_FLAG_UNUSED_1;
constexpr uint32_t kMonoFlag = OBS_SOURCE_FLAG_FORCE_MONO;

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* name) {
  ++g_checks;
  if (condition) {
    std::printf("  ok   %s\n", name);
  } else {
    ++g_failures;
    std::printf("  FAIL %s\n", name);
  }
}

struct SyntheticSourceData {
  uint32_t tag = 0;
};

const char* synthetic_source_name(void*) { return "BuffrX synthetic stereo test source"; }
void* synthetic_source_create(obs_data_t*, obs_source_t*) { return new SyntheticSourceData{1}; }
void synthetic_source_destroy(void* data) { delete static_cast<SyntheticSourceData*>(data); }

obs_source_info synthetic_source_info() {
  obs_source_info info{};
  info.id = kSyntheticSourceId;
  info.type = OBS_SOURCE_TYPE_INPUT;
  info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_DO_NOT_SELF_MONITOR;
  info.get_name = synthetic_source_name;
  info.create = synthetic_source_create;
  info.destroy = synthetic_source_destroy;
  return info;
}

struct FeedSignal {
  float left = 0.0f;
  float right = 0.0f;
};

struct TestSignal {
  const char* name;
  FeedSignal mic;
  float folded;
};

constexpr FeedSignal kReferenceSignal{0.125f, 0.03125f};

constexpr TestSignal kSignals[] = {
    {"left-only", {0.75f, 0.0f}, 0.375f},
    {"right-only", {0.0f, 0.5f}, 0.25f},
    {"centered", {0.5f, 0.5f}, 0.5f},
    {"asymmetric stereo", {0.625f, 0.125f}, 0.375f},
    {"silence", {0.0f, 0.0f}, 0.0f},
};

uint32_t wanted_source_flags(uint32_t flags, bool mono) {
  return mono ? (flags | kMonoFlag) : (flags & ~kMonoFlag);
}

// Mirrors the flag transition in ObsHost::apply_mic_filters; the target's configure-time source check
// ties this transition back to the actual engine wiring.
void apply_force_mono(obs_source_t* source, bool mono) {
  const uint32_t flags = obs_source_get_flags(source);
  const uint32_t wanted = wanted_source_flags(flags, mono);
  if (wanted != flags) obs_source_set_flags(source, wanted);
}

void push_audio(obs_source_t* source, const std::array<float, kBlockFrames>& left,
                const std::array<float, kBlockFrames>& right, uint64_t timestamp) {
  obs_source_audio audio{};
  audio.data[0] = reinterpret_cast<const uint8_t*>(left.data());
  audio.data[1] = reinterpret_cast<const uint8_t*>(right.data());
  audio.frames = kBlockFrames;
  audio.speakers = SPEAKERS_STEREO;
  audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
  audio.samples_per_sec = kRate;
  audio.timestamp = timestamp;
  obs_source_output_audio(source, &audio);
}

// Feeds both synthetic sources at 48 kHz with timestamps kept ahead of the audio thread by a small lead.
// The mutex also serializes flag changes with a push, so a flag change is never read mid-packet.
struct Feeder {
  std::mutex mutex;
  FeedSignal mic{};
  FeedSignal reference = kReferenceSignal;
  bool stop = false;
  obs_source_t* mic_source = nullptr;
  obs_source_t* reference_source = nullptr;
  std::thread thread;

  void start(obs_source_t* mic_source_, obs_source_t* reference_source_) {
    mic_source = mic_source_;
    reference_source = reference_source_;
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop = false;
    }
    thread = std::thread([this] { run(); });
  }

  void stop_and_join() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop = true;
    }
    if (thread.joinable()) thread.join();
  }

  ~Feeder() { stop_and_join(); }

  void run() {
    const uint64_t start_ns = os_gettime_ns();
    uint64_t block_index = 0;
    std::array<float, kBlockFrames> mic_left{};
    std::array<float, kBlockFrames> mic_right{};
    std::array<float, kBlockFrames> ref_left{};
    std::array<float, kBlockFrames> ref_right{};

    for (;;) {
      bool pushed = false;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (stop) break;
        const uint64_t now = os_gettime_ns();
        while (now + kFeedLeadNs >= start_ns + block_index * kBlockNs) {
          mic_left.fill(mic.left);
          mic_right.fill(mic.right);
          ref_left.fill(reference.left);
          ref_right.fill(reference.right);
          const uint64_t timestamp = start_ns + block_index * kBlockNs;
          push_audio(mic_source, mic_left, mic_right, timestamp);
          push_audio(reference_source, ref_left, ref_right, timestamp);
          ++block_index;
          pushed = true;
          if (stop) break;
        }
      }
      if (!pushed) Sleep(1);
    }
  }
};

struct MixSink {
  mutable std::mutex mutex;
  std::array<float, kHistoryFrames> left{};
  std::array<float, kHistoryFrames> right{};
  size_t write = 0;
  uint64_t total_frames = 0;
  uint64_t callbacks = 0;

  void add(const float* left_plane, const float* right_plane, uint32_t frames) {
    std::lock_guard<std::mutex> lock(mutex);
    ++callbacks;
    for (uint32_t index = 0; index < frames; ++index) {
      left[write] = left_plane[index];
      right[write] = right_plane[index];
      write = (write + 1) % kHistoryFrames;
      ++total_frames;
    }
  }

  void note_callback() {
    std::lock_guard<std::mutex> lock(mutex);
    ++callbacks;
  }

  bool last_frames_match(float expected_left, float expected_right) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (total_frames < kSteadyFrames) return false;
    const size_t first = (write + kHistoryFrames - kSteadyFrames) % kHistoryFrames;
    for (size_t index = 0; index < kSteadyFrames; ++index) {
      const size_t at = (first + index) % kHistoryFrames;
      if (std::fabs(left[at] - expected_left) > kLevelTolerance) return false;
      if (std::fabs(right[at] - expected_right) > kLevelTolerance) return false;
    }
    return true;
  }

  void last_sample(float& out_left, float& out_right) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (total_frames == 0) {
      out_left = 0.0f;
      out_right = 0.0f;
      return;
    }
    const size_t at = (write + kHistoryFrames - 1) % kHistoryFrames;
    out_left = left[at];
    out_right = right[at];
  }

  uint64_t callback_count() const {
    std::lock_guard<std::mutex> lock(mutex);
    return callbacks;
  }

  uint64_t frame_count() const {
    std::lock_guard<std::mutex> lock(mutex);
    return total_frames;
  }
};

void on_mix(void* param, size_t mix_index, audio_data* data) {
  MixSink* sink = static_cast<MixSink*>(param);
  if (!sink) return;
  if (mix_index != 0 || !data || !data->data[0] || !data->data[1] || data->frames == 0) {
    sink->note_callback();
    return;
  }
  sink->add(reinterpret_cast<const float*>(data->data[0]),
            reinterpret_cast<const float*>(data->data[1]), data->frames);
}

bool wait_for_levels(const MixSink& sink, float expected_left, float expected_right,
                     uint32_t timeout_ms) {
  const uint64_t deadline = GetTickCount64() + timeout_ms;
  for (;;) {
    if (sink.last_frames_match(expected_left, expected_right)) return true;
    if (GetTickCount64() >= deadline) return false;
    Sleep(5);
  }
}

bool set_runtime_directory() {
  wchar_t wide[MAX_PATH * 2]{};
  const int length = MultiByteToWideChar(CP_UTF8, 0, BUFFRX_SOURCE_DIR "/runtime/bin/64bit", -1, wide,
                                         static_cast<int>(sizeof(wide) / sizeof(wide[0])));
  return length > 1 && SetCurrentDirectoryW(wide) != 0;
}

enum class StartResult { startup_failed, setup_failed, ok };

StartResult start_libobs() {
  if (!obs_startup("en-US", nullptr, nullptr)) {
    std::printf("  obs_startup failed\n");
    return StartResult::startup_failed;
  }
  // libobs only mixes root_nodes from a canvas, and the main canvas gains its mix on a video reset.
  // This small canvas has no source and no capture; it exists only so the audio mixer has a home.
  obs_video_info video{};
  video.graphics_module = BUFFRX_SOURCE_DIR "/runtime/bin/64bit/libobs-d3d11.dll";
  video.fps_num = 60;
  video.fps_den = 1;
  video.base_width = 64;
  video.base_height = 64;
  video.output_width = 64;
  video.output_height = 64;
  video.output_format = VIDEO_FORMAT_NV12;
  video.adapter = 0;
  video.gpu_conversion = false;
  video.colorspace = VIDEO_CS_709;
  video.range = VIDEO_RANGE_PARTIAL;
  video.scale_type = OBS_SCALE_BILINEAR;
  if (obs_reset_video(&video) != OBS_VIDEO_SUCCESS) {
    std::printf("  obs_reset_video failed\n");
    return StartResult::setup_failed;
  }
  // One audio reset for the whole run: 48 kHz stereo, matching the engine and the test signals.
  obs_audio_info audio{};
  audio.samples_per_sec = kRate;
  audio.speakers = SPEAKERS_STEREO;
  if (!obs_reset_audio(&audio)) {
    std::printf("  obs_reset_audio failed\n");
    return StartResult::setup_failed;
  }
  return StartResult::ok;
}

obs_source_t* create_synthetic_source(const char* name) {
  obs_data_t* settings = obs_data_create();
  obs_source_t* source = obs_source_create(kSyntheticSourceId, name, settings, nullptr);
  obs_data_release(settings);
  return source;
}

struct SourcePair {
  obs_source_t* mic = nullptr;
  obs_source_t* reference = nullptr;
};

SourcePair create_sources() {
  SourcePair pair;
  pair.mic = create_synthetic_source("BuffrX mic mono test microphone");
  pair.reference = create_synthetic_source("BuffrX mic mono stereo reference");
  if (pair.mic) {
    obs_source_set_flags(pair.mic, kUnrelatedSourceFlags);
    obs_source_inc_active(pair.mic);
    obs_set_output_source(0, pair.mic);
  }
  if (pair.reference) {
    obs_source_set_flags(pair.reference, kUnrelatedSourceFlags);
    obs_source_inc_active(pair.reference);
    obs_set_output_source(1, pair.reference);
  }
  return pair;
}

void destroy_sources(SourcePair& pair) {
  obs_set_output_source(0, nullptr);
  obs_set_output_source(1, nullptr);
  if (pair.mic) {
    obs_source_dec_active(pair.mic);
    obs_source_release(pair.mic);
    pair.mic = nullptr;
  }
  if (pair.reference) {
    obs_source_dec_active(pair.reference);
    obs_source_release(pair.reference);
    pair.reference = nullptr;
  }
}

void run_channel_suite(const char* prefix, MixSink& sink) {
  SourcePair pair = create_sources();
  const std::string base(prefix);
  check(pair.mic != nullptr && pair.reference != nullptr,
        (base + ": synthetic mic and stereo reference sources are created").c_str());
  if (!pair.mic || !pair.reference) {
    destroy_sources(pair);
    return;
  }

  check(obs_source_get_flags(pair.mic) == kUnrelatedSourceFlags &&
            obs_source_get_flags(pair.reference) == kUnrelatedSourceFlags,
        (base + ": both synthetic sources start with the unrelated flag only").c_str());

  Feeder feeder;
  feeder.start(pair.mic, pair.reference);
  bool first_case = true;
  for (const TestSignal& signal : kSignals) {
    for (const bool mono : {false, true}) {
      const FeedSignal expected_mic =
          mono ? FeedSignal{signal.folded, signal.folded} : signal.mic;
      const float expected_left = expected_mic.left + kReferenceSignal.left;
      const float expected_right = expected_mic.right + kReferenceSignal.right;
      {
        std::lock_guard<std::mutex> lock(feeder.mutex);
        feeder.mic = signal.mic;
        feeder.reference = kReferenceSignal;
        apply_force_mono(pair.mic, mono);
      }

      const std::string label =
          base + " / " + signal.name + (mono ? " / force mono on" : " / force mono off");
      const uint32_t timeout_ms = first_case ? 4000 : 1500;
      first_case = false;
      const bool arrived = wait_for_levels(sink, expected_left, expected_right, timeout_ms);
      check(arrived, (label + ": post-mix output reaches expected stereo levels").c_str());
      if (!arrived) {
        float observed_left = 0.0f;
        float observed_right = 0.0f;
        sink.last_sample(observed_left, observed_right);
        std::printf("    observed L %.6f R %.6f (expected L %.6f R %.6f, frames %llu)\n",
                    observed_left, observed_right, expected_left, expected_right,
                    static_cast<unsigned long long>(sink.frame_count()));
      }

      const uint32_t expected_mic_flags = wanted_source_flags(kUnrelatedSourceFlags, mono);
      check(obs_source_get_flags(pair.mic) == expected_mic_flags,
            (label + ": mic flags toggle only FORCE_MONO and keep the unrelated flag").c_str());
      check(obs_source_get_flags(pair.reference) == kUnrelatedSourceFlags,
            (label + ": the stereo reference keeps its own source flags").c_str());

      float observed_left = 0.0f;
      float observed_right = 0.0f;
      sink.last_sample(observed_left, observed_right);
      const float observed_mic_left = observed_left - kReferenceSignal.left;
      const float observed_mic_right = observed_right - kReferenceSignal.right;
      check(std::fabs(observed_mic_left - expected_mic.left) <= kLevelTolerance &&
                std::fabs(observed_mic_right - expected_mic.right) <= kLevelTolerance,
            (label + ": the mic contribution matches the expected channel levels").c_str());
      if (mono) {
        check(std::fabs(observed_mic_left - observed_mic_right) <= kLevelTolerance,
              (label + ": mono output channels are equal").c_str());
        check(std::fabs(observed_mic_left - signal.folded) <= kLevelTolerance,
              (label + ": mono fold equals the OBS average of both input channels").c_str());
      } else {
        check(std::fabs(observed_mic_left - signal.mic.left) <= kLevelTolerance &&
                  std::fabs(observed_mic_right - signal.mic.right) <= kLevelTolerance,
              (label + ": stereo channels pass through unfolded").c_str());
      }
      check(std::fabs(observed_left - expected_left) <= kLevelTolerance &&
                std::fabs(observed_right - expected_right) <= kLevelTolerance,
            (label + ": the unrelated stereo reference stays untouched in the mix").c_str());
    }
  }
  feeder.stop_and_join();
  destroy_sources(pair);
}

}  // namespace

int main() {
  std::printf("microphone force mono source-only channel test\n");
  check(BUFFRX_MIC_MONO_WIRING_OK == 1,
        "apply_mic_filters wiring uses only FORCE_MONO and preserves other source flags");

  if (!set_runtime_directory()) {
    check(false, "the pinned libobs runtime directory is reachable");
    return 1;
  }
  const StartResult start = start_libobs();
  check(start == StartResult::ok, "private libobs starts with a 48 kHz stereo audio reset");
  if (start != StartResult::ok) {
    if (start == StartResult::setup_failed) obs_shutdown();
    return 1;
  }

  obs_audio_info info{};
  audio_t* audio = obs_get_audio();
  check(obs_get_audio_info(&info) && info.samples_per_sec == kRate &&
            info.speakers == SPEAKERS_STEREO,
        "libobs reports 48 kHz stereo audio after the one reset");
  check(audio != nullptr && audio_output_get_sample_rate(audio) == kRate &&
            audio_output_get_channels(audio) == 2,
        "the main libobs audio output is stereo at 48 kHz");

  obs_source_info source_info = synthetic_source_info();
  obs_register_source(&source_info);
  obs_source_t* registered_probe = create_synthetic_source("BuffrX mic mono probe source");
  check(registered_probe != nullptr, "the synthetic push-audio source type registers");
  if (registered_probe) obs_source_release(registered_probe);

  MixSink sink;
  audio_convert_info conversion{};
  conversion.samples_per_sec = kRate;
  conversion.format = AUDIO_FORMAT_FLOAT_PLANAR;
  conversion.speakers = SPEAKERS_STEREO;
  conversion.allow_clipping = false;
  const bool connected =
      audio != nullptr &&
      audio_output_connect(audio, 0, &conversion, on_mix, &sink);
  check(connected, "audio_output_connect attaches to the OBS main mix");
  if (!connected) {
    obs_shutdown();
    return 1;
  }

  run_channel_suite("first source creation", sink);
  run_channel_suite("recreated sources", sink);

  audio_output_disconnect(audio, 0, on_mix, &sink);
  const uint64_t callbacks_at_teardown = sink.callback_count();
  Sleep(120);  // bounded observation window after disconnecting the mix callback
  check(sink.callback_count() == callbacks_at_teardown,
        "no audio mix callback runs after audio_output_disconnect");

  obs_shutdown();
  Sleep(50);  // bounded observation window after libobs shutdown too
  check(sink.callback_count() == callbacks_at_teardown,
        "no audio mix callback runs after libobs shutdown");

  if (g_failures == 0) {
    std::printf("microphone force mono source test: %d checks passed\n", g_checks);
  } else {
    std::printf("microphone force mono source test: %d of %d checks failed\n", g_failures, g_checks);
  }
  return g_failures == 0 ? 0 : 1;
}
