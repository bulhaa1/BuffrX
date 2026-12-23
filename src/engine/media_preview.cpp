#include "media_preview.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "../shared/files.h"
#include "../shared/log.h"
#include "hdr_frame_convert.h"
#include "media.h"
#include "media_color.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace bx {
namespace {

using Clock = std::chrono::steady_clock;

bool env_on(const char* name) {
  const char* value = std::getenv(name);
  return value && std::strcmp(value, "1") == 0;
}

std::string av_text(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {0};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

AVPixelFormat pick_cuda(AVCodecContext*, const AVPixelFormat* formats) {
  for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
    if (*format == AV_PIX_FMT_CUDA) return *format;
  }
  return formats[0];
}

int depth_of(AVPixelFormat format) {
  const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(format);
  return descriptor ? descriptor->comp[0].depth : 0;
}

// The one graphics device this process decodes and encodes on. Making it is most of what a decoder
// costs to open, and Live opens a decoder per chunk.
AVBufferRef* cuda_device() {
  static AVBufferRef* device = [] {
    AVBufferRef* made = nullptr;
    if (env_on("BUFFRX_NO_HW_DECODE") || media_name_refused("cuda") ||
        av_hwdevice_ctx_create(&made, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) < 0) {
      return static_cast<AVBufferRef*>(nullptr);
    }
    return made;
  }();
  return device;
}

// The encoders that opened and then refused a picture. This process does not ask them again.
std::vector<std::string>& failed_encoders() {
  static std::vector<std::string> names;
  return names;
}

// Decode, scale, encode and mux one file's picture. Its first sound track is copied.
class CopyPipeline {
 public:
  CopyPipeline() = default;
  CopyPipeline(const CopyPipeline&) = delete;
  CopyPipeline& operator=(const CopyPipeline&) = delete;
  ~CopyPipeline() {
    avcodec_free_context(&decoder_);
    avcodec_free_context(&encoder_);
    if (output_) {
      if (output_->pb) avio_closep(&output_->pb);
      avformat_free_context(output_);
    }
    sws_freeContext(scaler_);
    sws_freeContext(packer_);
    for (AVFrame** frame : {&frame_, &software_, &scaled_, &converted_, &packed_, &card_frame_}) av_frame_free(frame);
    av_packet_free(&out_packet_);
    for (AVPacket*& packet : early_sound_) av_packet_free(&packet);
  }

