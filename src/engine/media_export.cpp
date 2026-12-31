// Every BX_LOG_* in this file belongs to the media log (shared/log.h).
#define BX_LOG_AREA "media"
#include "media_export.h"

#include "media_preview.h"


#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include <memory>
#include <mutex>

#include "audio_layout.h"
#include "clip_check.h"
#include "hdr_export.h"
#include "hdr_frame_convert.h"
#include "library.h"
#include "link_math.h"
#include "media.h"
#include "media_card.h"
#include "motion_blur.h"
#include "mp4_edit.h"
#include "stitch_plan.h"
#include "../shared/log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
}

namespace bx {
namespace {

// Set when a hardware video decoder opened but could not deliver a frame: the same save then runs once
// more in software instead of failing on a stream this machine's decoder happens not to take.
bool g_hardware_decode_failed = false;

// The encoder a job was using when it refused a frame, and the ones this job has given up on. Opening proves
// little: a driver may take the settings and fail on the first picture, and the next encoder then gets the job.
std::string g_encoder_failed;
std::vector<std::string> g_refused_encoders;

std::string av_text(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {0};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

struct InputFile {
  AVFormatContext* format = nullptr;
  ~InputFile() {
    if (format) avformat_close_input(&format);
  }
};

bool open_file(const std::string& path, InputFile& input, std::string& error) {
  // Without this the demuxer's own warnings ("UDTA parsing failed retrying raw" on every clip) go to
  // stderr with FFmpeg's default callback, where no log setting reaches them.
  media_install_log_callback();
  const int opened = avformat_open_input(&input.format, path.c_str(), nullptr, nullptr);
  if (opened < 0) {
    error = "the file could not be opened: " + av_text(opened);
    return false;
  }
  if (avformat_find_stream_info(input.format, nullptr) < 0) {
    error = "the file's streams could not be read";
    return false;
  }
  return true;
}

double file_duration(AVFormatContext* format) {
  return format->duration != AV_NOPTS_VALUE ? static_cast<double>(format->duration) / AV_TIME_BASE : 0.0;
}

int64_t file_bytes(const std::string& path) {
  fs::Info info;
  return fs::info(path, info) ? info.size : 0;
}

// The last write time, seconds since 1970: a cached track copy is keyed by it, because a replaced file
// keeps its path and may keep its size.
int64_t file_modified(const std::string& path) {
  fs::Info info;
  return fs::info(path, info) ? info.modified_ms / 1000 : 0;
}

// Owners for the FFmpeg objects one pipeline creates; released in reverse order by the destructor.
struct CodecContext {
  AVCodecContext* context = nullptr;
  ~CodecContext() { avcodec_free_context(&context); }
};
struct FilterGraph {
  AVFilterGraph* graph = nullptr;
  AVFilterContext* source = nullptr;
  AVFilterContext* sink = nullptr;
  ~FilterGraph() { avfilter_graph_free(&graph); }
};

bool build_graph(FilterGraph& graph, const char* source_name, const std::string& source_args, const char* sink_name,
                 const std::string& chain, std::string& error) {
  graph.graph = avfilter_graph_alloc();
  if (!graph.graph) {
    error = "out of memory";
    return false;
  }
  if (avfilter_graph_create_filter(&graph.source, avfilter_get_by_name(source_name), "in", source_args.c_str(), nullptr,
                                   graph.graph) < 0 ||
      avfilter_graph_create_filter(&graph.sink, avfilter_get_by_name(sink_name), "out", nullptr, nullptr, graph.graph) <
          0) {
    error = "the filter graph could not be created";
    return false;
  }
  AVFilterInOut* outputs = avfilter_inout_alloc();
  AVFilterInOut* inputs = avfilter_inout_alloc();
  if (!outputs || !inputs) {
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    error = "out of memory";
    return false;
  }
  outputs->name = av_strdup("in");
  inputs->name = av_strdup("out");
  if (!outputs->name || !inputs->name) {
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    error = "out of memory";
    return false;
  }
  outputs->filter_ctx = graph.source;
  outputs->pad_idx = 0;
  outputs->next = nullptr;
  inputs->filter_ctx = graph.sink;
  inputs->pad_idx = 0;
  inputs->next = nullptr;
  const int parsed = avfilter_graph_parse_ptr(graph.graph, chain.c_str(), &inputs, &outputs, nullptr);
  avfilter_inout_free(&inputs);
  avfilter_inout_free(&outputs);
  if (parsed < 0 || avfilter_graph_config(graph.graph, nullptr) < 0) {
    error = "the filter chain was refused: " + chain;
    return false;
  }
  return true;
}

bool open_decoder(AVStream* stream, CodecContext& decoder, std::string& error, bool allow_hardware = false) {
  // The graphics card's own decoder first, when the caller wants it: software AV1 (libaom, the
  // runtime's only one) decodes 1440p120 at about half real time, which is the whole cost of a save.
  // Every step may fail on a machine without the card or the driver, and each one falls through to the
  // software decoder below - that is the floor, never a failed save.
  const char* no_hardware = std::getenv("BUFFRX_NO_HW_DECODE");
  if (allow_hardware && !(no_hardware && std::strcmp(no_hardware, "1") == 0)) {
    const std::string name = hardware_decoder_name(avcodec_get_name(stream->codecpar->codec_id));
    const AVCodec* codec =
        name.empty() || media_name_refused(name) ? nullptr : avcodec_find_decoder_by_name(name.c_str());
    CodecContext attempt;
    if (codec) attempt.context = avcodec_alloc_context3(codec);
    if (attempt.context && avcodec_parameters_to_context(attempt.context, stream->codecpar) >= 0) {
      attempt.context->pkt_timebase = stream->time_base;
      AVBufferRef* device = nullptr;
      if (!media_name_refused("cuda") && av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) >= 0) {
        attempt.context->hw_device_ctx = device;  // released with the context
        if (avcodec_open2(attempt.context, codec, nullptr) >= 0) {
          decoder.context = attempt.context;
          attempt.context = nullptr;
          return true;
        }
      }
    }
    decoder.context = open_card_decoder(stream->codecpar, stream->time_base);
    if (decoder.context) return true;
  }
  const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
  decoder.context = codec ? avcodec_alloc_context3(codec) : nullptr;
  if (!decoder.context || avcodec_parameters_to_context(decoder.context, stream->codecpar) < 0) {
    error = "no decoder for the stream";
    return false;
  }
  decoder.context->pkt_timebase = stream->time_base;
  decoder.context->thread_count = 0;  // as many threads as the CPU has
  if (avcodec_open2(decoder.context, codec, nullptr) < 0) {
    error = "the decoder would not open";
    return false;
  }
  return true;
}

// The software pixels of a decoded frame: a card's frame is copied out into `software`, which the caller
// allocates once and reuses. `software`'s format says whether it was filled; anything else was already
// software and the caller keeps its own frame.
bool frame_to_software(AVFrame* frame, AVFrame* software, std::string& error) {
  av_frame_unref(software);
  if (!frame->hw_frames_ctx) return true;
  if (read_back_frame(frame, software)) return true;
  g_hardware_decode_failed = true;  // a card that was reset: the job runs again in software
  error = "the decoder's frame could not be copied out";
  return false;
}

// The pixel format the decoder delivers as software pixels: a GPU decoder delivers CUDA frames and
// names the software format it copies them out to, which is what the filter chain is fed.
AVPixelFormat decoder_software_format(AVCodecContext* context) {
  if (!context->hw_device_ctx) return context->pix_fmt;
  if (decodes_on_card(context)) {
    // Asked before the first frame, so from the stream's own format: 10-bit is copied out as P010.
    const AVPixFmtDescriptor* format = av_pix_fmt_desc_get(context->pix_fmt);
    return format && format->comp[0].depth > 8 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
  }
  return context->sw_pix_fmt != AV_PIX_FMT_NONE ? context->sw_pix_fmt : AV_PIX_FMT_NV12;
}

// The pixel format an encoder takes: NV12 (what GPU encoders want) or 4:2:0 planar (x264), whichever
// it lists first.
AVPixelFormat encoder_pixel_format(AVCodecContext* context, const AVCodec* codec) {
  const void* formats = nullptr;
  int count = 0;
  if (avcodec_get_supported_config(context, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &formats, &count) >= 0 && formats) {
    const auto* list = static_cast<const AVPixelFormat*>(formats);
    for (int i = 0; i < count; ++i) {
      if (list[i] == AV_PIX_FMT_NV12 || list[i] == AV_PIX_FMT_YUV420P) return list[i];
    }
  }
  return AV_PIX_FMT_YUV420P;
}

// The 10-bit pixel format an HDR encoder takes: P010LE for the GPU encoders, planar 10-bit otherwise.
AVPixelFormat encoder_pixel_format_10bit(AVCodecContext* context, const AVCodec* codec) {
  const void* formats = nullptr;
  int count = 0;
  if (avcodec_get_supported_config(context, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &formats, &count) >= 0 && formats) {
    const auto* list = static_cast<const AVPixelFormat*>(formats);
    for (const AVPixelFormat wanted : {AV_PIX_FMT_P010LE, AV_PIX_FMT_YUV420P10LE}) {
      for (int i = 0; i < count; ++i) {
        if (list[i] == wanted) return wanted;
      }
    }
  }
  return AV_PIX_FMT_NONE;
}

const char* hdr_export_path_name(HdrExportPath path) {
  switch (path) {
    case HdrExportPath::unchanged:
      return "unchanged";
    case HdrExportPath::keep_hdr:
      return "keep_hdr";
    case HdrExportPath::tonemap_sdr:
      return "tonemap_sdr";
  }
  return "unchanged";
}

bool job_graded(const ExportJob& job) {
  for (const ExportInput& input : job.inputs) {
    if (export_has_look(input.look)) return true;
  }
  return export_has_look(job.look);
}

HdrExportDecision decide_export_dynamic_range(const ExportJob& job) {
  std::vector<std::string> paths;
  if (!job.inputs.empty()) {
    for (const ExportInput& input : job.inputs) paths.push_back(input.input);
  } else {
    paths.push_back(job.input);
  }
  HdrExportInput input;
  input.requested = job.dynamic_range;
  input.graded = job_graded(job);
  std::string first_source_codec;
  bool have_pq = false, have_hlg = false;
  for (size_t index = 0; index < paths.size(); ++index) {
    const MediaDetails details = media_details(paths[index]);
    if (index == 0 && details.ok) first_source_codec = details.video_codec;
    if (details.ok && details.video_color.classification == VideoColorClass::pq) {
      ++input.hdr_inputs;
      have_pq = true;
    } else if (details.ok && details.video_color.classification == VideoColorClass::hlg) {
      ++input.hdr_inputs;
      have_hlg = true;
    } else {
      ++input.sdr_inputs;
    }
  }
  input.hdr_signals_differ = have_pq && have_hlg;
  std::string target_codec;
  if (!job.video_codec.empty()) {
    target_codec = job.video_codec;
  } else if (job.video_kbps > 0) {
    target_codec = "h264";  // a held share fit: video_encoder_candidates gives it H.264 only
  } else {
    // An editor re-encode or a join keeps the (first) source's codec; export_stitch follows this for keep_hdr.
    target_codec = first_source_codec;
  }
  input.force_h264 = target_codec != "hevc" && target_codec != "av1";
  return hdr_export_decide(input);
}

bool copy_hdr_side_data(AVCodecParameters* destination, const AVCodecParameters* source) {
  if (!destination || !source) return true;
  for (const AVPacketSideDataType type :
       {AV_PKT_DATA_MASTERING_DISPLAY_METADATA, AV_PKT_DATA_CONTENT_LIGHT_LEVEL}) {
    const AVPacketSideData* side =
        av_packet_side_data_get(source->coded_side_data, source->nb_coded_side_data, type);
    if (!side || !side->data || side->size == 0) continue;
    void* data = av_malloc(side->size);
    if (!data) return false;
    std::memcpy(data, side->data, side->size);
    if (!av_packet_side_data_add(&destination->coded_side_data, &destination->nb_coded_side_data,
                                 type, data, side->size, 0)) {
      av_free(data);
      return false;
    }
  }
  return true;
}

AVColorTransferCharacteristic av_transfer_for(ColorTransfer transfer) {
  return transfer == ColorTransfer::pq ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
}

// The chain `video_encoder_candidates` names: the clip's own codec first when the machine can encode
// it, then the H.264 floor. The first encoder that opens is used.
// The editor's motion blur (motion_blur.h) over every plane of a software frame, into a new frame of the same shape.
bool blur_frame(MotionBlur& blur, const AVFrame* from, AVFrame* to, double shutter) {
  const AVPixFmtDescriptor* format = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(from->format));
  constexpr uint64_t unfit = AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BITSTREAM |
                             AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_BE;
  if (!format || (format->flags & unfit) || format->nb_components > 4) return false;
  av_frame_unref(to);
  to->format = from->format;
  to->width = from->width;
  to->height = from->height;
  if (av_frame_get_buffer(to, 0) < 0 || av_frame_copy_props(to, from) < 0) return false;
  BlurPlane planes[4];
  for (int i = 0; i < format->nb_components; ++i) {
    const AVComponentDescriptor& part = format->comp[i];
    const bool chroma = i == 1 || i == 2;
    BlurPlane& plane = planes[i];
    plane.src = from->data[part.plane] + part.offset;
    plane.dst = to->data[part.plane] + part.offset;
    plane.src_stride = from->linesize[part.plane];
    plane.dst_stride = to->linesize[part.plane];
    plane.width = chroma ? AV_CEIL_RSHIFT(from->width, format->log2_chroma_w) : from->width;
    plane.height = chroma ? AV_CEIL_RSHIFT(from->height, format->log2_chroma_h) : from->height;
    plane.step = part.step;
    plane.bytes = part.depth > 8 ? 2 : 1;
    plane.shift = part.shift;
    plane.bits = part.depth;
  }
  blur.apply(planes, format->nb_components, shutter);
  return true;
}

bool open_video_encoder(int width, int height, AVRational time_base, AVRational frame_rate, int kbps, bool held,
                        const std::vector<std::string>& candidates, bool global_header, bool fragmented, HdrExportPath path,
                        ColorTransfer transfer, const AVCodecParameters* source, CodecContext& encoder, std::string& name,
                        std::string& error) {
  for (const std::string& candidate : candidates) {
    // Direct3D 12 writers have no extradata at open; a fragmented movie index written before frames would stay empty.
    if (fragmented && candidate.size() > 8 && candidate.compare(candidate.size() - 8, 8, "_d3d12va") == 0) continue;
    if (media_name_refused(candidate) || std::find(g_refused_encoders.begin(), g_refused_encoders.end(), candidate) !=
                                             g_refused_encoders.end()) {
      continue;
    }
    const AVCodec* codec = avcodec_find_encoder_by_name(candidate.c_str());
    if (!codec) continue;
    CodecContext attempt;
    attempt.context = avcodec_alloc_context3(codec);
    if (!attempt.context) continue;
    AVCodecContext* c = attempt.context;
    const bool on_card = candidate.ends_with(card_encoder_suffix());
    c->width = width;
    c->height = height;
    c->time_base = time_base;
    c->framerate = frame_rate;
    if (on_card) {
      const AVPixelFormat pixels = path == HdrExportPath::keep_hdr ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
      if (!give_card_frames(c, static_cast<int>(pixels))) continue;
    } else if (path == HdrExportPath::keep_hdr) {
      c->pix_fmt = encoder_pixel_format_10bit(c, codec);
      if (c->pix_fmt == AV_PIX_FMT_NONE) continue;
    } else {
      c->pix_fmt = encoder_pixel_format(c, codec);
    }
    c->bit_rate = static_cast<int64_t>(kbps) * 1000;
    // A share fit is a promise about the file's size: the peak is held to the average so the file
    // lands where the arithmetic said. An editor export may peak at one and a half times it.
    c->rc_max_rate = held ? c->bit_rate : c->bit_rate * 3 / 2;
    c->rc_buffer_size = static_cast<int>(std::min<int64_t>(INT32_MAX, held ? c->bit_rate : c->bit_rate * 2));
    const double fps = frame_rate.num > 0 && frame_rate.den > 0 ? av_q2d(frame_rate) : 60.0;
    c->gop_size = std::max(1, static_cast<int>(std::lround(fps * 2.0)));
    c->max_b_frames = 0;  // monotonic decode times, and every player handles it
    c->color_range = AVCOL_RANGE_MPEG;
    if (path == HdrExportPath::keep_hdr) {
      c->color_primaries = AVCOL_PRI_BT2020;
      c->color_trc = av_transfer_for(transfer);
      c->colorspace = AVCOL_SPC_BT2020_NCL;
    } else if (path == HdrExportPath::tonemap_sdr) {
      c->color_primaries = AVCOL_PRI_BT709;
      c->color_trc = AVCOL_TRC_BT709;
      c->colorspace = AVCOL_SPC_BT709;
    } else if (source) {
      // An SDR re-encode used to leave every tag unspecified, so players had to guess the matrix.
      c->color_primaries = source->color_primaries;
      c->color_trc = source->color_trc;
      c->colorspace = source->color_space;
      if (source->color_range == AVCOL_RANGE_JPEG) c->color_range = AVCOL_RANGE_JPEG;
    }
    if (global_header) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary* options = nullptr;
    // Each vendor's own speed knob, matched by suffix so AV1 and HEVC get the same ones as H.264.
    const bool nvenc = candidate.size() > 6 && candidate.compare(candidate.size() - 6, 6, "_nvenc") == 0;
    const bool amf = candidate.size() > 4 && candidate.compare(candidate.size() - 4, 4, "_amf") == 0;
    const bool mf = candidate.size() > 3 && candidate.compare(candidate.size() - 3, 3, "_mf") == 0;
    if (nvenc) {
      av_dict_set(&options, "preset", "p5", 0);
      av_dict_set(&options, "rc", "vbr", 0);
    } else if (candidate == "libx264") {
      av_dict_set(&options, "preset", "veryfast", 0);
    } else if (candidate == "libsvtav1") {
      // It takes a peak only with a constant-quality target, so the average is the whole promise here. Three
      // threads' worth of pictures in flight: left alone it holds 3.4 GB at 1440p.
      c->rc_max_rate = 0;
      c->rc_buffer_size = 0;
      av_dict_set(&options, "preset", "11", 0);
      av_dict_set(&options, "svtav1-params", "lp=3", 0);
    } else if (mf) {
      // Media Foundation picks its software encoder unless hardware is forced.
      av_dict_set(&options, "hw_encoding", "1", 0);
      av_dict_set(&options, "rate_control", "pc_vbr", 0);
    } else if (amf) {
      av_dict_set(&options, "quality", "balanced", 0);
    }
    if (path == HdrExportPath::keep_hdr && codec->id == AV_CODEC_ID_HEVC) {
      av_dict_set(&options, "profile", "main10", 0);
    }
    const int opened = avcodec_open2(c, codec, &options);
    av_dict_free(&options);
    if (opened < 0 || !encoder_is_usable(c)) continue;
    encoder.context = attempt.context;
    attempt.context = nullptr;
    name = candidate;
    return true;
  }
  error = "no encoder for this clip would open on this machine";
  return false;
}

// One audio track through decode -> volume -> AAC.
struct AudioPipe {
  int input_index = -1;
  double volume = 1.0;
  CodecContext decoder;
  CodecContext encoder;
  FilterGraph graph;
  AVStream* output = nullptr;
  bool done = false;
};

bool write_packet(AVFormatContext* output, AVPacket* packet, AVRational from, AVStream* stream, std::string& error) {
  av_packet_rescale_ts(packet, from, stream->time_base);
  packet->stream_index = stream->index;
  packet->pos = -1;
  const int written = av_interleaved_write_frame(output, packet);
  if (written < 0) {
    error = "writing stopped: " + av_text(written);
    return false;
  }
  return true;
}

// Sends one frame (or nullptr to flush) to an encoder and writes every packet it gives back.
bool encode_frame(AVCodecContext* encoder, AVFrame* frame, AVFormatContext* output, AVStream* stream, AVPacket* packet,
                  std::string& error) {
  // A probe, not a setting: BUFFRX_TEST_FAIL_ENCODER="h264_d3d12va" makes that video encoder fail on its first frame.
  if (frame && encoder->codec_type == AVMEDIA_TYPE_VIDEO) {
    const char* list = std::getenv("BUFFRX_TEST_FAIL_ENCODER");
    if (list && encoder->codec && encoder->codec->name && name_is_refused(list, encoder->codec->name)) {
      g_encoder_failed = encoder->codec->name;
      error = "refused by BUFFRX_TEST_FAIL_ENCODER";
      return false;
    }
  }
  AVFrame* on_card = nullptr;
  if (frame && encoder->hw_frames_ctx) {
    on_card = av_frame_alloc();
    if (!on_card || av_hwframe_get_buffer(encoder->hw_frames_ctx, on_card, 0) < 0 ||
        av_hwframe_transfer_data(on_card, frame, 0) < 0 || av_frame_copy_props(on_card, frame) < 0) {
      av_frame_free(&on_card);
      if (encoder->codec_type == AVMEDIA_TYPE_VIDEO) g_encoder_failed = encoder->codec->name;
      error = "the picture could not be given to the graphics card";
      return false;
    }
  }
  const int sent = avcodec_send_frame(encoder, on_card ? on_card : frame);
  av_frame_free(&on_card);
  if (sent < 0 && frame) {
    if (encoder->codec_type == AVMEDIA_TYPE_VIDEO) g_encoder_failed = encoder->codec->name;
    error = "the encoder refused a frame";
    return false;
  }
  while (true) {
    const int received = avcodec_receive_packet(encoder, packet);
    if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
    if (received < 0) {
      if (encoder->codec_type == AVMEDIA_TYPE_VIDEO) g_encoder_failed = encoder->codec->name;
      error = "the encoder failed: " + av_text(received);
      return false;
    }
    if (!write_packet(output, packet, encoder->time_base, stream, error)) return false;
  }
}

// Pulls whatever the filter graph has ready and encodes it. For a re-encoded video, `video_timing`
// corrects the retime filter's unscaled frame durations once; audio passes nullptr.
bool drain_filter(FilterGraph& graph, AVCodecContext* encoder, AVFormatContext* output, AVStream* stream,
                  AVFrame* filtered, AVPacket* packet, std::string& error,
                  const ExportVideoTiming* video_timing = nullptr) {
  while (true) {
    const int got = av_buffersink_get_frame(graph.sink, filtered);
    if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) return true;
    if (got < 0) {
      error = "the filter graph failed";
      return false;
    }
    filtered->pict_type = AV_PICTURE_TYPE_NONE;
    if (video_timing) filtered->duration = export_frame_duration_ticks(filtered->duration, *video_timing);
    const bool ok = encode_frame(encoder, filtered, output, stream, packet, error);
    av_frame_unref(filtered);
    if (!ok) return false;
  }
}

