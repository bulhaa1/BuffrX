// Every BX_LOG_* in this file belongs to the media log (shared/log.h).
#define BX_LOG_AREA "media"
#include "media.h"
#include "mp4_edit.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "audio_layout.h"
#include "hdr_thumbnail.h"
#include "log_policy.h"
#include "packet_hash.h"
#include "screenshot.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include "../shared/files.h"
#include "../shared/log.h"

namespace bx {

namespace {

// FFmpeg is not thread-safe. The engine decodes on several threads at once - the library listing on
// a pipe reader, a clip's thumbnail on another, the trim worker on its own - and two decoders
// running at the same time crash the process, which is what "the engine stops responding and
// starts working again" turned out to be.
//
// One lock for all of it. The media work is the slow part anyway, and the lock is NOT the engine
// lock: the engine keeps ticking, the watchdog keeps watching and the hotkeys keep working while a
// trim holds it.
//
// Historical constraint before media_gate.h introduced recursive locking for nested exports:
// The lock is not recursive, so nothing may call a public media function while holding it. A trim
// is a one-file join and wants the same copy as a concat, so the copy is a separate worker the two
// public entry points call - the first version took the lock in the trim and then called the
// concat, which took it again, and the engine hung on every clip it saved.
//
// The lock has a deadline. A decode that hangs - a damaged file, a file a writer still holds - would
// otherwise hold it for good, and every listing, thumbnail and save would queue behind it: the engine
// alive, its library answering nobody. Waiting callers give up with an answer instead. A save's trim
// waits much longer than a thumbnail, because the user was promised that clip.

const char* kMediaBusy = "the media work is busy; try again in a moment";

// Takes the media lock within `wait`, or reports that it could not.
class MediaLock {
public:
  explicit MediaLock(std::chrono::seconds wait) : owned_(media_lock().try_lock_for(wait)) {}
  ~MediaLock() {
    if (owned_) media_lock().unlock();
  }
  MediaLock(const MediaLock&) = delete;
  MediaLock& operator=(const MediaLock&) = delete;
  bool owned() const { return owned_; }

private:
  bool owned_;
};

// The copy itself, with no lock of its own: the two public entry points hold the media lock while
// they call it. A trim is a one-file join, so it needs the same worker.
bool concat_files(const std::vector<std::string>& files, const std::string& output_path, double start_in_first,
                  double end_in_last, std::string& error, double* first_keyframe_seconds = nullptr,
                  size_t* dropped_head = nullptr, bool rate_may_differ = false,
                  const std::vector<int>* audio_map = nullptr, bool video_aligned_seams = false,
                  const std::vector<std::string>* own_first_files = nullptr, int spare_track = -1,
                  const std::vector<SpareSpan>* spare_spans = nullptr);

std::string av_error(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {0};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

const char* codec_name(AVCodecID id) {
  const AVCodecDescriptor* descriptor = avcodec_descriptor_get(id);
  return descriptor && descriptor->name ? descriptor->name : "unknown";
}

struct Input {
  AVFormatContext* format = nullptr;

  ~Input() {
    if (format) avformat_close_input(&format);
  }
};

// FFmpeg's own log callback writes to stderr, so a demuxer that complains about a file complains once
// per open: `[mov,mp4,m4a,3gp,3g2,mj2] UDTA parsing failed retrying raw` printed for every clip on
// every listing, and with no callback installed nothing could route it.
// This one routes what went wrong into the engine log with a stable prefix and says a warning once, so
// the noise of a listing cannot flood the log while a real failure still names itself.
//
// Decoding is not touched: the av_log level is left exactly as the runtime set it, and this only
// chooses where a message that was already produced goes.
std::once_flag g_ffmpeg_log_once;
std::mutex g_ffmpeg_log_mutex;
std::set<std::string> g_ffmpeg_log_said;

void ffmpeg_log_callback(void* avcl, int level, const char* format, va_list args) {
  (void)avcl;
  // Only what went wrong: INFO and below is per-frame chatter (a frame rate note per stream, a
  // "guessed channel layout" per open) and never explains anything the log needs.
  if (level > AV_LOG_WARNING || level == AV_LOG_QUIET) return;
  char body[1024];
  std::vsnprintf(body, sizeof(body), format, args);
  std::string text = body;
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  if (text.empty()) return;
  // Errors are never dropped or folded: they are the lines that explain a file that will not read.
  // The one exception is the pair libaom prints once per packet while avformat_find_stream_info
  // probes an AV1 stream whose level it refuses (563 lines in one second for one thumbnail): said
  // once, then folded like a warning.
  const bool probe_chatter = text.find("Failed to decode frame: Corrupt frame detected") != std::string::npos ||
                             text.find("Additional information: No sequence header") != std::string::npos;
  if (level <= AV_LOG_ERROR && !probe_chatter) {
    BX_LOG_ERROR("ffmpeg: %s", text.c_str());
    return;
  }
  {
    // A bounded set of what has already been said. A demuxer repeats the same complaint for every
    // file it opens, and 90 clips meant 90 identical lines per listing. It is cleared rather than
    // grown so a long run cannot leak; the worst case is one repeated line per 128 messages.
    std::lock_guard<std::mutex> lock(g_ffmpeg_log_mutex);
    if (g_ffmpeg_log_said.size() >= 128) g_ffmpeg_log_said.clear();
    if (!g_ffmpeg_log_said.insert(text).second) return;
  }
  // A demuxer retrying a tag it could not parse is not a failure of the clip: it is debug, once.
  if (text.find("UDTA parsing failed") != std::string::npos) {
    BX_LOG_DEBUG("ffmpeg: %s", text.c_str());
  } else if (ffmpeg_warning_is_routine(text)) {
    BX_LOG_INFO("ffmpeg: %s", text.c_str());
  } else {
    BX_LOG_WARN("ffmpeg: %s", text.c_str());
  }
}

bool open_input(const std::string& path, Input& input, std::string& error) {
  // Every open goes through here, so this is also where the engine's log callback is guaranteed to be
  // in place, including in the short-lived --media-* processes.
  media_install_log_callback();
  const int result = avformat_open_input(&input.format, path.c_str(), nullptr, nullptr);
  if (result < 0) {
    error = "the file could not be opened: " + av_error(result);
    return false;
  }
  const int streams = avformat_find_stream_info(input.format, nullptr);
  if (streams < 0) {
    error = "the file has no readable streams: " + av_error(streams);
    return false;
  }
  return true;
}

// What a copy must know about one file before it opens the output (media_math.h's StreamSignature): the
// first video stream's codec, geometry, rate, color facts, mastering/content-light metadata and codec
// initialization, and the first audio stream's rate and layout. False when the file has no video: a
// chunk of the ring always does.
bool read_signature(AVFormatContext* format, StreamSignature& out) {
  const int video = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0) return false;
  const AVStream* stream = format->streams[video];
  const AVCodecParameters* parameters = stream->codecpar;
  out.codec_id = static_cast<int>(parameters->codec_id);
  out.width = parameters->width;
  out.height = parameters->height;
  out.pix_fmt = parameters->format;
  const AVRational rate = stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
                              ? stream->avg_frame_rate
                              : stream->r_frame_rate;
  out.frame_rate = Rational{rate.num, rate.den};
  out.time_base = Rational{stream->time_base.num, stream->time_base.den};
  out.color = media_color_from_codecpar(parameters);
  out.chroma_location = static_cast<int>(parameters->chroma_location);
  out.profile = parameters->profile;
  out.level = parameters->level;
  out.codec_extradata.clear();
  if (parameters->extradata && parameters->extradata_size > 0) {
    out.codec_extradata.assign(parameters->extradata, parameters->extradata + parameters->extradata_size);
  }
  // Stream-level HDR metadata lives in coded side data when the container and pinned demuxers expose
  // it; a malformed side-data size is ignored rather than read past. Structs are copied to locals
  // and compared field by field, never as raw bytes.
  out.mastering = MasteringDisplayMetadata{};
  if (const AVPacketSideData* side_data =
          av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data,
                                  AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
      side_data && side_data->data && side_data->size >= sizeof(AVMasteringDisplayMetadata)) {
    AVMasteringDisplayMetadata mastering{};
    std::memcpy(&mastering, side_data->data, sizeof(mastering));
    if (mastering.has_primaries) {
      out.mastering.has_primaries = true;
      for (int component = 0; component < 3; ++component) {
        for (int axis = 0; axis < 2; ++axis) {
          const AVRational& value = mastering.display_primaries[component][axis];
          out.mastering.primaries[component][axis] = Rational{value.num, value.den};
        }
      }
      out.mastering.white_point[0] = Rational{mastering.white_point[0].num, mastering.white_point[0].den};
      out.mastering.white_point[1] = Rational{mastering.white_point[1].num, mastering.white_point[1].den};
    }
    if (mastering.has_luminance) {
      out.mastering.has_luminance = true;
      out.mastering.min_luminance = Rational{mastering.min_luminance.num, mastering.min_luminance.den};
      out.mastering.max_luminance = Rational{mastering.max_luminance.num, mastering.max_luminance.den};
    }
  }
  out.content_light = ContentLightMetadata{};
  if (const AVPacketSideData* side_data =
          av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data,
                                  AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
      side_data && side_data->data && side_data->size >= sizeof(AVContentLightMetadata)) {
    AVContentLightMetadata light{};
    std::memcpy(&light, side_data->data, sizeof(light));
    if (light.MaxCLL != 0 || light.MaxFALL != 0) {
      out.content_light.present = true;
      out.content_light.max_cll = light.MaxCLL;
      out.content_light.max_fall = light.MaxFALL;
    }
  }
  out.audio_streams = 0;
  for (unsigned index = 0; index < format->nb_streams; ++index) {
    if (format->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) ++out.audio_streams;
  }
  const int audio = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (audio >= 0) {
    const AVCodecParameters* audio_parameters = format->streams[audio]->codecpar;
    out.sample_rate = audio_parameters->sample_rate;
    out.channel_layout = static_cast<uint64_t>(audio_parameters->ch_layout.u.mask);
  }
  return true;
}

}  // namespace

void media_install_log_callback() {
  std::call_once(g_ffmpeg_log_once, [] { av_log_set_callback(ffmpeg_log_callback); });
}

bool media_keyframes(const std::string& path, std::vector<double>& times, std::string& error) {
  times.clear();
  std::unique_lock<std::recursive_timed_mutex> lock(media_lock(), std::defer_lock);
  if (!lock.try_lock_for(kSaveWait)) {
    error = kMediaBusy;
    return false;
  }
  Input input;
  if (!open_input(path, input, error)) return false;
  AVFormatContext* format = input.format;
  const int video = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0) {
    error = "the file has no video stream";
    return false;
  }
  const AVRational base = format->streams[video]->time_base;
  AVPacket* packet = av_packet_alloc();
  if (!packet) {
    error = "out of memory";
    return false;
  }
  while (av_read_frame(format, packet) >= 0) {
    if (packet->stream_index == video && (packet->flags & AV_PKT_FLAG_KEY)) {
      const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
      if (stamp != AV_NOPTS_VALUE) {
        times.push_back(stamp * av_q2d(base));
        if (times.size() >= 5000) {
          av_packet_unref(packet);
          break;
        }
      }
    }
    av_packet_unref(packet);
  }
  av_packet_free(&packet);
  std::sort(times.begin(), times.end());
  times.erase(std::unique(times.begin(), times.end()), times.end());
  return true;
}