  bool open(AVFormatContext* input, const std::string& path, bool fragmented, bool live, bool hardware,
            std::string& error) {
    input_ = input;
    path_ = path;
    fragmented_ = fragmented;
    live_ = live;
    video_index_ = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_index_ < 0) return false;
    const AVStream* video = input->streams[video_index_];
    // The first sound track is the recorded mix, and the only one a page plays.
    for (unsigned i = 0; i < input->nb_streams && sound_index_ < 0; ++i) {
      if (input->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) sound_index_ = static_cast<int>(i);
    }
    // Only sound the page plays as it is can be copied; the ordinary export re-encodes the rest.
    if (sound_index_ >= 0 && input->streams[sound_index_]->codecpar->codec_id != AV_CODEC_ID_AAC) return false;
    color_ = media_color_from_codecpar(video->codecpar);
    hdr_ = color_.classification == VideoColorClass::pq || color_.classification == VideoColorClass::hlg;
    fix_packets_ = video_packets_need_fixing(video->codecpar);
    const AVRational sar = video->codecpar->sample_aspect_ratio;
    const auto [width, height] = preview_copy_size(video->codecpar->width, video->codecpar->height,
                                                   sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0);
    width_ = width;
    height_ = height;
    rate_ = av_guess_frame_rate(input, input->streams[video_index_], nullptr);
    if (rate_.num <= 0 || rate_.den <= 0 || av_q2d(rate_) > 1000.0) rate_ = {60, 1};
    frame_ = av_frame_alloc();
    software_ = av_frame_alloc();
    scaled_ = av_frame_alloc();
    converted_ = av_frame_alloc();
    packed_ = av_frame_alloc();
    card_frame_ = av_frame_alloc();
    out_packet_ = av_packet_alloc();
    if (!frame_ || !software_ || !scaled_ || !converted_ || !packed_ || !card_frame_ || !out_packet_) {
      error = "out of memory";
      return false;
    }
    if (hardware && (open_card_decoder(video) || open_any_card_decoder(video))) return true;
    const AVCodec* codec = avcodec_find_decoder(video->codecpar->codec_id);
    decoder_ = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!decoder_ || avcodec_parameters_to_context(decoder_, video->codecpar) < 0) return false;
    decoder_->pkt_timebase = video->time_base;
    decoder_->thread_count = 0;
    return avcodec_open2(decoder_, codec, nullptr) >= 0;
  }

  bool on_card() const { return card_; }
  // The first fragment is in the file, so a page that reads it now finds a picture.
  bool readable() const { return header_written_ && avio_tell(output_->pb) > header_end_; }
  double position() const { return position_; }
  const std::string& encoder_name() const { return encoder_name_; }
  int video_index() const { return video_index_; }

  bool packet(AVPacket* packet, std::string& error) {
    if (packet->stream_index == sound_index_) return sound(packet, error);
    if (packet->stream_index != video_index_) return true;
    while (true) {
      const int sent = send_video_packet(decoder_, packet, fix_packets_);
      if (sent < 0 && sent != AVERROR(EAGAIN) && decoder_ && decoder_->hw_device_ctx) {
        error = "the graphics card could not decode the video: " + av_text(sent);
        return false;
      }
      if (!pull(error)) return false;
      if (sent != AVERROR(EAGAIN)) return true;  // a damaged packet is skipped, as a player would
    }
  }

  bool finish(std::string& error) {
    avcodec_send_packet(decoder_, nullptr);
    if (!pull(error)) return false;
    if (!header_written_) {
      error = "no picture could be decoded";
      return false;
    }
    avcodec_send_frame(encoder_, nullptr);
    if (!drain(error)) return false;
    if (av_write_trailer(output_) < 0 || avio_closep(&output_->pb) < 0) {
      error = "the copy could not be finished";
      return false;
    }
    return true;
  }

 private:
  bool open_card_decoder(const AVStream* video) {
    const std::string name = hardware_decoder_name(avcodec_get_name(video->codecpar->codec_id));
    const AVCodec* codec =
        name.empty() || media_name_refused(name) ? nullptr : avcodec_find_decoder_by_name(name.c_str());
    AVBufferRef* device = codec ? cuda_device() : nullptr;
    if (!device) return false;
    decoder_ = avcodec_alloc_context3(codec);
    if (!decoder_ || avcodec_parameters_to_context(decoder_, video->codecpar) < 0) {
      avcodec_free_context(&decoder_);
      return false;
    }
    decoder_->pkt_timebase = video->time_base;
    decoder_->hw_device_ctx = av_buffer_ref(device);
    decoder_->get_format = pick_cuda;
    decoder_->extra_hw_frames = 12;  // a frame the encoder still holds is one the decoder cannot reuse
    if (live_) decoder_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    AVDictionary* options = nullptr;
    if (width_ != video->codecpar->width || height_ != video->codecpar->height) {
      av_dict_set(&options, "resize", (std::to_string(width_) + "x" + std::to_string(height_)).c_str(), 0);
    }
    card_ = avcodec_open2(decoder_, codec, &options) >= 0;
    av_dict_free(&options);
    if (!card_) avcodec_free_context(&decoder_);
    return card_;
  }

  // Any vendor's card. Its frames are read back: only NVIDIA's encoder takes a frame from its own decoder.
  bool open_any_card_decoder(const AVStream* video) {
    decoder_ = open_d3d11_decoder(video->codecpar, video->time_base);
    card_ = decoder_ != nullptr;
    return card_;
  }

  bool open_encoder(const char* name, AVPixelFormat format, AVBufferRef* card_frames) {
    const std::vector<std::string>& failed = failed_encoders();
    const bool refused = media_name_refused(name) || std::find(failed.begin(), failed.end(), name) != failed.end();
    const AVCodec* codec = refused ? nullptr : avcodec_find_encoder_by_name(name);
    AVCodecContext* context = codec ? avcodec_alloc_context3(codec) : nullptr;
    const bool d3d12 = std::strstr(name, "_d3d12va") != nullptr;
    const bool mf = std::strstr(name, "_mf") != nullptr;
    if (!context) return false;
    if (fragmented_ && d3d12) {
      avcodec_free_context(&context);
      return false;
    }
    const AVStream* video = input_->streams[video_index_];
    const AVCodecParameters* source = video->codecpar;
    const double fps = av_q2d(rate_);
    context->width = width_;
    context->height = height_;
    context->pix_fmt = format;
    if (card_frames) context->hw_frames_ctx = av_buffer_ref(card_frames);
    context->time_base = video->time_base;
    context->framerate = rate_;
    context->gop_size = std::max(1, static_cast<int>(std::lround(fps)));  // one a second: scrubbing stays quick
    context->max_b_frames = 0;
    context->bit_rate = static_cast<int64_t>(std::clamp(width_ * static_cast<double>(height_) * fps * 0.09, 4e6, 40e6));
    context->rc_max_rate = context->bit_rate * 3 / 2;
    context->rc_buffer_size = static_cast<int>(context->bit_rate * 2);
    if (tonemap_) {
      context->color_primaries = AVCOL_PRI_BT709;
      context->color_trc = AVCOL_TRC_BT709;
      context->colorspace = AVCOL_SPC_BT709;
      context->color_range = AVCOL_RANGE_MPEG;
    } else {
      context->color_primaries = source->color_primaries;
      context->color_trc = source->color_trc;
      context->colorspace = source->color_space;
      context->color_range = source->color_range;
    }
    context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (d3d12 && !give_card_frames(context, static_cast<int>(format))) {
      avcodec_free_context(&context);
      return false;
    }
    AVDictionary* options = nullptr;
    if (std::strstr(name, "_nvenc")) {
      av_dict_set(&options, "preset", "p1", 0);
      if (live_) {
        av_dict_set(&options, "tune", "ull", 0);
        av_dict_set(&options, "delay", "0", 0);
      }
    } else if (std::strstr(name, "_amf")) {
      av_dict_set(&options, "quality", "speed", 0);
      if (live_) {
        av_dict_set(&options, "usage", "ultralowlatency", 0);
        av_dict_set(&options, "async_depth", "1", 0);
      }
    } else if (std::strcmp(name, "libx264") == 0) {
      av_dict_set(&options, "preset", "ultrafast", 0);
      if (live_) av_dict_set(&options, "tune", "zerolatency", 0);
    } else if (std::strcmp(name, "libsvtav1") == 0) {
      // It takes a peak only with a constant-quality target. The rest keeps it to about half a gigabyte and
      // real time on two threads at 1080p60.
      context->rc_max_rate = 0;
      context->rc_buffer_size = 0;
      av_dict_set(&options, "preset", "11", 0);
      av_dict_set(&options, "svtav1-params", "lp=2:lookahead=0:enable-tf=0", 0);
    } else if (mf) {
      av_dict_set(&options, "hw_encoding", "1", 0);
      av_dict_set(&options, "rate_control", "pc_vbr", 0);
      if (live_) context->flags |= AV_CODEC_FLAG_LOW_DELAY;
    } else if (d3d12 && live_) {
      av_dict_set(&options, "async_depth", "1", 0);
    }
    const int opened = avcodec_open2(context, codec, &options);
    av_dict_free(&options);
    if (opened < 0 || !encoder_is_usable(context)) {
      avcodec_free_context(&context);
      return false;
    }
    encoder_ = context;
    encoder_format_ = format;
    encoder_name_ = name;
    return true;
  }

  // Chosen on the first decoded frame, which says what the decoder really delivers.
  bool choose_encoder(const AVFrame* first, std::string& error) {
    AVPixelFormat pixels = static_cast<AVPixelFormat>(first->format);
    const bool on_card = pixels == AV_PIX_FMT_CUDA && first->hw_frames_ctx;
    if (first->hw_frames_ctx) pixels = reinterpret_cast<const AVHWFramesContext*>(first->hw_frames_ctx->data)->sw_format;
    const bool deep = depth_of(pixels) > 8;
    const bool av1_hw = !env_on("BUFFRX_TEST_NO_AV1_ENCODER");
    const std::pair<int, int> whole{width_, height_};
    if (on_card && deep && av1_hw && open_encoder("av1_nvenc", AV_PIX_FMT_CUDA, first->hw_frames_ctx)) return true;
    if (on_card && !deep && open_encoder("h264_nvenc", AV_PIX_FMT_CUDA, first->hw_frames_ctx)) return true;
    if (deep && av1_hw) {
      if (open_encoder("av1_nvenc", AV_PIX_FMT_P010LE, nullptr)) return true;
      const std::pair<int, int> blocks = amf_av1_size(width_, height_);
      if (blocks.first > 0) {
        width_ = blocks.first;
        height_ = blocks.second;
        if (open_encoder("av1_amf", AV_PIX_FMT_P010LE, nullptr)) return true;
      }
      width_ = whole.first;
      height_ = whole.second;
      if (open_encoder("av1_d3d12va", AV_PIX_FMT_P010LE, nullptr)) return true;
    }
    if (deep && hdr_ && !live_) {
      // The processor's AV1 encoder keeps up at 1080p, not above, and never with a recording's edge.
      const AVCodecParameters* source = input_->streams[video_index_]->codecpar;
      const AVRational sar = source->sample_aspect_ratio;
      const std::pair<int, int> small =
          preview_copy_size(source->width, source->height, sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0, 1920);
      width_ = small.first;
      height_ = small.second;
      if (open_encoder("libsvtav1", AV_PIX_FMT_YUV420P10LE, nullptr)) return true;
    }
    width_ = whole.first;
    height_ = whole.second;
    // No 10-bit encoder a page can play: HDR is mapped to SDR, as an SDR export is.
    tonemap_ = hdr_;
    for (const std::string& name : video_encoder_candidates("h264", true)) {
      // A card's picture is NV12 already: an encoder that takes it saves a conversion per frame.
      const bool as_is = !tonemap_ && pixels == AV_PIX_FMT_NV12;
      for (const AVPixelFormat format : {as_is ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P,
                                         as_is ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12}) {
        if (open_encoder(name.c_str(), format, nullptr)) return true;
      }
    }
    error = "no encoder on this PC can make a viewing copy";
    return false;
  }

  bool start_output(std::string& error) {
    error = "out of memory";
    if (avformat_alloc_output_context2(&output_, nullptr, "mp4", path_.c_str()) < 0 || !output_) return false;
    AVStream* video = avformat_new_stream(output_, nullptr);
    if (!video || avcodec_parameters_from_context(video->codecpar, encoder_) < 0) return false;
    video->time_base = encoder_->time_base;
    video->avg_frame_rate = rate_;
    if (hdr_ && !tonemap_) {
      const AVCodecParameters* source = input_->streams[video_index_]->codecpar;
      for (const AVPacketSideDataType type :
           {AV_PKT_DATA_MASTERING_DISPLAY_METADATA, AV_PKT_DATA_CONTENT_LIGHT_LEVEL}) {
        const AVPacketSideData* side = av_packet_side_data_get(source->coded_side_data, source->nb_coded_side_data, type);
        if (!side) continue;
        AVPacketSideData* copy = av_packet_side_data_new(&video->codecpar->coded_side_data,
                                                         &video->codecpar->nb_coded_side_data, type, side->size, 0);
        if (copy) std::memcpy(copy->data, side->data, side->size);
      }
    }
    if (sound_index_ >= 0) {
      AVStream* sound = avformat_new_stream(output_, nullptr);
      if (!sound || avcodec_parameters_copy(sound->codecpar, input_->streams[sound_index_]->codecpar) < 0) return false;
      sound->codecpar->codec_tag = 0;
      sound->time_base = input_->streams[sound_index_]->time_base;
    }
    const int opened = avio_open(&output_->pb, path_.c_str(), AVIO_FLAG_WRITE);
    if (opened < 0) {
      error = "the copy could not be created: " + av_text(opened);
      return false;
    }
    output_->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;  // the copy stays on the original's clock
    AVDictionary* options = nullptr;
    if (fragmented_) {
      // frag_discont: the first fragment keeps its own time, so a Live copy begun mid-chunk lands
      // where it belongs.
      av_dict_set(&options, "movflags", "frag_keyframe+empty_moov+default_base_moof+frag_discont", 0);
      av_dict_set(&options, "frag_duration", live_ ? "200000" : "500000", 0);
    }
    if (live_) output_->flags |= AVFMT_FLAG_FLUSH_PACKETS;
    const int header = avformat_write_header(output_, &options);
    av_dict_free(&options);
    if (header < 0) {
      error = "the copy's header could not be written: " + av_text(header);
      return false;
    }
    avio_flush(output_->pb);
    header_end_ = avio_tell(output_->pb);
    header_written_ = true;
    error.clear();
    for (AVPacket* packet : early_sound_) {
      if (!write_sound(packet, error)) return false;
    }
    return true;
  }

  bool write(AVPacket* packet, std::string& error) {
    // Live writes at once: interleaving would hold the picture for sound not recorded yet.
    const int written = live_ ? av_write_frame(output_, packet) : av_interleaved_write_frame(output_, packet);
    if (written < 0) error = "writing the copy stopped: " + av_text(written);
    return written >= 0;
  }

  bool write_sound(AVPacket* packet, std::string& error) {
    av_packet_rescale_ts(packet, input_->streams[sound_index_]->time_base, output_->streams[1]->time_base);
    packet->stream_index = 1;
    packet->pos = -1;
    if (packet->dts != AV_NOPTS_VALUE) {
      if (packet->dts <= last_sound_) return true;
      last_sound_ = packet->dts;
    }
    return write(packet, error);
  }

  bool sound(AVPacket* packet, std::string& error) {
    // Sound from before the file's time zero (encoder priming, a trimmed head) is not in the copy.
    if (packet->pts != AV_NOPTS_VALUE && packet->pts < 0) return true;
    if (header_written_) return write_sound(packet, error);
    AVPacket* held = av_packet_clone(packet);
    if (held) early_sound_.push_back(held);
    return true;
  }

  bool drain(std::string& error) {
    while (true) {
      const int received = avcodec_receive_packet(encoder_, out_packet_);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
      if (received < 0) {
        failed_encoders().push_back(encoder_name_);
        error = "the encoder failed: " + av_text(received);
        return false;
      }
      av_packet_rescale_ts(out_packet_, encoder_->time_base, output_->streams[0]->time_base);
      out_packet_->stream_index = 0;
      if (!write(out_packet_, error)) return false;
    }
  }

  // `picture` at the copy's size in `format`, into `out`. A new buffer each time: the encoder may
  // still hold the last one.
  bool resample(SwsContext*& context, AVFrame*& picture, AVFrame* out, AVPixelFormat format, std::string& error) {
    if (picture->width == width_ && picture->height == height_ && picture->format == format) return true;
    context = sws_getCachedContext(context, picture->width, picture->height, static_cast<AVPixelFormat>(picture->format),
                                   width_, height_, format, SWS_BILINEAR, nullptr, nullptr, nullptr);
    av_frame_unref(out);
    out->format = format;
    out->width = width_;
    out->height = height_;
    if (!context || av_frame_get_buffer(out, 0) < 0 ||
        sws_scale(context, picture->data, picture->linesize, 0, picture->height, out->data, out->linesize) != height_) {
      error = "the picture could not be scaled";
      return false;
    }
    out->color_primaries = picture->color_primaries;
    out->color_trc = picture->color_trc;
    out->colorspace = picture->colorspace;
    out->color_range = picture->color_range;
    picture = out;
    return true;
  }

  // For an encoder that takes ordinary memory. A tone-mapped picture is scaled first: the mapping is
  // the slow part and costs by the pixel.
  bool prepare(AVFrame*& picture, std::string& error) {
    if (picture->hw_frames_ctx) {
      if (!read_back_frame(picture, software_)) {
        error = "the decoded frame could not be read back from the graphics card";
        return false;
      }
      picture = software_;
    }
    if (tonemap_) {
      const AVPixelFormat source = static_cast<AVPixelFormat>(picture->format);
      if (!resample(scaler_, picture, scaled_, source, error)) return false;
      if (!converter_ready_) converter_ready_ = converter_.init(width_, height_, source, color_, error);
      if (!converter_ready_ || !converter_.convert(picture, converted_, error)) return false;
      picture = converted_;
    }
    return resample(packer_, picture, packed_, encoder_format_, error);
  }

  bool pull(std::string& error) {
    while (true) {
      const int received = avcodec_receive_frame(decoder_, frame_);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
      if (received < 0) {
        error = "the video could not be decoded: " + av_text(received);
        return false;
      }
      const int64_t stamp = frame_->best_effort_timestamp != AV_NOPTS_VALUE ? frame_->best_effort_timestamp : frame_->pts;
      // A trim hides the frames before time zero.
      if (stamp == AV_NOPTS_VALUE || stamp < 0 || stamp <= last_picture_) {
        av_frame_unref(frame_);
        continue;
      }
      last_picture_ = stamp;
      if (!encoder_ && (!choose_encoder(frame_, error) || !start_output(error))) return false;
      AVFrame* picture = frame_;
      if (encoder_format_ != AV_PIX_FMT_CUDA && !prepare(picture, error)) return false;
      picture->pts = stamp;
      picture->pict_type = AV_PICTURE_TYPE_NONE;
      // A probe, not a setting: BUFFRX_TEST_FAIL_ENCODER="h264_d3d12va" makes that video encoder fail on its first frame.
      if (const char* list = std::getenv("BUFFRX_TEST_FAIL_ENCODER"); list && name_is_refused(list, encoder_name_)) {
        av_frame_unref(frame_);
        failed_encoders().push_back(encoder_name_);
        error = "refused by BUFFRX_TEST_FAIL_ENCODER";
        return false;
      }
      AVFrame* send = picture;
      if (encoder_format_ != AV_PIX_FMT_CUDA && encoder_->hw_frames_ctx) {
        av_frame_unref(card_frame_);
        if (av_hwframe_get_buffer(encoder_->hw_frames_ctx, card_frame_, 0) < 0 ||
            av_hwframe_transfer_data(card_frame_, picture, 0) < 0 || av_frame_copy_props(card_frame_, picture) < 0) {
          av_frame_unref(frame_);
          failed_encoders().push_back(encoder_name_);
          error = "the picture could not be given to the graphics card";
          return false;
        }
        card_frame_->pts = picture->pts;
        card_frame_->pict_type = AV_PICTURE_TYPE_NONE;
        send = card_frame_;
      }
      const int sent = avcodec_send_frame(encoder_, send);
      av_frame_unref(frame_);
      if (sent < 0) {
        failed_encoders().push_back(encoder_name_);
        error = "the encoder refused a frame: " + av_text(sent);
        return false;
      }
      position_ = static_cast<double>(stamp) * av_q2d(input_->streams[video_index_]->time_base);
      if (!drain(error)) return false;
    }
  }

  AVFormatContext* input_ = nullptr;  // the caller's
  AVFormatContext* output_ = nullptr;
  AVCodecContext* decoder_ = nullptr;
  AVCodecContext* encoder_ = nullptr;
  SwsContext* scaler_ = nullptr;
  SwsContext* packer_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVFrame* software_ = nullptr;
  AVFrame* scaled_ = nullptr;
  AVFrame* converted_ = nullptr;
  AVFrame* packed_ = nullptr;
  AVFrame* card_frame_ = nullptr;
  AVPacket* out_packet_ = nullptr;
  std::vector<AVPacket*> early_sound_;  // read before the first picture opened the output
  HdrToSdrConverter converter_;
  VideoColorInfo color_;
  AVRational rate_{60, 1};
  AVPixelFormat encoder_format_ = AV_PIX_FMT_NONE;
  std::string path_;
  std::string encoder_name_;
  int video_index_ = -1;
  int sound_index_ = -1;
  int width_ = 0;
  int height_ = 0;
  bool fragmented_ = false;
  bool live_ = false;
  bool card_ = false;
  bool hdr_ = false;
  bool tonemap_ = false;
  bool fix_packets_ = false;
  bool converter_ready_ = false;
  bool header_written_ = false;
  int64_t header_end_ = 0;
  int64_t last_picture_ = -1;
  int64_t last_sound_ = INT64_MIN;
  double position_ = 0.0;
};