// A recomputed mix (audio_layout.h: AudioMixPlan::recompute): the sources BuffrX recorded separately,
// summed through their edited levels, so a player that reads only the first audio track hears exactly
// the mix the editor shows. Every source is resampled to one format before the sum, and each keeps its
// own timestamps, so amix aligns them the way the recorder did.
struct MixPipe {
  std::vector<int> inputs;   // input stream indexes, in track order
  std::vector<double> gains;     // gain the filter chain applies
  std::vector<std::unique_ptr<CodecContext>> decoders;
  std::vector<int> rates;    // each decoder's own sample rate, its buffer's time base
  std::vector<int64_t> next_pts;  // the sample this source continues at, so a join never overlaps
  std::vector<AVFilterContext*> sources;
  std::vector<bool> done;
  FilterGraph graph;
  CodecContext encoder;
  AVStream* output = nullptr;
};

AVFilterContext* add_filter(FilterGraph& graph, const char* name, const std::string& instance, const char* args) {
  AVFilterContext* context = nullptr;
  if (avfilter_graph_create_filter(&context, avfilter_get_by_name(name), instance.c_str(), args, nullptr, graph.graph) < 0) {
    return nullptr;
  }
  return context;
}

// `chain` is parsed on the graph so a speed change can be several atempo stages: it takes one unlabelled
// input and one output, which are linked to the source and to the mix's own input.
bool link_chain(FilterGraph& graph, AVFilterContext* from, AVFilterContext* to, int to_pad, const std::string& chain,
                std::string& error) {
  AVFilterInOut* chain_in = nullptr;
  AVFilterInOut* chain_out = nullptr;
  if (avfilter_graph_parse2(graph.graph, chain.c_str(), &chain_in, &chain_out) < 0 || !chain_in || !chain_out) {
    avfilter_inout_free(&chain_in);
    avfilter_inout_free(&chain_out);
    error = "the mix chain was refused: " + chain;
    return false;
  }
  const int linked_in = avfilter_link(from, 0, chain_in->filter_ctx, chain_in->pad_idx);
  const int linked_out = avfilter_link(chain_out->filter_ctx, chain_out->pad_idx, to, to_pad);
  avfilter_inout_free(&chain_in);
  avfilter_inout_free(&chain_out);
  if (linked_in < 0 || linked_out < 0) {
    error = "the mix chain could not be linked: " + chain;
    return false;
  }
  return true;
}

bool build_mix_graph(MixPipe& pipe, int rate, const char* layout_out, double speed, const std::string& fade,
                     std::string& error) {
  pipe.graph.graph = avfilter_graph_alloc();
  if (!pipe.graph.graph) {
    error = "out of memory";
    return false;
  }
  const std::string mix_args = "inputs=" + std::to_string(pipe.inputs.size()) + ":normalize=0:duration=longest";
  AVFilterContext* mix = add_filter(pipe.graph, "amix", "mix", mix_args.c_str());
  if (!mix) {
    error = "the mix could not be built";
    return false;
  }
  for (size_t i = 0; i < pipe.inputs.size(); ++i) {
    AVCodecContext* decoder = pipe.decoders[i]->context;
    char layout_in[128] = {0};
    if (av_channel_layout_describe(&decoder->ch_layout, layout_in, sizeof(layout_in)) < 0) {
      AVChannelLayout fallback = {};
      av_channel_layout_default(&fallback, std::max(1, decoder->ch_layout.nb_channels));
      av_channel_layout_describe(&fallback, layout_in, sizeof(layout_in));
      av_channel_layout_uninit(&fallback);
    }
    char args[320];
    std::snprintf(args, sizeof(args), "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s", pipe.rates[i],
                  pipe.rates[i], av_get_sample_fmt_name(decoder->sample_fmt), layout_in);
    AVFilterContext* source = add_filter(pipe.graph, "abuffer", "in" + std::to_string(i), args);
    if (!source) {
      error = "the mix could not be built";
      return false;
    }
    char format[160];
    std::snprintf(format, sizeof(format), "aformat=sample_fmts=fltp:sample_rates=%d:channel_layouts=%s", rate, layout_out);
    std::string chain = format;
    const std::string tempo = atempo_chain(speed);
    // atempo works on packed samples and hands them on packed: the encoder and the mix want planar, so the
    // format is set again after it. Without this the AAC encoder was given a frame with no second plane and
    // the export process died on the first mixed frame of any sped-up edit that rebuilt its mix.
    if (!tempo.empty()) chain += "," + tempo.substr(0, tempo.size() - 1) + "," + format;
    char volume[64];
    std::snprintf(volume, sizeof(volume), ",volume=%.4f", pipe.gains[i]);
    chain += volume;
    if (!link_chain(pipe.graph, source, mix, static_cast<int>(i), chain, error)) return false;
    pipe.sources.push_back(source);
  }
  pipe.graph.sink = add_filter(pipe.graph, "abuffersink", "out", nullptr);
  if (!pipe.graph.sink) {
    error = "the mix could not be built";
    return false;
  }
  if (!fade.empty()) {
    char format[160];
    std::snprintf(format, sizeof(format), "aformat=sample_fmts=fltp:sample_rates=%d:channel_layouts=%s", rate, layout_out);
    if (!link_chain(pipe.graph, mix, pipe.graph.sink, 0, fade + format, error)) return false;
  } else if (avfilter_link(mix, 0, pipe.graph.sink, 0) < 0) {
    error = "the mix could not be built";
    return false;
  }
  if (avfilter_graph_config(pipe.graph.graph, nullptr) < 0) {
    error = "the mix was refused";
    return false;
  }
  av_buffersink_set_frame_size(pipe.graph.sink, static_cast<unsigned>(pipe.encoder.context->frame_size > 0
                                                                         ? pipe.encoder.context->frame_size
                                                                         : 1024));
  pipe.done.assign(pipe.inputs.size(), false);
  return true;
}