MediaInfo media_probe(const std::string& path, std::chrono::seconds wait) {
  MediaInfo info;
  const MediaLock lock(wait);
  if (!lock.owned()) {
    info.reason = kMediaBusy;
    return info;
  }
  Input input;
  if (!open_input(path, input, info.reason)) return info;

  if (input.format->duration != AV_NOPTS_VALUE) {
    info.duration_seconds = static_cast<double>(input.format->duration) / AV_TIME_BASE;
  }
  const int video = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video >= 0) {
    const AVCodecParameters* parameters = input.format->streams[video]->codecpar;
    info.width = parameters->width;
    info.height = parameters->height;
    info.video_codec = codec_name(parameters->codec_id);
    info.video_color = media_color_from_codecpar(parameters);
    info.video_kbps = static_cast<int>(parameters->bit_rate / 1000);
  }
  int64_t audio_bits = 0;
  const int audio = av_find_best_stream(input.format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (audio >= 0) {
    const AVCodecParameters* parameters = input.format->streams[audio]->codecpar;
    info.audio_codec = codec_name(parameters->codec_id);
    audio_bits += parameters->bit_rate > 0 ? parameters->bit_rate : 160000;
  }
  if (video < 0 && audio < 0) {
    info.reason = "the file has neither a video nor an audio stream";
    return info;
  }
  int audio_streams = 0;
  for (unsigned index = 0; index < input.format->nb_streams; ++index) {
    if (input.format->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) ++audio_streams;
  }
  info.audio_stream_count = audio_streams;
  info.ok = true;
  // Matroska rarely records a per-stream rate; the container's average less the sound is close.
  if (info.video_kbps <= 0 && input.format->bit_rate > 0) {
    info.video_kbps = static_cast<int>(std::max<int64_t>(0, input.format->bit_rate - audio_bits) / 1000);
  }
  return info;
}

bool video_packets_need_fixing(const AVCodecParameters* parameters) {
  return parameters && parameters->codec_id == AV_CODEC_ID_AV1;
}

int send_video_packet(AVCodecContext* decoder, const AVPacket* packet, bool fix) {
  if (!fix || !packet || !packet->data) return avcodec_send_packet(decoder, packet);
  const int level = av1_level(packet->data, static_cast<size_t>(packet->size));
  if (level < 20 || level > 23) return avcodec_send_packet(decoder, packet);
  // Only packets that carry a sequence header (keyframes) are copied; the demuxer's own stays as read.
  AVPacket* copy = av_packet_clone(packet);
  if (!copy) return AVERROR(ENOMEM);
  int result = av_packet_make_writable(copy);
  if (result >= 0) {
    av1_unconstrain_level(copy->data, static_cast<size_t>(copy->size));
    result = avcodec_send_packet(decoder, copy);
  }
  av_packet_free(&copy);
  return result;
}

namespace {

// The decode profiles of the codecs BuffrX records, as Microsoft's headers define them. Written out here
// because the pinned SDK headers do not all carry AV1's.
constexpr GUID kDecodeH264 = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr GUID kDecodeHevcMain = {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
constexpr GUID kDecodeHevcMain10 = {0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};
constexpr GUID kDecodeAv1Profile0 = {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};

AVPixelFormat pick_d3d11(AVCodecContext*, const AVPixelFormat* formats) {
  for (; *formats != AV_PIX_FMT_NONE; ++formats) {
    if (*formats == AV_PIX_FMT_D3D11) return *formats;
  }
  return AV_PIX_FMT_NONE;
}

// The first card whose driver says it decodes `profile`. A laptop's first card may be too old for AV1 when
// its second is not. Cards are opened as they are needed and kept: opening one is most of a decoder's cost.
// shortcut: a card that is reset stays dead here until the process ends, and its files decode in software.
// Media work runs in short processes; open it again here if a long-lived one ever decodes.
AVBufferRef* d3d11_decode_device(const GUID& profile, DXGI_FORMAT format) {
  static std::vector<AVBufferRef*> cards;
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return nullptr;
  AVBufferRef* found = nullptr;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT index = 0; !found && factory->EnumAdapters1(index, &adapter) == S_OK; ++index) {
    DXGI_ADAPTER_DESC1 description{};
    const bool real = SUCCEEDED(adapter->GetDesc1(&description)) && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
    adapter->Release();
    if (index == cards.size()) {
      AVBufferRef* made = nullptr;
      if (real) av_hwdevice_ctx_create(&made, AV_HWDEVICE_TYPE_D3D11VA, std::to_string(index).c_str(), nullptr, 0);
      cards.push_back(made);
    }
    if (!cards[index]) continue;
    const auto* context = reinterpret_cast<const AVHWDeviceContext*>(cards[index]->data);
    ID3D11VideoDevice* video = static_cast<const AVD3D11VADeviceContext*>(context->hwctx)->video_device;
    BOOL taken = FALSE;
    if (video && SUCCEEDED(video->CheckVideoDecoderFormat(&profile, format, &taken)) && taken) found = cards[index];
  }
  factory->Release();
  return found;
}

}  // namespace

