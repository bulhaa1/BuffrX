// Sound decoding for custom notification sounds (media.h). It runs under the same media gate as every
// other libav call in the engine, resamples through libavfilter and returns mono floats at 48 kHz.
#include "media.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

namespace bx {
namespace {

std::string av_text(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {0};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

struct FormatGuard {
  AVFormatContext* format = nullptr;
  ~FormatGuard() {
    if (format) avformat_close_input(&format);
  }
};

struct DecoderGuard {
  AVCodecContext* decoder = nullptr;
  ~DecoderGuard() {
    if (decoder) avcodec_free_context(&decoder);
  }
};

struct FilterGraph {
  AVFilterGraph* graph = nullptr;
  AVFilterContext* source = nullptr;
  AVFilterContext* sink = nullptr;
  ~FilterGraph() {
    if (graph) avfilter_graph_free(&graph);
  }
};

bool build_sound_graph(FilterGraph& graph, AVCodecContext* decoder, int input_rate, std::string& error) {
  graph.graph = avfilter_graph_alloc();
  if (!graph.graph) {
    error = "out of memory";
    return false;
  }
  char layout[128] = {0};
  if (av_channel_layout_describe(&decoder->ch_layout, layout, sizeof(layout)) < 0) {
    AVChannelLayout fallback = {};
    av_channel_layout_default(&fallback, std::max(1, decoder->ch_layout.nb_channels));
    av_channel_layout_describe(&fallback, layout, sizeof(layout));
    av_channel_layout_uninit(&fallback);
  }
  const char* sample_format = av_get_sample_fmt_name(decoder->sample_fmt);
  if (!sample_format) {
    error = "The audio could not be decoded.";
    return false;
  }
  char source_args[320];
  std::snprintf(source_args, sizeof(source_args),
                "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s", input_rate, input_rate, sample_format,
                layout);
  if (avfilter_graph_create_filter(&graph.source, avfilter_get_by_name("abuffer"), "in", source_args, nullptr,
                                   graph.graph) < 0 ||
      avfilter_graph_create_filter(&graph.sink, avfilter_get_by_name("abuffersink"), "out", nullptr, nullptr,
                                   graph.graph) < 0) {
    error = "the sound filter graph could not be created";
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
  const int parsed = avfilter_graph_parse_ptr(
      graph.graph, "aformat=sample_fmts=flt:sample_rates=48000:channel_layouts=mono", &inputs, &outputs, nullptr);
  avfilter_inout_free(&inputs);
  avfilter_inout_free(&outputs);
  if (parsed < 0 || avfilter_graph_config(graph.graph, nullptr) < 0) {
    error = "the sound filter chain was refused";
    return false;
  }
  return true;
}

struct FrameGuard {
  AVPacket* packet = nullptr;
  AVFrame* frame = nullptr;
  AVFrame* filtered = nullptr;
  ~FrameGuard() {
    if (filtered) av_frame_free(&filtered);
    if (frame) av_frame_free(&frame);
    if (packet) av_packet_free(&packet);
  }
};

}  // namespace

bool media_decode_sound(const std::string& path, double max_seconds, std::vector<float>& mono48k, std::string& error) {
  mono48k.clear();
  std::unique_lock<std::recursive_timed_mutex> lock(media_lock(), std::defer_lock);
  if (!lock.try_lock_for(std::chrono::seconds(8))) {
    error = "the media work is busy; try again in a moment";
    return false;
  }
  media_install_log_callback();
  FormatGuard input;
  const int opened = avformat_open_input(&input.format, path.c_str(), nullptr, nullptr);
  if (opened < 0) {
    error = "the file could not be opened: " + av_text(opened);
    return false;
  }
  const int streams = avformat_find_stream_info(input.format, nullptr);
  if (streams < 0) {
    error = "the file has no readable streams: " + av_text(streams);
    return false;
  }
  const int audio_index = av_find_best_stream(input.format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (audio_index < 0) {
    error = "The file has no audio.";
    return false;
  }
  AVStream* stream = input.format->streams[audio_index];
  const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
  if (!codec) {
    error = "The audio could not be decoded.";
    return false;
  }
  DecoderGuard decoder_guard;
  decoder_guard.decoder = avcodec_alloc_context3(codec);
  if (!decoder_guard.decoder) {
    error = "out of memory";
    return false;
  }
  AVCodecContext* decoder = decoder_guard.decoder;
  decoder->thread_count = 1;
  decoder->pkt_timebase = stream->time_base;
  if (avcodec_parameters_to_context(decoder, stream->codecpar) < 0 ||
      avcodec_open2(decoder, codec, nullptr) < 0) {
    error = "The audio could not be decoded.";
    return false;
  }
  const int input_rate = decoder->sample_rate > 0 ? decoder->sample_rate : 48000;
  FilterGraph graph;
  if (!build_sound_graph(graph, decoder, input_rate, error)) return false;

  FrameGuard frames;
  frames.packet = av_packet_alloc();
  frames.frame = av_frame_alloc();
  frames.filtered = av_frame_alloc();
  if (!frames.packet || !frames.frame || !frames.filtered) {
    error = "out of memory";
    return false;
  }
  const size_t limit = static_cast<size_t>(std::ceil((std::max(0.0, max_seconds) + 1.0) * 48000.0));
  bool reached_limit = false;
  auto drain_sink = [&]() -> bool {
    while (true) {
      const int got = av_buffersink_get_frame(graph.sink, frames.filtered);
      if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) return true;
      if (got < 0) {
        error = "the sound could not be converted";
        return false;
      }
      if (frames.filtered->format != AV_SAMPLE_FMT_FLT || frames.filtered->nb_samples <= 0) {
        av_frame_unref(frames.filtered);
        error = "the sound could not be converted";
        return false;
      }
      const float* samples = reinterpret_cast<const float*>(frames.filtered->data[0]);
      mono48k.insert(mono48k.end(), samples, samples + frames.filtered->nb_samples);
      av_frame_unref(frames.filtered);
      if (mono48k.size() >= limit) {
        mono48k.resize(limit);
        reached_limit = true;
        return false;
      }
    }
  };
  int64_t next_pts = 0;
  auto push_decoded = [&](AVFrame* decoded) -> bool {
    decoded->pts = next_pts;
    next_pts += decoded->nb_samples;
    if (av_buffersrc_add_frame_flags(graph.source, decoded, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) {
      error = "the sound could not be filtered";
      return false;
    }
    return drain_sink();
  };
  auto drain_decoder = [&]() -> bool {
    while (true) {
      const int received = avcodec_receive_frame(decoder, frames.frame);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
      if (received < 0) return true;  // a damaged audio frame is skipped
      const bool ok = push_decoded(frames.frame);
      av_frame_unref(frames.frame);
      if (!ok) return false;
    }
  };
  bool stop = false;
  while (!stop) {
    const int read = av_read_frame(input.format, frames.packet);
    if (read < 0) break;
    if (frames.packet->stream_index == audio_index) {
      const int sent = avcodec_send_packet(decoder, frames.packet);
      if (sent >= 0 && !drain_decoder()) stop = true;
    }
    av_packet_unref(frames.packet);
  }
  if (!stop) {
    avcodec_send_packet(decoder, nullptr);
    if (!drain_decoder()) stop = true;
  }
  if (!stop && !reached_limit) {
    (void)av_buffersrc_add_frame_flags(graph.source, nullptr, 0);
    drain_sink();
  }
  if (!error.empty()) return false;
  return true;
}

}  // namespace bx