bool open_aac_encoder(CodecContext& encoder, int rate, int channels, int kbps, bool global_header, std::string& error) {
  const AVCodec* aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
  encoder.context = aac ? avcodec_alloc_context3(aac) : nullptr;
  if (!encoder.context) {
    error = "no AAC encoder";
    return false;
  }
  AVCodecContext* e = encoder.context;
  e->sample_rate = rate;
  e->sample_fmt = AV_SAMPLE_FMT_FLTP;
  av_channel_layout_default(&e->ch_layout, std::max(1, channels));
  e->bit_rate = kbps > 0 ? static_cast<int64_t>(kbps) * 1000 : 160000;
  e->time_base = AVRational{1, rate};
  if (global_header) e->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  if (avcodec_open2(e, aac, nullptr) < 0) {
    error = "the AAC encoder would not open";
    return false;
  }
  return true;
}

// The sidecar a finished export carries (audio_layout.h): the labels of the file it was written from,
// rewritten beside the output, or removed when the output has none. Never a stale label on a new file.
void sync_export_layout(const std::string& output, const AudioLayout& layout) {
  if (layout.buffrx && layout.tracks.size() > 1) {
    if (!write_audio_layout(output, layout)) {
      BX_LOG_WARN("the audio track labels for %s were not written", output.c_str());
    }
    return;
  }
  remove_audio_layout(output);
}

// How long one picture lasts, from the stream's own frame rate.
double frame_length(AVFormatContext* format, int video) {
  if (video < 0) return 0.0;
  const AVRational rate = av_guess_frame_rate(format, format->streams[video], nullptr);
  return rate.num > 0 && rate.den > 0 ? av_q2d(av_inv_q(rate)) : 0.0;
}

// The keyframe a stream copy would begin on: the last one at or before `start`, -1 when none is found.
double keyframe_before(AVFormatContext* format, int video, double start) {
  if (video < 0 || start <= 0.001) return 0.0;
  AVStream* stream = format->streams[video];
  const int64_t target = std::llround(start / av_q2d(stream->time_base));
  if (av_seek_frame(format, video, target, AVSEEK_FLAG_BACKWARD) < 0) return -1.0;
  AVPacket* packet = av_packet_alloc();
  double keyframe = -1.0;
  for (int read = 0; packet && read < 4096 && av_read_frame(format, packet) >= 0; ++read) {
    const bool is_video = packet->stream_index == video;
    const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
    if (is_video && stamp != AV_NOPTS_VALUE && (packet->flags & AV_PKT_FLAG_KEY)) {
      keyframe = stamp * av_q2d(stream->time_base);
    }
    av_packet_unref(packet);
    if (is_video) break;
  }
  av_packet_free(&packet);
  return keyframe;
}

}  // namespace

MediaDetails media_details(const std::string& path) {
  MediaDetails details;
  constexpr std::chrono::seconds kDetailsWait{8};
  // Hold the recursive media gate for the whole probe, including InputFile's close. Nested export
  // work already holding the gate re-enters it; another caller waits at most the interactive deadline.
  std::unique_lock<std::recursive_timed_mutex> lock(media_lock(), std::defer_lock);
  if (!lock.try_lock_for(kDetailsWait)) {
    details.reason = "the media work is busy; try again in a moment";
    return details;
  }
  InputFile input;
  if (!open_file(path, input, details.reason)) return details;
  details.duration = file_duration(input.format);
  details.bytes = file_bytes(path);
  // The same best-stream choice as media_probe, with attached cover art never treated as the primary video.
  int video = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video >= 0 && (input.format->streams[video]->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
    video = -1;
    for (unsigned i = 0; i < input.format->nb_streams; ++i) {
      AVStream* candidate = input.format->streams[i];
      if (candidate->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
          (candidate->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0) {
        video = static_cast<int>(i);
        break;
      }
    }
  }
  if (video >= 0) {
    AVStream* stream = input.format->streams[video];
    const AVCodecParameters* parameters = stream->codecpar;
    details.width = parameters->width;
    details.height = parameters->height;
    const AVRational sar = parameters->sample_aspect_ratio;
    details.sample_aspect_ratio = sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0;
    const AVRational rate = av_guess_frame_rate(input.format, stream, nullptr);
    details.fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0.0;
    const AVCodecDescriptor* descriptor = avcodec_descriptor_get(parameters->codec_id);
    details.video_codec = descriptor ? descriptor->name : "unknown";
    // Stream tags from codecpar/pixel descriptors; any facts the demuxer's probe already read from
    // a decoded frame are included there. An ordinary query decodes no extra frame.
    details.video_color = media_color_from_codecpar(parameters);
    details.video_kbps = static_cast<int>(parameters->bit_rate / 1000);
  }
  int64_t audio_bits = 0;
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    AVStream* stream = input.format->streams[i];
    const AVCodecParameters* parameters = stream->codecpar;
    if (parameters->codec_type != AVMEDIA_TYPE_AUDIO) continue;
    MediaTrack track;
    track.index = static_cast<int>(i);
    track.channels = parameters->ch_layout.nb_channels;
    track.sample_rate = parameters->sample_rate;
    const AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0);
    if (title && title->value) track.title = title->value;
    details.audio.push_back(track);
    audio_bits += parameters->bit_rate > 0 ? parameters->bit_rate : 160000;
  }
  if (details.width == 0) {
    details.reason = "the file has no video";
    return details;
  }
  details.modified = file_modified(path);
  // The tracks' labels and whether track 1 is a mix this editor may rebuild come from the file's own
  // sidecar, never from the current capture settings (audio_layout.h). A file without one keeps generic
  // labels and no aggregate.
  details.layout = read_audio_layout(path, static_cast<int>(details.audio.size()));
  for (size_t i = 0; i < details.audio.size() && i < details.layout.tracks.size(); ++i) {
    details.audio[i].role = details.layout.tracks[i].role;
    details.audio[i].sources = details.layout.tracks[i].sources;
    if (!details.layout.tracks[i].title.empty()) details.audio[i].title = details.layout.tracks[i].title;
  }
  // Matroska rarely records a per-stream rate; the container's average less the audio is close.
  if (details.video_kbps <= 0 && details.duration > 0.0) {
    const double total = static_cast<double>(details.bytes) * 8.0 / details.duration;
    details.video_kbps = static_cast<int>(std::max(0.0, total - static_cast<double>(audio_bits)) / 1000.0);
  }
  details.ok = true;
  return details;
}

SequenceReport media_sequence_report(const std::string& path, double decode_seconds) {
  SequenceReport report;
  InputFile input;
  if (!open_file(path, input, report.reason)) return report;
  const int video = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0) {
    report.reason = "the file has no video";
    return report;
  }
  AVStream* stream = input.format->streams[video];
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    if (static_cast<int>(i) != video) input.format->streams[i]->discard = AVDISCARD_ALL;
  }
  CodecContext decoder;
  if (!open_decoder(stream, decoder, report.reason)) return report;
  const bool fix = video_packets_need_fixing(stream->codecpar);
  report.delta_histogram.assign(9, 0);
  AVPacket* packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  int64_t previous = -1, first = -1, last = -1;
  double first_time = -1.0, last_time = 0.0;
  int run = 0;
  bool done = false;
  auto take = [&]() {
    while (avcodec_receive_frame(decoder.context, frame) >= 0) {
      const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
      const double at = stamp != AV_NOPTS_VALUE ? static_cast<double>(stamp) * av_q2d(stream->time_base) : 0.0;
      if (first_time < 0.0) first_time = at;
      if (at - first_time > decode_seconds) {
        done = true;
        av_frame_unref(frame);
        return;
      }
      ++report.decoded;
      const AVPixFmtDescriptor* description = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
      const bool wide = description && description->comp[0].depth > 8;
      const int height = frame->height;
      const int cell = std::max(4, height / 36), margin = std::max(2, height / 180), pitch = cell + std::max(1, height / 360);
      int64_t value = 0;
      int guard = 0;
      for (int bit = 0; bit < 32; ++bit) {
        const int px = margin + bit * pitch + cell / 2, py = margin + cell / 2;
        const uint8_t* row = frame->data[0] + static_cast<ptrdiff_t>(py) * frame->linesize[0];
        const int luma = wide ? (reinterpret_cast<const uint16_t*>(row)[px] >> (description->comp[0].depth - 8)) : row[px];
        const int set = luma > 126 ? 1 : 0;
        if (bit < 28) value |= static_cast<int64_t>(set) << bit;
        else guard |= set << (bit - 28);
      }
      if (getenv("BUFFRX_SEQUENCE_VERBOSE")) std::fprintf(stderr, "t=%.4f value=%lld guard=%x\n", at, static_cast<long long>(value), guard);
      av_frame_unref(frame);
      if (guard != 0xA) {
        ++report.unreadable;
        continue;
      }
      if (first < 0) first = value;
      last = value;
      last_time = at;
      if (previous >= 0) {
        const int64_t delta = value - previous;
        if (delta < 0) {
          ++report.backwards;
        } else {
          const size_t bucket = static_cast<size_t>(std::min<int64_t>(delta, 8));
          ++report.delta_histogram[bucket];
          if (delta == 0) {
            ++report.repeats;
            report.worst_stall_frames = std::max(report.worst_stall_frames, ++run);
          } else {
            run = 0;
          }
        }
      }
      previous = value;
    }
  };
  while (!done && av_read_frame(input.format, packet) >= 0) {
    if (packet->stream_index == video && send_video_packet(decoder.context, packet, fix) >= 0) take();
    av_packet_unref(packet);
  }
  if (!done) {
    avcodec_send_packet(decoder.context, nullptr);
    take();
  }
  av_frame_free(&frame);
  av_packet_free(&packet);
  const int readable = report.decoded - report.unreadable;
  if (readable < 3 || first < 0) {
    report.reason = "the probe window was not visible in the recording";
    return report;
  }
  const double span = last_time - first_time;
  if (span > 0.0) {
    report.source_per_second = static_cast<double>(last - first) / span;
    report.recorded_fps = static_cast<double>(readable - 1) / span;
  }
  report.ok = true;
  return report;
}

FrameReport media_frame_report(const std::string& path, double decode_seconds) {
  FrameReport report;
  InputFile input;
  if (!open_file(path, input, report.reason)) return report;
  const int video = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0) {
    report.reason = "the file has no video";
    return report;
  }
  AVStream* stream = input.format->streams[video];
  report.duration = file_duration(input.format);
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    if (static_cast<int>(i) != video) input.format->streams[i]->discard = AVDISCARD_ALL;
  }

  // Pass one: every video packet's presentation time.
  std::vector<double> times;
  AVPacket* packet = av_packet_alloc();
  while (av_read_frame(input.format, packet) >= 0) {
    if (packet->stream_index == video) {
      const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
      if (stamp != AV_NOPTS_VALUE) times.push_back(static_cast<double>(stamp) * av_q2d(stream->time_base));
    }
    av_packet_unref(packet);
  }
  std::sort(times.begin(), times.end());
  report.packets = static_cast<int>(times.size());
  if (times.size() < 3) {
    av_packet_free(&packet);
    report.reason = "too few frames to measure";
    return report;
  }
  std::vector<double> deltas;
  for (size_t i = 1; i < times.size(); ++i) deltas.push_back(times[i] - times[i - 1]);
  std::vector<double> sorted = deltas;
  std::sort(sorted.begin(), sorted.end());
  const double nominal = sorted[sorted.size() / 2];
  report.nominal_fps = nominal > 0.0 ? 1.0 / nominal : 0.0;
  const double span = times.back() - times.front();
  report.average_fps = span > 0.0 ? static_cast<double>(times.size() - 1) / span : 0.0;
  std::vector<double> gaps;
  for (double delta : deltas) {
    if (nominal > 0.0 && delta > nominal * 1.5) {
      ++report.gaps;
      report.gap_seconds_total += delta - nominal;
      gaps.push_back(delta * 1000.0);
    }
  }
  std::sort(gaps.rbegin(), gaps.rend());
  for (size_t i = 0; i < gaps.size() && i < 5; ++i) report.worst_gaps_ms.push_back(gaps[i]);
  const int seconds = static_cast<int>(span);
  if (seconds >= 2) {
    std::vector<int> per_second(static_cast<size_t>(seconds), 0);
    for (double t : times) {
      const int at = static_cast<int>(t - times.front());
      if (at >= 0 && at < seconds) ++per_second[static_cast<size_t>(at)];
    }
    report.frames_per_second_min = *std::min_element(per_second.begin(), per_second.end());
  }

  // Pass two: decode the start and compare each frame with the one before it.
  CodecContext decoder;
  std::string decoder_error;
  const bool fix = video_packets_need_fixing(stream->codecpar);
  if (decode_seconds > 0.0 && open_decoder(stream, decoder, decoder_error)) {
    av_seek_frame(input.format, video, 0, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(decoder.context);
    AVFrame* frame = av_frame_alloc();
    constexpr int kGridX = 96, kGridY = 54;
    std::vector<uint8_t> previous, current(static_cast<size_t>(kGridX) * kGridY);
    bool have_previous = false;
    int run = 1;
    double first_time = -1.0;
    bool done = false;
    auto take = [&]() {
      while (avcodec_receive_frame(decoder.context, frame) >= 0) {
        const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
        const double at = stamp != AV_NOPTS_VALUE ? static_cast<double>(stamp) * av_q2d(stream->time_base) : 0.0;
        if (first_time < 0.0) first_time = at;
        if (at - first_time > decode_seconds) {
          done = true;
          av_frame_unref(frame);
          return;
        }
        const AVPixFmtDescriptor* description = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
        const bool wide = description && description->comp[0].depth > 8;
        for (int y = 0; y < kGridY; ++y) {
          for (int x = 0; x < kGridX; ++x) {
            const int px = x * frame->width / kGridX, py = y * frame->height / kGridY;
            const uint8_t* row = frame->data[0] + static_cast<ptrdiff_t>(py) * frame->linesize[0];
            const int value = wide ? (reinterpret_cast<const uint16_t*>(row)[px] >> (description->comp[0].depth - 8)) : row[px];
            current[static_cast<size_t>(y) * kGridX + x] = static_cast<uint8_t>(value);
          }
        }
        ++report.decoded;
        if (have_previous) {
          long difference = 0;
          for (size_t i = 0; i < current.size(); ++i) difference += std::abs(static_cast<int>(current[i]) - static_cast<int>(previous[i]));
          const double mean = static_cast<double>(difference) / static_cast<double>(current.size());
          if (mean < 0.25) {
            ++report.repeats;
            ++run;
          } else {
            if (run > 1) {
              if (report.repeat_runs.size() < static_cast<size_t>(run)) report.repeat_runs.resize(static_cast<size_t>(run), 0);
              ++report.repeat_runs[static_cast<size_t>(run - 1)];
            }
            run = 1;
          }
        }
        previous = current;
        have_previous = true;
        av_frame_unref(frame);
      }
    };
    while (!done && av_read_frame(input.format, packet) >= 0) {
      if (packet->stream_index == video && send_video_packet(decoder.context, packet, fix) >= 0) take();
      av_packet_unref(packet);
    }
    if (!done) {
      avcodec_send_packet(decoder.context, nullptr);
      take();
    }
    av_frame_free(&frame);
  }
  av_packet_free(&packet);
  report.ok = true;
  return report;
}