AVCodecContext* open_d3d11_decoder(const AVCodecParameters* parameters, AVRational time_base) {
  const char* off = std::getenv("BUFFRX_NO_HW_DECODE");
  if ((off && std::strcmp(off, "1") == 0) || media_name_refused("d3d11va")) return nullptr;
  // Cards decode 4:2:0 video-range pictures; anything else is the processor's. A live file does not say its
  // format before the first picture (AV_PIX_FMT_NONE), and is always one of ours.
  const auto format = static_cast<AVPixelFormat>(parameters->format);
  const bool deep = format == AV_PIX_FMT_YUV420P10LE || format == AV_PIX_FMT_P010LE ||
                    parameters->profile == AV_PROFILE_HEVC_MAIN_10 || parameters->bits_per_raw_sample > 8;
  if (!deep && format != AV_PIX_FMT_NONE && format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_NV12) return nullptr;
  const GUID* profile = nullptr;
  if (parameters->codec_id == AV_CODEC_ID_H264 && !deep) profile = &kDecodeH264;
  if (parameters->codec_id == AV_CODEC_ID_HEVC) profile = deep ? &kDecodeHevcMain10 : &kDecodeHevcMain;
  if (parameters->codec_id == AV_CODEC_ID_AV1) profile = &kDecodeAv1Profile0;
  AVBufferRef* device = profile ? d3d11_decode_device(*profile, deep ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12) : nullptr;
  // By name: FFmpeg's default AV1 decoder is a processor one, and only the decoder named "av1" reaches the card.
  const char* name = avcodec_get_name(parameters->codec_id);
  const AVCodec* codec = device ? avcodec_find_decoder_by_name(name) : nullptr;
  AVCodecContext* context = codec ? avcodec_alloc_context3(codec) : nullptr;
  if (!context) return nullptr;
  if (avcodec_parameters_to_context(context, parameters) >= 0) {
    context->pkt_timebase = time_base;
    context->hw_device_ctx = av_buffer_ref(device);
    context->get_format = pick_d3d11;
    context->thread_count = 1;  // the card does the work
    if (avcodec_open2(context, codec, nullptr) >= 0) {
      BX_LOG_NOTE("decoding %s on the graphics card (d3d11va: d3d11 frames, %s readback)", name,
                  deep ? "p010le" : "nv12");
      return context;
    }
  }
  avcodec_free_context(&context);
  return nullptr;
}

bool decodes_on_d3d11(const AVCodecContext* decoder) {
  return decoder && decoder->hw_device_ctx &&
         reinterpret_cast<const AVHWDeviceContext*>(decoder->hw_device_ctx->data)->type == AV_HWDEVICE_TYPE_D3D11VA;
}

bool read_back_frame(const AVFrame* card, AVFrame* software) {
  // Probe only: makes a card decoder that opened fail on its first read-back, so the software retry runs.
  if (const char* fail = std::getenv("BUFFRX_TEST_FAIL_HW_DECODE");
      fail && std::strcmp(fail, "1") == 0 && GetEnvironmentVariableA("BUFFRX_DATA_ROOT", nullptr, 0) > 0) {
    return false;
  }
  av_frame_unref(software);
  if (av_hwframe_transfer_data(software, card, 0) < 0) return false;
  if (card->format != AV_PIX_FMT_D3D11) {
    software->pts = card->pts;
    return true;
  }
  // FFmpeg crops a card's frame on the right and bottom only; the left and top are cut here.
  return av_frame_copy_props(software, card) >= 0 &&
         av_frame_apply_cropping(software, AV_FRAME_CROP_UNALIGNED) >= 0;
}

bool encoder_is_usable(const AVCodecContext* encoder) {
  // Direct3D 12's encoders write their parameter sets in the bitstream itself, so they have no extradata at open.
  const bool in_band_headers = encoder->codec && encoder->codec->name &&
                               std::strstr(encoder->codec->name, "_d3d12va") != nullptr;
  if (!in_band_headers && (encoder->flags & AV_CODEC_FLAG_GLOBAL_HEADER) && encoder->extradata_size <= 0) return false;
  const AVPacketSideData* crop =
      av_packet_side_data_get(encoder->coded_side_data, encoder->nb_coded_side_data, AV_PKT_DATA_FRAME_CROPPING);
  if (!crop || crop->size < 16) return true;
  uint32_t edges[4];  // top, bottom, left, right
  std::memcpy(edges, crop->data, sizeof(edges));
  return edges[0] == 0 && edges[1] <= 2 && edges[2] == 0 && edges[3] == 0;
}

bool give_card_frames(AVCodecContext* encoder, int pixels) {
  if (media_name_refused("d3d12va")) return false;
  const auto sw_format = static_cast<AVPixelFormat>(pixels);
  if (sw_format != AV_PIX_FMT_NV12 && sw_format != AV_PIX_FMT_P010LE) return false;
  static AVBufferRef* const device = [] {
    AVBufferRef* made = nullptr;
    return av_hwdevice_ctx_create(&made, AV_HWDEVICE_TYPE_D3D12VA, nullptr, nullptr, 0) >= 0 ? made : nullptr;
  }();
  AVBufferRef* frames = device ? av_hwframe_ctx_alloc(device) : nullptr;
  if (!frames) return false;
  auto* context = reinterpret_cast<AVHWFramesContext*>(frames->data);
  context->format = AV_PIX_FMT_D3D12;
  context->sw_format = sw_format;
  context->width = encoder->width;
  context->height = encoder->height;
  if (av_hwframe_ctx_init(frames) < 0) {
    av_buffer_unref(&frames);
    return false;
  }
  encoder->hw_frames_ctx = frames;  // released with the encoder
  encoder->pix_fmt = AV_PIX_FMT_D3D12;
  return true;
}

int encoder_input_format(const AVCodecContext* encoder) {
  if (!encoder->hw_frames_ctx) return encoder->pix_fmt;
  return reinterpret_cast<const AVHWFramesContext*>(encoder->hw_frames_ctx->data)->sw_format;
}

bool learn_video_format(AVFormatContext* format, int stream_index) {
  AVStream* stream = format->streams[stream_index];
  AVCodecParameters* parameters = stream->codecpar;
  if (parameters->format != AV_PIX_FMT_NONE) return true;
  const AVCodec* codec = avcodec_find_decoder(parameters->codec_id);
  AVCodecContext* decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
  AVPacket* packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  bool learned = false;
  if (decoder && packet && frame && avcodec_parameters_to_context(decoder, parameters) >= 0) {
    decoder->thread_count = 1;
    if (avcodec_open2(decoder, codec, nullptr) >= 0) {
      av_seek_frame(format, stream_index, 0, AVSEEK_FLAG_BACKWARD);
      const bool fix = video_packets_need_fixing(parameters);
      // A keyframe and a few frames are all a decoder needs; a stream that gives nothing in this many
      // packets will not give a frame later either.
      for (int read = 0; !learned && read < 512 && av_read_frame(format, packet) >= 0; ++read) {
        if (packet->stream_index == stream_index && send_video_packet(decoder, packet, fix) >= 0 &&
            avcodec_receive_frame(decoder, frame) >= 0) {
          parameters->format = frame->format;
          if (parameters->width <= 0) parameters->width = frame->width;
          if (parameters->height <= 0) parameters->height = frame->height;
          learned = true;
        }
        av_packet_unref(packet);
      }
      av_seek_frame(format, stream_index, 0, AVSEEK_FLAG_BACKWARD);
    }
  }
  av_frame_free(&frame);
  av_packet_free(&packet);
  avcodec_free_context(&decoder);
  return learned;
}

