// Starts libobs from a built runtime and records a moving test card with a tone: the smallest proof that the Linux runtime
// works on a machine. Not packaged.
//
//   buffrx-record-probe <runtime prefix> <output.mp4> [encoder id] [seconds]
//
// Prints RECORD_OK, or RECORD_FAILED with the reason, and exits 0 or 1.
#include <obs-module.h>
#include <obs.h>
#include <util/platform.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../platform/linux/graphics_display.h"

namespace {

constexpr uint32_t kWidth = 1280, kHeight = 720, kRate = 60, kSampleRate = 48000;

struct TestCard {
  obs_source_t* source = nullptr;
  uint64_t frame = 0;
  uint64_t samples = 0;
  uint64_t started = 0;
};

// A bar that crosses a background which changes shade: every frame differs from the one before it.
void draw_card(void* data, gs_effect_t*) {
  auto* card = static_cast<TestCard*>(data);
  gs_effect_t* solid = obs_get_base_effect(OBS_EFFECT_SOLID);
  gs_eparam_t* color = gs_effect_get_param_by_name(solid, "color");
  const auto fill = [&](uint32_t value, float x, uint32_t width) {
    gs_effect_set_color(color, value);
    gs_matrix_push();
    gs_matrix_translate3f(x, 0.0f, 0.0f);
    while (gs_effect_loop(solid, "Solid")) gs_draw_sprite(nullptr, 0, width, kHeight);
    gs_matrix_pop();
  };
  fill(0xFF400000u | static_cast<uint32_t>(card->frame % 200), 0.0f, kWidth);
  fill(0xFFFFFFFFu, static_cast<float>(card->frame * 8 % kWidth), 40);
}

void tick_card(void* data, float) {
  auto* card = static_cast<TestCard*>(data);
  ++card->frame;
  if (!card->started) card->started = os_gettime_ns();
  constexpr uint32_t kFrames = kSampleRate / kRate;
  float tone[kFrames];
  for (uint32_t i = 0; i < kFrames; ++i) tone[i] = 0.2f * std::sin(static_cast<float>((card->samples + i) % kSampleRate) * 440.0f * 6.2831853f / kSampleRate);
  obs_source_audio audio{};
  audio.data[0] = reinterpret_cast<const uint8_t*>(tone);
  audio.frames = kFrames;
  audio.speakers = SPEAKERS_MONO;
  audio.format = AUDIO_FORMAT_FLOAT;
  audio.samples_per_sec = kSampleRate;
  audio.timestamp = card->started + card->samples * 1000000000ull / kSampleRate;
  card->samples += kFrames;
  obs_source_output_audio(card->source, &audio);
}

obs_source_info test_card() {
  obs_source_info info{};
  info.id = "buffrx_probe_card";
  info.type = OBS_SOURCE_TYPE_INPUT;
  info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_AUDIO;
  info.get_name = [](void*) { return "BuffrX probe card"; };
  info.create = [](obs_data_t*, obs_source_t* source) -> void* { return new TestCard{source}; };
  info.destroy = [](void* data) { delete static_cast<TestCard*>(data); };
  info.get_width = [](void*) { return kWidth; };
  info.get_height = [](void*) { return kHeight; };
  info.video_tick = tick_card;
  info.video_render = draw_card;
  return info;
}

int failed(const std::string& why) {
  std::printf("RECORD_FAILED %s\n", why.c_str());
  return 1;
}

int record(const std::string& prefix, const std::string& output, const std::string& encoder_id, int seconds) {
  std::string error;
  if (!bx::open_graphics_display(error)) return failed(error);
  if (!obs_startup("en-US", nullptr, nullptr)) return failed("libobs did not start");
  obs_add_data_path((prefix + "/share/obs/libobs/").c_str());

  const std::string graphics = prefix + "/lib/libobs-opengl.so";
  obs_video_info video{};
  video.graphics_module = graphics.c_str();
  video.fps_num = kRate;
  video.fps_den = 1;
  video.base_width = video.output_width = kWidth;
  video.base_height = video.output_height = kHeight;
  video.output_format = VIDEO_FORMAT_NV12;
  video.colorspace = VIDEO_CS_709;
  video.range = VIDEO_RANGE_PARTIAL;
  video.gpu_conversion = true;
  video.scale_type = OBS_SCALE_BICUBIC;
  if (const int code = obs_reset_video(&video); code != OBS_VIDEO_SUCCESS) return failed("video reset: " + std::to_string(code));
  obs_audio_info audio{};
  audio.samples_per_sec = kSampleRate;
  audio.speakers = SPEAKERS_STEREO;
  if (!obs_reset_audio(&audio)) return failed("audio reset");

  for (const char* name : {"image-source", "obs-ffmpeg", "obs-x264", "obs-nvenc", "obs-qsv11", "obs-filters", "linux-capture",
                           "linux-pipewire", "linux-pulseaudio"}) {
    obs_module_t* module = nullptr;
    const std::string binary = prefix + "/lib/obs-modules/core/" + name + ".so";
    const std::string data = prefix + "/share/obs/obs-modules/core/" + name + "/";
    const int code = obs_open_module(&module, binary.c_str(), data.c_str());
    // A module may decline on a machine without its hardware; one that cannot be opened is a broken build.
    if (code != MODULE_SUCCESS) return failed(std::string(name) + " could not be opened: " + std::to_string(code));
    std::printf("module %s: %s\n", name, obs_init_module(module) ? "ready" : "declined");
  }
  obs_post_load_modules();
  const char* id = nullptr;
  for (size_t i = 0; obs_enum_encoder_types(i, &id); ++i) std::printf("encoder %s\n", id);
  for (size_t i = 0; obs_enum_input_types(i, &id); ++i) std::printf("input %s\n", id);

  const obs_source_info info = test_card();
  obs_register_source(&info);
  obs_source_t* card = obs_source_create("buffrx_probe_card", "card", nullptr, nullptr);
  if (!card) return failed("the test card was not created");
  obs_set_output_source(0, card);

  obs_data_t* settings = obs_data_create();
  obs_data_set_string(settings, "rate_control", "CBR");
  obs_data_set_int(settings, "bitrate", 6000);
  obs_encoder_t* picture = obs_video_encoder_create(encoder_id.c_str(), "picture", settings, nullptr);
  obs_data_release(settings);
  obs_encoder_t* sound = obs_audio_encoder_create("ffmpeg_aac", "sound", nullptr, 0, nullptr);
  if (!picture || !sound) return failed("an encoder was not created");
  obs_encoder_set_video(picture, obs_get_video());
  obs_encoder_set_audio(sound, obs_get_audio());
  settings = obs_data_create();
  obs_data_set_string(settings, "path", output.c_str());
  obs_output_t* file = obs_output_create("ffmpeg_muxer", "file", settings, nullptr);
  obs_data_release(settings);
  if (!file) return failed("the output was not created");
  obs_output_set_video_encoder(file, picture);
  obs_output_set_audio_encoder(file, sound, 0);
  if (!obs_output_start(file)) {
    const char* reason = obs_output_get_last_error(file);
    return failed(std::string("the recording did not start: ") + (reason ? reason : "no reason given"));
  }
  os_sleep_ms(static_cast<uint32_t>(seconds) * 1000);
  obs_output_stop(file);
  for (int i = 0; i < 1000 && obs_output_active(file); ++i) os_sleep_ms(10);
  const bool stuck = obs_output_active(file);
  const int frames = obs_output_get_total_frames(file);
  const uint32_t lagged = obs_get_lagged_frames();

  obs_output_release(file);
  obs_encoder_release(picture);
  obs_encoder_release(sound);
  obs_set_output_source(0, nullptr);
  obs_source_release(card);
  obs_shutdown();
  if (stuck) return failed("the recording did not stop");
  // A fixed block or two is left when a module has no hardware to work with; one for each frame or packet would be hundreds.
  const long leaks = bnum_allocs();
  if (leaks > 8) return failed("libobs leaked " + std::to_string(leaks) + " blocks");
  std::printf("RECORD_OK %s %s frames=%d lagged=%u left=%ld display=%s\n", encoder_id.c_str(), output.c_str(), frames, lagged, leaks,
              bx::graphics_display_kind());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return failed("usage: buffrx-record-probe <runtime prefix> <output.mp4> [encoder id] [seconds]");
  return record(argv[1], argv[2], argc > 3 ? argv[3] : "obs_x264", argc > 4 ? std::atoi(argv[4]) : 5);
}