bool media_audio_track(const std::string& path, int track, const std::string& out, std::string& error) {
  std::error_code fs_error;
  const auto source = std::filesystem::u8path(path);
  const auto target = std::filesystem::u8path(out);
  if (std::filesystem::exists(target, fs_error) &&
      std::filesystem::last_write_time(target, fs_error) >= std::filesystem::last_write_time(source, fs_error) && !fs_error) {
    return true;
  }
  InputFile input;
  if (!open_file(path, input, error)) return false;
  int stream_index = -1;
  for (unsigned i = 0, seen = 0; i < input.format->nb_streams; ++i) {
    if (input.format->streams[i]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
    if (static_cast<int>(seen++) == track) stream_index = static_cast<int>(i);
  }
  if (stream_index < 0) {
    error = "the file has no audio track " + std::to_string(track + 1);
    return false;
  }
  // The demuxer skips what the copy never takes (picture, other tracks): a long recording is read much faster.
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    if (static_cast<int>(i) != stream_index) input.format->streams[i]->discard = AVDISCARD_ALL;
  }
  AVStream* in = input.format->streams[stream_index];
  std::filesystem::create_directories(target.parent_path(), fs_error);
  const std::string part = out + ".part";
  AVFormatContext* output = nullptr;
  if (avformat_alloc_output_context2(&output, nullptr, "mp4", part.c_str()) < 0 || !output) {
    error = "the audio file could not be made";
    return false;
  }
  struct Owner {
    AVFormatContext* output;
    ~Owner() {
      if (output->pb) avio_closep(&output->pb);
      avformat_free_context(output);
    }
  } owner{output};
  AVStream* copy = avformat_new_stream(output, nullptr);
  if (!copy || avcodec_parameters_copy(copy->codecpar, in->codecpar) < 0) {
    error = "out of memory";
    return false;
  }
  copy->codecpar->codec_tag = 0;
  copy->time_base = in->time_base;
  if (avio_open(&output->pb, part.c_str(), AVIO_FLAG_WRITE) < 0 || avformat_write_header(output, nullptr) < 0) {
    error = "the audio file could not be written";
    return false;
  }
  // The clip's time zero: the earliest start of any stream, which is what the video element calls 0.
  const int64_t origin = input.format->start_time != AV_NOPTS_VALUE
                             ? av_rescale_q(input.format->start_time, AV_TIME_BASE_Q, in->time_base)
                             : 0;
  AVPacket* packet = av_packet_alloc();
  bool ok = packet != nullptr;
  while (ok && av_read_frame(input.format, packet) >= 0) {
    if (packet->stream_index == stream_index) {
      if (packet->pts != AV_NOPTS_VALUE) packet->pts -= origin;
      if (packet->dts != AV_NOPTS_VALUE) packet->dts -= origin;
      av_packet_rescale_ts(packet, in->time_base, copy->time_base);
      packet->stream_index = 0;
      packet->pos = -1;
      ok = av_interleaved_write_frame(output, packet) >= 0;
    }
    av_packet_unref(packet);
  }
  av_packet_free(&packet);
  if (!ok || av_write_trailer(output) < 0) {
    error = "the audio file could not be written";
    avio_closep(&output->pb);
    fs::remove_file(part);
    return false;
  }
  avio_closep(&output->pb);
  if (!fs::move_file(part, out, fs::Move::replace)) {
    fs::remove_file(part);
    error = "the audio file could not be saved";
    return false;
  }
  // The folder is a cache: a copy nobody opened for a week goes, so it never grows without end. A `.part` a killed
  // copy left goes after an hour; a younger one may belong to a copy still being written beside this one.
  const auto now = std::filesystem::file_time_type::clock::now();
  const auto week_ago = now - std::chrono::hours(24 * 7), hour_ago = now - std::chrono::hours(1);
  for (const auto& entry : std::filesystem::directory_iterator(target.parent_path(), fs_error)) {
    std::error_code entry_error;
    const bool copy_file = entry.path().extension() == ".m4a";
    const bool part_file = entry.path().extension() == ".part" && entry.path().stem().extension() == ".m4a";
    if ((copy_file || part_file) && entry.last_write_time(entry_error) < (copy_file ? week_ago : hour_ago) && !entry_error) {
      std::filesystem::remove(entry.path(), entry_error);
    }
  }
  return true;
}

bool media_peaks(const std::string& path, int buckets, std::vector<std::vector<float>>& tracks,
                 std::string& error, std::vector<bool>* decoded, bool normalize) {
  tracks.clear();
  if (decoded) decoded->clear();
  buckets = std::clamp(buckets, 16, 4000);
  InputFile input;
  if (!open_file(path, input, error)) return false;
  const double duration = file_duration(input.format);
  if (duration <= 0.0) {
    error = "the file has no duration";
    return false;
  }
  std::vector<int> stream_track(input.format->nb_streams, -1);
  // One lane per audio stream, in stream order, even when its decoder will not open: a silently failed
  // lane must not shift every lane after it away from the track it belongs to.
  std::vector<std::unique_ptr<CodecContext>> decoders;
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    AVStream* stream = input.format->streams[i];
    if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
      stream->discard = AVDISCARD_ALL;  // the waveform never needs a video frame
      continue;
    }
    const int lane = static_cast<int>(tracks.size());
    stream_track[i] = lane;
    tracks.emplace_back(static_cast<size_t>(buckets), 0.0f);
    auto decoder = std::make_unique<CodecContext>();
    std::string decoder_error;
    const bool opened = open_decoder(stream, *decoder, decoder_error);
    decoders.push_back(opened ? std::move(decoder) : nullptr);
    if (decoded) decoded->push_back(opened);
  }
  AVPacket* packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  auto take = [&](int track, AVStream* stream) {
    if (track < 0 || !decoders[static_cast<size_t>(track)]) return;
    AVCodecContext* decoder = decoders[static_cast<size_t>(track)]->context;
    while (avcodec_receive_frame(decoder, frame) >= 0) {
      const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
      const double start = stamp != AV_NOPTS_VALUE ? stamp * av_q2d(stream->time_base) : 0.0;
      const int channels = std::max(1, frame->ch_layout.nb_channels);
      const AVSampleFormat format = static_cast<AVSampleFormat>(frame->format);
      const bool planar = av_sample_fmt_is_planar(format) != 0;
      for (int s = 0; s < frame->nb_samples; ++s) {
        float peak = 0.0f;
        for (int c = 0; c < channels; ++c) {
          const int plane = planar ? c : 0;
          const int at = planar ? s : s * channels + c;
          float value = 0.0f;
          switch (av_get_packed_sample_fmt(format)) {
            case AV_SAMPLE_FMT_FLT: value = reinterpret_cast<const float*>(frame->extended_data[plane])[at]; break;
            case AV_SAMPLE_FMT_S16: value = reinterpret_cast<const int16_t*>(frame->extended_data[plane])[at] / 32768.0f; break;
            case AV_SAMPLE_FMT_S32: value = static_cast<float>(reinterpret_cast<const int32_t*>(frame->extended_data[plane])[at] / 2147483648.0); break;
            case AV_SAMPLE_FMT_DBL: value = static_cast<float>(reinterpret_cast<const double*>(frame->extended_data[plane])[at]); break;
            default: break;
          }
          peak = std::max(peak, std::fabs(value));
        }
        const double t = start + static_cast<double>(s) / std::max(1, frame->sample_rate);
        const int bucket = std::clamp(static_cast<int>(t / duration * buckets), 0, buckets - 1);
        float& slot = tracks[static_cast<size_t>(track)][static_cast<size_t>(bucket)];
        slot = std::max(slot, peak);
      }
      av_frame_unref(frame);
    }
  };
  while (av_read_frame(input.format, packet) >= 0) {
    const int track = stream_track[static_cast<size_t>(packet->stream_index)];
    if (track >= 0 && decoders[static_cast<size_t>(track)] &&
        avcodec_send_packet(decoders[static_cast<size_t>(track)]->context, packet) >= 0) {
      take(track, input.format->streams[packet->stream_index]);
    }
    av_packet_unref(packet);
  }
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    const int track = stream_track[i];
    if (track < 0 || !decoders[static_cast<size_t>(track)]) continue;
    avcodec_send_packet(decoders[static_cast<size_t>(track)]->context, nullptr);
    take(track, input.format->streams[i]);
  }
  av_frame_free(&frame);
  av_packet_free(&packet);
  // Each lane normalised to its own loudest point, so a quiet microphone track still reads. The editor
  // asks for unnormalised lanes instead: normalising here threw away the level difference it draws.
  if (normalize) {
    for (std::vector<float>& lane : tracks) {
      const float loudest = *std::max_element(lane.begin(), lane.end());
      if (loudest > 0.0f) {
        for (float& value : lane) value /= loudest;
      }
    }
  }
  return true;
}

// Puts the verified export in place. "Replace original" never overwrites in one step: the original is
// renamed aside first, so a failure at any point leaves one of the two files whole, and the aside file
// goes to the Recycle Bin rather than being deleted.
bool put_export_in_place(const ExportJob& job, const std::string& part, std::string& error) {
  const bool replacing = job.replace_original && fs::exists(job.output);
  std::string aside = job.output + ".old-" + std::to_string(process_id());
  for (int n = 1; fs::exists(aside) && n < 100; ++n) {
    aside = job.output + ".old-" + std::to_string(process_id()) + "-" + std::to_string(n);
  }
  if (fs::exists(aside)) {
    fs::remove_file(part);
    error = "the original could not be set aside; it was left as it was";
    return false;
  }
  if (replacing && !fs::move_file(job.output, aside, fs::Move::replace)) {
    fs::remove_file(part);
    error = "the original could not be set aside; it was left as it was";
    return false;
  }
  const fs::Move how = job.fail_if_exists && !replacing ? fs::Move::keep : fs::Move::replace;
  if (!fs::move_file(part, job.output, how)) {
    const bool name_taken = fs::error_is_exists(fs::last_error());
    const bool restore_failed =
        replacing && !fs::move_file(aside, job.output, fs::Move::replace);
    fs::remove_file(part);
    if (restore_failed) {
      const size_t slash = aside.find_last_of("\\/");
      const std::string aside_name = slash == std::string::npos ? aside : aside.substr(slash + 1);
      error = "the export could not be put in place; the original is kept as \"" + aside_name + "\" in the same folder";
    } else {
      error = job.fail_if_exists && name_taken
                  ? "a file with that name appeared while saving; save again to choose another name"
                  : "the export could not be put in place; the original was left as it was";
    }
    return false;
  }
  library_forget_cached_images(job.output);
  if (replacing) library_trash(aside);  // a refusal leaves the old file beside the clip, never lost
  return true;
}

std::filesystem::path utf8_path(const std::string& text) {
  return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

// The colour table and title picture one export's filters read, removed when it ends.
struct LookFiles {
  std::string cube, title;
  bool write(const std::string& path, const std::string& bytes, std::string& kept) {
    FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) return false;
    const bool whole = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    std::fclose(file);
    kept = path;
    return whole;
  }
  ~LookFiles() {
    for (const std::string* path : {&cube, &title}) {
      if (path->empty()) continue;
      std::error_code ignored;
      std::filesystem::remove(utf8_path(*path), ignored);
    }
  }
};

// The music under the first track: read by the graph itself, faded out over the last second, and summed
// without lowering the clip's own sound (a limiter keeps the peaks in range).
std::string music_filters(const ExportJob& job, double length, const std::string& format) {
  char level[96];
  std::snprintf(level, sizeof(level), "volume=%.4f,atrim=0:%.3f,afade=t=out:st=%.3f:d=1,apad", job.music_volume, length,
                std::max(0.0, length - 1.0));
  return "[own];amovie=filename=" + export_filter_path(job.music) + "," + format + "," + level +
         "[song];[own][song]amix=inputs=2:duration=first:normalize=0,alimiter=limit=0.95:level=disabled," + format;
}