namespace {

// One frame of a file, decoded at `at_seconds` and scaled to fit a `box`-pixel square, as BGRA. The
// library's thumbnails and the interface's previews both come through here: one FFmpeg decode path.
bool decode_frame_bgra(const std::string& path, double at_seconds, int box, std::vector<uint8_t>& pixels,
                       int& out_width, int& out_height, std::string& error) {
  Input input;
  if (!open_input(path, input, error)) return false;

  const int video = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0) {
    error = "the file has no video stream";
    return false;
  }
  AVStream* stream = input.format->streams[video];
  const VideoColorInfo stream_color = media_color_from_codecpar(stream->codecpar);
  const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
  if (!codec) {
    error = std::string("no decoder for ") + codec_name(stream->codecpar->codec_id);
    return false;
  }
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  if (!decoder) {
    error = "the decoder could not be allocated";
    return false;
  }
  // One thread. A thumbnail is a single frame: FFmpeg's default is one thread per core, so every
  // decode of every clip in a listing spawned two dozen threads, and the engine reached a hundred
  // and fifty before a thread could not be created any more - which is a C++ exception, and an
  // exception nobody catches at that point ends the process. The frame is wanted, not the speed.
  decoder->thread_count = 1;
  bool ok = false;
  AVFrame* frame = av_frame_alloc();
  AVPacket* packet = av_packet_alloc();
  SwsContext* scaler = nullptr;
  do {
    if (!frame || !packet) {
      error = "out of memory";
      break;
    }
    if (avcodec_parameters_to_context(decoder, stream->codecpar) < 0 || avcodec_open2(decoder, codec, nullptr) < 0) {
      error = "the decoder could not be opened";
      break;
    }
    // Seek to the keyframe at or before the requested moment; the first frame that decodes after that
    // is the one. A clip shorter than the request simply gives its last frames.
    const double duration = input.format->duration != AV_NOPTS_VALUE
                                ? static_cast<double>(input.format->duration) / AV_TIME_BASE
                                : 0.0;
    const double moment = duration > 0.0 ? std::min(at_seconds, duration * 0.9) : at_seconds;
    if (moment > 0.0) {
      const int64_t timestamp = static_cast<int64_t>(moment / av_q2d(stream->time_base));
      av_seek_frame(input.format, video, timestamp, AVSEEK_FLAG_BACKWARD);
      avcodec_flush_buffers(decoder);
    }

    bool decoded = false;
    const bool fix = video_packets_need_fixing(stream->codecpar);
    while (!decoded && av_read_frame(input.format, packet) >= 0) {
      if (packet->stream_index == video && send_video_packet(decoder, packet, fix) >= 0) {
        decoded = avcodec_receive_frame(decoder, frame) >= 0;
      }
      av_packet_unref(packet);
    }
    // A single still image (PNG, JPEG) may only come out once the decoder is drained.
    if (!decoded && avcodec_send_packet(decoder, nullptr) >= 0) decoded = avcodec_receive_frame(decoder, frame) >= 0;
    if (!decoded) {
      error = "no frame could be decoded";
      break;
    }

    thumbnail_size(frame->width, frame->height, box, out_width, out_height);
    if (out_width <= 0 || out_height <= 0) {
      error = "the frame has no usable size";
      break;
    }
    HdrThumbnailResult hdr = hdr_frame_to_sdr_bgra(frame, stream_color, out_width, out_height);
    if (hdr.status == HdrThumbnailStatus::converted) {
      pixels = std::move(hdr.bgra);
      ok = true;
      break;
    }
    if (hdr.status != HdrThumbnailStatus::not_applicable) {
      error = hdr.error.empty() ? "the HDR frame could not be converted" : hdr.error;
      break;
    }
    scaler = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format), out_width,
                            out_height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!scaler) {
      error = "the frame could not be scaled";
      break;
    }
    pixels.assign(static_cast<size_t>(out_width) * out_height * 4, 0);
    uint8_t* planes[4] = {pixels.data(), nullptr, nullptr, nullptr};
    int strides[4] = {out_width * 4, 0, 0, 0};
    sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, planes, strides);
    ok = true;
  } while (false);

  if (scaler) sws_freeContext(scaler);
  if (packet) av_packet_free(&packet);
  if (frame) av_frame_free(&frame);
  avcodec_free_context(&decoder);
  return ok;
}

}  // namespace

bool media_thumbnail(const std::string& path, const std::string& output_path, int width, double at_seconds,
                     std::string& error) {
  const MediaLock lock(kInteractiveWait);
  if (!lock.owned()) {
    error = kMediaBusy;
    return false;
  }
  std::vector<uint8_t> pixels;
  int out_width = 0, out_height = 0;
  if (!decode_frame_bgra(path, at_seconds, width, pixels, out_width, out_height, error)) return false;
  // WIC writes the JPEG: the same encoder the screenshot path uses, so there is one image writer.
  return encode_image_wic(pixels.data(), out_width, out_height, output_path, true, error);
}

bool media_loudness(const std::string& path, std::vector<float>& rms_per_second, std::string& error) {
  rms_per_second.clear();
  const MediaLock lock(kInteractiveWait);
  if (!lock.owned()) {
    error = kMediaBusy;
    return false;
  }
  Input input;
  if (!open_input(path, input, error)) return false;
  constexpr size_t kMaxSeconds = 600;
  struct Track {
    AVCodecContext* decoder = nullptr;
    std::vector<double> sum;           // sum of squares per second
    std::vector<uint32_t> count;       // samples per second
    double first = -1.0;               // the first sample's time, so the file's own offset is not a silence
  };
  std::vector<Track> tracks;
  std::vector<int> stream_track(input.format->nb_streams, -1);
  for (unsigned i = 0; i < input.format->nb_streams; ++i) {
    AVStream* stream = input.format->streams[i];
    if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
      stream->discard = AVDISCARD_ALL;
      continue;
    }
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    AVCodecContext* decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!decoder) continue;
    decoder->thread_count = 1;
    if (avcodec_parameters_to_context(decoder, stream->codecpar) < 0 || avcodec_open2(decoder, codec, nullptr) < 0) {
      avcodec_free_context(&decoder);
      continue;
    }
    stream_track[i] = static_cast<int>(tracks.size());
    Track track;
    track.decoder = decoder;
    tracks.push_back(std::move(track));
  }
  AVPacket* packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  if (!packet || !frame) {
    // Nothing was read yet: fail the read rather than report a file with no sound.
    if (frame) av_frame_free(&frame);
    if (packet) av_packet_free(&packet);
    for (Track& track : tracks) avcodec_free_context(&track.decoder);
    error = "out of memory";
    return false;
  }
  auto take = [&](Track& track, AVStream* stream) {
    while (avcodec_receive_frame(track.decoder, frame) >= 0) {
      const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
      const double start = stamp != AV_NOPTS_VALUE ? stamp * av_q2d(stream->time_base) : 0.0;
      if (track.first < 0.0) track.first = start;
      const int channels = std::max(1, frame->ch_layout.nb_channels);
      const AVSampleFormat format = static_cast<AVSampleFormat>(frame->format);
      const bool planar = av_sample_fmt_is_planar(format) != 0;
      const AVSampleFormat packed = av_get_packed_sample_fmt(format);
      for (int s = 0; s < frame->nb_samples; ++s) {
        const double t = start - track.first + static_cast<double>(s) / std::max(1, frame->sample_rate);
        const size_t second = t < 0.0 ? 0 : static_cast<size_t>(t);
        if (second >= kMaxSeconds) break;
        if (track.sum.size() <= second) {
          track.sum.resize(second + 1, 0.0);
          track.count.resize(second + 1, 0);
        }
        for (int c = 0; c < channels; ++c) {
          const int plane = planar ? c : 0;
          const int at = planar ? s : s * channels + c;
          double value = 0.0;
          switch (packed) {
            case AV_SAMPLE_FMT_FLT: value = reinterpret_cast<const float*>(frame->extended_data[plane])[at]; break;
            case AV_SAMPLE_FMT_S16: value = reinterpret_cast<const int16_t*>(frame->extended_data[plane])[at] / 32768.0; break;
            case AV_SAMPLE_FMT_S32: value = reinterpret_cast<const int32_t*>(frame->extended_data[plane])[at] / 2147483648.0; break;
            case AV_SAMPLE_FMT_DBL: value = reinterpret_cast<const double*>(frame->extended_data[plane])[at]; break;
            default: break;
          }
          track.sum[second] += value * value;
          track.count[second] += 1;
        }
      }
      av_frame_unref(frame);
    }
  };
  if (packet && frame) {
    while (av_read_frame(input.format, packet) >= 0) {
      const int index = stream_track[static_cast<size_t>(packet->stream_index)];
      if (index >= 0 && avcodec_send_packet(tracks[static_cast<size_t>(index)].decoder, packet) >= 0) {
        take(tracks[static_cast<size_t>(index)], input.format->streams[packet->stream_index]);
      }
      av_packet_unref(packet);
    }
  }
  for (Track& track : tracks) {
    for (size_t second = 0; second < track.sum.size(); ++second) {
      if (rms_per_second.size() <= second) rms_per_second.resize(second + 1, 0.0f);
      if (track.count[second] == 0) continue;
      const float rms = static_cast<float>(std::sqrt(track.sum[second] / track.count[second]));
      rms_per_second[second] = std::max(rms_per_second[second], rms);
    }
    avcodec_free_context(&track.decoder);
  }
  if (frame) av_frame_free(&frame);
  if (packet) av_packet_free(&packet);
  return true;
}

