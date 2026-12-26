// Offline GPU encoder and decoder self-test. It runs in its own short-lived process (--compat-selftest),
// uses only FFmpeg and the engine's existing media helpers, and writes one privacy-safe report.
#include "compat_selftest.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "../shared/files.h"
#include "../shared/log.h"
#include "commands.h"
#include "config.h"
#include "gpu.h"
#include "hdr_source.h"
#include "media.h"
#include "media_export.h"
#include "media_gate.h"
#include "media_math.h"
#include "media_preview.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

namespace bx {
namespace {

std::atomic<bool> g_selftest_cancelled{false};

struct CodecOwner {
  AVCodecContext* value = nullptr;
  ~CodecOwner() {
    if (value) avcodec_free_context(&value);
  }
};

struct FrameOwner {
  AVFrame* value = nullptr;
  ~FrameOwner() {
    if (value) av_frame_free(&value);
  }
};

struct PacketOwner {
  AVPacket* value = nullptr;
  ~PacketOwner() {
    if (value) av_packet_free(&value);
  }
};

struct InputFormatOwner {
  AVFormatContext* value = nullptr;
  ~InputFormatOwner() {
    if (value) avformat_close_input(&value);
  }
};

struct OutputFormatOwner {
  AVFormatContext* value = nullptr;
  ~OutputFormatOwner() {
    if (!value) return;
    if (value->pb) avio_closep(&value->pb);
    avformat_free_context(value);
    value = nullptr;
  }
};

struct BufferRefOwner {
  AVBufferRef* value = nullptr;
  ~BufferRefOwner() {
    if (value) av_buffer_unref(&value);
  }
};

struct WallRecorder {
  std::chrono::steady_clock::time_point started;
  int64_t& target;
  explicit WallRecorder(int64_t& out) : started(std::chrono::steady_clock::now()), target(out) {}
  ~WallRecorder() {
    target = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
  }
};

bool ends_with(const std::string& text, const char* suffix) {
  const size_t length = std::strlen(suffix);
  return text.size() >= length && text.compare(text.size() - length, length, suffix) == 0;
}

AVPixelFormat supported_encoder_format(AVCodecContext* context, const AVCodec* codec,
                                       const AVPixelFormat* preferred, size_t preferred_count, AVPixelFormat fallback) {
  const void* formats = nullptr;
  int count = 0;
  if (avcodec_get_supported_config(context, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &formats, &count) >= 0 && formats) {
    const auto* list = static_cast<const AVPixelFormat*>(formats);
    for (size_t want = 0; want < preferred_count; ++want) {
      for (int i = 0; i < count; ++i) {
        if (list[i] == preferred[want]) return preferred[want];
      }
    }
  }
  return fallback;
}

AVPixelFormat cuda_format(AVCodecContext*, const AVPixelFormat* formats) {
  for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
    if (*format == AV_PIX_FMT_CUDA) return *format;
  }
  return AV_PIX_FMT_NONE;
}

bool fill_test_frame(AVFrame* frame, AVPixelFormat format, int frame_index, int width, int height) {
  if (format == AV_PIX_FMT_NV12 || format == AV_PIX_FMT_YUV420P) {
    constexpr int kMinY = 16;
    constexpr int kMaxY = 235;
    constexpr int kSpan = kMaxY - kMinY + 1;
    for (int row = 0; row < height; ++row) {
      const int value = kMinY + ((row + frame_index * 3) % kSpan);
      std::memset(frame->data[0] + static_cast<ptrdiff_t>(row) * frame->linesize[0], value, static_cast<size_t>(width));
    }
    if (format == AV_PIX_FMT_NV12) {
      for (int row = 0; row < height / 2; ++row) {
        std::memset(frame->data[1] + static_cast<ptrdiff_t>(row) * frame->linesize[1], 128, static_cast<size_t>(width));
      }
    } else {
      for (int row = 0; row < height / 2; ++row) {
        std::memset(frame->data[1] + static_cast<ptrdiff_t>(row) * frame->linesize[1], 128,
                    static_cast<size_t>(width / 2));
        std::memset(frame->data[2] + static_cast<ptrdiff_t>(row) * frame->linesize[2], 128,
                    static_cast<size_t>(width / 2));
      }
    }
    return true;
  }
  if (format == AV_PIX_FMT_YUV420P10LE || format == AV_PIX_FMT_P010LE) {
    constexpr int kMinY = 64;
    constexpr int kMaxY = 940;
    constexpr int kSpan = kMaxY - kMinY + 1;
    constexpr int kNeutral = 512;
    const int shift = format == AV_PIX_FMT_P010LE ? 6 : 0;
    for (int row = 0; row < height; ++row) {
      const uint16_t value = static_cast<uint16_t>((kMinY + ((row + frame_index * 3) % kSpan)) << shift);
      auto* destination = reinterpret_cast<uint16_t*>(frame->data[0] + static_cast<ptrdiff_t>(row) * frame->linesize[0]);
      std::fill_n(destination, width, value);
    }
    const uint16_t chroma = static_cast<uint16_t>(kNeutral << shift);
    if (format == AV_PIX_FMT_P010LE) {
      for (int row = 0; row < height / 2; ++row) {
        auto* destination =
            reinterpret_cast<uint16_t*>(frame->data[1] + static_cast<ptrdiff_t>(row) * frame->linesize[1]);
        std::fill_n(destination, width, chroma);
      }
    } else {
      for (int row = 0; row < height / 2; ++row) {
        auto* u =
            reinterpret_cast<uint16_t*>(frame->data[1] + static_cast<ptrdiff_t>(row) * frame->linesize[1]);
        auto* v =
            reinterpret_cast<uint16_t*>(frame->data[2] + static_cast<ptrdiff_t>(row) * frame->linesize[2]);
        std::fill_n(u, width / 2, chroma);
        std::fill_n(v, width / 2, chroma);
      }
    }
    return true;
  }
  return false;
}

SelfTestDecode run_decoder(const std::string& path, const std::string& kind, int max_frames) {
  SelfTestDecode out;
  out.decoder = kind;
  InputFormatOwner format;
  CodecOwner decoder;
  FrameOwner frame;
  FrameOwner software;
  PacketOwner packet;
  if (avformat_open_input(&format.value, path.c_str(), nullptr, nullptr) < 0) {
    out.error = "the test file could not be opened";
    return out;
  }
  if (avformat_find_stream_info(format.value, nullptr) < 0) {
    out.error = "the test file could not be read";
    return out;
  }
  const int video = av_find_best_stream(format.value, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0) {
    out.error = "the test file has no video stream";
    return out;
  }
  AVStream* stream = format.value->streams[video];
  AVCodecParameters* parameters = stream->codecpar;
  const bool fix = video_packets_need_fixing(parameters);
  if (kind == "cuda") {
    const std::string codec_name = avcodec_get_name(parameters->codec_id);
    const std::string hw_name = hardware_decoder_name(codec_name);
    if (hw_name.empty() || media_name_refused(hw_name) || media_name_refused("cuda")) {
      out.error = "not available";
      return out;
    }
    BufferRefOwner device;
    if (av_hwdevice_ctx_create(&device.value, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) < 0 || !device.value) {
      out.error = "not available";
      return out;
    }
    const AVCodec* codec = avcodec_find_decoder_by_name(hw_name.c_str());
    if (!codec) {
      out.error = "not available";
      return out;
    }
    decoder.value = avcodec_alloc_context3(codec);
    if (!decoder.value || avcodec_parameters_to_context(decoder.value, parameters) < 0) {
      out.error = "not available";
      return out;
    }
    decoder.value->pkt_timebase = stream->time_base;
    decoder.value->hw_device_ctx = device.value;
    device.value = nullptr;
    decoder.value->get_format = cuda_format;
    if (avcodec_open2(decoder.value, codec, nullptr) < 0) {
      out.error = "not available";
      return out;
    }
  } else if (kind == "d3d11va") {
    decoder.value = open_d3d11_decoder(parameters, stream->time_base);
    if (!decoder.value) {
      out.error = "not available";
      return out;
    }
  } else if (kind == "software") {
    const AVCodec* codec = avcodec_find_decoder(parameters->codec_id);
    if (!codec) {
      out.error = "the decoder would not open";
      return out;
    }
    decoder.value = avcodec_alloc_context3(codec);
    if (!decoder.value || avcodec_parameters_to_context(decoder.value, parameters) < 0) {
      out.error = "the decoder would not open";
      return out;
    }
    decoder.value->pkt_timebase = stream->time_base;
    decoder.value->thread_count = 0;
    if (avcodec_open2(decoder.value, codec, nullptr) < 0) {
      out.error = "the decoder would not open";
      return out;
    }
  } else {
    out.error = "not available";
    return out;
  }
  out.name = decoder.value->codec && decoder.value->codec->name ? decoder.value->codec->name : "";
  frame.value = av_frame_alloc();
  software.value = av_frame_alloc();
  packet.value = av_packet_alloc();
  if (!frame.value || !software.value || !packet.value) {
    out.error = "out of memory";
    return out;
  }
  int frames = 0;
  bool enough = false;
  auto drain = [&]() -> bool {
    while (true) {
      const int received = avcodec_receive_frame(decoder.value, frame.value);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
      if (received < 0) {
        out.error = "the video could not be decoded";
        return false;
      }
      ++frames;
      if (frame.value->hw_frames_ctx && !read_back_frame(frame.value, software.value)) {
        out.error = "the card frame could not be copied out";
        av_frame_unref(frame.value);
        return false;
      }
      av_frame_unref(frame.value);
      if (max_frames > 0 && frames >= max_frames) {
        enough = true;
        return true;
      }
    }
  };
  while (out.error.empty() && !enough) {
    const int read = av_read_frame(format.value, packet.value);
    if (read < 0) break;
    if (packet.value->stream_index == video) {
      while (true) {
        const int sent = send_video_packet(decoder.value, packet.value, fix);
        if (sent < 0 && sent != AVERROR(EAGAIN)) {
          out.error = "the decoder refused a packet";
          break;
        }
        if (!drain()) break;
        if (sent != AVERROR(EAGAIN)) break;
        if (enough) break;
      }
    }
    av_packet_unref(packet.value);
  }
  if (out.error.empty() && !enough) {
    avcodec_send_packet(decoder.value, nullptr);
    drain();
  }
  out.frames = frames;
  out.ok = out.error.empty() && frames > 0;
  if (frames == 0 && out.error.empty()) out.error = "no frames were decoded";
  return out;
}

SelfTestDecode decode_chain(const std::string& path, int max_frames) {
  SelfTestDecode result = run_decoder(path, "cuda", max_frames);
  if (result.ok) return result;
  result = run_decoder(path, "d3d11va", max_frames);
  if (result.ok) return result;
  result = run_decoder(path, "software", max_frames);
  if (!result.ok && result.error.empty()) result.error = "no decoder could read the test file";
  return result;
}

bool encode_trial(const SelfTestSpec& spec, const SelfTestTarget& target, const std::string& output_path,
                  SelfTestTrial& out) {
  out = SelfTestTrial();
  out.id = spec.id;
  out.codec = spec.codec;
  out.hdr = spec.hdr;
  try {
    if (media_name_refused(spec.id)) {
      out.error = "refused for testing";
      return false;
    }
    const AVCodec* codec = avcodec_find_encoder_by_name(spec.id.c_str());
    if (!codec) {
      out.error = "encoder is not in this build";
      return false;
    }
    CodecOwner context;
    context.value = avcodec_alloc_context3(codec);
    if (!context.value) {
      out.error = "the encoder would not open";
      return false;
    }
    AVCodecContext* c = context.value;
    c->width = target.width;
    c->height = target.height;
    c->time_base = {1, target.fps};
    c->framerate = {target.fps, 1};
    c->gop_size = target.fps * 2;
    c->max_b_frames = 0;
    c->color_range = AVCOL_RANGE_MPEG;
    const int64_t pixels_per_second = static_cast<int64_t>(target.width) * target.height * target.fps;
    const int kbps = static_cast<int>(std::clamp<int64_t>(pixels_per_second / 20000, 1000, 60000));
    c->bit_rate = static_cast<int64_t>(kbps) * 1000;
    c->rc_max_rate = c->bit_rate * 3 / 2;
    c->rc_buffer_size = static_cast<int>(c->bit_rate * 2);
    if (spec.hdr) {
      c->color_primaries = AVCOL_PRI_BT2020;
      c->color_trc = AVCOL_TRC_SMPTE2084;
      c->colorspace = AVCOL_SPC_BT2020_NCL;
    } else {
      c->color_primaries = AVCOL_PRI_BT709;
      c->color_trc = AVCOL_TRC_BT709;
      c->colorspace = AVCOL_SPC_BT709;
    }
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    const bool on_card = ends_with(spec.id, "_d3d12va");
    if (on_card) {
      if (!give_card_frames(c, static_cast<int>(spec.hdr ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12))) {
        out.error = "the card encoder could not be opened";
        return false;
      }
    } else if (spec.hdr) {
      const AVPixelFormat preferred[] = {AV_PIX_FMT_P010LE, AV_PIX_FMT_YUV420P10LE};
      const AVPixelFormat chosen = supported_encoder_format(c, codec, preferred, 2, AV_PIX_FMT_NONE);
      if (chosen == AV_PIX_FMT_NONE) {
        out.error = "the encoder takes no 10-bit format";
        return false;
      }
      c->pix_fmt = chosen;
    } else {
      const AVPixelFormat preferred[] = {AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P};
      c->pix_fmt = supported_encoder_format(c, codec, preferred, 2, AV_PIX_FMT_YUV420P);
    }
    AVDictionary* options = nullptr;
    if (ends_with(spec.id, "_nvenc")) {
      av_dict_set(&options, "preset", "p5", 0);
      av_dict_set(&options, "rc", "vbr", 0);
    } else if (spec.id == "libx264") {
      av_dict_set(&options, "preset", "veryfast", 0);
    } else if (spec.id == "libsvtav1") {
      c->rc_max_rate = 0;
      c->rc_buffer_size = 0;
      av_dict_set(&options, "preset", "11", 0);
      av_dict_set(&options, "svtav1-params", "lp=3", 0);
    } else if (ends_with(spec.id, "_mf")) {
      av_dict_set(&options, "hw_encoding", "1", 0);
      av_dict_set(&options, "rate_control", "pc_vbr", 0);
    } else if (ends_with(spec.id, "_amf")) {
      av_dict_set(&options, "quality", "balanced", 0);
    }
    if (spec.hdr && codec->id == AV_CODEC_ID_HEVC) av_dict_set(&options, "profile", "main10", 0);
    WallRecorder wall(out.wall_ms);
    const int opened = avcodec_open2(c, codec, &options);
    av_dict_free(&options);
    if (opened < 0) {
      char why[AV_ERROR_MAX_STRING_SIZE] = {0};
      av_strerror(opened, why, sizeof(why));
      out.error = std::string("the encoder would not open: ") + why + " (" + std::to_string(opened) + ")";
      return false;
    }
    if (!encoder_is_usable(c)) {
      out.error = "the encoder header is unusable";
      return false;
    }
    out.opened = true;

    OutputFormatOwner format;
    if (avformat_alloc_output_context2(&format.value, nullptr, "mp4", output_path.c_str()) < 0 || !format.value) {
      out.error = "the test file could not be opened";
      return false;
    }
    AVStream* stream = avformat_new_stream(format.value, nullptr);
    if (!stream || avcodec_parameters_from_context(stream->codecpar, c) < 0) {
      out.error = "the test file could not be opened";
      return false;
    }
    stream->time_base = {1, target.fps};
    stream->avg_frame_rate = {target.fps, 1};
    stream->r_frame_rate = {target.fps, 1};
    stream->codecpar->codec_tag = 0;
    if (avio_open(&format.value->pb, output_path.c_str(), AVIO_FLAG_WRITE) < 0) {
      out.error = "the test file could not be opened";
      return false;
    }
    if (avformat_write_header(format.value, nullptr) < 0) {
      out.error = "the test file could not be opened";
      return false;
    }

    const AVPixelFormat input_format = static_cast<AVPixelFormat>(encoder_input_format(c));
    if (input_format != AV_PIX_FMT_NV12 && input_format != AV_PIX_FMT_P010LE &&
        input_format != AV_PIX_FMT_YUV420P && input_format != AV_PIX_FMT_YUV420P10LE) {
      out.error = "the encoder format is not supported";
      return false;
    }
    FrameOwner picture;
    picture.value = av_frame_alloc();
    if (!picture.value) {
      out.error = "out of memory";
      return false;
    }
    picture.value->format = input_format;
    picture.value->width = target.width;
    picture.value->height = target.height;
    if (av_frame_get_buffer(picture.value, 0) < 0) {
      out.error = "out of memory";
      return false;
    }
    PacketOwner packet;
    packet.value = av_packet_alloc();
    if (!packet.value) {
      out.error = "out of memory";
      return false;
    }
    auto write_packets = [&]() -> bool {
      while (true) {
        const int received = avcodec_receive_packet(c, packet.value);
        if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
        if (received < 0) {
          out.error = "the encoded frame could not be written";
          return false;
        }
        av_packet_rescale_ts(packet.value, c->time_base, stream->time_base);
        packet.value->stream_index = stream->index;
        packet.value->pos = -1;
        const int written = av_interleaved_write_frame(format.value, packet.value);
        av_packet_unref(packet.value);
        if (written < 0) {
          out.error = "the encoded frame could not be written";
          return false;
        }
      }
    };
    const int total = target.seconds * target.fps;
    for (int i = 0; i < total; ++i) {
      if (av_frame_make_writable(picture.value) < 0) {
        out.error = "the test picture could not be made";
        break;
      }
      if (!fill_test_frame(picture.value, input_format, i, target.width, target.height)) {
        out.error = "the encoder format is not supported";
        break;
      }
      picture.value->pts = i;
      picture.value->pict_type = AV_PICTURE_TYPE_NONE;
      picture.value->color_range = AVCOL_RANGE_MPEG;
      if (spec.hdr) {
        picture.value->color_primaries = AVCOL_PRI_BT2020;
        picture.value->color_trc = AVCOL_TRC_SMPTE2084;
        picture.value->colorspace = AVCOL_SPC_BT2020_NCL;
      } else {
        picture.value->color_primaries = AVCOL_PRI_BT709;
        picture.value->color_trc = AVCOL_TRC_BT709;
        picture.value->colorspace = AVCOL_SPC_BT709;
      }
      int sent = 0;
      if (c->hw_frames_ctx) {
        AVFrame* on_card_frame = av_frame_alloc();
        if (!on_card_frame || av_hwframe_get_buffer(c->hw_frames_ctx, on_card_frame, 0) < 0 ||
            av_hwframe_transfer_data(on_card_frame, picture.value, 0) < 0 ||
            av_frame_copy_props(on_card_frame, picture.value) < 0) {
          av_frame_free(&on_card_frame);
          out.error = "the picture could not be given to the graphics card";
          break;
        }
        sent = avcodec_send_frame(c, on_card_frame);
        av_frame_free(&on_card_frame);
      } else {
        sent = avcodec_send_frame(c, picture.value);
      }
      if (sent < 0) {
        out.error = "the encoder refused a frame";
        break;
      }
      ++out.encoded_frames;
      if (!write_packets()) break;
    }
    if (out.error.empty()) {
      const int flushed = avcodec_send_frame(c, nullptr);
      if (flushed < 0 && flushed != AVERROR_EOF) out.error = "the encoder refused a frame";
    }
    if (out.error.empty() && !write_packets()) {
      // write_packets sets the error
    }
    if (out.error.empty() && av_write_trailer(format.value) < 0) {
      out.error = "the encoded frame could not be written";
    }
    if (out.error.empty() && out.encoded_frames != total) out.error = "the encoder stopped early";
  } catch (...) {
    out.error = "the test stopped unexpectedly";
    return false;
  }
  const bool reached_decode = out.error.empty();
  if (reached_decode) {
    out.decode = decode_chain(output_path, 0);
    if (out.decode.ok && (out.decode.frames <= 0 || out.decode.frames < out.encoded_frames - 2)) {
      out.decode.ok = false;
      out.decode.error = "the decoded frame count is short";
    }
  }
  return out.opened && reached_decode;
}

bool create_temp_directory(const std::string& temp) {
  std::error_code ignored;
  std::filesystem::remove_all(temp, ignored);
  std::error_code error;
  std::filesystem::create_directories(temp, error);
  return !error && std::filesystem::is_directory(temp);
}

}  // namespace