bool export_once(const ExportJob& job, const std::function<void(double)>& progress, std::string& encoder_name,
                 std::string& error, bool allow_hardware, HdrExportDecision& decision,
                 bool force_reencode = false) {
  encoder_name.clear();
  InputFile input;
  if (!open_file(job.input, input, error)) return false;
  const double duration = file_duration(input.format);
  // The parts the cut keeps, in order. A plain trim is one part.
  const std::vector<std::pair<double, double>> segments = export_segments(job, duration);
  const double total = segments_length(segments);
  if (segments.empty() || total < 0.1) {
    error = "the selection is too short";
    return false;
  }
  const double start = segments.front().first;
  const double end = segments.back().second;
  const std::string part = job.output + ".part";
  // The output's own length: what the fades are timed against.
  const double clip_seconds = segments_length(segments) / (export_retimed(job) ? std::clamp(job.speed, 0.25, 4.0) : 1.0);
  LookFiles look_files;
  const size_t extension = job.output.find_last_of('.');
  const std::string staged = job.output + ".part" + (extension == std::string::npos ? "" : job.output.substr(extension));
  std::error_code path_error;
  if (std::filesystem::equivalent(job.input, part, path_error) ||
      std::filesystem::equivalent(job.input, staged, path_error)) {
    error = "the export temporary file is the clip it reads";
    return false;
  }
  fs::remove_file(part);
  // The library's listing skips any name with ".part" in it, so a temporary left behind by a failed
  // export would sit in the clips folder, unseen, at the clip's own size. Both success paths move
  // their temporary into place first, so deleting a name that is no longer there costs nothing.
  struct TemporaryOwner {
    const std::string& part;
    const std::string& staged;
    ~TemporaryOwner() {
      fs::remove_file(part);
      fs::remove_file(staged);
    }
  } temporaries{part, staged};
  ExportJob planned = job;
  planned.segments = segments;
  ExportPlan plan = export_plan(planned);
  // The fallback from a cut that could not be hidden: the same export with the video re-encoded.
  if (force_reencode) plan = ExportPlan::reencode;
  // A tone-mapped export must convert every picture, so it never takes a stream-copy path.
  if (decision.path == HdrExportPath::tonemap_sdr) plan = ExportPlan::reencode;
  const int video_index = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video_index < 0) {
    error = "the file has no video";
    return false;
  }
  // The file's own audio tracks and labels, read once: both the copy path (which carries the sidecar to
  // the output) and the audio path below need the same answer (audio_layout.h).
  int audio_count = 0;
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    if (input.format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) ++audio_count;
  }
  AudioLayout layout = read_audio_layout(job.input, audio_count);
  // A copy begins on the keyframe at or before the cut whatever it is, and the frames between that
  // keyframe and the cut are hidden by an edit list, so the picture starts where the user cut it. A
  // keyframe further back than an edit list may hide is re-encoded instead: never a wrong file.
  const double frame_seconds = frame_length(input.format, video_index);
  const double keyframe = keyframe_before(input.format, video_index, start);
  // A seek that found no keyframe is not "a cut on a keyframe": it goes to the re-encode, where the
  // range is decoded and the cut is exact.
  const double probed_head =
      edit_head_seconds(start, keyframe >= 0.0 ? keyframe : start, frame_seconds);
  if (std::isnan(probed_head) || (keyframe < 0.0 && start > 0.001)) plan = ExportPlan::reencode;

  if (plan == ExportPlan::copy) {
    avformat_close_input(&input.format);
    encoder_name = "copy";
    if (progress) progress(0.0);
    // The muxer is chosen from the real name, written to the .part file through a same-format copy.
    double copy_keyframe = -1.0;
    if (!media_concat({job.input}, staged, start, end, error, &copy_keyframe)) return false;
    // The head is measured against the keyframe the copy itself began on, not the probe's.
    const double head = edit_head_seconds(start, copy_keyframe < 0.0 ? start : copy_keyframe, frame_seconds);
    const bool small_head = !std::isnan(head);
    if (small_head && mp4_head_trim(staged, head, error, end - start)) {
      if (!put_export_in_place(job, staged, error)) return false;
      sync_export_layout(job.output, layout);
      if (progress) progress(1.0);
      return true;
    }
    // The keyframe this copy landed on cannot be hidden, or the index would not take it: the copy is
    // thrown away and the same range re-encoded, so the cut is honoured however slow that is.
    fs::remove_file(staged);
    encoder_name.clear();
    error.clear();
    if (!open_file(job.input, input, error)) return false;
    plan = ExportPlan::reencode;
  }

  AVStream* video_in = input.format->streams[video_index];
  const bool reencode_video = plan == ExportPlan::reencode;
  const bool fix_video = video_packets_need_fixing(video_in->codecpar);
  const VideoColorInfo source_color = media_color_from_codecpar(video_in->codecpar);
  const bool source_hdr =
      source_color.classification == VideoColorClass::pq || source_color.classification == VideoColorClass::hlg;

  // The format comes from the real name, the context's own url is the .part file: +faststart re-opens
  // the file by that url to move the index to the front.
  AVFormatContext* output = nullptr;
  const AVOutputFormat* format = av_guess_format(nullptr, job.output.c_str(), nullptr);
  if (!format || avformat_alloc_output_context2(&output, format, nullptr, part.c_str()) < 0 || !output) {
    error = "the output format is not supported";
    return false;
  }
  struct OutputOwner {
    AVFormatContext*& output;
    ~OutputOwner() {
      if (output) {
        if (output->pb) avio_closep(&output->pb);
        avformat_free_context(output);
      }
    }
  } output_owner{output};
  const bool global_header = (output->oformat->flags & AVFMT_GLOBALHEADER) != 0;

  // ---- video
  CodecContext video_decoder;
  CodecContext video_encoder;
  FilterGraph video_graph;
  ExportVideoTiming video_timing;
  bool keep_hdr_stream = false;
  bool tonemap_stream = false;
  bool convert_hdr_frames = false;
  HdrToSdrConverter converter;
  AVStream* video_out = avformat_new_stream(output, nullptr);
  if (!video_out) {
    error = "out of memory";
    return false;
  }
  if (reencode_video) {
    if (!learn_video_format(input.format, video_index)) {
      error = "the video could not be decoded";
      return false;
    }
    if (!open_decoder(video_in, video_decoder, error, allow_hardware)) return false;
    const int source_width = video_in->codecpar->width;
    const int source_height = video_in->codecpar->height;
    int crop_x = 0, crop_y = 0, crop_w = source_width, crop_h = source_height;
    const bool cropped = export_crop(source_width, source_height, job.crop_x, job.crop_y, job.crop_width,
                                     job.crop_height, crop_x, crop_y, crop_w, crop_h);
    int out_w = crop_w, out_h = crop_h;
    if (job.out_width > 0 && job.out_height > 0) {
      out_w = job.out_width & ~1;
      out_h = job.out_height & ~1;
    }
    const AVRational guessed_rate = av_guess_frame_rate(input.format, video_in, nullptr);
    AVRational frame_rate = job.fps > 0.0 ? av_d2q(job.fps, 100000) : guessed_rate;
    video_timing = export_video_timing(job, {video_in->time_base.num, video_in->time_base.den},
                                       {frame_rate.num, frame_rate.den});
    frame_rate = {video_timing.frame_rate.num, video_timing.frame_rate.den};
    const MediaDetails details = media_details(job.input);
    const bool held = job.video_kbps > 0;
    const int kbps = held                ? job.video_kbps
                     : job.rate_kbps > 0 ? job.rate_kbps
                                         : export_video_kbps(details.video_kbps, source_width * source_height, out_w * out_h,
                                                             job.quality);
    // The clip's own codec is kept only for an Original save: a size setting asks for a smaller file,
    // and H.264 is what every player and Discord take. A share fit is H.264 by the same rule. A join
    // names its common codec, because every part must carry the same stream parameters.
    const std::string source_codec =
        !job.video_codec.empty() ? job.video_codec
                                 : (job.quality > 0.0 ? std::string() : avcodec_get_name(video_in->codecpar->codec_id));
    // A join pins the first part's encoder so later parts carry the same profile. Re-picking could land
    // on another vendor's encoder when a session limit is reached, which concat refuses.
    const std::string hdr_target_codec = !job.video_codec.empty() ? job.video_codec : std::string(avcodec_get_name(video_in->codecpar->codec_id));
    std::vector<std::string> candidates;
    if (!job.video_encoder.empty()) {
      candidates = {job.video_encoder};
    } else if (decision.path == HdrExportPath::keep_hdr) {
      // Keeping HDR tries the clip's own codec first; hdr_video_encoder_candidates ends at
      // libsvtav1, which keeps HDR as AV1 when no HEVC 10-bit encoder opens.
      candidates = hdr_video_encoder_candidates(hdr_target_codec);
      if (candidates.empty()) {
        BX_LOG_NOTE("export: keeping HDR needs a 10-bit HEVC or AV1 encoder; converting to SDR instead");
        decision.path = HdrExportPath::tonemap_sdr;
        decision.reason = "no 10-bit encoder for this codec";
      }
    }
    if (decision.path != HdrExportPath::keep_hdr && candidates.empty()) {
      candidates = video_encoder_candidates(source_codec, held);
    }
    // The encoder, muxer stream and video filter sink share one time base: the requested rate's
    // inverse for an explicit fps, 1/90000 for a retimed clip without one (the filter sink scales PTS
    // on that clock), and the source's own otherwise. A mismatch makes ticks mean different seconds.
    const AVRational out_tb{video_timing.time_base.num, video_timing.time_base.den};
    bool opened = open_video_encoder(out_w, out_h, out_tb, frame_rate, kbps, held, candidates, global_header,
                                     job.fragmented_preview, decision.path, source_color.transfer, video_in->codecpar,
                                     video_encoder, encoder_name, error);
    if (!opened && decision.path == HdrExportPath::keep_hdr) {
      BX_LOG_NOTE("export: keeping HDR needs a 10-bit encoder that did not open; converting to SDR instead");
      decision.path = HdrExportPath::tonemap_sdr;
      decision.reason = "no 10-bit encoder opened";
      encoder_name.clear();
      error.clear();
      candidates = job.video_encoder.empty() ? video_encoder_candidates(source_codec, held)
                                              : std::vector<std::string>{job.video_encoder};
      opened = open_video_encoder(out_w, out_h, out_tb, frame_rate, kbps, held, candidates, global_header,
                                  job.fragmented_preview, decision.path, source_color.transfer, video_in->codecpar,
                                  video_encoder, encoder_name, error);
    }
    if (!opened) return false;
    if (decision.path == HdrExportPath::keep_hdr && encoder_name == "libsvtav1" && hdr_target_codec != "av1") {
      BX_LOG_NOTE("export: no HEVC 10-bit encoder opened; keeping HDR in AV1 with software encoding");
    }
    keep_hdr_stream = decision.path == HdrExportPath::keep_hdr;
    tonemap_stream = decision.path == HdrExportPath::tonemap_sdr;
    convert_hdr_frames = tonemap_stream && source_hdr;
    if (convert_hdr_frames) {
      std::string convert_error;
      if (!converter.init(source_width, source_height, decoder_software_format(video_decoder.context),
                          source_color, convert_error)) {
        error = "the HDR video could not be converted to SDR: " + convert_error;
        return false;
      }
    }
    std::string chain;
    if (cropped) chain += "crop=" + std::to_string(crop_w) + ":" + std::to_string(crop_h) + ":" +
                          std::to_string(crop_x) + ":" + std::to_string(crop_y) + ",";
    // The editor's colour table and title picture travel in the job; FFmpeg reads them from files beside the
    // output, removed when this export ends.
    if (!job.look.lut.empty()) {
      std::vector<uint8_t> table;
      const std::string cube = base64url_decode(job.look.lut, table) ? export_cube_text(table) : std::string();
      if (cube.empty() || !look_files.write(job.output + ".cube", cube, look_files.cube)) {
        error = "the colour settings could not be applied";
        return false;
      }
      chain += export_lut_filter(look_files.cube,
                                 tonemap_stream ? "bt709" : export_lut_matrix(source_color.matrix, source_height));
    }
    if (!job.look.title.empty()) {
      std::vector<uint8_t> png;
      if (!base64url_decode(job.look.title, png) ||
          !look_files.write(job.output + ".title.png", std::string(png.begin(), png.end()), look_files.title)) {
        error = "the title could not be drawn";
        return false;
      }
    }
    // A join fits the whole picture inside the first clip's frame and pads the rest, never stretches it.
    if (job.fill_blur && (job.fit_pad || out_w * crop_h != out_h * crop_w)) {
      chain += export_fill_filter(out_w, out_h);
    } else if (job.fit_pad) {
      chain += "scale=" + std::to_string(out_w) + ":" + std::to_string(out_h) +
               ":force_original_aspect_ratio=decrease:flags=lanczos,pad=" + std::to_string(out_w) + ":" +
               std::to_string(out_h) + ":(ow-iw)/2:(oh-ih)/2:color=black,";
    } else if (out_w != crop_w || out_h != crop_h) {
      chain += "scale=" + std::to_string(out_w) + ":" + std::to_string(out_h) + ":flags=lanczos,";
    }
    chain += export_sharpen_filter(job.look.sharpen);
    // The retime is one timestamp scale; the frames themselves are untouched, so quality is too. It
    // runs first and on a fine time base: a half tick of a coarse one (1/60 divided by a speed of 2)
    // rounds two frames onto one stamp, and the muxer refuses a dts that does not increase.
    if (video_timing.retimed) {
      char setpts[80];
      std::snprintf(setpts, sizeof(setpts), "settb=1/90000,setpts=PTS/%.6f,", video_timing.speed);
      chain += setpts;
    }
    if (video_timing.explicit_fps) {
      chain += "fps=" + std::to_string(frame_rate.num) + "/" + std::to_string(frame_rate.den) +
               ",settb=" + std::to_string(out_tb.num) + "/" + std::to_string(out_tb.den) + ",";
    }
    if (job.square_pixels) chain += "setsar=1,";
    chain += export_finish_filters(job.look, out_w, out_h, clip_seconds, look_files.title);
    chain += std::string("format=") +
             av_get_pix_fmt_name(static_cast<AVPixelFormat>(encoder_input_format(video_encoder.context)));
    const AVRational sar = video_in->codecpar->sample_aspect_ratio.num > 0 ? video_in->codecpar->sample_aspect_ratio
                                                                           : AVRational{1, 1};
    const AVPixelFormat buffersrc_format =
        convert_hdr_frames ? AV_PIX_FMT_YUV420P : decoder_software_format(video_decoder.context);
    char args[320];
    const int args_written = std::snprintf(
        args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d", source_width,
        source_height, static_cast<int>(buffersrc_format), video_in->time_base.num, video_in->time_base.den,
        sar.num, sar.den);
    if (args_written > 0 && static_cast<size_t>(args_written) < sizeof(args)) {
      if (keep_hdr_stream) {
        std::snprintf(args + args_written, sizeof(args) - static_cast<size_t>(args_written),
                      ":colorspace=bt2020nc:range=%s",
                      source_color.range == ColorRange::full ? "full" : "limited");
      } else if (tonemap_stream) {
        std::snprintf(args + args_written, sizeof(args) - static_cast<size_t>(args_written),
                      ":colorspace=bt709:range=limited");
      }
    }
    if (!build_graph(video_graph, "buffer", args, "buffersink", chain, error)) return false;
    avcodec_parameters_from_context(video_out->codecpar, video_encoder.context);
    if (keep_hdr_stream) {
      video_out->codecpar->color_primaries = AVCOL_PRI_BT2020;
      video_out->codecpar->color_trc = av_transfer_for(source_color.transfer);
      video_out->codecpar->color_space = AVCOL_SPC_BT2020_NCL;
      video_out->codecpar->color_range = AVCOL_RANGE_MPEG;
      if (!copy_hdr_side_data(video_out->codecpar, video_in->codecpar)) {
        error = "out of memory copying the HDR metadata";
        return false;
      }
    } else if (tonemap_stream) {
      video_out->codecpar->color_primaries = AVCOL_PRI_BT709;
      video_out->codecpar->color_trc = AVCOL_TRC_BT709;
      video_out->codecpar->color_space = AVCOL_SPC_BT709;
      video_out->codecpar->color_range = AVCOL_RANGE_MPEG;
    } else {
      video_out->codecpar->color_primaries = video_in->codecpar->color_primaries;
      video_out->codecpar->color_trc = video_in->codecpar->color_trc;
      video_out->codecpar->color_space = video_in->codecpar->color_space;
      video_out->codecpar->color_range = video_encoder.context->color_range;
    }
    video_out->time_base = out_tb;
    video_out->avg_frame_rate = frame_rate;
    video_out->r_frame_rate = frame_rate;
  } else {
    // A volume change only: the picture is copied untouched.
    avcodec_parameters_copy(video_out->codecpar, video_in->codecpar);
    video_out->codecpar->codec_tag = 0;
    video_out->time_base = video_in->time_base;
    encoder_name = "copy";
  }

  // ---- audio
  // Every track is re-encoded through its own level. A BuffrX recording whose sidecar names track 1 as
  // the mix of the tracks after it has that mix rebuilt from them, so a mute or a level reaches both the
  // ordinary mix a player hears and the separate tracks a remix would use (audio_layout.h). A file whose
  // tracks nothing describes keeps every stream at its own gain: no track is assumed to be a mix of the
  // others, and no stream is dropped, so a track keeps its place and its label.
  // A mix-only job (the explicit Discord fit) writes the first audio stream alone, untouched by any
  // volume list: the recorded mix stays authoritative even when its sidecar is partial or stale.
  std::vector<int> all_audio_streams;
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    if (input.format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
      all_audio_streams.push_back(static_cast<int>(i));
    }
  }
  std::vector<int> audio_streams = export_audio_streams(all_audio_streams, job.mix_only);
  if (job.mix_only) layout = export_mix_only_layout(layout, static_cast<int>(all_audio_streams.size()));
  AudioGains gains = audio_gains(export_volumes(job), {}, {}, static_cast<int>(audio_streams.size()));
  std::string mix_error;
  const AudioMixPlan mix_plan = audio_mix_plan(layout, gains, mix_error);
  if (mix_plan == AudioMixPlan::refuse) {
    error = mix_error;
    return false;
  }
  const auto channels_of = [&](AVCodecContext* decoder) {
    int channels = decoder->ch_layout.nb_channels;
    if (job.audio_channels == 1) channels = 1;
    else if (job.audio_channels >= 2) channels = 2;
    return std::min(2, std::max(1, channels));
  };

  std::unique_ptr<MixPipe> mix;
  if (mix_plan == AudioMixPlan::recompute && audio_streams.size() > 1) {
    mix = std::make_unique<MixPipe>();
    // read_audio_layout proved every non-isolated track after the first is a source of the mix, exactly
    // once. Isolated tracks keep their slot for stream/decoder indexing but contribute nothing to the mix.
    for (size_t track = 1; track < audio_streams.size(); ++track) {
      const int index = audio_streams[track];
      auto decoder = std::make_unique<CodecContext>();
      if (!open_decoder(input.format->streams[index], *decoder, error)) return false;
      const int rate = decoder->context->sample_rate > 0 ? decoder->context->sample_rate : 48000;
      mix->inputs.push_back(index);

      mix->rates.push_back(rate);
      const bool isolated = track < layout.tracks.size() && layout.tracks[track].role == "isolated";
      // The mix's own level scales what is summed: its row is not editable when the mix is rebuilt, but
      // a job may still carry a level for track 1, and it must mean the same as it does on the mix itself.
      const double base_gain = gains.values[track] * gains.values[0];
      mix->gains.push_back(isolated ? 0.0 : base_gain);
      mix->decoders.push_back(std::move(decoder));
    }
    mix->next_pts.assign(mix->inputs.size(), 0);
    const int rate = job.audio_rate > 0 ? job.audio_rate : mix->rates.front();
    if (!open_aac_encoder(mix->encoder, rate, channels_of(mix->decoders.front()->context), job.audio_kbps, global_header,
                          error)) {
      return false;
    }
    char layout_out[128] = {0};
    av_channel_layout_describe(&mix->encoder.context->ch_layout, layout_out, sizeof(layout_out));
    if (!build_mix_graph(*mix, rate, layout_out, job.speed, export_audio_fades(job.look, clip_seconds), error)) return false;
    mix->output = avformat_new_stream(output, nullptr);
    if (!mix->output) {
      error = "out of memory";
      return false;
    }
    avcodec_parameters_from_context(mix->output->codecpar, mix->encoder.context);
    mix->output->time_base = mix->encoder.context->time_base;
    const std::string title = !layout.tracks.front().title.empty() ? layout.tracks.front().title : "BuffrX Mix";
    av_dict_set(&mix->output->metadata, "title", title.c_str(), 0);
  }

  std::vector<std::unique_ptr<AudioPipe>> audio;
  for (size_t track = 0; track < audio_streams.size(); ++track) {
    // The recorded mix is replaced by the rebuilt one; every other stream is written as it is.
    if (mix && track == 0) continue;
    AVStream* stream = input.format->streams[audio_streams[track]];
    auto pipe = std::make_unique<AudioPipe>();
    pipe->input_index = audio_streams[track];
    pipe->volume = std::clamp(gains.values[track], 0.0, 4.0);
    if (!open_decoder(stream, pipe->decoder, error)) return false;
    const int rate = job.audio_rate > 0
                         ? job.audio_rate
                         : (pipe->decoder.context->sample_rate > 0 ? pipe->decoder.context->sample_rate : 48000);
    const int input_rate = pipe->decoder.context->sample_rate > 0 ? pipe->decoder.context->sample_rate : 48000;
    if (!open_aac_encoder(pipe->encoder, rate, channels_of(pipe->decoder.context), job.audio_kbps, global_header, error)) {
      return false;
    }
    AVCodecContext* e = pipe->encoder.context;
    char layout_in[128] = {0};
    char layout_out[128] = {0};
    if (av_channel_layout_describe(&pipe->decoder.context->ch_layout, layout_in, sizeof(layout_in)) < 0) {
      // An unspecified order (AV_CHANNEL_ORDER_UNSPEC) has no name to describe: build a default layout of
      // the same width instead, because an empty channel_layout= is refused by abuffer.
      AVChannelLayout fallback = {};
      av_channel_layout_default(&fallback, std::max(1, pipe->decoder.context->ch_layout.nb_channels));
      av_channel_layout_describe(&fallback, layout_in, sizeof(layout_in));
      av_channel_layout_uninit(&fallback);
    }
    av_channel_layout_describe(&e->ch_layout, layout_out, sizeof(layout_out));
    char args[320];
    std::snprintf(args, sizeof(args), "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s", input_rate, input_rate,
                  av_get_sample_fmt_name(pipe->decoder.context->sample_fmt), layout_in);
    char level[64];
    std::snprintf(level, sizeof(level), "volume=%.4f,", pipe->volume);
    char format[192];
    std::snprintf(format, sizeof(format), "aformat=sample_fmts=fltp:sample_rates=%d:channel_layouts=%s", rate, layout_out);
    std::string chain = level + atempo_chain(job.speed) + export_audio_fades(job.look, clip_seconds) + format;
    if (track == 0 && !job.music.empty()) chain += music_filters(job, clip_seconds, format);
    if (!build_graph(pipe->graph, "abuffer", args, "abuffersink", chain, error)) return false;
    av_buffersink_set_frame_size(pipe->graph.sink, static_cast<unsigned>(e->frame_size > 0 ? e->frame_size : 1024));
    pipe->output = avformat_new_stream(output, nullptr);
    if (!pipe->output) {
      error = "out of memory";
      return false;
    }
    avcodec_parameters_from_context(pipe->output->codecpar, e);
    pipe->output->time_base = e->time_base;
    const std::string own = track < layout.tracks.size() ? layout.tracks[track].title : std::string();
    const AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0);
    if (!own.empty()) av_dict_set(&pipe->output->metadata, "title", own.c_str(), 0);
    else if (title && title->value) av_dict_set(&pipe->output->metadata, "title", title->value, 0);
    audio.push_back(std::move(pipe));
  }

  if (audio_streams.empty() && !job.music.empty()) {
    // No sound in the source: the music is the whole audio track. A silent source feeds the same music
    // chain (volume, trim, fade, format and limiter), cut to the clip's own length. It is pulled once, at
    // the flush.
    // shortcut: that writes the sound after the picture in the file; pull it in step if a player minds.
    auto pipe = std::make_unique<AudioPipe>();
    const int rate = job.audio_rate > 0 ? job.audio_rate : 48000;
    const int channels = job.audio_channels == 1 ? 1 : 2;
    if (!open_aac_encoder(pipe->encoder, rate, channels, job.audio_kbps, global_header, error)) return false;
    AVCodecContext* e = pipe->encoder.context;
    char layout_out[128] = {0};
    char format[192];
    av_channel_layout_describe(&e->ch_layout, layout_out, sizeof(layout_out));
    std::snprintf(format, sizeof(format), "aformat=sample_fmts=fltp:sample_rates=%d:channel_layouts=%s", rate, layout_out);
    char args[160];
    std::snprintf(args, sizeof(args), "sample_rate=%d:channel_layout=%s", rate, channels == 1 ? "mono" : "stereo");
    char trim[64];
    std::snprintf(trim, sizeof(trim), ",atrim=0:%.3f", clip_seconds);
    const std::string chain = std::string(format) + trim + music_filters(job, clip_seconds, format);
    if (!build_graph(pipe->graph, "anullsrc", args, "abuffersink", chain, error)) return false;
    av_buffersink_set_frame_size(pipe->graph.sink, static_cast<unsigned>(e->frame_size > 0 ? e->frame_size : 1024));
    pipe->output = avformat_new_stream(output, nullptr);
    if (!pipe->output) {
      error = "out of memory";
      return false;
    }
    avcodec_parameters_from_context(pipe->output->codecpar, e);
    pipe->output->time_base = e->time_base;
    pipe->done = true;
    audio.push_back(std::move(pipe));
  }

  if (avio_open(&output->pb, part.c_str(), AVIO_FLAG_WRITE) < 0) {
    error = "the export file could not be created";
    return false;
  }
  AVDictionary* mux_options = nullptr;
  // The index goes first only for a share fit, which is played while it downloads; a local save is read
  // from the folder, so it writes the index once, at the end (and the head trim in Task 8 needs that).
  // A fragmented preview job asks for MediaSource-compatible fragments instead, never both.
  const std::string movflags = export_movflags(job);
  if (!movflags.empty()) av_dict_set(&mux_options, "movflags", movflags.c_str(), 0);
  if (const int fragment_us = export_frag_duration_us(job); fragment_us > 0) {
    av_dict_set(&mux_options, "frag_duration", std::to_string(fragment_us).c_str(), 0);
  }
  const int header = avformat_write_header(output, &mux_options);
  av_dict_free(&mux_options);
  if (header < 0) {
    error = "the export header could not be written: " + av_text(header);
    return false;
  }


  // The clip's time zero for the copied picture: the keyframe the copy begins on (a copy cannot start
  // mid-GOP; the plan above made sure that keyframe is the requested start). A re-encode maps every
  // part onto the output's own clock instead, so the parts follow each other with no gap.
  double origin = -1.0;
  AVPacket* packet = av_packet_alloc();
  AVPacket* out_packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  AVFrame* filtered = av_frame_alloc();
  AVFrame* software = av_frame_alloc();
  AVFrame* converted = av_frame_alloc();
  AVFrame* blurred = av_frame_alloc();
  struct Frees {
    AVPacket*& a;
    AVPacket*& b;
    AVFrame*& c;
    AVFrame*& d;
    AVFrame*& e;
    AVFrame*& f;
    AVFrame*& g;
    ~Frees() {
      av_packet_free(&a);
      av_packet_free(&b);
      av_frame_free(&c);
      av_frame_free(&d);
      av_frame_free(&e);
      av_frame_free(&f);
      av_frame_free(&g);
    }
  } frees{packet, out_packet, frame, filtered, software, converted, blurred};
  if (!packet || !out_packet || !frame || !filtered || !software || !converted || !blurred) {
    error = "out of memory";
    return false;
  }

  double last_reported = -1.0;
  auto report = [&](double written) {
    if (!progress) return;
    const double share = std::clamp(written / std::max(0.1, total), 0.0, 1.0);
    if (share - last_reported >= 0.01) {
      last_reported = share;
      progress(share);
    }
  };

  // The part being read: its range in the file and where it lands in the output.
  double part_from = start;
  double part_to = end;
  double part_offset = 0.0;
  bool video_done = false;
  int64_t last_video_pts = INT64_MIN;
  std::vector<int64_t> next_audio_pts(audio.size(), 0);
  // Motion blur compares each frame with the one before it, so it starts afresh after a cut.
  MotionBlur blur;
  double blur_from = -1.0;
  // A faster clip moves further between the frames it shows, so it smears as much further.
  const double shutter = job.look.blur / 100.0 * (video_timing.retimed ? std::max(1.0, video_timing.speed) : 1.0);

  auto push_video_frames = [&]() -> bool {
    while (true) {
      const int received = avcodec_receive_frame(video_decoder.context, frame);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
      if (received < 0) {
        // A hardware decoder that opened but cannot deliver this stream is retried in software once.
        if (video_decoder.context->hw_device_ctx) g_hardware_decode_failed = true;
        error = "the video could not be decoded";
        return false;
      }
      const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
      const double t = stamp != AV_NOPTS_VALUE ? stamp * av_q2d(video_in->time_base) : part_from;
      if (t < part_from - 0.0005 || video_done) {
        av_frame_unref(frame);
        continue;
      }
      if (t >= part_to) {
        video_done = true;
        av_frame_unref(frame);
        continue;
      }
      const double at = part_offset + (t - part_from);
      int64_t pts = std::llround(at / av_q2d(video_in->time_base));
      if (last_video_pts != INT64_MIN && pts <= last_video_pts) pts = last_video_pts + 1;  // never backwards at a join
      last_video_pts = pts;
      // A GPU decoder hands back a CUDA frame; the filter graph is fed software pixels.
      if (!frame_to_software(frame, software, error)) {
        av_frame_unref(frame);
        return false;
      }
      AVFrame* picture = software->format != AV_PIX_FMT_NONE ? software : frame;
      picture->pts = pts;
      if (convert_hdr_frames) {
        if (!converter.convert(picture, converted, error)) {
          av_frame_unref(frame);
          return false;
        }
        picture = converted;
      } else if (keep_hdr_stream) {
        picture->color_range = source_color.range == ColorRange::full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        picture->colorspace = AVCOL_SPC_BT2020_NCL;
        picture->color_primaries = AVCOL_PRI_BT2020;
        picture->color_trc = av_transfer_for(source_color.transfer);
      } else if (tonemap_stream) {
        picture->color_range = AVCOL_RANGE_MPEG;
        picture->colorspace = AVCOL_SPC_BT709;
        picture->color_primaries = AVCOL_PRI_BT709;
        picture->color_trc = AVCOL_TRC_BT709;
      }
      // CUVID may omit duration. The fps filter needs the final frame's end time on flush.
      if (picture->duration <= 0 && frame_seconds > 0.0)
        picture->duration = std::llround(frame_seconds / av_q2d(video_in->time_base));
      report(at);
      // Before the graph: bars, a fill behind the picture and the colour table are never smeared.
      if (job.look.blur > 0.0) {
        if (t < blur_from || t - blur_from > 0.25) blur.reset();
        blur_from = t;
        if (!blur_frame(blur, picture, blurred, shutter)) {
          av_frame_unref(frame);
          error = "smooth motion cannot be applied to this video";
          return false;
        }
        picture = blurred;
      }
      const int added = av_buffersrc_add_frame_flags(video_graph.source, picture, AV_BUFFERSRC_FLAG_KEEP_REF);
      av_frame_unref(frame);
      av_frame_unref(blurred);
      if (added < 0) {
        error = "the picture could not be filtered";
        return false;
      }
      if (!drain_filter(video_graph, video_encoder.context, output, video_out, filtered, out_packet, error,
                        &video_timing)) {
        return false;
      }
    }
  };

  auto push_audio_frames = [&](size_t which) -> bool {
    AudioPipe& pipe = *audio[which];
    AVStream* stream = input.format->streams[pipe.input_index];
    // The copied picture starts on its keyframe; the sound starts with it.
    const double base = reencode_video ? part_from : origin;
    while (true) {
      const int received = avcodec_receive_frame(pipe.decoder.context, frame);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
      if (received < 0) return true;  // a damaged audio packet is skipped, not fatal
      const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
      const double t = stamp != AV_NOPTS_VALUE ? stamp * av_q2d(stream->time_base) : base;
      if (base < 0.0 || t < base || t >= part_to || pipe.done) {
        if (t >= part_to) pipe.done = true;
        av_frame_unref(frame);
        continue;
      }
      // On the output's clock, and never overlapping the frame before: at a join the sound of the next
      // part follows the last sample of the one before it.
      // These are decoded samples; the filter resamples them to the encoder's rate.
      const int rate = pipe.decoder.context->sample_rate > 0 ? pipe.decoder.context->sample_rate : 48000;
      int64_t pts = std::llround((part_offset + (t - base)) * rate);
      pts = std::max(pts, next_audio_pts[which]);
      next_audio_pts[which] = pts + frame->nb_samples;
      frame->pts = pts;
      const int added = av_buffersrc_add_frame_flags(pipe.graph.source, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
      av_frame_unref(frame);
      if (added < 0) {
        error = "the audio could not be filtered";
        return false;
      }
      if (!drain_filter(pipe.graph, pipe.encoder.context, output, pipe.output, filtered, out_packet, error)) return false;
    }
  };

  // A rebuilt mix receives the same packets as the tracks it is made of, keeps each source on its own
  // clock, and is summed by amix. A source that ends before the others leaves the sum silent, not short.
  auto push_mix_frames = [&]() -> bool {
    if (!mix) return true;
    const double base = reencode_video ? part_from : origin;
    for (size_t which = 0; which < mix->inputs.size(); ++which) {
      AVCodecContext* decoder = mix->decoders[which]->context;
      AVStream* stream = input.format->streams[mix->inputs[which]];
      while (true) {
        const int received = avcodec_receive_frame(decoder, frame);
        if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) break;
        if (received < 0) break;  // a damaged audio packet is skipped, not fatal
        const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
        const double t = stamp != AV_NOPTS_VALUE ? stamp * av_q2d(stream->time_base) : base;
        if (base < 0.0 || t < base || t >= part_to || mix->done[which]) {
          if (t >= part_to) mix->done[which] = true;
          av_frame_unref(frame);
          continue;
        }
        // The buffer declares this source's own rate, so its timestamps are counted in it; the chain
        // resamples to the mix's rate after that. A part that follows another continues where the last
        // sample of the one before ended, as the separate tracks do, so a cut never adds a sample twice.
        int64_t pts = std::llround((part_offset + (t - base)) * mix->rates[which]);
        pts = std::max(pts, mix->next_pts[which]);
        mix->next_pts[which] = pts + frame->nb_samples;
        frame->pts = pts;
        const int added = av_buffersrc_add_frame_flags(mix->sources[which], frame, AV_BUFFERSRC_FLAG_KEEP_REF);
        av_frame_unref(frame);
        if (added < 0) {
          error = "the mix could not be built";
          return false;
        }
        if (!drain_filter(mix->graph, mix->encoder.context, output, mix->output, filtered, out_packet, error)) {
          return false;
        }
      }
    }
    return true;
  };

  auto part_finished = [&]() {
    if (!video_done) return false;
    for (const auto& pipe : audio) {
      if (!pipe->done) return false;
    }
    if (mix) {
      for (bool done : mix->done) {
        if (!done) return false;
      }
    }
    return true;
  };

  bool reached_end_of_file = false;
  for (size_t index = 0; index < segments.size() && !reached_end_of_file; ++index) {
    part_from = segments[index].first;
    part_to = segments[index].second;
    video_done = false;
    for (auto& pipe : audio) pipe->done = pipe->input_index < 0;
    if (mix) mix->done.assign(mix->inputs.size(), false);
    // Each part is read from the keyframe before it: the frames between that keyframe and the cut are
    // decoded (a frame needs the ones before it) and then dropped.
    if (av_seek_frame(input.format, -1, static_cast<int64_t>(part_from * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD) < 0) {
      av_seek_frame(input.format, -1, 0, AVSEEK_FLAG_BACKWARD);
    }
    if (reencode_video) avcodec_flush_buffers(video_decoder.context);
    for (auto& pipe : audio) {
      if (pipe->decoder.context) avcodec_flush_buffers(pipe->decoder.context);
    }
    if (mix) {
      for (auto& decoder : mix->decoders) avcodec_flush_buffers(decoder->context);
    }

    while (!part_finished()) {
      const int read = av_read_frame(input.format, packet);
      if (read < 0) {
        // Only the real end of the file ends a clip: a disk or network fault here would save a short one as finished.
        if (read != AVERROR_EOF) {
          error = "the clip could not be read to its end: " + av_text(read);
          return false;
        }
        reached_end_of_file = true;
        break;
      }
      AVStream* stream = input.format->streams[packet->stream_index];
      if (packet->stream_index == video_index) {
        if (reencode_video) {
          const int sent = send_video_packet(video_decoder.context, packet, fix_video);
          // A card says here that it cannot decode the stream, or that it was reset. Skipped as a damaged
          // packet, the rest of the picture would be missing without a word.
          if (sent < 0 && sent != AVERROR(EAGAIN) && video_decoder.context->hw_device_ctx != nullptr) {
            g_hardware_decode_failed = true;
            error = "the graphics card could not decode the video: " + av_text(sent);
            av_packet_unref(packet);
            return false;
          }
          if (sent >= 0 && !push_video_frames()) {
            av_packet_unref(packet);
            return false;
          }
        } else if (!video_done) {
          const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
          const double t = stamp != AV_NOPTS_VALUE ? stamp * av_q2d(stream->time_base) : 0.0;
          if (origin < 0.0) {
            if (!(packet->flags & AV_PKT_FLAG_KEY)) {
              av_packet_unref(packet);
              continue;
            }
            origin = t;  // the copy starts on this keyframe
          }
          const double decode = packet->dts == AV_NOPTS_VALUE ? t : packet->dts * av_q2d(stream->time_base);
          if (copy_packet_past_end(true, t, decode, part_to)) {
            video_done = true;
          } else {
            const int64_t shift = std::llround(origin / av_q2d(stream->time_base));
            if (packet->pts != AV_NOPTS_VALUE) packet->pts -= shift;
            if (packet->dts != AV_NOPTS_VALUE) packet->dts -= shift;
            report(t - origin);
            if (!write_packet(output, packet, stream->time_base, video_out, error)) {
              av_packet_unref(packet);
              return false;
            }
          }
        }
      } else {
        for (size_t which = 0; which < audio.size(); ++which) {
          if (audio[which]->input_index != packet->stream_index) continue;
          if (avcodec_send_packet(audio[which]->decoder.context, packet) >= 0 && !push_audio_frames(which)) {
            av_packet_unref(packet);
            return false;
          }
        }
        if (mix) {
          for (size_t which = 0; which < mix->inputs.size(); ++which) {
            if (mix->inputs[which] != packet->stream_index) continue;
            if (avcodec_send_packet(mix->decoders[which]->context, packet) >= 0 && !push_mix_frames()) {
              av_packet_unref(packet);
              return false;
            }
          }
        }
      }
      av_packet_unref(packet);
    }
    if (reached_end_of_file) {
      // The last part ran to the end of the file: what the decoders still hold belongs to it.
      if (reencode_video) {
        avcodec_send_packet(video_decoder.context, nullptr);
        if (!push_video_frames()) return false;
      }
      for (size_t which = 0; which < audio.size(); ++which) {
        if (audio[which]->input_index < 0) continue;
        avcodec_send_packet(audio[which]->decoder.context, nullptr);
        if (!push_audio_frames(which)) return false;
      }
      if (mix) {
        for (auto& decoder : mix->decoders) avcodec_send_packet(decoder->context, nullptr);
        if (!push_mix_frames()) return false;
      }
    }
    part_offset += part_to - part_from;
  }

  // Flush: the filter graphs, then the encoders.
  if (reencode_video) {
    (void)av_buffersrc_add_frame_flags(video_graph.source, nullptr, 0);  // the flush: a failure shows in the drain below
    if (!drain_filter(video_graph, video_encoder.context, output, video_out, filtered, out_packet, error,
                      &video_timing)) {
      return false;
    }
    if (!encode_frame(video_encoder.context, nullptr, output, video_out, out_packet, error)) return false;
  }
  for (auto& pipe : audio) {
    if (pipe->input_index >= 0) (void)av_buffersrc_add_frame_flags(pipe->graph.source, nullptr, 0);
    if (!drain_filter(pipe->graph, pipe->encoder.context, output, pipe->output, filtered, out_packet, error)) return false;
    if (!encode_frame(pipe->encoder.context, nullptr, output, pipe->output, out_packet, error)) return false;
  }
  if (mix) {
    for (AVFilterContext* source : mix->sources) (void)av_buffersrc_add_frame_flags(source, nullptr, 0);
    if (!drain_filter(mix->graph, mix->encoder.context, output, mix->output, filtered, out_packet, error)) return false;
    if (!encode_frame(mix->encoder.context, nullptr, output, mix->output, out_packet, error)) return false;
  }
  if (av_write_trailer(output) < 0) {
    error = "the export could not be finished";
    return false;
  }
  avio_closep(&output->pb);
  // The input is closed before the rename: "Replace original" renames over the very file it read.
  avformat_close_input(&input.format);

  // A volume-only save copies the picture from the keyframe as well, so it carries the same head; it
  // is hidden here too, or the file would play the footage that was cut away. `origin` is the keyframe
  // this file actually starts on.
  if (!reencode_video && origin >= 0.0) {
    const double head = edit_head_seconds(start, origin, frame_seconds);
    if (std::isnan(head) || !mp4_head_trim(part, head, error, end - start)) {
      // The keyframe is further back than an edit list may hide, or this container has no edit list to
      // write: the part is thrown away and the same range re-encoded, so the picture still starts where
      // the user cut it. Once only - the re-encode is the same export with the video re-encoded.
      fs::remove_file(part);
      encoder_name.clear();
      error.clear();
      if (export_once(job, progress, encoder_name, error, allow_hardware, decision,
                      /*force_reencode=*/true)) return true;
      if (error.empty()) error = "the cut could not be hidden; re-encoding instead";
      return false;
    }
  }

  // Verified before it is put in place, the same way a saved clip is.
  const ClipCheck check = check_clip_file(part);
  if (!check.ok) {
    fs::remove_file(part);
    error = "the export did not verify: " + check.reason;
    return false;
  }
  if (!put_export_in_place(job, part, error)) return false;
  sync_export_layout(job.output, layout);
  if (progress) progress(1.0);
  return true;
}