struct PacketOwner {
  AVPacket* packet = av_packet_alloc();
  ~PacketOwner() { av_packet_free(&packet); }
};

bool copy_once(const ExportJob& job, const std::string& part, bool hardware,
               const std::function<void(double)>& progress, std::string& encoder, std::string& error, bool& on_card) {
  struct Input {
    AVFormatContext* format = nullptr;
    ~Input() { avformat_close_input(&format); }
  } input;
  if (avformat_open_input(&input.format, job.input.c_str(), nullptr, nullptr) < 0 ||
      avformat_find_stream_info(input.format, nullptr) < 0) {
    return false;
  }
  PacketOwner owner;
  CopyPipeline copy;
  if (!owner.packet || !copy.open(input.format, part, job.fragmented_preview, false, hardware, error)) return false;
  on_card = copy.on_card();
  // A fragmented source names no length of its own, so the job does.
  const double length =
      input.format->duration > 0 ? static_cast<double>(input.format->duration) / AV_TIME_BASE : job.end;
  double reported = 0.0;
  int read = 0;
  while ((read = av_read_frame(input.format, owner.packet)) >= 0) {
    const bool taken = copy.packet(owner.packet, error);
    av_packet_unref(owner.packet);
    if (!taken) return false;
    const double share = length > 0.0 ? std::clamp(copy.position() / length, 0.0, 1.0) : 0.0;
    if (progress && share - reported >= 0.01) progress(reported = share);
  }
  if (!copy.finish(error)) return false;
  encoder = copy.encoder_name();
  return true;
}

