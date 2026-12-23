#include "test_encoder.h"

#include <obs.h>
#include <util/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
}

#include "../shared/log.h"
#include "media_gate.h"

namespace bx {
namespace {

enum class TestEncoderCodec { h264, hevc, av1 };

struct TestEncoderDef {
  const char* id;
  const char* codec;
  const char* display_name;
  TestEncoderCodec kind;
  bool texture;
  size_t index;
};

constexpr TestEncoderDef kDefs[] = {
    {"h264_texture_amf", "h264", "AMD HW H.264 (AVC)", TestEncoderCodec::h264, true, 0},
    {"h265_texture_amf", "hevc", "AMD HW H.265 (HEVC)", TestEncoderCodec::hevc, true, 1},
    {"av1_texture_amf", "av1", "AMD HW AV1", TestEncoderCodec::av1, true, 2},
    {"h264_fallback_amf", "h264", "AMD HW H.264 (AVC)", TestEncoderCodec::h264, false, 3},
    {"h265_fallback_amf", "hevc", "AMD HW H.265 (HEVC)", TestEncoderCodec::hevc, false, 4},
    {"av1_fallback_amf", "av1", "AMD HW AV1", TestEncoderCodec::av1, false, 5},
};

std::array<std::atomic<int>, 6> g_creates;
std::atomic<bool> g_active{false};

struct TestEncoder {
  const TestEncoderDef* def = nullptr;
  int create_number = 0;
  TestEncoderSpec spec;
  int width = 0;
  int height = 0;
  int fps_num = 0;
  int fps_den = 0;
  AVCodecContext* codec = nullptr;
  AVFrame* frame = nullptr;
  AVPacket* packet = nullptr;
  AVPixelFormat format = AV_PIX_FMT_NONE;
  std::vector<uint8_t> packet_buffer;
  std::vector<uint8_t> extra_data;
  int64_t frame_number = 0;
  int64_t last_frame_delivered = -1;
  bool blocked = false;
  std::map<int64_t, int64_t> frame_by_pts;
};

constexpr std::chrono::seconds kMediaWait{180};

std::string env_value(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
}

std::string load_test_encoder_list() {
  const std::string value = env_value("BUFFRX_TEST_ENCODER");
  if (value.empty() || value[0] != '@') return value;
  std::ifstream file(value.substr(1).c_str(), std::ios::binary);
  if (!file) return std::string();
  std::ostringstream contents;
  contents << file.rdbuf();
  return contents.str();
}

TestEncoderSpec effective_spec(const TestEncoderSpec& parsed, int create_number) {
  if (test_encoder_spec_active(parsed, create_number)) return parsed;
  TestEncoderSpec healthy;
  healthy.mode = TestEncoderMode::ok;
  return healthy;
}

void log_fault(const TestEncoderDef& def, int create_number, const TestEncoderSpec& spec, const std::string& what,
               int64_t last_frame) {
  BX_LOG_WARN("test encoder: %s create #%d mode %s: %s; last frame delivered %lld", def.id, create_number,
              test_encoder_mode_text(spec).c_str(), what.c_str(), static_cast<long long>(last_frame));
}

std::string av_error_text(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {0};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

AVPixelFormat choose_pixel_format(AVCodecContext* context, const AVCodec* codec, bool prefer_nv12) {
  const AVPixelFormat preferred[2] = {prefer_nv12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P,
                                      prefer_nv12 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12};
  const void* formats = nullptr;
  int count = 0;
  if (avcodec_get_supported_config(context, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &formats, &count) < 0) {
    return preferred[0];
  }
  if (!formats || count == 0) return preferred[0];
  const auto* list = static_cast<const AVPixelFormat*>(formats);
  for (const AVPixelFormat wanted : preferred) {
    for (int i = 0; i < count; ++i) {
      if (list[i] == wanted) return wanted;
    }
  }
  return AV_PIX_FMT_NONE;
}

bool init_frame(TestEncoder* enc) {
  AVFrame* frame = av_frame_alloc();
  if (!frame) return false;
  frame->format = enc->format;
  frame->width = enc->width;
  frame->height = enc->height;
  frame->color_range = AVCOL_RANGE_MPEG;
  frame->color_primaries = AVCOL_PRI_BT709;
  frame->color_trc = AVCOL_TRC_BT709;
  frame->colorspace = AVCOL_SPC_BT709;
  if (av_frame_get_buffer(frame, 32) < 0 || av_frame_make_writable(frame) < 0) {
    av_frame_free(&frame);
    return false;
  }

  for (int y = 0; y < enc->height; ++y) {
    std::memset(frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0], 128,
                static_cast<size_t>(enc->width));
  }
  if (enc->format == AV_PIX_FMT_NV12) {
    for (int y = 0; y < (enc->height + 1) / 2; ++y) {
      std::memset(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], 128,
                  static_cast<size_t>(enc->width));
    }
  } else {
    const int chroma_width = (enc->width + 1) / 2;
    for (int y = 0; y < (enc->height + 1) / 2; ++y) {
      std::memset(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], 128,
                  static_cast<size_t>(chroma_width));
      std::memset(frame->data[2] + static_cast<ptrdiff_t>(y) * frame->linesize[2], 128,
                  static_cast<size_t>(chroma_width));
    }
  }
  enc->frame = frame;
  return true;
}