bool media_decode_image(const std::string& path, int box, std::vector<uint8_t>& bgra, int& width, int& height,
                        std::string& error) {
  const MediaLock lock(kInteractiveWait);
  if (!lock.owned()) {
    error = kMediaBusy;
    return false;
  }
  return decode_frame_bgra(path,0.0, box, bgra, width, height, error);
}

bool media_trim(const std::string& path, const std::string& output_path, double start_seconds, double length_seconds,
                std::string& error, double* first_keyframe_seconds) {
  const MediaLock lock(kSaveWait);
  if (!lock.owned()) {
    error = kMediaBusy;
    return false;
  }
  Input input;
  if (!open_input(path, input, error)) return false;

  const double duration = input.format->duration != AV_NOPTS_VALUE
                              ? static_cast<double>(input.format->duration) / AV_TIME_BASE
                              : 0.0;
  double start = 0.0;
  double length = 0.0;
  if (!trim_range(duration, start_seconds, length_seconds, start, length)) {
    error = "there is nothing to copy in that range";
    return false;
  }
  avformat_close_input(&input.format);  // the copy reopens the file
  // A trim is a one-file join: the same stream copy that starts on the keyframe at or before `start`,
  // shifts every timestamp so the clip begins at 0, maps the streams it keeps, and drops audio from
  // before that keyframe. The old copy kept the source's timestamps (a clip that "started" at 41 s).
  //
  // The copy is the unlocked worker, not media_concat: this function already holds the media lock,
  // and the lock is not recursive.
  return concat_files({path}, output_path, start, start + length, error, first_keyframe_seconds);
}

bool media_concat(const std::vector<std::string>& files, const std::string& output_path, double start_in_first,
                  double end_in_last, std::string& error, double* first_keyframe_seconds, size_t* dropped_head,
                  bool rate_may_differ, const std::vector<int>* audio_map, bool video_aligned_seams,
                  const std::vector<std::string>* own_first_files, int spare_track,
                  const std::vector<SpareSpan>* spare_spans) {
  const MediaLock lock(kSaveWait);
  if (!lock.owned()) {
    error = kMediaBusy;
    return false;
  }
  return concat_files(files, output_path, start_in_first, end_in_last, error, first_keyframe_seconds, dropped_head,
                      rate_may_differ, audio_map, video_aligned_seams, own_first_files, spare_track, spare_spans);
}