// ---- Live

struct LiveAsk {
  std::string input;
  std::string output;
};

struct LiveState {
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<LiveAsk> asks;
  Clock::time_point heard = Clock::now();
  bool closed = false;

  // Nobody is watching: the shell's pipe closed, or the page has not asked for a while.
  bool over_locked() const { return closed || Clock::now() - heard > std::chrono::seconds(8); }
  bool over() {
    std::lock_guard<std::mutex> lock(mutex);
    return over_locked();
  }
  bool newer() {
    std::lock_guard<std::mutex> lock(mutex);
    return !asks.empty();
  }
};

// Read with ReadFile, not the C runtime: a thread blocked inside `std::cin` holds the lock that exit
// takes to flush the streams, and the process would never end.
void read_asks(LiveState& state) {
  const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
  std::string pending;
  char buffer[4096];
  DWORD got = 0;
  while (ReadFile(input, buffer, sizeof(buffer), &got, nullptr) && got > 0) {
    pending.append(buffer, got);
    std::lock_guard<std::mutex> lock(state.mutex);
    state.heard = Clock::now();
    for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
      std::string line = pending.substr(0, end);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const size_t tab = line.find('\t');
      if (tab != std::string::npos) state.asks.push_back({line.substr(0, tab), line.substr(tab + 1)});
    }
    state.changed.notify_all();
  }
  std::lock_guard<std::mutex> lock(state.mutex);
  state.closed = true;
  state.changed.notify_all();
}