void draw_frame_number(AVFrame* frame, int width, int height, uint32_t number) {
  // Leftmost block is bit 23, so the top row reads as a 24-bit binary number from left to right.
  const int band = std::max(1, height / 8);
  uint8_t* luma = frame->data[0];
  const int stride = frame->linesize[0];
  for (int block = 0; block < 24; ++block) {
    const int x0 = block * width / 24;
    const int x1 = (block + 1) * width / 24;
    if (x1 <= x0) continue;
    const bool bit = ((number >> (23 - block)) & 1u) != 0;
    const uint8_t value = bit ? 235 : 16;
    for (int y = 0; y < band; ++y) {
      std::memset(luma + static_cast<ptrdiff_t>(y) * stride + x0, value, static_cast<size_t>(x1 - x0));
    }
  }
}

void refresh_extra_data(TestEncoder* enc, const AVPacket* packet) {
  if (packet) {
    for (int i = 0; i < packet->side_data_elems; ++i) {
      const AVPacketSideData& side = packet->side_data[i];
      if (side.type == AV_PKT_DATA_NEW_EXTRADATA && side.data && side.size > 0) {
        enc->extra_data.assign(side.data, side.data + side.size);
        return;
      }
    }
  }
  if (enc->extra_data.empty() && enc->codec && enc->codec->extradata && enc->codec->extradata_size > 0) {
    enc->extra_data.assign(enc->codec->extradata, enc->codec->extradata + enc->codec->extradata_size);
  }
}

bool open_ffmpeg_encoder(TestEncoder* enc, obs_data_t* settings, std::string& error) {
  const char* candidates[2] = {nullptr, nullptr};
  switch (enc->def->kind) {
    case TestEncoderCodec::h264:
      candidates[0] = "libx264";
      break;
    case TestEncoderCodec::hevc:
      candidates[0] = "hevc_nvenc";
      break;
    case TestEncoderCodec::av1:
      candidates[0] = "av1_nvenc";
      candidates[1] = "libsvtav1";
      break;
  }

  const int64_t bitrate_kbps = std::max<int64_t>(1, settings ? obs_data_get_int(settings, "bitrate") : 6000);
  const int64_t bitrate = bitrate_kbps * 1000;
  const int keyint_sec = settings ? static_cast<int>(obs_data_get_int(settings, "keyint_sec")) : 0;
  int64_t gop = keyint_sec > 0 ? static_cast<int64_t>(keyint_sec) * enc->fps_num / enc->fps_den : 250;
  gop = std::max<int64_t>(1, gop);

  for (const char* candidate : candidates) {
    if (!candidate) break;
    const auto fail = [&](const std::string& why) {
      if (!error.empty()) error += "; ";
      error += std::string(candidate) + ": " + why;
    };
    const AVCodec* codec = avcodec_find_encoder_by_name(candidate);
    if (!codec) {
      fail("not in this FFmpeg build");
      continue;
    }
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (!context) {
      fail("out of memory");
      continue;
    }
    const bool nvenc = std::strstr(candidate, "nvenc") != nullptr;
    const AVPixelFormat format = choose_pixel_format(context, codec, nvenc);
    if (format == AV_PIX_FMT_NONE) {
      avcodec_free_context(&context);
      fail("no 8-bit 4:2:0 pixel format");
      continue;
    }
    context->width = enc->width;
    context->height = enc->height;
    context->time_base = {enc->fps_den, enc->fps_num};
    context->framerate = {enc->fps_num, enc->fps_den};
    context->pix_fmt = format;
    context->bit_rate = bitrate;
    context->rc_max_rate = bitrate * 3 / 2;
    context->rc_buffer_size =
        static_cast<int>(std::min<int64_t>(std::numeric_limits<int>::max(), context->rc_max_rate));
    context->gop_size = static_cast<int>(std::min<int64_t>(std::numeric_limits<int>::max(), gop));
    context->max_b_frames = 0;
    context->color_range = AVCOL_RANGE_MPEG;
    context->color_primaries = AVCOL_PRI_BT709;
    context->color_trc = AVCOL_TRC_BT709;
    context->colorspace = AVCOL_SPC_BT709;
    context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    AVDictionary* options = nullptr;
    if (std::strcmp(candidate, "libx264") == 0) {
      av_dict_set(&options, "preset", "ultrafast", 0);
      av_dict_set(&options, "tune", "zerolatency", 0);
    } else if (nvenc) {
      av_dict_set(&options, "preset", "p4", 0);
      av_dict_set(&options, "rc", "vbr", 0);
    } else if (std::strcmp(candidate, "libsvtav1") == 0) {
      context->rc_max_rate = 0;
      context->rc_buffer_size = 0;
      av_dict_set(&options, "preset", "11", 0);
      av_dict_set(&options, "svtav1-params", "lp=3", 0);
    }
    const int opened = avcodec_open2(context, codec, &options);
    av_dict_free(&options);
    if (opened < 0) {
      avcodec_free_context(&context);
      fail(av_error_text(opened));
      continue;
    }

    AVPacket* packet = av_packet_alloc();
    if (!packet) {
      avcodec_free_context(&context);
      fail("out of memory");
      continue;
    }
    enc->codec = context;
    enc->packet = packet;
    enc->format = format;
    if (!init_frame(enc)) {
      enc->frame = nullptr;
      av_packet_free(&enc->packet);
      avcodec_free_context(&enc->codec);
      enc->codec = nullptr;
      fail("could not allocate the picture");
      continue;
    }
    refresh_extra_data(enc, nullptr);
    return true;
  }
  return false;
}