bool compat_selftest_run(const std::string& data_root, std::string& file, std::string& error) {
  error.clear();
  file.clear();
  media_install_log_callback();
  std::unique_lock<std::recursive_timed_mutex> lock(media_lock());

  Config config;
  std::string ignored;
  load_config(data_root + fs::kSep + "config.json", config, ignored);
  int configured_width = 0;
  int configured_height = 0;
  int display_width = 0;
  int display_height = 0;
  if (config.output_width > 0 && config.output_height > 0) {
    configured_width = config.output_width;
    configured_height = config.output_height;
  } else {
    DEVMODEA mode{};
    mode.dmSize = sizeof(mode);
    const char* device = config.display_name.empty() ? nullptr : config.display_name.c_str();
    if (EnumDisplaySettingsA(device, ENUM_CURRENT_SETTINGS, &mode)) {
      display_width = static_cast<int>(mode.dmPelsWidth);
      display_height = static_cast<int>(mode.dmPelsHeight);
    } else {
      display_width = GetSystemMetrics(SM_CXSCREEN);
      display_height = GetSystemMetrics(SM_CYSCREEN);
    }
  }
  const SelfTestTarget target =
      selftest_target(configured_width, configured_height, config.capture_fps, display_width, display_height);

  SelfTestResult result;
  result.buffrx_version = kEngineVersion;
  result.width = target.width;
  result.height = target.height;
  result.fps = target.fps;
  result.seconds = target.seconds;

  for (const GpuAdapterInfo& adapter : gpu_adapters()) {
    SelfTestGpu gpu;
    gpu.name = adapter.name;
    gpu.driver = adapter.driver;
    gpu.vendor_id = adapter.vendor_id;
    gpu.software = adapter.software;
    result.gpus.push_back(gpu);
  }

  EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR monitor, HDC, LPRECT, LPARAM parameter) -> BOOL {
        auto* displays = reinterpret_cast<std::vector<SelfTestDisplay>*>(parameter);
        MONITORINFOEXA info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoA(monitor, &info)) {
          SelfTestDisplay display;
          display.width = info.rcMonitor.right - info.rcMonitor.left;
          display.height = info.rcMonitor.bottom - info.rcMonitor.top;
          display.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
          const bx::HdrDisplayResult state = bx::query_selected_display_hdr(info.szDevice);
          display.hdr = state.source == bx::HdrSource::pq ? "on"
                        : state.source == bx::HdrSource::sdr ? "off"
                                                             : "unknown";
          displays->push_back(std::move(display));
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&result.displays));

  const std::string temp = data_root + fs::kSep + "selftest-temp";
  if (!create_temp_directory(temp)) {
    error = "the self-test folder could not be created";
    return false;
  }
  struct TempGuard {
    const std::string& path;
    explicit TempGuard(const std::string& value) : path(value) {}
    ~TempGuard() {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  } temp_guard(temp);

  const std::vector<SelfTestSpec> specs = selftest_specs();
  std::string samples[3];
  std::string first_any;
  std::string first_hdr_hevc;
  std::string first_hdr_av1;
  std::vector<std::string> trial_files;
  // One step per encoder, per decoder pass and for the preview copy; the engine that started this process reads the file.
  const std::string progress_path = data_root + fs::kSep + "selftest-progress.txt";
  const int steps = static_cast<int>(specs.size()) + 9 + 1;
  int done = 0;
  const auto step = [&] { write_file_atomic(progress_path, std::to_string(std::min(99, ++done * 100 / steps))); };
  for (size_t i = 0; i < specs.size(); ++i) {
    const SelfTestSpec& spec = specs[i];
    const std::string path = temp + fs::kSep + "trial-" + std::to_string(i) + "-" + spec.id +
                             (spec.hdr ? "-hdr" : "-sdr") + ".mp4";
    SelfTestTrial trial;
    encode_trial(spec, target, path, trial);
    result.encoders.push_back(trial);
    step();
    trial_files.push_back(path);
    const bool success = trial.opened && trial.error.empty() &&
                         trial.encoded_frames == target.seconds * target.fps && trial.decode.ok &&
                         trial.decode.error.empty();
    if (!success) continue;
    const int codec_index = spec.codec == "h264" ? 0 : spec.codec == "hevc" ? 1 : 2;
    if (samples[codec_index].empty()) samples[codec_index] = path;
    if (first_any.empty()) first_any = path;
    if (spec.hdr && spec.codec == "hevc" && first_hdr_hevc.empty()) first_hdr_hevc = path;
    if (spec.hdr && spec.codec == "av1" && first_hdr_av1.empty()) first_hdr_av1 = path;
  }
  const std::string preview_input =
      !first_hdr_hevc.empty() ? first_hdr_hevc : !first_hdr_av1.empty() ? first_hdr_av1 : first_any;
  for (const std::string& path : trial_files) {
    bool kept = path == preview_input;
    for (const std::string& sample : samples) {
      if (!sample.empty() && path == sample) kept = true;
    }
    if (!kept) DeleteFileA(path.c_str());
  }

  const char* const codec_names[3] = {"h264", "hevc", "av1"};
  for (int codec = 0; codec < 3; ++codec) {
    for (const char* kind : {"cuda", "d3d11va", "software"}) {
      SelfTestDecoder entry;
      entry.codec = codec_names[codec];
      entry.decoder = kind;
      if (samples[codec].empty()) {
        entry.ok = false;
        entry.error = "no test clip was produced for this codec";
      } else {
        const SelfTestDecode decoded = run_decoder(samples[codec], kind, target.fps * 2);
        entry.name = decoded.name;
        entry.ok = decoded.ok;
        entry.frames = decoded.frames;
        entry.error = decoded.error;
      }
      result.decoders.push_back(entry);
      step();
    }
  }

  if (preview_input.empty()) {
    result.preview.ok = false;
    result.preview.error = "no test clip was produced";
  } else {
    const MediaDetails input_details = media_details(preview_input);
    result.preview.input_codec = input_details.video_codec;
    result.preview.input_hdr = input_details.video_color.classification == VideoColorClass::pq ||
                               input_details.video_color.classification == VideoColorClass::hlg;
    ExportJob job;
    job.input = preview_input;
    job.output = temp + fs::kSep + "preview.mp4";
    job.preview_copy = true;
    job.quality = 0.9;
    job.video_kbps = 8000;
    job.audio_kbps = 160;
    const bool copied = media_preview_copy(job, {}, result.preview.encoder, result.preview.error);
    if (copied) {
      const MediaDetails output_details = media_details(job.output);
      bool hdr_kept = false;
      if (output_details.ok) {
        result.preview.output_codec = output_details.video_codec;
        result.preview.bit_depth = output_details.video_color.bit_depth;
        result.preview.transfer = color_transfer_name(output_details.video_color.transfer);
        result.preview.classification = video_color_class_name(output_details.video_color.classification);
        hdr_kept = output_details.video_color.bit_depth >= 10 &&
                   (output_details.video_color.classification == VideoColorClass::pq ||
                    output_details.video_color.classification == VideoColorClass::hlg);
      }
      const SelfTestDecode decoded = decode_chain(job.output, target.fps * 2);
      result.preview.decoded_frames = decoded.frames;
      result.preview.ok = output_details.ok && decoded.ok && (!result.preview.input_hdr || hdr_kept);
      if (result.preview.ok) {
        result.preview.error.clear();
      } else if (!output_details.ok) {
        result.preview.error =
            output_details.reason.empty() ? "the preview copy could not be read" : output_details.reason;
      } else if (result.preview.input_hdr && !hdr_kept) {
        result.preview.error = "the preview copy did not keep HDR";
      } else if (!decoded.ok) {
        result.preview.error = decoded.error.empty() ? "the preview copy could not be decoded" : decoded.error;
      }
    } else if (result.preview.error.empty()) {
      result.preview.error = "the preview copy was not made";
    }
  }

  file = data_root + fs::kSep + "BuffrX self-test report.json";
  Json wrapper = Json::object();
  wrapper.set("about", Json(selftest_report_text(result)));
  wrapper.set("selftest", selftest_report_json(result));
  if (!write_file_atomic(file, wrapper.dump(2))) {
    error = "the self-test report could not be written";
    return false;
  }
  BX_LOG_NOTE("self-test report written");
  return true;
}