// The chunk being written: read to its end, then as it grows. It ends when its writer lets go of it.
class GrowingFile {
 public:
  GrowingFile(const std::string& path, LiveState& state) : path_(wide_path(path)), state_(state) {
    file_ = CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, 0, nullptr);
  }
  GrowingFile(const GrowingFile&) = delete;
  GrowingFile& operator=(const GrowingFile&) = delete;
  ~GrowingFile() {
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
  }
  bool ok() const { return file_ != INVALID_HANDLE_VALUE; }
  int64_t size() const {
    LARGE_INTEGER bytes{};
    return GetFileSizeEx(file_, &bytes) ? bytes.QuadPart : 0;
  }
  int64_t position() const { return position_; }

  static int read(void* opaque, uint8_t* buffer, int size) {
    auto* self = static_cast<GrowingFile*>(opaque);
    const auto quiet_since = Clock::now();
    while (true) {
      // Asked before the read, so the last bytes of a writer that has just finished are still read.
      const bool written = self->being_written();
      DWORD got = 0;
      if (!ReadFile(self->file_, buffer, static_cast<DWORD>(size), &got, nullptr)) return AVERROR(EIO);
      if (got > 0) {
        self->position_ += got;
        return static_cast<int>(got);
      }
      if (!written || self->state_.over()) return AVERROR_EOF;
      if (self->state_.newer() && Clock::now() - quiet_since > std::chrono::seconds(1)) return AVERROR_EOF;
      Sleep(15);
    }
  }

 private:
  bool being_written() const {
    const HANDLE probe = CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                     OPEN_EXISTING, 0, nullptr);
    if (probe == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(probe);
    return false;
  }

  std::wstring path_;
  LiveState& state_;
  HANDLE file_ = INVALID_HANDLE_VALUE;
  int64_t position_ = 0;
};