bool encode_common(TestEncoder* enc, int64_t pts, encoder_packet* packet, bool* received_packet) {
  if (!enc || !packet || !received_packet) return false;
  *received_packet = false;
  packet->data = nullptr;
  packet->size = 0;

  const int64_t frame_number = enc->frame_number;
  if (enc->spec.mode == TestEncoderMode::die && frame_number == enc->spec.first) {
    log_fault(*enc->def, enc->create_number, enc->spec, "encode failed at packet " + std::to_string(enc->spec.first),
              enc->last_frame_delivered);
    return false;
  }
  if (enc->spec.mode == TestEncoderMode::block && !enc->blocked && frame_number == enc->spec.first) {
    enc->blocked = true;
    log_fault(*enc->def, enc->create_number, enc->spec,
              "sleeping " + std::to_string(enc->spec.second) + " ms at frame " + std::to_string(enc->spec.first),
              enc->last_frame_delivered);
    std::this_thread::sleep_for(std::chrono::milliseconds(enc->spec.second));
  }
  if (enc->spec.mode == TestEncoderMode::silent) {
    ++enc->frame_number;
    return true;
  }
  if (!enc->codec || !enc->frame || !enc->packet) return false;

  // No media lock here: this context is ours alone, and waiting for a media job would look like the stall this encoder is meant to test.
  if (av_frame_make_writable(enc->frame) < 0) {
    log_fault(*enc->def, enc->create_number, enc->spec, "could not make the picture writable",
              enc->last_frame_delivered);
    return false;
  }
  draw_frame_number(enc->frame, enc->width, enc->height, static_cast<uint32_t>(frame_number & 0xFFFFFF));
  enc->frame->pts = pts;
  enc->frame_by_pts[pts] = frame_number;

  const int sent = avcodec_send_frame(enc->codec, enc->frame);
  if (sent < 0) {
    log_fault(*enc->def, enc->create_number, enc->spec, "FFmpeg refused a frame: " + av_error_text(sent),
              enc->last_frame_delivered);
    return false;
  }
  refresh_extra_data(enc, nullptr);
  av_packet_unref(enc->packet);
  const int received = avcodec_receive_packet(enc->codec, enc->packet);
  if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) {
    refresh_extra_data(enc, nullptr);
    ++enc->frame_number;
    return true;
  }
  if (received < 0) {
    log_fault(*enc->def, enc->create_number, enc->spec, "FFmpeg failed to encode: " + av_error_text(received),
              enc->last_frame_delivered);
    return false;
  }
  refresh_extra_data(enc, enc->packet);
  if (enc->packet->size > 0 && enc->packet->data) {
    enc->packet_buffer.assign(enc->packet->data, enc->packet->data + enc->packet->size);
    const int64_t out_pts = enc->packet->pts != AV_NOPTS_VALUE ? enc->packet->pts : pts;
    const int64_t out_dts = enc->packet->dts != AV_NOPTS_VALUE ? enc->packet->dts : out_pts;
    packet->data = enc->packet_buffer.data();
    packet->size = enc->packet_buffer.size();
    packet->type = OBS_ENCODER_VIDEO;
    packet->pts = out_pts;
    packet->dts = out_dts;
    packet->keyframe = (enc->packet->flags & AV_PKT_FLAG_KEY) != 0;
    *received_packet = true;
    auto found = enc->frame_by_pts.find(out_pts);
    if (found != enc->frame_by_pts.end()) {
      enc->last_frame_delivered = found->second;
      ++found;
      enc->frame_by_pts.erase(enc->frame_by_pts.begin(), found);
    }
  }
  ++enc->frame_number;
  return true;
}