void compat_selftest_cancel() { g_selftest_cancelled.store(true); }

bool compat_selftest_child(const std::string& data_root, std::string& file, std::string& error,
                           const std::function<void(int)>& progress) {
  file = data_root + fs::kSep + "BuffrX self-test report.json";
  const std::string progress_path = data_root + fs::kSep + "selftest-progress.txt";
  DeleteFileA(progress_path.c_str());
  std::wstring executable(MAX_PATH, L'\0');
  while (true) {
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length == 0) {
      error = "the self-test process could not start";
      return false;
    }
    if (length < executable.size()) {
      executable.resize(length);
      break;
    }
    if (executable.size() >= 32768) {
      executable.resize(length);
      break;
    }
    const size_t next = executable.size() * 2 < 32768 ? executable.size() * 2 : 32768;
    executable.resize(next);
  }
  std::wstring command = L"\"" + executable + L"\" --compat-selftest";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  if (g_selftest_cancelled.load()) {
    error = "the self-test was cancelled because BuffrX is closing";
    return false;
  }
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                      &process)) {
    error = "the self-test process could not start";
    return false;
  }
  CloseHandle(process.hThread);
  const ULONGLONG deadline = GetTickCount64() + 300000;
  int shown = 0;
  DWORD waited = WAIT_TIMEOUT;
  bool cancelled = false;
  while ((waited = WaitForSingleObject(process.hProcess, 250)) == WAIT_TIMEOUT && GetTickCount64() < deadline) {
    if (g_selftest_cancelled.load()) {
      cancelled = true;
      break;
    }
    int percent = 0;
    std::ifstream in(progress_path);
    if (progress && (in >> percent) && percent > shown) progress(shown = percent);
  }
  if (cancelled || (waited == WAIT_TIMEOUT && g_selftest_cancelled.load())) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 1000);
    CloseHandle(process.hProcess);
    DeleteFileA(progress_path.c_str());
    error = "the self-test was cancelled because BuffrX is closing";
    return false;
  }
  DeleteFileA(progress_path.c_str());
  if (waited == WAIT_TIMEOUT) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 1000);
    CloseHandle(process.hProcess);
    error = "the self-test took too long";
    return false;
  }
  DWORD exit_code = 0;
  GetExitCodeProcess(process.hProcess, &exit_code);
  CloseHandle(process.hProcess);
  if (exit_code != 0) {
    error = "the self-test failed (code " + std::to_string(static_cast<unsigned long>(exit_code)) + ")";
    return false;
  }
  if (GetFileAttributesA(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
    error = "the self-test report was not written";
    return false;
  }
  return true;
}

}  // namespace bx