void say(const std::string& line) {
  std::printf("%s\n", line.c_str());
  std::fflush(stdout);
}

bool live_once(const LiveAsk& ask, bool hardware, LiveState& state, bool& ready, bool& on_card, std::string& error) {
  GrowingFile file(ask.input, state);
  if (!file.ok()) {
    error = "the footage is not there";
    return false;
  }
  struct Reader {
    AVIOContext* io = nullptr;
    AVFormatContext* format = nullptr;
    ~Reader() {
      avformat_close_input(&format);
      if (io) av_freep(&io->buffer);
      avio_context_free(&io);
    }
  } reader;
  constexpr int kBuffer = 256 * 1024;
  auto* buffer = static_cast<unsigned char*>(av_malloc(kBuffer));
  reader.io = buffer ? avio_alloc_context(buffer, kBuffer, 0, &file, &GrowingFile::read, nullptr, nullptr) : nullptr;
  reader.format = avformat_alloc_context();
  if (!reader.io || !reader.format) {
    error = "out of memory";
    return false;
  }
  reader.io->seekable = 0;
  reader.format->pb = reader.io;
  const int64_t there = file.size();
  // The headers name everything the copy needs, so the stream probe (which decodes) is left out.
  if (avformat_open_input(&reader.format, nullptr, av_find_input_format("mp4"), nullptr) < 0) {
    error = "the footage could not be read";
    return false;
  }
  CopyPipeline copy;
  if (!copy.open(reader.format, ask.output, true, true, hardware, error)) {
    if (error.empty()) error = "this footage cannot be shown live";
    return false;
  }
  on_card = copy.on_card();

  // What the chunk already holds is read past, not decoded: the copy starts on the keyframe before
  // the last one, so Live opens near the edge however long the chunk has been running.
  struct Held {
    std::deque<AVPacket*> packets;
    ~Held() {
      for (AVPacket*& packet : packets) av_packet_free(&packet);
    }
  } held;
  size_t last_key = 0;
  bool have_key = false;
  bool ended = false;
  while (file.position() < there) {
    AVPacket* packet = av_packet_alloc();
    if (!packet || av_read_frame(reader.format, packet) < 0) {
      av_packet_free(&packet);
      ended = true;
      break;
    }
    if (packet->stream_index == copy.video_index() && (packet->flags & AV_PKT_FLAG_KEY)) {
      for (; have_key && last_key > 0; --last_key) {
        av_packet_free(&held.packets.front());
        held.packets.pop_front();
      }
      last_key = held.packets.size();
      have_key = true;
    }
    held.packets.push_back(packet);
  }

  const auto feed = [&](AVPacket* packet) {
    if (!copy.packet(packet, error)) return false;
    if (!ready && copy.readable()) {
      ready = true;
      say("LIVE_READY " + ask.output);
    }
    return true;
  };
  for (AVPacket* packet : held.packets) {
    if (!feed(packet)) return false;
  }
  PacketOwner owner;
  while (!ended && owner.packet && av_read_frame(reader.format, owner.packet) >= 0) {
    const bool taken = feed(owner.packet);
    av_packet_unref(owner.packet);
    if (!taken) return false;
  }
  if (state.over()) return true;
  if (!copy.finish(error)) return false;
  if (!ready) {
    ready = true;
    say("LIVE_READY " + ask.output);
  }
  return true;
}

}  // namespace