void test_encoder_destroy(void* data) {
  auto* enc = static_cast<TestEncoder*>(data);
  if (!enc) return;
  BX_LOG_NOTE("test encoder: %s create #%d mode %s: destroy; last frame delivered %lld", enc->def->id,
              enc->create_number, test_encoder_mode_text(enc->spec).c_str(),
              static_cast<long long>(enc->last_frame_delivered));
  std::unique_lock<std::recursive_timed_mutex> gate(media_lock(), std::defer_lock);
  if (gate.try_lock_for(kMediaWait)) {
    if (enc->packet) av_packet_free(&enc->packet);
    if (enc->frame) av_frame_free(&enc->frame);
    if (enc->codec) avcodec_free_context(&enc->codec);
  } else {
    BX_LOG_WARN("test encoder: %s create #%d mode %s: destroy could not take the media lock", enc->def->id,
                enc->create_number, test_encoder_mode_text(enc->spec).c_str());
  }
  delete enc;
}

bool test_encoder_encode(void* data, encoder_frame* frame, encoder_packet* packet, bool* received_packet) {
  if (!frame) return false;
  return encode_common(static_cast<TestEncoder*>(data), frame->pts, packet, received_packet);
}

bool test_encoder_encode_texture2(void* data, encoder_texture* texture, int64_t pts, uint64_t lock_key,
                                  uint64_t* next_key, encoder_packet* packet, bool* received_packet) {
  (void)texture;
  if (next_key) *next_key = lock_key;
  return encode_common(static_cast<TestEncoder*>(data), pts, packet, received_packet);
}

bool test_encoder_extra_data(void* data, uint8_t** extra_data, size_t* size) {
  auto* enc = static_cast<TestEncoder*>(data);
  if (!enc || !extra_data || !size || enc->extra_data.empty()) return false;
  *extra_data = enc->extra_data.data();
  *size = enc->extra_data.size();
  return true;
}

const char* test_encoder_name(void* type_data) {
  const auto* def = static_cast<const TestEncoderDef*>(type_data);
  return def ? def->display_name : "AMD HW";
}

void test_encoder_defaults(obs_data_t* settings, void* type_data) {
  const auto* def = static_cast<const TestEncoderDef*>(type_data);
  if (!def) return;
  switch (def->kind) {
    case TestEncoderCodec::h264:
      obs_data_set_default_string(settings, "rate_control", "CBR");
      obs_data_set_default_int(settings, "bitrate", 6000);
      obs_data_set_default_int(settings, "cqp", 20);
      obs_data_set_default_string(settings, "preset", "quality");
      obs_data_set_default_string(settings, "profile", "high");
      obs_data_set_default_int(settings, "bf", 2);
      break;
    case TestEncoderCodec::hevc:
      obs_data_set_default_string(settings, "rate_control", "CBR");
      obs_data_set_default_int(settings, "bitrate", 6000);
      obs_data_set_default_int(settings, "cqp", 20);
      obs_data_set_default_string(settings, "preset", "quality");
      break;
    case TestEncoderCodec::av1:
      obs_data_set_default_int(settings, "bitrate", 6000);
      obs_data_set_default_int(settings, "cqp", 20);
      obs_data_set_default_string(settings, "rate_control", "CBR");
      obs_data_set_default_string(settings, "preset", "highQuality");
      obs_data_set_default_int(settings, "bf", 2);
      break;
  }
}