namespace {

std::string utf8_text(const std::filesystem::path& path) {
  const std::u8string text = path.u8string();
  return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

// One join: each input is trimmed and re-encoded to the same target, then the parts are copied end
// to end. The target is the size chosen for the export, else the first input's own, so a join never
// changes the first clip's shape; every part pins the first part's encoder and one shared average
// bit rate, because concat refuses streams whose SPS/PPS differ — and a per-part rate derived from
// each clip's own bitrate writes a different HRD bitrate into each part's SPS.
bool export_stitch(const ExportJob& job, const std::function<void(double)>& progress, std::string& encoder_name,
                   std::string& error, HdrExportDecision& decision) {
  std::string first_codec;
  std::vector<std::pair<int, int>> source_rates;  // {video kbps, pixels} per clip
  std::vector<StitchSource> sources;
  sources.reserve(job.inputs.size());
  std::vector<AudioLayout> layouts;
  layouts.reserve(job.inputs.size());
  for (const ExportInput& input : job.inputs) {
    const MediaDetails details = media_details(input.input);
    if (!details.ok) {
      error = "a clip in the join could not be read: " + input.input + " (" + details.reason + ")";
      return false;
    }
    layouts.push_back(job.mix_only
                          ? export_mix_only_layout(details.layout, static_cast<int>(details.audio.size()))
                          : details.layout);
    if (first_codec.empty()) first_codec = details.video_codec;
    source_rates.emplace_back(details.video_kbps, details.width * details.height);
    StitchSource source;
    source.path = input.input;
    source.duration = details.duration;
    source.width = details.width;
    source.height = details.height;
    source.fps = details.fps;
    source.audio_tracks = static_cast<int>(details.audio.size());
    source.start = input.start;
    source.end = input.end;
    source.segments = input.segments;
    source.speed = input.speed;
    sources.push_back(std::move(source));
  }
  StitchPlan plan;
  if (!make_stitch_plan(sources, job, plan, error)) return false;
  // What the output's sound will be, decided before the first expensive encode: a join of a mix-first
  // clip with one that has only independent tracks cannot be described, so it is refused here rather
  // than written with tracks that play as an import (audio twice) or with no labels at all.
  const JoinAudioLayout joined = join_audio_layout(layouts);
  if (!joined.error.empty()) {
    error = joined.error;
    return false;
  }
  // One rate for every part (stitch_rate_kbps): it keeps each part's HRD header identical, which
  // the copy below requires, whatever order the clips are in.
  const int part_kbps = stitch_rate_kbps(source_rates, plan.width * plan.height, job.quality);

  const std::filesystem::path output = utf8_path(job.output);
  const std::filesystem::path work =
      output.parent_path() / ".buffrx" / "stitch" /
      (std::to_string(process_id()) + "-" + std::to_string(uptime_ms()));
  std::error_code made;
  std::filesystem::create_directories(work, made);
  if (made) {
    error = "the join's work folder could not be made: " + made.message();
    return false;
  }
  struct Cleanup {
    std::filesystem::path work;
    ~Cleanup() {
      std::error_code ignored;
      std::filesystem::remove_all(work, ignored);
    }
  } cleanup{work};

  const size_t count = sources.size();
  std::vector<std::string> parts;
  parts.reserve(count);
  std::string first_encoder;
  for (size_t i = 0; i < count; ++i) {
    ExportJob one;
    one.input = sources[i].path;
    one.segments = plan.parts[i];
    one.output = utf8_text(work / ("part-" + std::to_string(i) + ".mp4"));
    one.out_width = plan.width;
    one.out_height = plan.height;
    one.square_pixels = true;
    one.fps = plan.fps;
    one.quality = job.quality;
    one.video_kbps = job.video_kbps;  // a share fit stays held to its size
    one.rate_kbps = part_kbps;
    // A join of HDR parts keeps their codec so each part can stay 10-bit; otherwise H.264, as before.
    one.video_codec = !job.video_codec.empty() ? job.video_codec
                      : decision.path == HdrExportPath::keep_hdr ? first_codec
                                                                  : std::string("h264");
    one.video_encoder = i == 0 ? std::string() : first_encoder;
    one.fit_pad = true;
    one.audio_rate = plan.has_audio ? 48000 : 0;
    one.audio_channels = plan.has_audio ? 2 : 0;
    one.audio_kbps = job.audio_kbps;
    // The clip's own edit: it is applied in this part's own export, before the common target and the
    // join, so one clip's crop or grade never reaches another's picture.
    const ExportInput& edit = job.inputs[i];
    one.crop_x = edit.crop_x;
    one.crop_y = edit.crop_y;
    one.crop_width = edit.crop_width;
    one.crop_height = edit.crop_height;
    one.look = edit.look;
    one.fill_blur = job.fill_blur;
    one.speed = edit.speed;
    one.volumes = edit.volumes;

    one.mix_only = job.mix_only;
    const auto report = [&](double share) {
      if (progress) progress((static_cast<double>(i) + share) / static_cast<double>(count) * 0.9);
    };
    std::string part_encoder;
    bool ok = export_once(one, report, part_encoder, error, /*allow_hardware=*/true, decision);
    if (!ok && g_hardware_decode_failed) {
      g_hardware_decode_failed = false;
      BX_LOG_WARN("export: the graphics card could not decode a part; trying in software");
      error.clear();
      part_encoder.clear();
      ok = export_once(one, report, part_encoder, error, /*allow_hardware=*/false, decision);
    }
    if (!ok) return false;
    if (i == 0) {
      first_encoder = part_encoder;
      if (first_encoder.empty() || first_encoder == "copy") {
        error = "the join could not choose an encoder";
        return false;
      }
    }
    parts.push_back(one.output);
  }

  if (progress) progress(0.90);
  const std::string staged = job.output + ".part.mp4";
  fs::remove_file(staged);
  const double last_length = segments_length(plan.parts.back()) / sources.back().speed;
  if (!media_concat(parts, staged, 0.0, last_length, error)) {
    fs::remove_file(staged);
    return false;
  }
  if (progress) progress(0.97);
  const ClipCheck check = check_clip_file(staged);
  if (!check.ok) {
    fs::remove_file(staged);
    error = "the join did not verify: " + check.reason;
    return false;
  }
  const MediaInfo probe = media_probe(staged);
  if (!probe.ok || !stitch_duration_ok(plan.total_seconds, probe.duration_seconds)) {
    fs::remove_file(staged);
    error = "the join did not come out the right length";
    return false;
  }
  ExportJob final_job = job;
  final_job.replace_original = false;
  if (!put_export_in_place(final_job, staged, error)) {
    fs::remove_file(staged);
    return false;
  }
  // The joined file carries the layout decided from every clip before the encode: identical clips keep
  // their own labels, and clips whose lanes differ get an honest positional one (audio_layout.h) so the
  // editor never reads the mix and its stems as independent streams and plays the sound twice.
  if (joined.carries) {
    sync_export_layout(job.output, joined.layout);
  } else {
    remove_audio_layout(job.output);
  }
  encoder_name = first_encoder;
  if (progress) progress(1.0);
  return true;
}

}  // namespace

static bool media_export_attempt(const ExportJob& job, const std::function<void(double)>& progress,
                                 std::string& encoder_name, std::string& error, HdrExportDecision& decision) {
  if (job.inputs.size() > 1) {
    g_hardware_decode_failed = false;
    return export_stitch(job, progress, encoder_name, error, decision);
  }
  if (job.inputs.size() == 1) {
    ExportJob one = job;
    const ExportInput& only = job.inputs[0];
    one.input = only.input;
    one.start = only.start;
    one.end = only.end;
    one.segments = only.segments;
    // One clip of a sequence carries its own edit too: the job's own fields are the global ones.
    one.crop_x = only.crop_x;
    one.crop_y = only.crop_y;
    one.crop_width = only.crop_width;
    one.crop_height = only.crop_height;
    one.look = only.look;
    one.speed = only.speed;
    one.volumes = only.volumes;

    one.mix_only = job.mix_only;
    one.inputs.clear();
    return media_export_attempt(one, progress, encoder_name, error, decision);
  }
  g_hardware_decode_failed = false;
  if (export_once(job, progress, encoder_name, error, /*allow_hardware=*/true, decision)) return true;
  // A decoder that opened but could not deliver a frame (an unusual chroma format, a driver reset) is
  // not worth failing a save over: the same save runs once more, in software.
  if (!g_hardware_decode_failed) return false;
  g_hardware_decode_failed = false;
  BX_LOG_WARN("export: the graphics card could not decode the video; trying in software");
  encoder_name.clear();
  error.clear();
  return export_once(job, progress, encoder_name, error, /*allow_hardware=*/false, decision);
}

static bool media_export_locked(const ExportJob& job, const std::function<void(double)>& progress,
                                std::string& encoder_name, std::string& error, HdrExportDecision& decision) {
  const HdrExportDecision asked = decision;
  g_refused_encoders.clear();
  while (true) {
    g_encoder_failed.clear();
    if (media_export_attempt(job, progress, encoder_name, error, decision)) return true;
    // Refused once already means the list did not get shorter, so another run would end the same way.
    if (g_encoder_failed.empty() || std::find(g_refused_encoders.begin(), g_refused_encoders.end(), g_encoder_failed) !=
                                        g_refused_encoders.end()) {
      return false;
    }
    BX_LOG_WARN("export: %s opened but failed (%s); trying the next encoder", g_encoder_failed.c_str(), error.c_str());
    g_refused_encoders.push_back(g_encoder_failed);
    encoder_name.clear();
    error.clear();
    decision = asked;
  }
}

// Music goes on in a second pass over the finished file, so a join gets one song across its clips and not one
// per clip: the picture is copied, the first track (the mix) is rebuilt with the music under it.
static bool media_export_scored(const ExportJob& job, const std::function<void(double)>& progress,
                                std::string& encoder_name, std::string& error, HdrExportDecision& decision) {
  const std::string plain = job.output + ".nomusic.part.mp4";
  const std::string mixed = job.output + ".music.part.mp4";
  struct Gone {
    std::string a, b;
    ~Gone() {
      for (const std::string* path : {&a, &b}) {
        std::error_code ignored;
        std::filesystem::remove(utf8_path(*path), ignored);
        remove_audio_layout(*path);
      }
    }
  } gone{plain, mixed};
  fs::remove_file(plain);
  fs::remove_file(mixed);

  ExportJob picture = job;
  picture.music.clear();
  picture.output = plain;
  picture.replace_original = false;
  picture.fail_if_exists = false;
  if (!media_export_locked(picture, [&](double share) { if (progress) progress(share * 0.9); }, encoder_name, error,
                           decision)) {
    return false;
  }
  ExportJob song;
  song.input = plain;
  song.output = mixed;
  song.mix_only = true;
  song.music = job.music;
  song.music_volume = job.music_volume;
  song.audio_kbps = job.audio_kbps;
  std::string copied;
  HdrExportDecision kept = decide_export_dynamic_range(song);
  if (!media_export_locked(song, [&](double share) { if (progress) progress(0.9 + share * 0.1); }, copied, error, kept)) {
    return false;
  }
  if (!put_export_in_place(job, mixed, error)) return false;
  remove_audio_layout(job.output);
  return true;
}

bool media_export(const ExportJob& job, const std::function<void(double)>& progress, std::string& encoder_name,
                  std::string& error) {
  // One gate for the whole job: keyframe probe, decode, encode, mux and the final frame check all
  // touch FFmpeg. Thumbnails and peaks queue behind it instead of racing the encoder.
  constexpr std::chrono::seconds kExportWait{180};
  std::unique_lock<std::recursive_timed_mutex> lock(media_lock(), std::defer_lock);
  if (!lock.try_lock_for(kExportWait)) {
    error = "the media work is busy; try again in a moment";
    return false;
  }
  if (job.preview_copy) {
    if (media_preview_copy(job, progress, encoder_name, error)) return true;
    error.clear();
    // The ordinary SDR copy, at the size the quick one would have had.
    ExportJob plain = job;
    plain.preview_copy = false;
    plain.dynamic_range = "sdr";
    plain.video_codec = "h264";
    plain.square_pixels = true;
    const MediaDetails details = media_details(job.input);
    std::tie(plain.out_width, plain.out_height) =
        preview_copy_size(details.width, details.height, details.sample_aspect_ratio, 1920);
    return media_export(plain, progress, encoder_name, error);
  }
  HdrExportDecision decision = decide_export_dynamic_range(job);
  BX_LOG_NOTE("export dynamic range: %s (%s)", hdr_export_path_name(decision.path), decision.reason.c_str());
  if (!job.music.empty()) return media_export_scored(job, progress, encoder_name, error, decision);
  return media_export_locked(job, progress, encoder_name, error, decision);
}

}  // namespace bx