bool media_preview_copy(const ExportJob& job, const std::function<void(double)>& progress, std::string& encoder,
                        std::string& error) {
  // Somebody is waiting for this picture; the other media jobs keep the background mode.
  SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
  const std::string part = job.output + ".part";
  const auto began = Clock::now();
  bool hardware = true;
  while (true) {
    const size_t failed_before = failed_encoders().size();
    error.clear();
    bool on_card = false;
    if (copy_once(job, part, hardware, progress, encoder, error, on_card)) {
      if (!MoveFileExW(wide_path(part).c_str(), wide_path(job.output).c_str(), MOVEFILE_REPLACE_EXISTING)) {
        error = "the copy could not be put in place";
        break;
      }
      const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count();
      BX_LOG_NOTE("preview copy: %s, decoded %s, %lld ms", encoder.c_str(), on_card ? "on the card" : "in software",
                  static_cast<long long>(took));
      return true;
    }
    if (failed_encoders().size() > failed_before) {
      BX_LOG_WARN("preview copy: %s; trying the next encoder", error.c_str());
      continue;  // the same copy with the next encoder
    }
    if (!error.empty()) BX_LOG_WARN("preview copy: %s%s", error.c_str(), on_card ? "; trying in software" : "");
    if (!on_card) break;
    hardware = false;
  }
  DeleteFileW(wide_path(part).c_str());
  return false;
}