namespace {

// The copy itself, with no lock of its own: the two public entry points above hold the media lock
// while they call it.
bool concat_files(const std::vector<std::string>& requested_files, const std::string& output_path, double start_in_first,
                  double end_in_last, std::string& error, double* first_keyframe_seconds, size_t* dropped_head,
                  bool rate_may_differ, const std::vector<int>* audio_map, bool video_aligned_seams,
                  const std::vector<std::string>* own_first_files, int spare_track,
                  const std::vector<SpareSpan>* spare_spans) {
  if (first_keyframe_seconds) *first_keyframe_seconds = -1.0;
  if (dropped_head) *dropped_head = 0;
  if (requested_files.empty()) {
    error = "there are no chunks to join";
    return false;
  }
  // Every file must carry the same stream, and it is known before the output exists: a join across a
  // settings change used to copy the second chunk's packets into the first chunk's codec and write a clip
  // that plays broken, quietly. Codec, size, pixel format, frame rate, sample rate, channel layout and time
  // bases, not just the stream types the mapping below checks.
  std::vector<StreamSignature> signatures;
  for (const std::string& file : requested_files) {
    Input probe;
    if (!open_input(file, probe, error)) return false;
    StreamSignature signature;
    if (!read_signature(probe.format, signature)) {
      error = "a chunk has no video: " + file;
      return false;
    }
    signatures.push_back(signature);
  }
  // Color changes are refused for callers that need every chunk. A Timeline save keeps the run that
  // holds the end of its range and reports the cut, as for any other layout change.
  const size_t color_mismatch = first_stream_color_mismatch(signatures);
  if (!dropped_head && color_mismatch < signatures.size()) {
    const StreamSignature& signature = signatures[color_mismatch];
    const StreamSignature& expected = signatures.back();
    BX_LOG_WARN("chunk color mismatch in %s: depth %d/%d primaries %s/%s transfer %s/%s matrix %s/%s "
                "range %s/%s chroma %d/%d mastering flags %d%d/%d%d content light %d:%u:%u/%d:%u:%u",
                requested_files[color_mismatch].c_str(), signature.color.bit_depth, expected.color.bit_depth,
                color_primaries_name(signature.color.primaries), color_primaries_name(expected.color.primaries),
                color_transfer_name(signature.color.transfer), color_transfer_name(expected.color.transfer),
                color_matrix_name(signature.color.matrix), color_matrix_name(expected.color.matrix),
                color_range_name(signature.color.range), color_range_name(expected.color.range),
                signature.chroma_location, expected.chroma_location, signature.mastering.has_primaries ? 1 : 0,
                signature.mastering.has_luminance ? 1 : 0, expected.mastering.has_primaries ? 1 : 0,
                expected.mastering.has_luminance ? 1 : 0, signature.content_light.present ? 1 : 0,
                signature.content_light.max_cll, signature.content_light.max_fall,
                expected.content_light.present ? 1 : 0, expected.content_light.max_cll,
                expected.content_light.max_fall);
    error = "the chunks do not share one color layout";
    return false;
  }
  // The run that shares the last chunk's stream: all of them when nothing changed. A join across a change is refused unless
  // the caller (a Timeline save) asked for the part that holds the end of its range.
  const size_t from = trailing_compatible_run(signatures, rate_may_differ);
  if (from > 0 && !dropped_head) {
    // The person sees one sentence; whatever asks "why did my clip not save" needs the number that
    // differed, and probing it again by hand is the whole afternoon.
    const StreamSignature& signature = signatures[from - 1];
    const StreamSignature& expected = signatures.back();
    BX_LOG_WARN("chunk layout mismatch in %s: codec %d/%d %dx%d/%dx%d pix %d/%d fps %d/%d/%d/%d "
                "tb %d/%d/%d/%d audio %d/%d layout %llu/%llu tracks %d/%d",
                requested_files[from - 1].c_str(), signature.codec_id, expected.codec_id, signature.width, signature.height,
                expected.width, expected.height, signature.pix_fmt, expected.pix_fmt,
                signature.frame_rate.num, signature.frame_rate.den, expected.frame_rate.num,
                expected.frame_rate.den, signature.time_base.num, signature.time_base.den,
                expected.time_base.num, expected.time_base.den, signature.sample_rate, expected.sample_rate,
                static_cast<unsigned long long>(signature.channel_layout),
                static_cast<unsigned long long>(expected.channel_layout), signature.audio_streams, expected.audio_streams);
    error = "the chunks do not share one stream layout";
    return false;
  }
  if (from > 0) {
    BX_LOG_INFO(!streams_color_compatible(signatures[from - 1], signatures.back())
                    ? "a join crosses a change of color layout: copying the last %zu of %zu chunks"
                    : "a join crosses a change of stream layout: copying the last %zu of %zu chunks",
                requested_files.size() - from, requested_files.size());
    *dropped_head = from;
    start_in_first = 0.0;  // the run begins at a chunk's own start
  }
  const std::vector<std::string> files(requested_files.begin() + static_cast<std::ptrdiff_t>(from), requested_files.end());
  AVFormatContext* output = nullptr;
  if (avformat_alloc_output_context2(&output, nullptr, nullptr, output_path.c_str()) < 0 || !output) {
    error = "the output container is not supported";
    return false;
  }
  AVPacket* packet = av_packet_alloc();
  std::vector<int64_t> last_dts;  // per output stream, in the output time base
  std::vector<int64_t> written_end;  // likewise: where each stream's written packets end
  double cursor = 0.0;            // seconds of footage already written
  double presentation_limit = 0.0;
  const bool mp4 = std::string(output->oformat->name) == "mp4";
  bool header_written = false;

  for (size_t file_index = 0; file_index < files.size() && error.empty(); ++file_index) {
    if (!packet) {
      error = "out of memory";
      break;
    }
    Input input;
    if (!open_input(files[file_index], input, error)) break;

    // Video and audio only, mapped in order; the first file defines the layout the others must match.
    // An audio map (0-based audio ordinals) puts video first and audio in map order, dropping the rest.
    std::vector<int> map(input.format->nb_streams, -1);
    std::vector<int> order;
    std::vector<int> audio_streams;
    order.reserve(input.format->nb_streams);
    audio_streams.reserve(input.format->nb_streams);
    for (unsigned index = 0; index < input.format->nb_streams; ++index) {
      const AVMediaType type = input.format->streams[index]->codecpar->codec_type;
      if (type == AVMEDIA_TYPE_AUDIO) audio_streams.push_back(static_cast<int>(index));
    }
    const bool remap_audio = audio_map && !audio_map->empty();
    if (remap_audio) {
      for (unsigned index = 0; index < input.format->nb_streams; ++index) {
        if (input.format->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
          order.push_back(static_cast<int>(index));
      }
      const bool own_first = own_first_files && std::find(own_first_files->begin(), own_first_files->end(),
                                                          files[file_index]) != own_first_files->end();
      for (size_t slot = 0; slot < audio_map->size(); ++slot) {
        const int ordinal = slot == 0 && own_first ? 0 : (*audio_map)[slot];
        if (ordinal < 0 || static_cast<size_t>(ordinal) >= audio_streams.size()) continue;
        order.push_back(audio_streams[static_cast<size_t>(ordinal)]);
      }
    } else {
      for (unsigned index = 0; index < input.format->nb_streams; ++index) {
        const AVMediaType type = input.format->streams[index]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO) order.push_back(static_cast<int>(index));
      }
    }
    unsigned mapped = 0;
    for (int index : order) {
      AVStream* source = input.format->streams[static_cast<unsigned>(index)];
      const AVMediaType type = source->codecpar->codec_type;
      if (file_index == 0) {
        AVStream* target = avformat_new_stream(output, nullptr);
        if (!target || avcodec_parameters_copy(target->codecpar, source->codecpar) < 0) {
          error = "a stream could not be copied";
          break;
        }
        target->codecpar->codec_tag = 0;
        target->time_base = source->time_base;
      } else if (mapped >= output->nb_streams || output->streams[mapped]->codecpar->codec_type != type) {
        error = "the chunks do not share one stream layout";
        break;
      } else if (remap_audio && type == AVMEDIA_TYPE_AUDIO) {
        // One output track may be fed by two source tracks (own_first_files): both must decode the same way.
        const AVCodecParameters* have = output->streams[mapped]->codecpar;
        const AVCodecParameters* next = source->codecpar;
        if (have->extradata_size != next->extradata_size ||
            (have->extradata_size > 0 && std::memcmp(have->extradata, next->extradata, have->extradata_size) != 0)) {
          error = "the chunks do not share one stream layout";
          break;
        }
      }
      map[static_cast<size_t>(index)] = static_cast<int>(mapped++);
    }
    if (!error.empty()) break;
    if (mapped == 0 || mapped != output->nb_streams) {
      error = "the chunks do not share one stream layout";
      break;
    }
    // The backup copy stands in for output track 1 over some stretches: both inputs feed that one stream.
    int mix_input = -1, spare_input = -1;
    if (remap_audio && spare_spans && !spare_spans->empty() && spare_track > 0 &&
        static_cast<size_t>(spare_track) < audio_streams.size() && (*audio_map)[0] == 0) {
      mix_input = audio_streams[0];
      spare_input = audio_streams[static_cast<size_t>(spare_track)];
      const AVCodecParameters* mix = input.format->streams[mix_input]->codecpar;
      const AVCodecParameters* spare = input.format->streams[spare_input]->codecpar;
      if (map[static_cast<size_t>(mix_input)] < 0 || map[static_cast<size_t>(spare_input)] >= 0 ||
          mix->extradata_size != spare->extradata_size ||
          (mix->extradata_size > 0 && std::memcmp(mix->extradata, spare->extradata, mix->extradata_size) != 0)) {
        error = "the backup audio track cannot be joined to the main one";
        break;
      }
      map[static_cast<size_t>(spare_input)] = map[static_cast<size_t>(mix_input)];
    }

    if (!header_written) {
      if (avio_open(&output->pb, output_path.c_str(), AVIO_FLAG_WRITE) < 0) {
        error = "the output file could not be created";
        break;
      }
      if (avformat_write_header(output, nullptr) < 0) {
        error = "the output header could not be written";
        break;
      }
      header_written = true;
      last_dts.assign(output->nb_streams, INT64_MIN);
      written_end.assign(output->nb_streams, INT64_MIN);
    }

    const bool last_file = file_index + 1 == files.size();
    const double cut = file_index == 0 ? std::max(start_in_first, 0.0) : 0.0;
    if (cut > 0.0) av_seek_frame(input.format, -1, static_cast<int64_t>(cut * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
    const int video = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    // The nominal frame interval, used only for a video packet whose container duration is
    // missing: that packet's presentation end is still its pts plus one interval.
    double video_frame_seconds = 0.0;
    if (video >= 0) {
      const AVRational rate = input.format->streams[video]->avg_frame_rate.num > 0
                                  ? input.format->streams[video]->avg_frame_rate
                                  : input.format->streams[video]->r_frame_rate;
      if (rate.num > 0 && rate.den > 0) video_frame_seconds = static_cast<double>(rate.den) / rate.num;
    }

    // `origin` is the file time that lands at `cursor`: the first video keyframe read, so the joined
    // file starts, and continues at every seam, on a frame that decodes by itself.
    bool have_origin = false;
    double origin = 0.0;
    double file_end = 0.0;
    double video_end = 0.0;
    while (av_read_frame(input.format, packet) >= 0) {
      const int target_index = map[packet->stream_index];
      AVStream* source = input.format->streams[packet->stream_index];
      const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
      if (target_index < 0 || stamp == AV_NOPTS_VALUE) {
        av_packet_unref(packet);
        continue;
      }
      const double at = stamp * av_q2d(source->time_base);
      const bool is_video = packet->stream_index == video;
      // A truncated tail can hand over a packet with no bytes; writing it makes the MP4 muxer's mdat
      // size go negative and the file unfinalized. A negative duration poisons the cursor the same way.
      if (packet->flags & AV_PKT_FLAG_CORRUPT) {
        av_packet_unref(packet);
        continue;
      }
      if (packet->size <= 0 || packet->size > 64 * 1024 * 1024) {
        av_packet_unref(packet);
        continue;
      }
      const double packet_seconds = packet->duration > 0 ? packet->duration * av_q2d(source->time_base) : 0.0;
      // Video arrives in decode order: a reference frame past the out point is still needed by an
      // in-range B frame written after it, so cut on decode time and keep every chosen frame.
      const double decode_seconds = packet->dts != AV_NOPTS_VALUE ? packet->dts * av_q2d(source->time_base)
                                                                  : std::numeric_limits<double>::quiet_NaN();
      if (last_file && copy_packet_past_end(is_video && mp4, at, decode_seconds, end_in_last)) {
        av_packet_unref(packet);
        if (is_video || video < 0) break;
        continue;
      }
      if (!have_origin) {
        if (video >= 0 && (!is_video || !(packet->flags & AV_PKT_FLAG_KEY))) {
          av_packet_unref(packet);
          continue;
        }
        origin = at;
        have_origin = true;
        // Where the copy itself begins: the caller hides the distance from its own cut with an edit list.
        if (file_index == 0 && first_keyframe_seconds) *first_keyframe_seconds = origin;
      }
      if (at < origin) {  // audio from before the keyframe the copy starts on
        av_packet_unref(packet);
        continue;
      }
      const bool spliced = spare_input >= 0 && (packet->stream_index == mix_input || packet->stream_index == spare_input);
      if (spliced && in_spare_spans(*spare_spans, static_cast<int64_t>((at - origin) * 1000.0)) !=
                         (packet->stream_index == spare_input)) {
        av_packet_unref(packet);
        continue;
      }
      file_end = std::max(file_end, at - origin + packet_seconds);
      if (is_video) {
        const double span = packet_seconds > 0.0 ? packet_seconds : video_frame_seconds;
        video_end = std::max(video_end, at - origin + span);
      }
      const int64_t shift = static_cast<int64_t>(std::llround((cursor - origin) / av_q2d(source->time_base)));
      if (packet->pts != AV_NOPTS_VALUE) packet->pts += shift;
      if (packet->dts != AV_NOPTS_VALUE) packet->dts += shift;
      AVStream* target = output->streams[target_index];
      packet->stream_index = target_index;
      av_packet_rescale_ts(packet, source->time_base, target->time_base);
      if ((video_aligned_seams || spliced) && !is_video && packet->pts != AV_NOPTS_VALUE &&
          join_audio_overlapped(packet->pts, packet->duration, written_end[static_cast<size_t>(target_index)])) {
        av_packet_unref(packet);
        continue;
      }
      // Matroska stores no decode times, so a chunk's first keyframe comes back without one; and rounding
      // at a seam must never make a stream step backwards. Either way the packet gets a decode time just
      // after the stream's previous one, and never after its own presentation time.
      int64_t& previous = last_dts[static_cast<size_t>(target_index)];
      if (packet->dts == AV_NOPTS_VALUE) {
        packet->dts = previous == INT64_MIN ? packet->pts : std::min(previous + 1, packet->pts);
      }
      if (previous != INT64_MIN && packet->dts <= previous) packet->dts = previous + 1;
      if (packet->pts != AV_NOPTS_VALUE && packet->pts < packet->dts) packet->pts = packet->dts;
      previous = packet->dts;
      if (packet->duration < 0) packet->duration = 0;
      written_end[static_cast<size_t>(target_index)] = packet->dts + packet->duration;
      packet->pos = -1;
      const int written = av_interleaved_write_frame(output, packet);
      av_packet_unref(packet);
      if (written < 0) {
        error = "the copy stopped early: " + av_error(written);
        break;
      }
    }
    // Decode references can outlive the selected range. Include earlier chunks in the output clock.
    if (mp4 && last_file && have_origin && file_end > end_in_last - origin)
      presentation_limit = cursor + (end_in_last - origin);
    // A video-aligned seam (a Timeline save) advances by this file's video end: the longest
    // stream end is its container end, and an audio tail packetized past the last frame would
    // leave that much of a hole before the next file's first frame. Every stream still shifts
    // by the same cursor, so a tail packet is kept and A/V sync inside the file is untouched;
    // the next file's first audio packet lands just after it under the monotonic-DTS rule below.
    cursor += join_cursor_advance(video_end, file_end, video_aligned_seams);
  }

  bool ok = false;
  if (error.empty() && header_written) {
    if (av_write_trailer(output) < 0) {
      error = "the output trailer could not be written";
    } else {
      ok = true;
    }
  }
  if (packet) av_packet_free(&packet);
  if (output->pb) avio_closep(&output->pb);
  avformat_free_context(output);
  if (ok && presentation_limit > 0.0)
    ok = mp4_head_trim(output_path, 0.0, error, presentation_limit);
  if (!ok) std::remove(output_path.c_str());
  return ok;
}

}  // namespace

// Every packet of a file as packet_hash.h sees it: the picture hash of each video packet, the whole-payload hash of each audio packet, and the stream
// signature a join checks. A probe of the Timeline dedupe spike (docs/review-timeline-mux-2026-11-02.md), run in a process of its own.
PacketReport media_packet_report(const std::string& path) {
  PacketReport report;
  Input input;
  if (!open_input(path, input, report.reason)) return report;
  AVFormatContext* format = input.format;
  std::vector<int> ordinal(format->nb_streams, -1);  // audio ordinal; the first video stream is 'v'
  std::vector<int> length_size(format->nb_streams, 0);
  std::vector<HashCodec> codec(format->nb_streams, HashCodec::other);
  int video_stream = -1, audio_streams = 0;
  for (unsigned i = 0; i < format->nb_streams; ++i) {
    const AVCodecParameters* parameters = format->streams[i]->codecpar;
    if (parameters->codec_type == AVMEDIA_TYPE_VIDEO && video_stream < 0) {
      video_stream = static_cast<int>(i);
      const uint8_t* extra = parameters->extradata;
      const int extra_size = parameters->extradata_size;
      if (parameters->codec_id == AV_CODEC_ID_H264) {
        codec[i] = HashCodec::h264;
        length_size[i] = (extra && extra_size >= 5 && extra[0] == 1) ? (extra[4] & 3) + 1 : 0;
      } else if (parameters->codec_id == AV_CODEC_ID_HEVC) {
        codec[i] = HashCodec::hevc;
        length_size[i] = (extra && extra_size >= 23 && extra[0] == 1) ? (extra[21] & 3) + 1 : 0;
      } else if (parameters->codec_id == AV_CODEC_ID_AV1) {
        codec[i] = HashCodec::av1;
      }
    } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
      ordinal[i] = audio_streams++;
    }
  }
  if (video_stream < 0) {
    report.reason = "the file has no video stream";
    return report;
  }
  StreamSignature signature;
  read_signature(format, signature);
  char line[320];
  std::snprintf(line, sizeof(line), "codec=%d width=%d height=%d pix_fmt=%d fps=%d/%d time_base=%d/%d sample_rate=%d channel_layout=%llu audio_streams=%d length_size=%d",
                signature.codec_id, signature.width, signature.height, signature.pix_fmt, signature.frame_rate.num, signature.frame_rate.den, signature.time_base.num,
                signature.time_base.den, signature.sample_rate, static_cast<unsigned long long>(signature.channel_layout), audio_streams, length_size[video_stream]);
  report.signature = line;
  AVPacket* packet = av_packet_alloc();
  if (!packet) {
    report.reason = "out of memory";
    return report;
  }
  while (av_read_frame(format, packet) >= 0) {
    PacketLine entry;
    const int stream = packet->stream_index;
    if (stream == video_stream) {
      const VclDigest digest = vcl_digest(codec[stream], packet->data, static_cast<size_t>(packet->size), length_size[stream]);
      entry.kind = 'v';
      entry.key = (packet->flags & AV_PKT_FLAG_KEY) != 0;
      entry.size = static_cast<uint32_t>(packet->size);
      entry.vcl_bytes = digest.ok ? digest.bytes : 0;
      entry.hash = digest.ok ? digest.hash : 0;
      report.lines.push_back(entry);
    } else if (stream >= 0 && stream < static_cast<int>(ordinal.size()) && ordinal[stream] >= 0) {
      entry.kind = 'a';
      entry.stream = ordinal[stream];
      entry.size = static_cast<uint32_t>(packet->size);
      entry.hash = payload_hash(packet->data, static_cast<size_t>(packet->size));
      report.lines.push_back(entry);
    }
    av_packet_unref(packet);
  }
  av_packet_free(&packet);
  report.ok = true;
  return report;
}

ChunkReport media_chunk_probe(const std::string& path) {
  ChunkReport report;
  const MediaLock lock(kInteractiveWait);
  if (!lock.owned()) {
    report.busy = true;
    report.reason = kMediaBusy;
    return report;
  }
  Input input;
  if (!open_input(path, input, report.reason)) return report;
  AVFormatContext* format = input.format;
  const int video = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0) {
    report.reason = "the file has no video stream";
    return report;
  }
  const AVCodecParameters* parameters = format->streams[video]->codecpar;
  HashCodec codec = HashCodec::other;
  int length_size = 0;
  const uint8_t* extra = parameters->extradata;
  const int extra_size = parameters->extradata_size;
  if (parameters->codec_id == AV_CODEC_ID_H264) {
    codec = HashCodec::h264;
    length_size = (extra && extra_size >= 5 && extra[0] == 1) ? (extra[4] & 3) + 1 : 0;
  } else if (parameters->codec_id == AV_CODEC_ID_HEVC) {
    codec = HashCodec::hevc;
    length_size = (extra && extra_size >= 23 && extra[0] == 1) ? (extra[21] & 3) + 1 : 0;
  } else if (parameters->codec_id == AV_CODEC_ID_AV1) {
    codec = HashCodec::av1;
  }
  if (codec == HashCodec::other) {
    report.reason = "the codec is not one the ring can match";
    return report;
  }
  const AVRational base = format->streams[video]->time_base;
  AVPacket* packet = av_packet_alloc();
  if (!packet) {
    report.reason = "out of memory";
    return report;
  }
  int64_t first_dts = 0;
  double last_end = 0;
  while (av_read_frame(format, packet) >= 0) {
    if (packet->stream_index == video) {
      const int64_t dts = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
      if (report.video_count == 0) first_dts = dts;
      if (packet->flags & AV_PKT_FLAG_KEY) {
        const VclDigest digest = vcl_digest(codec, packet->data, static_cast<size_t>(packet->size), length_size);
        ChunkKeyFact key;
        key.index = report.video_count;
        key.dts_us = static_cast<int64_t>(std::llround((dts - first_dts) * av_q2d(base) * 1e6));
        const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : dts;
        key.file_seconds = stamp * av_q2d(base);
        key.hash = digest.ok ? digest.hash : 0;
        key.vcl_bytes = digest.ok ? digest.bytes : 0;
        report.keys.push_back(key);
      }
      const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : dts;
      last_end = std::max(last_end, (stamp + packet->duration) * av_q2d(base));
      ++report.video_count;
    }
    av_packet_unref(packet);
  }
  av_packet_free(&packet);
  report.duration_seconds = last_end;
  report.ok = report.video_count > 0;
  if (!report.ok) report.reason = "the file holds no video packet";
  return report;
}