obs_properties_t* test_encoder_properties(void* data, void* type_data) {
  (void)data;
  const auto* def = static_cast<const TestEncoderDef*>(type_data);
  obs_properties_t* props = obs_properties_create();
  if (!def) return props;

  obs_property_t* property = obs_properties_add_list(props, "rate_control", "Rate control", OBS_COMBO_TYPE_LIST,
                                                     OBS_COMBO_FORMAT_STRING);
  for (const char* value : {"CBR", "CQP", "VBR", "VBR_LAT", "QVBR", "HQVBR", "HQCBR"}) {
    obs_property_list_add_string(property, value, value);
  }
  property = obs_properties_add_int(props, "bitrate", "Bitrate", 50, 100000, 50);
  obs_property_int_set_suffix(property, " Kbps");
  obs_properties_add_int(props, "cqp", "CQ level", 0, def->kind == TestEncoderCodec::av1 ? 63 : 51, 1);
  property = obs_properties_add_int(props, "keyint_sec", "Keyframe interval", 0, 10, 1);
  obs_property_int_set_suffix(property, " s");

  property = obs_properties_add_list(props, "preset", "Preset", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
  if (def->kind == TestEncoderCodec::av1) obs_property_list_add_string(property, "High Quality", "highQuality");
  obs_property_list_add_string(property, "Quality", "quality");
  obs_property_list_add_string(property, "Balanced", "balanced");
  obs_property_list_add_string(property, "Speed", "speed");

  if (def->kind == TestEncoderCodec::h264 || def->kind == TestEncoderCodec::av1) {
    property = obs_properties_add_list(props, "profile", "Profile", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    if (def->kind == TestEncoderCodec::h264) obs_property_list_add_string(property, "High", "high");
    obs_property_list_add_string(property, "Main", "main");
    if (def->kind == TestEncoderCodec::h264) obs_property_list_add_string(property, "Baseline", "baseline");
  }

  obs_properties_add_bool(props, "pre_analysis", "Pre-analysis");
  if (def->kind == TestEncoderCodec::h264 || def->kind == TestEncoderCodec::av1) {
    obs_properties_add_int(props, "bf", "B-frames", 0, 5, 1);
  }
  return props;
}

template <size_t Index>
void* test_encoder_create(obs_data_t* settings, obs_encoder_t* encoder) {
  const TestEncoderDef& def = kDefs[Index];
  const int create_number = g_creates[Index].fetch_add(1, std::memory_order_relaxed) + 1;
  const std::string list = load_test_encoder_list();
  const TestEncoderSpec parsed = parse_test_encoder_spec(list, def.id);
  const TestEncoderSpec spec = effective_spec(parsed, create_number);
  const std::string mode_text = test_encoder_mode_text(spec);
  BX_LOG_NOTE("test encoder: %s create #%d mode %s", def.id, create_number, mode_text.c_str());
  if (parsed.unreadable) {
    BX_LOG_WARN("test encoder: %s create #%d mode %s: unreadable mode, using ok", def.id, create_number,
                mode_text.c_str());
  }

  if (spec.mode == TestEncoderMode::createfail || spec.mode == TestEncoderMode::absent) {
    log_fault(def, create_number, spec, spec.mode == TestEncoderMode::absent ? "encoder is absent" : "create failed",
              -1);
    return nullptr;
  }
  if (spec.mode == TestEncoderMode::max) {
    const int width = static_cast<int>(obs_encoder_get_width(encoder));
    if (width > spec.first) {
      log_fault(def, create_number, spec,
                "width " + std::to_string(width) + " over max " + std::to_string(spec.first), -1);
      return nullptr;
    }
  }
  if (spec.mode == TestEncoderMode::crash) {
    log_fault(def, create_number, spec, "crash requested", -1);
    bcrash("test encoder %s create #%d mode crash", def.id, create_number);
  }
  if (spec.mode == TestEncoderMode::fault) {
    log_fault(def, create_number, spec, "null write requested", -1);
    volatile int* volatile target = nullptr;
    *target = 1;
  }
  if (spec.mode == TestEncoderMode::slowcreate) {
    log_fault(def, create_number, spec, "sleeping " + std::to_string(spec.first) + " ms in create", -1);
    std::this_thread::sleep_for(std::chrono::milliseconds(spec.first));
  }
  if (spec.mode == TestEncoderMode::silent) {
    log_fault(def, create_number, spec, "encode will never deliver a packet", -1);
  }

  auto* enc = new TestEncoder;
  enc->def = &def;
  enc->create_number = create_number;
  enc->spec = spec;
  video_t* video = obs_encoder_video(encoder);
  const video_output_info* info = video ? video_output_get_info(video) : nullptr;
  enc->width = static_cast<int>(obs_encoder_get_width(encoder));
  enc->height = static_cast<int>(obs_encoder_get_height(encoder));
  enc->fps_num = info ? static_cast<int>(info->fps_num) : 0;
  enc->fps_den = info ? static_cast<int>(info->fps_den) : 0;
  if (enc->width <= 0 || enc->height <= 0 || enc->fps_num <= 0 || enc->fps_den <= 0) {
    BX_LOG_WARN("test encoder: %s create #%d mode %s: no video size or frame rate", def.id, create_number,
                mode_text.c_str());
    delete enc;
    return nullptr;
  }

  std::unique_lock<std::recursive_timed_mutex> gate(media_lock(), std::defer_lock);
  if (!gate.try_lock_for(kMediaWait)) {
    log_fault(def, create_number, spec, "could not take the media lock to create", -1);
    delete enc;
    return nullptr;
  }
  std::string error;
  if (!open_ffmpeg_encoder(enc, settings, error)) {
    BX_LOG_WARN("test encoder: %s create #%d mode %s: no encoder could be opened (%s)", def.id, create_number,
                mode_text.c_str(), error.c_str());
    obs_encoder_set_last_error(encoder, error.c_str());
    delete enc;
    return nullptr;
  }
  return enc;
}

bool encoder_already_registered(const char* id) {
  for (size_t index = 0;; ++index) {
    const char* existing = nullptr;
    if (!obs_enum_encoder_types(index, &existing) || !existing) return false;
    if (std::strcmp(existing, id) == 0) return true;
  }
}

using CreateFn = void* (*)(obs_data_t*, obs_encoder_t*);
constexpr CreateFn kCreators[] = {&test_encoder_create<0>, &test_encoder_create<1>, &test_encoder_create<2>,
                                  &test_encoder_create<3>, &test_encoder_create<4>, &test_encoder_create<5>};

}  // namespace

bool test_encoders_active() { return g_active.load(std::memory_order_relaxed); }

void register_test_encoders() {
  const std::string data_root = env_value("BUFFRX_DATA_ROOT");
  const std::string test_env = env_value("BUFFRX_TEST_ENCODER");
  if (data_root.empty() || test_env.empty()) return;
  g_active.store(true, std::memory_order_relaxed);
  for (auto& count : g_creates) count.store(0, std::memory_order_relaxed);

  const std::string list = load_test_encoder_list();
  std::string registered;
  bool warned_unreadable = false;
  for (size_t i = 0; i < std::size(kDefs); ++i) {
    const TestEncoderDef& def = kDefs[i];
    const TestEncoderSpec spec = parse_test_encoder_spec(list, def.id);
    if (spec.unreadable && !warned_unreadable) {
      BX_LOG_WARN("test encoder: %s mode %s: unreadable mode, using ok", def.id,
                  test_encoder_mode_text(spec).c_str());
      warned_unreadable = true;
    }
    if (spec.mode == TestEncoderMode::absent) continue;
    if (encoder_already_registered(def.id)) continue;

    obs_encoder_info info{};
    info.id = def.id;
    info.type = OBS_ENCODER_VIDEO;
    info.codec = def.codec;
    info.get_name = test_encoder_name;
    info.create = kCreators[i];
    info.destroy = test_encoder_destroy;
    if (def.texture) {
      info.encode_texture2 = test_encoder_encode_texture2;
      info.caps = OBS_ENCODER_CAP_PASS_TEXTURE | OBS_ENCODER_CAP_DYN_BITRATE |
                  OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE | OBS_ENCODER_CAP_ROI;
    } else {
      info.encode = test_encoder_encode;
      info.caps = OBS_ENCODER_CAP_INTERNAL | OBS_ENCODER_CAP_DYN_BITRATE |
                  OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE | OBS_ENCODER_CAP_ROI;
    }
    info.get_defaults2 = test_encoder_defaults;
    info.get_properties2 = test_encoder_properties;
    info.get_extra_data = test_encoder_extra_data;
    info.type_data = const_cast<TestEncoderDef*>(&def);
    obs_register_encoder(&info);

    if (!registered.empty()) registered += " ";
    registered += def.id;
    registered += "=";
    registered += test_encoder_mode_text(spec);
  }
  BX_LOG_WARN("test encoder: registered %s", registered.empty() ? "none" : registered.c_str());
}

}  // namespace bx