int media_live_main() {
  media_install_log_callback();
  SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
  static LiveState state;  // the reading thread outlives this call
  std::thread([] { read_asks(state); }).detach();

  std::deque<std::string> outputs;
  while (true) {
    LiveAsk ask;
    {
      std::unique_lock<std::mutex> lock(state.mutex);
      state.changed.wait_for(lock, std::chrono::seconds(1), [] { return state.closed || !state.asks.empty(); });
      if (state.over_locked()) break;
      if (state.asks.empty()) continue;
      ask = state.asks.front();
      state.asks.pop_front();
    }
    outputs.push_back(ask.output);
    // The page has read past a copy two chunks old.
    while (outputs.size() > 2) {
      DeleteFileW(wide_path(outputs.front()).c_str());
      outputs.pop_front();
    }
    bool ready = false;
    bool on_card = false;
    std::string error;
    const auto try_live = [&](bool hardware) {
      while (true) {
        const size_t failed_before = failed_encoders().size();
        error.clear();
        const bool ok = live_once(ask, hardware, state, ready, on_card, error);
        if (ok || ready || failed_encoders().size() == failed_before) return ok;
        BX_LOG_WARN("live copy: %s; trying the next encoder", error.c_str());
      }
    };
    bool ok = try_live(true);
    if (!ok && on_card && !ready) {
      BX_LOG_WARN("live copy: %s; trying in software", error.c_str());
      error.clear();
      ok = try_live(false);
    }
    if (!ok) {
      BX_LOG_WARN("live copy: %s", error.c_str());
      if (!ready) say("LIVE_FAIL " + ask.output + "\t" + error);
    }
  }
  for (const std::string& output : outputs) DeleteFileW(wide_path(output).c_str());
  return 0;
}

}  // namespace bx