namespace {

// The spec and its result sit beside a clip, so they carry whatever name the user gave that folder.
std::string read_text_file(const std::string& path) {
  std::string text;
  if (FILE* file = _wfopen(wide_path(path).c_str(), L"rb")) {
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
    std::fclose(file);
  }
  if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);  // a UTF-8 BOM
  return text;
}

}  // namespace

int run_media_join(const std::string& spec_path) {
  Json result = Json::object();
  result.set("ok", Json(false));
  result.set("error", Json("the join spec could not be read"));
  result.set("first_keyframe", Json(-1.0));
  result.set("dropped_head", Json(static_cast<int64_t>(0)));

  // The engine reads this file, so it is written whatever the outcome, beside the video it describes: an
  // outcome the engine cannot read is a save that fails with no reason to show.
  const auto write_result = [](const std::string& output, const Json& body) {
    if (output.empty()) return;
    const std::string result_path = media_join_result_path(output);
    if (FILE* file = _wfopen(wide_path(result_path).c_str(), L"wb")) {
      const std::string dumped = body.dump() + "\n";
      std::fwrite(dumped.data(), 1, dumped.size(), file);
      std::fclose(file);
    } else {
      BX_LOG_WARN("the join result could not be written beside the clip: %s", result_path.c_str());
    }
  };

  Json spec;
  std::string error;
  const std::string text = read_text_file(spec_path);
  if (text.empty() || !Json::parse(text, spec, error)) {
    std::printf("%s\n", result.dump().c_str());
    return 3;
  }
  MediaJoinRequest request;
  if (!parse_media_join_request(spec, request, error)) {
    result.set("error", Json(error));
    // A spec that names its output can still carry the sentence home; one that cannot is all the parent has.
    write_result(spec["output"].as_string(), result);
    std::printf("%s\n", result.dump().c_str());
    return 3;
  }

  // What the join can honestly say about the output's sound is decided before the copy runs (audio_layout.h).
  // A mix-first clip joined with one that has only independent tracks cannot be described by any one
  // sidecar, and writing the copy anyway left the mix and its stems playing as independent streams (every
  // sound heard twice). The stitch export refuses such a join from the same helper, from the same layouts:
  // each input's own sidecar, believed only when the container really reports that many audio streams, so
  // an import is counted as the streams it has and a sidecar that is still pending reads as an import.
  // Headers are probed only; nothing is decoded, re-encoded or copied, and a refused join writes no video.
  const auto refuse = [&](const std::string& why) {
    result.set("error", Json(why));
    write_result(request.output, result);
    std::printf("%s\n", result.dump().c_str());
    return 3;
  };
  JoinAudioLayout joined;
  std::vector<AudioLayout> run_layouts;
  size_t run_from = 0;
  if (request.carry_audio_labels) {
    // The files the copy will really join: media_concat keeps the run that shares the last file's stream
    // and drops what came before a settings change (trailing_compatible_run). The labels describe that
    // same run, so a range that crossed a rebuild is neither described by a chunk the copy no longer
    // holds nor refused here though its copy could still be saved.
    std::vector<StreamSignature> signatures;
    std::vector<int> audio_streams;
    signatures.reserve(request.files.size());
    audio_streams.reserve(request.files.size());
    for (const std::string& file : request.files) {
      Input probe;
      std::string probe_error;
      if (!open_input(file, probe, probe_error)) {
        return refuse("a clip in the join could not be read: " + file + " (" + probe_error + ")");
      }
      StreamSignature signature;
      if (!read_signature(probe.format, signature)) return refuse("a clip in the join has no video: " + file);
      int streams = 0;
      for (unsigned i = 0; i < probe.format->nb_streams; ++i) {
        if (probe.format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) ++streams;
      }
      signatures.push_back(signature);
      audio_streams.push_back(streams);
    }
    run_from = trailing_compatible_run(signatures, true);
    run_layouts.reserve(request.files.size() - run_from);
    for (size_t i = run_from; i < request.files.size(); ++i) {
      run_layouts.push_back(read_audio_layout(request.files[i], audio_streams[i]));
    }
    joined = join_audio_layout(run_layouts);
    // Refused before anything is written: a file already at the output belongs to someone else and stays.
    if (!joined.error.empty()) return refuse(joined.error);
  }

  // The join's own spare decision: the spare copy in the joined layout is used only when the run recorded
  // a leak inside the range copied and nothing forbids it (audio_layout.h: decide_join_spare). A non-empty
  // request audio map (a recording remux) is used as given and nothing is decided here.
  SpareDecision join_spare;
  const bool join_has_spare =
      request.carry_audio_labels && joined.carries && request.audio_map.empty() &&
      join_spare_decision(joined.layout, run_layouts, run_from, request.start_in_first_seconds,
                          request.end_in_last_seconds, join_spare);

  double first_keyframe = -1.0;
  size_t dropped_head = 0;
  const std::vector<int>* audio_map = nullptr;
  if (!request.audio_map.empty()) audio_map = &request.audio_map;
  else if (join_has_spare && !join_spare.map.empty()) audio_map = &join_spare.map;
  std::vector<std::string> own_first;
  for (size_t i = 0; join_has_spare && i < join_spare.keep_own.size(); ++i) {
    if (join_spare.keep_own[i]) own_first.push_back(request.files[run_from + i]);
  }
  // A frame-rate change (the encoder controller's divisor, a person's own setting) is joined, rescaled, as a replay save across
  // a swap is; only a change the copy cannot carry (codec, size, sound) keeps the part that holds the range's end.
  const bool ok = media_concat(request.files, request.output, request.start_in_first_seconds,
                               request.end_in_last_seconds, error, &first_keyframe, &dropped_head, true, audio_map,
                               request.video_aligned_seams, &own_first, request.spare_track, &request.spare_spans);
  result.set("ok", Json(ok));
  result.set("error", Json(ok ? std::string() : error));
  result.set("first_keyframe", Json(first_keyframe));
  result.set("dropped_head", Json(static_cast<int64_t>(dropped_head)));
  if (join_has_spare && !join_spare.missed.empty()) {
    Json missed = Json::array();
    for (const std::string& name : join_spare.missed) missed.push(Json(name));
    result.set("missed", std::move(missed));
  }
  // A finished join the caller publishes carries the layout decided above, and only now that the writer
  // has let go: identical layouts are carried, aggregates with different lanes get one honest positional
  // layout, and an import join carries none.
  if (ok && request.carry_audio_labels) {
    if (!joined.carries) {
      remove_audio_layout(request.output);
    } else {
      const AudioLayout labeled =
          join_has_spare ? layout_after_spare(joined.layout, join_spare) : joined.layout;
      if (!write_audio_layout(request.output, labeled)) {
        BX_LOG_WARN("the audio track labels for the joined file %s were not written", request.output.c_str());
      }
    }
  }

  // The engine reads this file, so it is written whatever the outcome, beside the video it describes. A
  // failed join leaves no video behind (concat_files removes its own output).
  write_result(request.output, result);
  std::printf("%s\n", result.dump().c_str());
  return ok ? 0 : 3;
}

}  // namespace bx
