#define BX_LOG_AREA "ui"
#include "clip_player.h"

#include <SDL3/SDL.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../engine/file_final.h"
#include "../../engine/hdr_frame_convert.h"
#include "../../engine/media.h"
#include "../../engine/media_card.h"
#include "../../engine/media_color.h"
#include "../../engine/media_gate.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "clip_player_math.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
#include <libswscale/swscale.h>
}

namespace bx::ui {
namespace {

using Clock = std::chrono::steady_clock;
using MediaLock = std::unique_lock<std::recursive_timed_mutex>;

constexpr size_t kVideoSlots = 6;
constexpr size_t kAudioBacklog = 512;  // packets: about ten seconds of AAC

enum class SeekMode { exact, keyframe, step };

struct FrameMeta {
  uint64_t epoch = 1;
  bool seek_result = false;
  bool snap = false;
};

struct FrameSlot {
  std::vector<uint8_t> bytes;
  int width = 0, height = 0;
  ClipPixelFormat format = ClipPixelFormat::nv12;
  bool full_range = false;
  int y_pitch = 0, u_pitch = 0, v_pitch = 0;
  size_t u_offset = 0, v_offset = 0;
  double pts_ms = 0.0, duration_ms = 0.0;
  FrameMeta meta;
};

struct AudioChunk {
  std::vector<uint8_t> bytes;
  SDL_AudioFormat format = SDL_AUDIO_S16;
  int channels = 0, freq = 0;
  uint64_t epoch = 0;
  double pts_ms = 0.0;
};

struct Core {
  Core() {
    for (size_t i = 0; i < kVideoSlots; ++i) {
      auto slot = std::make_unique<FrameSlot>();
      free_slots.push_back(slot.get());
      slots.push_back(std::move(slot));
    }
    for (size_t i = 0; i < 4; ++i) {
      auto chunk = std::make_unique<AudioChunk>();
      free_audio.push_back(chunk.get());
      audio_pool.push_back(std::move(chunk));
    }
  }

  std::mutex mutex;
  std::condition_variable cv;
  std::atomic<bool> stop{false};
  std::atomic<bool> finished{false};  // the worker is past its last line of FFmpeg: joining it no longer waits
  std::string path;

  bool opened = false;
  bool failed = false;
  std::string error;
  bool audio_spec_set = false;
  SDL_AudioFormat audio_format = SDL_AUDIO_S16;
  int audio_channels = 0, audio_freq = 0;
  int width = 0, height = 0;
  int rotation_deg = 0;
  bool has_audio = false;
  double aspect = 16.0 / 9.0;
  double duration_ms = 0.0;
  double frame_interval_ms = 16.667;
  bool hdr = false;

  bool playing = true;
  bool eof = false;
  uint64_t epoch = 1;
  uint64_t request_serial = 1;
  SeekMode request_mode = SeekMode::exact;
  double request_ms = 0.0;
  int request_delta = 0;
  double request_from_ms = 0.0;
  double current_pts_ms = 0.0;

  std::deque<FrameSlot*> video;
  std::vector<FrameSlot*> free_slots;
  std::vector<std::unique_ptr<FrameSlot>> slots;
  std::deque<AudioChunk*> audio;
  std::vector<AudioChunk*> free_audio;
  std::vector<std::unique_ptr<AudioChunk>> audio_pool;
  size_t audio_bytes_queued = 0;
};

struct Request {
  SeekMode mode = SeekMode::exact;
  double ms = 0.0;
  int delta = 0;
  double from_ms = 0.0;
  uint64_t epoch = 1;
  uint64_t serial = 0;
};

std::string av_text(int code) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {0};
  av_strerror(code, buffer, sizeof(buffer));
  return buffer;
}

void set_failed(const std::shared_ptr<Core>& core, const std::string& why) {
  if (core->stop.load(std::memory_order_relaxed)) return;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    if (core->failed) return;
    core->failed = true;
    core->error = why;
  }
  BX_LOG_WARN("clip player: %s", why.c_str());
  core->cv.notify_all();
}

bool acquire_media(const std::shared_ptr<Core>& core, MediaLock& lock, int wait_ms) {
  lock = MediaLock(media_lock(), std::defer_lock);
  const auto deadline = Clock::now() + std::chrono::milliseconds(wait_ms);
  while (!core->stop.load(std::memory_order_relaxed)) {
    const auto now = Clock::now();
    if (now >= deadline) return false;
    auto slice = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    if (slice > std::chrono::milliseconds(50)) slice = std::chrono::milliseconds(50);
    if (slice <= std::chrono::milliseconds(0)) slice = std::chrono::milliseconds(1);
    if (lock.try_lock_for(slice)) return true;
  }
  return false;
}

void acquire_media_cleanup(MediaLock& lock) {
  lock = MediaLock(media_lock(), std::defer_lock);
  while (!lock.owns_lock()) (void)lock.try_lock_for(std::chrono::milliseconds(100));
}

AVPixelFormat pick_cuda(AVCodecContext*, const AVPixelFormat* formats) {
  for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
    if (*format == AV_PIX_FMT_CUDA) return *format;
  }
  return formats[0];
}

bool hardware_decode_off() {
  const char* off = std::getenv("BUFFRX_NO_HW_DECODE");
  return off && std::strcmp(off, "1") == 0;
}

bool sample_format_to_sdl(AVSampleFormat format, bool& planar, SDL_AudioFormat& sdl) {
  planar = format == AV_SAMPLE_FMT_U8P || format == AV_SAMPLE_FMT_S16P || format == AV_SAMPLE_FMT_S32P ||
           format == AV_SAMPLE_FMT_FLTP || format == AV_SAMPLE_FMT_DBLP;
  switch (format) {
    case AV_SAMPLE_FMT_U8:
    case AV_SAMPLE_FMT_U8P:
      sdl = SDL_AUDIO_U8;
      return true;
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S16P:
      sdl = SDL_AUDIO_S16;
      return true;
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_S32P:
      sdl = SDL_AUDIO_S32;
      return true;
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP:
    case AV_SAMPLE_FMT_DBL:
    case AV_SAMPLE_FMT_DBLP:
      sdl = SDL_AUDIO_F32;
      return true;
    default:
      return false;
  }
}

void copy_plane(uint8_t* destination, const uint8_t* source, int rows, int row_bytes, int source_pitch) {
  for (int y = 0; y < rows; ++y) {
    std::memcpy(destination + static_cast<size_t>(y) * row_bytes, source + static_cast<size_t>(y) * source_pitch,
                static_cast<size_t>(row_bytes));
  }
}

int64_t now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

class Worker {
 public:
  Worker(std::shared_ptr<Core> core, std::string path) : core_(std::move(core)), path_(std::move(path)) {
    for (AVFrame** frame : {&decode_frame_, &software_, &cand_frame_, &pending_video_, &step_prev_, &hdr_out_,
                            &sws_out_, &audio_frame_, &pending_audio_}) {
      *frame = av_frame_alloc();
    }
    packet_ = av_packet_alloc();
  }

  ~Worker() {
    cleanup();
    for (AVFrame** frame : {&decode_frame_, &software_, &cand_frame_, &pending_video_, &step_prev_, &hdr_out_,
                            &sws_out_, &audio_frame_, &pending_audio_}) {
      av_frame_free(frame);
    }
    av_packet_free(&packet_);
  }

  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  void run() {
    if (!open()) {
      if (!core_->stop.load(std::memory_order_relaxed)) {
        set_failed(core_, error_.empty() ? "the clip could not be opened" : error_);
      }
      return;
    }
    uint64_t handled = 0;
    Request active;
    bool have_active = false;
    while (!core_->stop.load(std::memory_order_relaxed)) {
      Request request;
      if (take_request(handled, request)) {
        active = request;
        have_active = true;
        if (!handle_request(request)) {
          if (core_->stop.load(std::memory_order_relaxed)) break;
          if (try_fallback(request)) {
            continue;
          }
          set_failed(core_, error_.empty() ? "the clip could not be decoded" : error_);
          break;
        }
        continue;
      }
      if (pending_video_set_ || pending_audio_set_) {
        if (!process_pending()) {
          if (core_->stop.load(std::memory_order_relaxed)) break;
          if (pending_video_failed_ && hardware_ && frames_delivered_ == 0 && !fallback_tried_ && have_active &&
              try_fallback(active)) {
            pending_video_failed_ = false;
            continue;
          }
          if (pending_video_failed_) {
            set_failed(core_, error_.empty() ? "the clip could not be decoded" : error_);
            break;
          }
        }
        continue;
      }
      if (!is_playing()) {
        wait_paused();
        continue;
      }
      const StepResult result = step_once();
      if (result == StepResult::error) {
        if (core_->stop.load(std::memory_order_relaxed)) break;
        if (hardware_ && frames_delivered_ == 0 && !fallback_tried_ && have_active && try_fallback(active)) continue;
        set_failed(core_, error_.empty() ? "the clip could not be decoded" : error_);
        break;
      }
      if (result == StepResult::eof) {
        {
          std::lock_guard<std::mutex> lock(core_->mutex);
          core_->eof = true;
        }
        wait_for_request_or_stop(handled);
      }
    }
  }

 private:
  enum class StepResult { progress, error, eof };

  bool open() {
    if (!file_writer_closed(path_)) {
      set_failed(core_, "the file is still being written");
      return false;
    }
    MediaLock lock;
    if (!acquire_media(core_, lock, 8000)) {
      if (!core_->stop.load(std::memory_order_relaxed)) set_failed(core_, "the media work is busy; try again in a moment");
      return false;
    }
    media_install_log_callback();
    int result = avformat_open_input(&format_, path_.c_str(), nullptr, nullptr);
    if (result < 0) {
      error_ = "the file could not be opened: " + av_text(result);
      return false;
    }
    result = avformat_find_stream_info(format_, nullptr);
    if (result < 0) {
      error_ = "the file could not be read: " + av_text(result);
      return false;
    }
    video_index_ = av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_index_ < 0) {
      error_ = "the file has no video stream";
      return false;
    }
    AVStream* video = format_->streams[video_index_];
    video_tb_ = video->time_base;
    fix_packets_ = video_packets_need_fixing(video->codecpar);
    stream_color_ = media_color_from_codecpar(video->codecpar);
    audio_index_ = -1;
    for (unsigned i = 0; i < format_->nb_streams; ++i) {
      if (format_->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        audio_index_ = static_cast<int>(i);
        break;
      }
    }
    if (!open_video_decoder_locked(true)) return false;
    if (audio_index_ >= 0 && !open_audio_decoder_locked()) audio_index_ = -1;

    double duration_ms = 0.0;
    if (format_->duration != AV_NOPTS_VALUE && format_->duration > 0) {
      duration_ms = static_cast<double>(format_->duration) * 1000.0 / AV_TIME_BASE;
    } else if (video->duration != AV_NOPTS_VALUE && video->duration > 0) {
      duration_ms = static_cast<double>(video->duration) * av_q2d(video_tb_) * 1000.0;
    }
    AVRational rate = video->avg_frame_rate.num > 0 && video->avg_frame_rate.den > 0 ? video->avg_frame_rate
                                                                                       : video->r_frame_rate;
    double fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0.0;
    double interval = fps > 0.0 ? 1000.0 / fps : 1000.0 / 60.0;
    if (!(interval >= 1.0) || interval > 1000.0) interval = 1000.0 / 60.0;
    frame_interval_ms_ = interval;
    double sar = 1.0;
    if (video->codecpar->sample_aspect_ratio.num > 0 && video->codecpar->sample_aspect_ratio.den > 0) {
      sar = av_q2d(video->codecpar->sample_aspect_ratio);
    }
    const int width = std::max(1, video->codecpar->width);
    const int height = std::max(1, video->codecpar->height);
    int rotation_deg = 0;
    if (video->codecpar->coded_side_data && video->codecpar->nb_coded_side_data > 0) {
      const AVPacketSideData* matrix_data =
          av_packet_side_data_get(video->codecpar->coded_side_data, video->codecpar->nb_coded_side_data,
                                  AV_PKT_DATA_DISPLAYMATRIX);
      if (matrix_data && matrix_data->data && matrix_data->size >= 9 * sizeof(int32_t)) {
        int32_t matrix[9] = {};
        std::memcpy(matrix, matrix_data->data, sizeof(matrix));
        rotation_deg = normalize_rotation_deg(av_display_rotation_get(matrix));
      }
    }
    double aspect = width * sar / height;
    if (!(aspect > 0.0) || !std::isfinite(aspect)) aspect = static_cast<double>(width) / height;
    if (rotation_deg == 90 || rotation_deg == 270) aspect = 1.0 / aspect;
    {
      std::lock_guard<std::mutex> core_lock(core_->mutex);
      core_->opened = true;
      core_->duration_ms = duration_ms;
      core_->frame_interval_ms = interval;
      core_->aspect = aspect;
      core_->width = width;
      core_->height = height;
      core_->rotation_deg = rotation_deg;
      core_->has_audio = audio_index_ >= 0;
      core_->audio_spec_set = false;
    }
    return true;
  }

  bool open_video_decoder_locked(bool allow_hardware) {
    AVStream* video = format_->streams[video_index_];
    if (allow_hardware && !hardware_decode_off()) {
      const std::string codec_name = avcodec_get_name(video->codecpar->codec_id);
      const std::string hw_name = hardware_decoder_name(codec_name);
      if (!hw_name.empty() && !media_name_refused(hw_name) && !media_name_refused("cuda")) {
        const AVCodec* codec = avcodec_find_decoder_by_name(hw_name.c_str());
        AVCodecContext* context = codec ? avcodec_alloc_context3(codec) : nullptr;
        AVBufferRef* device = nullptr;
        if (context && av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) >= 0) {
          if (avcodec_parameters_to_context(context, video->codecpar) >= 0) {
            context->pkt_timebase = video->time_base;
            context->hw_device_ctx = device;
            device = nullptr;
            context->get_format = pick_cuda;
            context->thread_count = 1;
            context->extra_hw_frames = 12;
            if (avcodec_open2(context, codec, nullptr) >= 0) {
              video_dec_ = context;
              hardware_ = true;
              BX_LOG_NOTE("playing a clip on the graphics card (cuda)");
              return true;
            }
          }
        }
        if (device) av_buffer_unref(&device);
        avcodec_free_context(&context);
      }
      if (AVCodecContext* card = bx::open_card_decoder(video->codecpar, video->time_base)) {
        video_dec_ = card;
        hardware_ = true;
        return true;
      }
    }
    const AVCodec* codec = avcodec_find_decoder(video->codecpar->codec_id);
    video_dec_ = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!video_dec_ || avcodec_parameters_to_context(video_dec_, video->codecpar) < 0) {
      error_ = "the video decoder could not be opened";
      return false;
    }
    video_dec_->pkt_timebase = video->time_base;
    video_dec_->thread_count = 0;
    if (avcodec_open2(video_dec_, codec, nullptr) < 0) {
      error_ = "the video decoder could not be opened";
      avcodec_free_context(&video_dec_);
      return false;
    }
    hardware_ = false;
    return true;
  }

  bool open_audio_decoder_locked() {
    AVStream* audio = format_->streams[audio_index_];
    const AVCodec* codec = avcodec_find_decoder(audio->codecpar->codec_id);
    if (!codec) return false;
    audio_dec_ = avcodec_alloc_context3(codec);
    if (!audio_dec_ || avcodec_parameters_to_context(audio_dec_, audio->codecpar) < 0) {
      avcodec_free_context(&audio_dec_);
      return false;
    }
    audio_tb_ = audio->time_base;
    audio_dec_->pkt_timebase = audio->time_base;
    audio_dec_->thread_count = 1;
    if (avcodec_open2(audio_dec_, codec, nullptr) < 0) {
      avcodec_free_context(&audio_dec_);
      return false;
    }
    return true;
  }

  bool acquire_media_for_request(MediaLock& lock, uint64_t serial, int wait_ms) {
    lock = MediaLock(media_lock(), std::defer_lock);
    const auto deadline = Clock::now() + std::chrono::milliseconds(wait_ms);
    while (!core_->stop.load(std::memory_order_relaxed)) {
      if (request_changed(serial)) return false;
      const auto now = Clock::now();
      if (now >= deadline) return false;
      auto slice = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      if (slice > std::chrono::milliseconds(50)) slice = std::chrono::milliseconds(50);
      if (slice <= std::chrono::milliseconds(0)) slice = std::chrono::milliseconds(1);
      if (lock.try_lock_for(slice)) return true;
    }
    return false;
  }

  bool take_request(uint64_t& handled, Request& out) {
    std::lock_guard<std::mutex> lock(core_->mutex);
    if (core_->request_serial == handled) return false;
    out.mode = core_->request_mode;
    out.ms = core_->request_ms;
    out.delta = core_->request_delta;
    out.from_ms = core_->request_from_ms;
    out.epoch = core_->epoch;
    out.serial = core_->request_serial;
    handled = out.serial;
    handled_serial_ = out.serial;
    return true;
  }

  bool request_changed(uint64_t serial) {
    if (core_->stop.load(std::memory_order_relaxed)) return true;
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->request_serial != serial;
  }

  bool is_playing() {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->playing;
  }

  void wait_idle(int ms) {
    std::unique_lock<std::mutex> lock(core_->mutex);
    core_->cv.wait_for(lock, std::chrono::milliseconds(ms), [&] {
      return core_->stop.load(std::memory_order_relaxed) || core_->request_serial != handled_serial_;
    });
  }

  void wait_paused() {
    std::unique_lock<std::mutex> lock(core_->mutex);
    core_->cv.wait(lock, [&] {
      return core_->stop.load(std::memory_order_relaxed) || core_->request_serial != handled_serial_ || core_->playing;
    });
  }

  void wait_for_request_or_stop(uint64_t handled) {
    std::unique_lock<std::mutex> lock(core_->mutex);
    core_->cv.wait(lock, [&] {
      return core_->stop.load(std::memory_order_relaxed) || core_->request_serial != handled;
    });
  }

  void clear_waiting_frames() {
    for (AVFrame** frame : {&decode_frame_, &cand_frame_, &pending_video_, &step_prev_, &pending_audio_}) {
      av_frame_unref(*frame);
    }
    if (held_video_packet_ || held_audio_packet_) av_packet_unref(packet_);
    held_video_packet_ = false;
    held_audio_packet_ = false;
    pending_video_set_ = false;
    pending_audio_set_ = false;
    pending_video_failed_ = false;
    step_times_.clear();
    clear_audio_backlog();
  }

  void clear_audio_backlog() {
    for (AVPacket*& packet : audio_backlog_) av_packet_free(&packet);
    audio_backlog_.clear();
  }

  // Keeps an audio packet read while looking for a picture, so the opening sound is not lost. A full backlog drops
  // its oldest packet: after an exact seek the sound that is wanted is the newest.
  void keep_audio_packet() {
    AVPacket* kept = av_packet_alloc();
    if (!kept) {
      av_packet_unref(packet_);
      return;
    }
    av_packet_move_ref(kept, packet_);
    audio_backlog_.push_back(kept);
    if (audio_backlog_.size() > kAudioBacklog) {
      av_packet_free(&audio_backlog_.front());
      audio_backlog_.pop_front();
    }
  }

  // Decodes the backlog in order until it is empty or the queue is full (that frame waits in pending_audio_).
  // The caller holds the media lock.
  void feed_audio_backlog() {
    while (audio_dec_ && !audio_broken_ && !pending_audio_set_) {
      const int received = avcodec_receive_frame(audio_dec_, audio_frame_);
      if (received == 0) {
        if (queue_audio_frame(audio_frame_)) {
          av_frame_unref(audio_frame_);
        } else {
          av_frame_unref(pending_audio_);
          av_frame_move_ref(pending_audio_, audio_frame_);
          pending_audio_set_ = true;
        }
        continue;
      }
      if (received != AVERROR(EAGAIN)) {
        if (received != AVERROR_EOF) mark_audio_broken();
        break;
      }
      if (audio_backlog_.empty()) break;
      const int sent = avcodec_send_packet(audio_dec_, audio_backlog_.front());
      if (sent == AVERROR(EAGAIN)) break;  // the next call receives first
      av_packet_free(&audio_backlog_.front());
      audio_backlog_.pop_front();
      if (sent < 0 && sent != AVERROR_EOF) mark_audio_broken();
    }
    if (audio_broken_) clear_audio_backlog();
  }

  bool handle_request(const Request& request) {
    clear_waiting_frames();
    epoch_ = request.epoch;
    handled_serial_ = request.serial;
    demux_eof_ = false;
    video_flush_sent_ = false;
    audio_flush_sent_ = false;
    video_drained_ = false;
    audio_drained_ = false;
    audio_drop_ms_ = request.ms;
    audio_next_pts_ms_ = request.ms;
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      core_->eof = false;
    }
    MediaLock lock;
    if (!acquire_media_for_request(lock, request.serial, 8000)) {
      if (core_->stop.load(std::memory_order_relaxed) || request_changed(request.serial)) return true;
      error_ = "the media work is busy; try again in a moment";
      return false;
    }
    double seek_ms = request.ms;
    if (request.mode == SeekMode::step) {
      seek_ms = request.delta < 0 ? std::max(0.0, request.from_ms - 1.0) : std::max(0.0, request.from_ms);
    }
    const int64_t timestamp = seek_ms <= 0.0
                                  ? 0
                                  : static_cast<int64_t>(std::llround(seek_ms / 1000.0 / av_q2d(video_tb_)));
    int sought = av_seek_frame(format_, video_index_, timestamp, AVSEEK_FLAG_BACKWARD);
    if (sought < 0 && seek_ms > 0.0) {
      sought = av_seek_frame(format_, -1, static_cast<int64_t>(std::llround(seek_ms * 1000.0)), AVSEEK_FLAG_BACKWARD);
    }
    if (sought < 0) {
      error_ = "the file could not seek: " + av_text(sought);
      return false;
    }
    avcodec_flush_buffers(video_dec_);
    if (audio_dec_) avcodec_flush_buffers(audio_dec_);
    lock.unlock();

    const FrameMeta meta{epoch_, true, request.mode == SeekMode::step};
    if (request.mode == SeekMode::keyframe) {
      const NextResult next = next_video_frame(request.serial, decode_frame_);
      if (next != NextResult::frame) {
        if (next == NextResult::aborted) return true;
        if (next == NextResult::error) return false;
        error_ = "no picture could be decoded";
        return false;
      }
      return emit_with_lock(decode_frame_, meta, request.serial);
    }
    if (request.mode == SeekMode::exact) {
      bool have_candidate = false;
      bool chosen_ready = false;
      AVFrame* chosen = nullptr;
      while (true) {
        const NextResult next = next_video_frame(request.serial, decode_frame_);
        if (next == NextResult::aborted) return true;
        if (next == NextResult::error) return false;
        if (next == NextResult::eof) {
          if (have_candidate) {
            chosen = cand_frame_;
            chosen_ready = true;
          } else {
            error_ = "no picture could be decoded";
            return false;
          }
          break;
        }
        const double pts = frame_time_ms(decode_frame_);
        if (pts <= request.ms + 0.5) {
          av_frame_unref(cand_frame_);
          av_frame_move_ref(cand_frame_, decode_frame_);
          have_candidate = true;
          double duration = 0.0;
          if (cand_frame_->duration > 0) duration = static_cast<double>(cand_frame_->duration) * av_q2d(video_tb_) * 1000.0;
          if (duration > 0.0 && duration <= 1000.0 && request.ms + 0.001 < pts + duration) {
            chosen = cand_frame_;
            chosen_ready = true;
            break;
          }
        } else {
          if (have_candidate) {
            chosen = cand_frame_;
            av_frame_unref(pending_video_);
            av_frame_move_ref(pending_video_, decode_frame_);
            pending_video_set_ = true;
            pending_meta_ = FrameMeta{epoch_, false, false};
          } else {
            chosen = decode_frame_;
          }
          chosen_ready = true;
          break;
        }
      }
      if (!chosen_ready || !chosen) {
        error_ = "no picture could be decoded";
        return false;
      }
      return emit_with_lock(chosen, meta, request.serial);
    }
    return step_request(request, meta);
  }

  bool step_request(const Request& request, const FrameMeta& meta) {
    bool have_prev = false;
    bool have_cur = false;
    bool eof = false;
    while (!eof) {
      const NextResult next = next_video_frame(request.serial, decode_frame_);
      if (next == NextResult::aborted) {
        av_frame_unref(step_prev_);
        return true;
      }
      if (next == NextResult::error) {
        av_frame_unref(step_prev_);
        return false;
      }
      if (next == NextResult::eof) {
        eof = true;
        if (request.delta > 0) have_prev = step_prev_->buf[0] != nullptr;
        break;
      }
      const double pts = frame_time_ms(decode_frame_);
      step_times_.push_back(pts);
      if (request.delta > 0) {
        if (pts > request.from_ms + 0.5) {
          have_prev = step_prev_->buf[0] != nullptr;
          have_cur = true;
          break;
        }
        av_frame_unref(step_prev_);
        av_frame_move_ref(step_prev_, decode_frame_);
        have_prev = true;
        continue;
      }
      if (pts >= request.from_ms - 0.5) {
        have_cur = true;
        break;
      }
      av_frame_unref(step_prev_);
      av_frame_move_ref(step_prev_, decode_frame_);
      have_prev = true;
    }

    const double target = frame_step_target_ms(step_times_, request.from_ms, request.delta);
    AVFrame* chosen = nullptr;
    bool hold_cur = false;
    if (request.delta > 0) {
      if (have_cur && std::fabs(frame_time_ms(decode_frame_) - target) <= 0.5) {
        chosen = decode_frame_;
      } else if (have_prev) {
        chosen = step_prev_;
        if (have_cur) hold_cur = true;
      } else if (have_cur) {
        chosen = decode_frame_;
      }
    } else {
      if (have_prev && std::fabs(frame_time_ms(step_prev_) - target) <= 0.5) {
        chosen = step_prev_;
        if (have_cur) hold_cur = true;
      } else if (have_cur && std::fabs(frame_time_ms(decode_frame_) - target) <= 0.5) {
        chosen = decode_frame_;
      } else if (have_prev) {
        chosen = step_prev_;
        if (have_cur) hold_cur = true;
      } else if (have_cur) {
        chosen = decode_frame_;
      }
    }
    if (!chosen) {
      av_frame_unref(step_prev_);
      error_ = "no picture could be decoded";
      return false;
    }
    if (hold_cur && decode_frame_ != chosen) {
      av_frame_unref(pending_video_);
      av_frame_move_ref(pending_video_, decode_frame_);
      pending_video_set_ = true;
      pending_meta_ = FrameMeta{epoch_, false, false};
    }
    const bool ok = emit_with_lock(chosen, meta, request.serial);
    if (step_prev_->buf[0]) av_frame_unref(step_prev_);
    return ok;
  }

  enum class NextResult { frame, eof, aborted, error };

  NextResult next_video_frame(uint64_t serial, AVFrame* out) {
    while (!core_->stop.load(std::memory_order_relaxed)) {
      if (request_changed(serial)) return NextResult::aborted;
      MediaLock lock;
      if (!acquire_media_for_request(lock, serial, 200)) {
        wait_idle(2);
        continue;
      }
      if (request_changed(serial)) return NextResult::aborted;
      const int received = avcodec_receive_frame(video_dec_, out);
      if (received == 0) return NextResult::frame;
      if (received != AVERROR(EAGAIN) && received != AVERROR_EOF) {
        error_ = "the video could not be decoded: " + av_text(received);
        if (hardware_) fallback_needed_ = true;
        return NextResult::error;
      }
      if (received == AVERROR_EOF) return NextResult::eof;
      if (held_video_packet_) {
        const int sent = send_video_packet(video_dec_, packet_, fix_packets_);
        if (sent == AVERROR(EAGAIN)) continue;
        held_video_packet_ = false;
        av_packet_unref(packet_);
        if (sent < 0 && sent != AVERROR_INVALIDDATA) {  // one damaged packet costs its picture, not the clip
          error_ = "the video could not be decoded: " + av_text(sent);
          if (hardware_) fallback_needed_ = true;
          return NextResult::error;
        }
        continue;
      }
      if (demux_eof_) {
        if (!video_flush_sent_) {
          avcodec_send_packet(video_dec_, nullptr);
          video_flush_sent_ = true;
          continue;
        }
        return NextResult::eof;
      }
      const int read = av_read_frame(format_, packet_);
      if (read < 0) {
        demux_eof_ = true;
        continue;
      }
      if (packet_->stream_index == video_index_) {
        const int sent = send_video_packet(video_dec_, packet_, fix_packets_);
        if (sent == AVERROR(EAGAIN)) {
          held_video_packet_ = true;
          continue;
        }
        av_packet_unref(packet_);
        if (sent < 0 && sent != AVERROR_INVALIDDATA) {  // one damaged packet costs its picture, not the clip
          error_ = "the video could not be decoded: " + av_text(sent);
          if (hardware_) fallback_needed_ = true;
          return NextResult::error;
        }
      } else if (audio_dec_ && !audio_broken_ && packet_->stream_index == audio_index_) {
        keep_audio_packet();
      } else {
        av_packet_unref(packet_);
      }
    }
    return NextResult::aborted;
  }

  bool emit_with_lock(AVFrame* frame, const FrameMeta& meta, uint64_t serial) {
    MediaLock lock;
    if (!acquire_media_for_request(lock, serial, 8000)) {
      if (core_->stop.load(std::memory_order_relaxed) || request_changed(serial)) return true;
      error_ = "the media work is busy; try again in a moment";
      return false;
    }
    if (frame->hw_frames_ctx) {
      if (!read_back_frame(frame, software_)) {
        error_ = "the graphics card could not copy out a decoded frame";
        if (hardware_) fallback_needed_ = true;
        return false;
      }
      frame = software_;
    }
    FrameSlot* slot = nullptr;
    {
      std::lock_guard<std::mutex> core_lock(core_->mutex);
      if (!core_->free_slots.empty()) {
        slot = core_->free_slots.back();
        core_->free_slots.pop_back();
      }
    }
    if (!slot) {
      if (frame != pending_video_) {
        av_frame_unref(pending_video_);
        av_frame_move_ref(pending_video_, frame);
        pending_video_set_ = true;
        pending_meta_ = meta;
      }
      return true;
    }
    if (!fill_slot(*slot, frame, meta)) {
      std::lock_guard<std::mutex> core_lock(core_->mutex);
      core_->free_slots.push_back(slot);
      core_->cv.notify_all();
      if (hardware_) fallback_needed_ = true;
      return false;
    }
    av_frame_unref(frame);
    if (meta.seek_result) feed_audio_backlog();  // before the picture: the sound is queued when the clock starts
    {
      std::lock_guard<std::mutex> core_lock(core_->mutex);
      core_->video.push_back(slot);
      const double end_ms = slot->pts_ms + slot->duration_ms;
      if (end_ms > core_->duration_ms) core_->duration_ms = end_ms;
    }
    ++frames_delivered_;
    return true;
  }

  double frame_time_ms(const AVFrame* frame, AVRational base) const {
    const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
    if (stamp != AV_NOPTS_VALUE) return static_cast<double>(stamp) * av_q2d(base) * 1000.0;
    return std::numeric_limits<double>::quiet_NaN();
  }

  double frame_time_ms(const AVFrame* frame) const {
    double pts = frame_time_ms(frame, video_tb_);
    if (!std::isfinite(pts)) pts = last_video_pts_ms_ + frame_interval_ms_;
    return pts;
  }

  bool fill_slot(FrameSlot& slot, AVFrame* picture, const FrameMeta& meta) {
    if (!picture || picture->width <= 0 || picture->height <= 0 || !picture->data[0]) {
      error_ = "the decoded picture has no usable pixels";
      return false;
    }
    const double pts = frame_time_ms(picture);
    if (!std::isfinite(pts)) {
      error_ = "the decoded picture has no timestamp";
      return false;
    }
    double duration_ms = frame_interval_ms_;
    if (picture->duration > 0) duration_ms = static_cast<double>(picture->duration) * av_q2d(video_tb_) * 1000.0;
    if (!(duration_ms > 0.0) || !std::isfinite(duration_ms)) duration_ms = frame_interval_ms_;
    last_video_pts_ms_ = pts;

    const AVPixelFormat format = static_cast<AVPixelFormat>(picture->format);
    const int width = picture->width, height = picture->height;
    if (!hdr_checked_) {
      const VideoColorInfo frame_color = media_color_from_frame(picture);
      const HdrConversionPlan plan = plan_hdr_to_sdr(stream_color_, frame_color);
      const bool evidence = stream_color_.transfer == ColorTransfer::pq || stream_color_.transfer == ColorTransfer::hlg ||
                            frame_color.transfer == ColorTransfer::pq || frame_color.transfer == ColorTransfer::hlg;
      if (plan.decision == HdrConversionDecision::convert) {
        if (!hdr_converter_.init(width, height, format, stream_color_, error_)) return false;
        hdr_on_ = true;
      } else if (plan.decision == HdrConversionDecision::unsupported && evidence) {
        error_ = plan.reason && plan.reason[0] ? plan.reason : "the HDR picture could not be converted";
        return false;
      } else {
        hdr_on_ = false;
      }
      hdr_checked_ = true;
      std::lock_guard<std::mutex> core_lock(core_->mutex);
      core_->hdr = hdr_on_;
    }

    if (hdr_on_) {
      if (!hdr_out_->buf[0] || hdr_out_->width != width || hdr_out_->height != height) {
        av_frame_unref(hdr_out_);
        hdr_out_->format = AV_PIX_FMT_YUV420P;
        hdr_out_->width = width;
        hdr_out_->height = height;
        if (av_frame_get_buffer(hdr_out_, 32) < 0) {
          error_ = "out of memory for the tone-mapped picture";
          return false;
        }
      }
      if (!hdr_converter_.convert(picture, hdr_out_, error_)) return false;
      const int chroma_w = chroma_size(width), chroma_h = chroma_size(height);
      slot.width = width;
      slot.height = height;
      slot.format = ClipPixelFormat::iyuv;
      slot.full_range = false;
      slot.y_pitch = width;
      slot.u_pitch = chroma_w;
      slot.v_pitch = chroma_w;
      slot.u_offset = static_cast<size_t>(width) * height;
      slot.v_offset = slot.u_offset + static_cast<size_t>(chroma_w) * chroma_h;
      const size_t size = slot.v_offset + static_cast<size_t>(chroma_w) * chroma_h;
      slot.bytes.resize(size);
      copy_plane(slot.bytes.data(), hdr_out_->data[0], height, width, hdr_out_->linesize[0]);
      copy_plane(slot.bytes.data() + slot.u_offset, hdr_out_->data[1], chroma_h, chroma_w, hdr_out_->linesize[1]);
      copy_plane(slot.bytes.data() + slot.v_offset, hdr_out_->data[2], chroma_h, chroma_w, hdr_out_->linesize[2]);
    } else if (format == AV_PIX_FMT_NV12) {
      slot.width = width;
      slot.height = height;
      slot.format = ClipPixelFormat::nv12;
      slot.full_range = picture->color_range == AVCOL_RANGE_JPEG;
      const int uv_bytes = 2 * chroma_size(width), uv_rows = chroma_size(height);
      slot.y_pitch = width;
      slot.u_pitch = uv_bytes;
      slot.v_pitch = 0;
      slot.u_offset = static_cast<size_t>(width) * height;
      slot.v_offset = 0;
      const size_t size = slot.u_offset + static_cast<size_t>(uv_bytes) * uv_rows;
      slot.bytes.resize(size);
      copy_plane(slot.bytes.data(), picture->data[0], height, width, picture->linesize[0]);
      copy_plane(slot.bytes.data() + slot.u_offset, picture->data[1], uv_rows, uv_bytes, picture->linesize[1]);
    } else if (format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P) {
      const int chroma_w = chroma_size(width), chroma_h = chroma_size(height);
      slot.width = width;
      slot.height = height;
      slot.format = ClipPixelFormat::iyuv;
      slot.full_range = format == AV_PIX_FMT_YUVJ420P || picture->color_range == AVCOL_RANGE_JPEG;
      slot.y_pitch = width;
      slot.u_pitch = chroma_w;
      slot.v_pitch = chroma_w;
      slot.u_offset = static_cast<size_t>(width) * height;
      slot.v_offset = slot.u_offset + static_cast<size_t>(chroma_w) * chroma_h;
      const size_t size = slot.v_offset + static_cast<size_t>(chroma_w) * chroma_h;
      slot.bytes.resize(size);
      copy_plane(slot.bytes.data(), picture->data[0], height, width, picture->linesize[0]);
      copy_plane(slot.bytes.data() + slot.u_offset, picture->data[1], chroma_h, chroma_w, picture->linesize[1]);
      copy_plane(slot.bytes.data() + slot.v_offset, picture->data[2], chroma_h, chroma_w, picture->linesize[2]);
    } else {
      sws_ = sws_getCachedContext(sws_, width, height, format, width, height, AV_PIX_FMT_NV12, SWS_BILINEAR, nullptr,
                                  nullptr, nullptr);
      if (!sws_) {
        error_ = "the picture could not be converted to NV12";
        return false;
      }
      const VideoColorInfo color = media_color_from_frame(picture);
      int src_cs = SWS_CS_ITU709;
      if (color.matrix == ColorMatrix::bt2020_ncl || color.matrix == ColorMatrix::bt2020_cl) src_cs = SWS_CS_BT2020;
      else if (color.matrix == ColorMatrix::bt601_525) src_cs = SWS_CS_ITU601;
      else if (color.matrix == ColorMatrix::bt601_625) src_cs = SWS_CS_DEFAULT;
      const bool full = picture->color_range == AVCOL_RANGE_JPEG;
      sws_setColorspaceDetails(sws_, sws_getCoefficients(src_cs), full ? 1 : 0, sws_getCoefficients(SWS_CS_ITU709), 0,
                               0, 1 << 16, 1 << 16);
      if (!sws_out_->buf[0] || sws_out_->format != AV_PIX_FMT_NV12 || sws_out_->width != width || sws_out_->height != height) {
        av_frame_unref(sws_out_);
        sws_out_->format = AV_PIX_FMT_NV12;
        sws_out_->width = width;
        sws_out_->height = height;
        if (av_frame_get_buffer(sws_out_, 32) < 0) {
          error_ = "out of memory for the converted picture";
          return false;
        }
      }
      if (sws_scale(sws_, picture->data, picture->linesize, 0, height, sws_out_->data, sws_out_->linesize) != height) {
        error_ = "the picture could not be converted to NV12";
        return false;
      }
      slot.width = width;
      slot.height = height;
      slot.format = ClipPixelFormat::nv12;
      slot.full_range = false;
      const int uv_bytes = 2 * chroma_size(width), uv_rows = chroma_size(height);
      slot.y_pitch = width;
      slot.u_pitch = uv_bytes;
      slot.v_pitch = 0;
      slot.u_offset = static_cast<size_t>(width) * height;
      slot.v_offset = 0;
      const size_t size = slot.u_offset + static_cast<size_t>(uv_bytes) * uv_rows;
      slot.bytes.resize(size);
      copy_plane(slot.bytes.data(), sws_out_->data[0], height, width, sws_out_->linesize[0]);
      copy_plane(slot.bytes.data() + slot.u_offset, sws_out_->data[1], uv_rows, uv_bytes, sws_out_->linesize[1]);
    }
    slot.pts_ms = pts;
    slot.duration_ms = duration_ms;
    slot.meta = meta;
    return true;
  }

  void mark_audio_broken() { audio_broken_ = true; }

  bool process_pending() {
    if (pending_video_set_) {
      {
        std::unique_lock<std::mutex> lock(core_->mutex);
        if (core_->free_slots.empty()) {
          if (!core_->playing) {
            lock.unlock();
            wait_paused();
            return true;
          }
          core_->cv.wait_for(lock, std::chrono::milliseconds(10), [&] {
            return core_->stop.load(std::memory_order_relaxed) || !core_->free_slots.empty() ||
                   core_->request_serial != handled_serial_;
          });
          return true;
        }
      }
      MediaLock lock;
      if (!acquire_media(core_, lock, 100)) {
        wait_idle(2);
        return true;
      }
      FrameSlot* slot = nullptr;
      {
        std::lock_guard<std::mutex> core_lock(core_->mutex);
        if (core_->free_slots.empty()) return true;
        slot = core_->free_slots.back();
        core_->free_slots.pop_back();
      }
      if (!fill_slot(*slot, pending_video_, pending_meta_)) {
        {
          std::lock_guard<std::mutex> core_lock(core_->mutex);
          core_->free_slots.push_back(slot);
          core_->cv.notify_all();
        }
        pending_video_failed_ = true;
        return false;
      }
      av_frame_unref(pending_video_);
      pending_video_set_ = false;
      {
        std::lock_guard<std::mutex> core_lock(core_->mutex);
        core_->video.push_back(slot);
        const double end_ms = slot->pts_ms + slot->duration_ms;
        if (end_ms > core_->duration_ms) core_->duration_ms = end_ms;
      }
      ++frames_delivered_;
      return true;
    }
    if (pending_audio_set_) {
      if (!queue_audio_frame(pending_audio_)) {
        if (!is_playing()) {
          wait_paused();
          return true;
        }
        std::unique_lock<std::mutex> lock(core_->mutex);
        core_->cv.wait_for(lock, std::chrono::milliseconds(10), [&] {
          return core_->stop.load(std::memory_order_relaxed) || core_->request_serial != handled_serial_ ||
                 core_->audio_bytes_queued < 8192;
        });
        return true;
      }
      av_frame_unref(pending_audio_);
      pending_audio_set_ = false;
    }
    return true;
  }

  StepResult step_once() {
    if (pending_video_set_ || pending_audio_set_) return StepResult::progress;
    MediaLock lock;
    if (!acquire_media(core_, lock, 200)) {
      wait_idle(2);
      return StepResult::progress;
    }
    if (core_->stop.load(std::memory_order_relaxed) || !is_playing()) return StepResult::progress;
    if (request_changed(handled_serial_)) return StepResult::progress;

    // Before anything newer is read or the decoder is flushed, the sound kept from the seek goes out.
    if (!audio_backlog_.empty()) {
      feed_audio_backlog();
      if (pending_audio_set_ || !audio_backlog_.empty()) return StepResult::progress;
    }

    if (video_dec_) {
      const int received = avcodec_receive_frame(video_dec_, decode_frame_);
      if (received == 0) {
        queue_decoded_video();
        if (step_error_) {
          step_error_ = false;
          return StepResult::error;
        }
        return StepResult::progress;
      }
      if (received != AVERROR(EAGAIN) && received != AVERROR_EOF) {
        error_ = "the video could not be decoded: " + av_text(received);
        if (hardware_) fallback_needed_ = true;
        return StepResult::error;
      }
      if (received == AVERROR_EOF) video_drained_ = true;
    }
    if (audio_dec_ && !audio_broken_ && !audio_drained_) {
      const int received = avcodec_receive_frame(audio_dec_, audio_frame_);
      if (received == 0) {
        if (!queue_audio_frame(audio_frame_)) {
          av_frame_unref(pending_audio_);
          av_frame_move_ref(pending_audio_, audio_frame_);
          pending_audio_set_ = true;
        } else {
          av_frame_unref(audio_frame_);
        }
        return StepResult::progress;
      }
      if (received == AVERROR_EOF) {
        audio_drained_ = true;
      } else if (received != AVERROR(EAGAIN)) {
        mark_audio_broken();
      }
    }

    if (held_video_packet_) {
      const int sent = send_video_packet(video_dec_, packet_, fix_packets_);
      if (sent == AVERROR(EAGAIN)) return StepResult::progress;
      held_video_packet_ = false;
      av_packet_unref(packet_);
      if (sent < 0 && sent != AVERROR_INVALIDDATA) {
        error_ = "the video could not be decoded: " + av_text(sent);
        if (hardware_) fallback_needed_ = true;
        return StepResult::error;
      }
      return StepResult::progress;
    }
    if (held_audio_packet_) {
      const int sent = avcodec_send_packet(audio_dec_, packet_);
      if (sent == AVERROR(EAGAIN)) return StepResult::progress;
      held_audio_packet_ = false;
      av_packet_unref(packet_);
      if (sent < 0 && sent != AVERROR_EOF) mark_audio_broken();
      return StepResult::progress;
    }

    if (demux_eof_) {
      if (!video_drained_) {
        if (!video_flush_sent_) {
          avcodec_send_packet(video_dec_, nullptr);
          video_flush_sent_ = true;
          return StepResult::progress;
        }
        video_drained_ = true;
      }
      if (audio_dec_ && !audio_broken_ && !audio_drained_) {
        if (!audio_flush_sent_) {
          avcodec_send_packet(audio_dec_, nullptr);
          audio_flush_sent_ = true;
          return StepResult::progress;
        }
        audio_drained_ = true;
      }
      return StepResult::eof;
    }

    const int read = av_read_frame(format_, packet_);
    if (read < 0) {
      demux_eof_ = true;
      return StepResult::progress;
    }
    if (packet_->stream_index == video_index_) {
      const int sent = send_video_packet(video_dec_, packet_, fix_packets_);
      if (sent == AVERROR(EAGAIN)) {
        held_video_packet_ = true;
        return StepResult::progress;
      }
      av_packet_unref(packet_);
      if (sent < 0 && sent != AVERROR_INVALIDDATA) {
        error_ = "the video could not be decoded: " + av_text(sent);
        if (hardware_) fallback_needed_ = true;
        return StepResult::error;
      }
    } else if (audio_dec_ && !audio_broken_ && packet_->stream_index == audio_index_) {
      const int sent = avcodec_send_packet(audio_dec_, packet_);
      if (sent == AVERROR(EAGAIN)) {
        held_audio_packet_ = true;
        return StepResult::progress;
      }
      av_packet_unref(packet_);
      if (sent < 0 && sent != AVERROR_EOF) mark_audio_broken();
    } else {
      av_packet_unref(packet_);
    }
    return StepResult::progress;
  }

  void queue_decoded_video() {
    if (decode_frame_->hw_frames_ctx && !read_back_frame(decode_frame_, software_)) {
      error_ = "the graphics card could not copy out a decoded frame";
      if (hardware_) fallback_needed_ = true;
      av_frame_unref(decode_frame_);
      step_error_ = true;
      return;
    }
    AVFrame* picture = decode_frame_->hw_frames_ctx ? software_ : decode_frame_;
    FrameSlot* slot = nullptr;
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      if (!core_->free_slots.empty()) {
        slot = core_->free_slots.back();
        core_->free_slots.pop_back();
      }
    }
    if (!slot) {
      av_frame_unref(pending_video_);
      av_frame_move_ref(pending_video_, picture);
      pending_video_set_ = true;
      pending_meta_ = FrameMeta{epoch_, false, false};
      av_frame_unref(decode_frame_);
      return;
    }
    const FrameMeta meta{epoch_, false, false};
    if (!fill_slot(*slot, picture, meta)) {
      if (hardware_) fallback_needed_ = true;
      {
        std::lock_guard<std::mutex> lock(core_->mutex);
        core_->free_slots.push_back(slot);
        core_->cv.notify_all();
      }
      av_frame_unref(decode_frame_);
      step_error_ = true;
      return;
    }
    av_frame_unref(decode_frame_);
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      core_->video.push_back(slot);
      const double end_ms = slot->pts_ms + slot->duration_ms;
      if (end_ms > core_->duration_ms) core_->duration_ms = end_ms;
    }
    ++frames_delivered_;
  }

  // True when the frame was queued or skipped; false when the queue is full and the frame must be held.
  bool queue_audio_frame(AVFrame* frame) {
    if (!audio_dec_ || !frame) return true;
    const int channels = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels
                                                           : (audio_dec_->ch_layout.nb_channels > 0 ? audio_dec_->ch_layout.nb_channels : 1);
    const int rate = frame->sample_rate > 0 ? frame->sample_rate : audio_dec_->sample_rate;
    const AVSampleFormat format = static_cast<AVSampleFormat>(frame->format);
    bool planar = false;
    SDL_AudioFormat sdl_format = SDL_AUDIO_S16;
    if (channels <= 0 || channels > 8 || rate <= 0 || !sample_format_to_sdl(format, planar, sdl_format)) {
      mark_audio_broken();
      return true;
    }
    const int bytes_per_sample = SDL_AUDIO_BYTESIZE(sdl_format);
    const size_t cap = std::max<size_t>(8192, static_cast<size_t>(rate) * channels * bytes_per_sample / 4);
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      if (core_->audio_bytes_queued >= cap) return false;
    }

    const bool convert_double = format == AV_SAMPLE_FMT_DBL || format == AV_SAMPLE_FMT_DBLP;
    const int sample_bytes = av_get_bytes_per_sample(format);
    double start_ms = frame_time_ms(frame, audio_tb_);
    if (!std::isfinite(start_ms)) start_ms = audio_next_pts_ms_;
    const double frame_ms = static_cast<double>(frame->nb_samples) * 1000.0 / rate;
    audio_next_pts_ms_ = start_ms + frame_ms;
    int skip = 0;
    if (audio_drop_ms_ >= 0.0) {
      if (start_ms + frame_ms <= audio_drop_ms_ + 0.5) return true;
      if (start_ms < audio_drop_ms_) {
        skip = static_cast<int>(std::ceil((audio_drop_ms_ - start_ms) * rate / 1000.0));
        skip = std::clamp(skip, 0, frame->nb_samples);
      }
      audio_drop_ms_ = -1.0;
    }
    const int samples = frame->nb_samples - skip;
    if (samples <= 0) return true;

    audio_scratch_.resize(static_cast<size_t>(samples) * channels * bytes_per_sample);
    if (convert_double) {
      float* out = reinterpret_cast<float*>(audio_scratch_.data());
      if (planar) {
        for (int i = 0; i < samples; ++i) {
          for (int c = 0; c < channels; ++c) {
            const double* src = reinterpret_cast<const double*>(frame->extended_data[c]) + skip + i;
            out[static_cast<size_t>(i) * channels + c] = static_cast<float>(*src);
          }
        }
      } else {
        const double* src = reinterpret_cast<const double*>(frame->extended_data[0]) + skip * channels;
        for (int i = 0; i < samples * channels; ++i) out[i] = static_cast<float>(src[i]);
      }
    } else if (planar) {
      for (int i = 0; i < samples; ++i) {
        uint8_t* dst = audio_scratch_.data() + static_cast<size_t>(i) * channels * bytes_per_sample;
        for (int c = 0; c < channels; ++c) {
          const uint8_t* src = frame->extended_data[c] + static_cast<size_t>(skip + i) * sample_bytes;
          std::memcpy(dst + static_cast<size_t>(c) * bytes_per_sample, src, static_cast<size_t>(bytes_per_sample));
        }
      }
    } else {
      const uint8_t* src = frame->extended_data[0] + static_cast<size_t>(skip) * channels * bytes_per_sample;
      std::memcpy(audio_scratch_.data(), src, audio_scratch_.size());
    }

    std::lock_guard<std::mutex> lock(core_->mutex);
    AudioChunk* chunk = nullptr;
    if (!core_->free_audio.empty()) {
      chunk = core_->free_audio.back();
      core_->free_audio.pop_back();
    } else {
      core_->audio_pool.push_back(std::make_unique<AudioChunk>());
      chunk = core_->audio_pool.back().get();
    }
    chunk->bytes.swap(audio_scratch_);
    chunk->format = sdl_format;
    chunk->channels = channels;
    chunk->freq = rate;
    chunk->epoch = epoch_;
    chunk->pts_ms = start_ms + static_cast<double>(skip) * 1000.0 / rate;
    if (!core_->audio_spec_set) {
      core_->audio_spec_set = true;
      core_->audio_format = sdl_format;
      core_->audio_channels = channels;
      core_->audio_freq = rate;
    }
    core_->audio.push_back(chunk);
    core_->audio_bytes_queued += chunk->bytes.size();
    return true;
  }

  bool try_fallback(const Request& request) {
    if (!hardware_ || fallback_tried_ || frames_delivered_ > 0) return false;
    fallback_tried_ = true;
    fallback_needed_ = false;
    step_error_ = false;
    pending_video_failed_ = false;
    clear_waiting_frames();
    MediaLock lock;
    acquire_media_cleanup(lock);
    avcodec_free_context(&video_dec_);
    AVStream* video = format_->streams[video_index_];
    const AVCodec* codec = avcodec_find_decoder(video->codecpar->codec_id);
    video_dec_ = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!video_dec_ || avcodec_parameters_to_context(video_dec_, video->codecpar) < 0) {
      avcodec_free_context(&video_dec_);
      error_ = "the software decoder could not be opened";
      return false;
    }
    video_dec_->pkt_timebase = video->time_base;
    video_dec_->thread_count = 0;
    if (avcodec_open2(video_dec_, codec, nullptr) < 0) {
      avcodec_free_context(&video_dec_);
      error_ = "the software decoder could not be opened";
      return false;
    }
    hardware_ = false;
    error_.clear();
    lock.unlock();
    return handle_request(request);
  }

  void cleanup() {
    if (cleaned_) return;
    cleaned_ = true;
    MediaLock lock;
    acquire_media_cleanup(lock);
    for (AVFrame** frame : {&decode_frame_, &software_, &cand_frame_, &pending_video_, &step_prev_, &hdr_out_, &sws_out_,
                            &audio_frame_, &pending_audio_}) {
      if (*frame) av_frame_unref(*frame);
    }
    if (sws_) {
      sws_freeContext(sws_);
      sws_ = nullptr;
    }
    av_packet_free(&packet_);
    clear_audio_backlog();
    if (video_dec_) avcodec_free_context(&video_dec_);
    if (audio_dec_) avcodec_free_context(&audio_dec_);
    if (format_) avformat_close_input(&format_);
  }

  std::shared_ptr<Core> core_;
  std::string path_;
  std::string error_;
  AVFormatContext* format_ = nullptr;
  AVCodecContext* video_dec_ = nullptr;
  AVCodecContext* audio_dec_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::deque<AVPacket*> audio_backlog_;
  AVFrame* decode_frame_ = nullptr;
  AVFrame* software_ = nullptr;
  AVFrame* cand_frame_ = nullptr;
  AVFrame* pending_video_ = nullptr;
  AVFrame* step_prev_ = nullptr;
  AVFrame* hdr_out_ = nullptr;
  AVFrame* sws_out_ = nullptr;
  AVFrame* audio_frame_ = nullptr;
  AVFrame* pending_audio_ = nullptr;
  SwsContext* sws_ = nullptr;
  HdrToSdrConverter hdr_converter_;
  VideoColorInfo stream_color_;
  AVRational video_tb_{1, 30}, audio_tb_{1, 48000};
  int video_index_ = -1, audio_index_ = -1;
  bool fix_packets_ = false;
  bool hardware_ = false;
  bool fallback_tried_ = false;
  bool fallback_needed_ = false;
  bool cleaned_ = false;
  bool hdr_checked_ = false;
  bool hdr_on_ = false;
  bool demux_eof_ = false;
  bool video_flush_sent_ = false;
  bool audio_flush_sent_ = false;
  bool video_drained_ = false;
  bool audio_drained_ = false;
  bool audio_broken_ = false;
  bool pending_video_set_ = false;
  bool pending_audio_set_ = false;
  bool pending_video_failed_ = false;
  bool step_error_ = false;
  bool held_video_packet_ = false;
  bool held_audio_packet_ = false;
  double frame_interval_ms_ = 16.667;
  double last_video_pts_ms_ = 0.0;
  double audio_drop_ms_ = 0.0;
  double audio_next_pts_ms_ = 0.0;
  uint64_t epoch_ = 1;
  uint64_t handled_serial_ = 0;
  uint64_t frames_delivered_ = 0;
  FrameMeta pending_meta_;
  std::vector<double> step_times_;
  std::vector<uint8_t> audio_scratch_;
};

}  // namespace

struct ClipPlayer::Impl {
  ~Impl() {
    close();
    reap_workers(true);
  }

  std::string path_;
  std::shared_ptr<Core> core_;
  std::vector<std::pair<std::shared_ptr<Core>, std::thread>> workers_;
  FrameSlot* current_slot_ = nullptr;
  uint64_t current_version_ = 0;
  uint64_t epoch_ = 1;
  bool ready_ = false;
  bool failed_ = false;
  bool suspended_ = false;
  bool playing_ = true;
  bool clock_started_ = false;
  bool pending_resume_ = false;
  bool snap_on_frame_ = false;
  bool seeking_ = false;
  bool frame_after_worker_ = false;
  std::string error_;
  double position_ms_ = 0.0;
  double duration_ms_ = 0.0;
  double wall_origin_ms_ = 0.0;
  int64_t wall_origin_us_ = 0;
  double frame_interval_ms_ = 16.667;
  float volume_ = 1.0f;
  bool muted_ = false;
  bool hdr_ = false;
  int rotation_deg_ = 0;
  bool has_audio_ = false;
  double aspect_ = 16.0 / 9.0;

  SDL_AudioStream* audio_stream_ = nullptr;
  bool audio_subsystem_ = false;
  bool audio_failed_ = false;
  bool audio_active_ = false;
  SDL_AudioFormat audio_format_ = SDL_AUDIO_S16;
  int audio_channels_ = 0, audio_freq_ = 0;
  double audio_origin_ms_ = 0.0;
  uint64_t audio_put_bytes_ = 0;
  int64_t last_audio_progress_us_ = 0;
  std::vector<AudioChunk*> audio_take_;

  bool stat_valid_ = false;
  struct stat file_stat_ {};
  int64_t stat_checked_us_ = 0;

  void start_worker(double start_ms, bool playing) {
    auto core = std::make_shared<Core>();
    core->path = path_;
    core->playing = playing;
    core->request_serial = 1;
    core->request_mode = SeekMode::exact;
    core->request_ms = start_ms;
    core->epoch = 1;
    core_ = core;
    epoch_ = 1;
    current_slot_ = nullptr;
    position_ms_ = start_ms;
    wall_origin_ms_ = start_ms;
    wall_origin_us_ = now_us();
    clock_started_ = false;
    pending_resume_ = false;
    snap_on_frame_ = false;
    frame_after_worker_ = false;
    stat_valid_ = ::stat(path_.c_str(), &file_stat_) == 0;
    stat_checked_us_ = now_us();
    reap_workers(false);
    workers_.emplace_back(core, std::thread([core, path = path_]() {
      try {
        Worker worker(core, path);
        worker.run();
      } catch (const std::exception& failure) {
        set_failed(core, std::string("the clip player failed: ") + failure.what());
      } catch (...) {
        set_failed(core, "the clip player failed");
      }
      core->finished = true;
    }));
  }

  // A closed clip's worker ends within one decode step. The window thread never waits for that: it collects ended
  // workers when the next clip starts, and waits only when the player itself goes.
  void reap_workers(bool wait) {
    std::erase_if(workers_, [&](auto& worker) {
      if (!wait && !worker.first->finished) return false;
      worker.second.join();
      return true;
    });
  }

  void stop_worker(bool keep_current) {
    (void)keep_current;
    if (core_) {
      {
        std::lock_guard<std::mutex> lock(core_->mutex);
        core_->stop = true;
      }
      core_->cv.notify_all();
    }
    current_slot_ = nullptr;  // the slot belongs to the old core; the texture keeps the last picture
    core_.reset();
  }

  void destroy_audio() {
    if (audio_stream_) SDL_DestroyAudioStream(audio_stream_);
    audio_stream_ = nullptr;
    if (audio_subsystem_) {
      SDL_QuitSubSystem(SDL_INIT_AUDIO);
      audio_subsystem_ = false;
    }
    audio_failed_ = false;
    audio_active_ = false;
    audio_put_bytes_ = 0;
    audio_channels_ = 0;
    audio_freq_ = 0;
  }

  void close() {
    stop_worker(false);
    destroy_audio();
    path_.clear();
    current_slot_ = nullptr;
    epoch_ = 1;
    ready_ = false;
    failed_ = false;
    suspended_ = false;
    playing_ = true;
    clock_started_ = false;
    pending_resume_ = false;
    snap_on_frame_ = false;
    seeking_ = false;
    frame_after_worker_ = false;
    error_.clear();
    position_ms_ = 0.0;
    duration_ms_ = 0.0;
    volume_ = 1.0f;
    muted_ = false;
    hdr_ = false;
    rotation_deg_ = 0;
    has_audio_ = false;
    aspect_ = 16.0 / 9.0;
    frame_interval_ms_ = 16.667;
  }

  void suspend() {
    if (path_.empty() || suspended_) return;
    if (core_ && clock_started_ && playing_) update_clock(now_us(), true);
    playing_ = playing();
    suspended_ = true;
    stop_worker(false);
    destroy_audio();
    clock_started_ = false;
    pending_resume_ = false;
    snap_on_frame_ = false;
    seeking_ = false;
    frame_after_worker_ = false;
  }

  void resume() {
    if (!suspended_ || path_.empty()) return;
    suspended_ = false;
    start_worker(position_ms_, playing_);
  }

  double current_wall_ms(int64_t now_us) const {
    if (!clock_started_ || !playing_) return position_ms_;
    return wall_origin_ms_ + static_cast<double>(now_us - wall_origin_us_) / 1000.0;
  }

  void update_clock(int64_t now_us, bool force_position_only) {
    if (!core_) return;
    if (!clock_started_) return;
    if (!playing_) return;
    double pos = position_ms_;
    if (audio_stream_ && audio_active_ && audio_channels_ > 0 && audio_freq_ > 0) {
      const int queued = SDL_GetAudioStreamQueued(audio_stream_);
      if (queued < 0) {
        audio_failed_ = true;
        audio_active_ = false;
        wall_origin_ms_ = position_ms_;
        wall_origin_us_ = now_us;
      } else {
        const uint64_t queued_bytes = static_cast<uint64_t>(queued);
        const uint64_t consumed = audio_put_bytes_ > queued_bytes ? audio_put_bytes_ - queued_bytes : 0;
        const double bps = static_cast<double>(audio_freq_) * audio_channels_ * SDL_AUDIO_BYTESIZE(audio_format_);
        pos = audio_origin_ms_ + (bps > 0.0 ? consumed * 1000.0 / bps : 0.0);
        if (consumed != last_audio_consumed_ || force_position_only) {
          last_audio_consumed_ = consumed;
          last_audio_progress_us_ = now_us;
        } else if (now_us - last_audio_progress_us_ > 150000) {
          audio_active_ = false;
          if (audio_stream_) SDL_ClearAudioStream(audio_stream_);
          audio_put_bytes_ = 0;
          last_audio_consumed_ = 0;
          wall_origin_ms_ = pos;
          wall_origin_us_ = now_us;
        }
      }
    } else {
      pos = wall_origin_ms_ + static_cast<double>(now_us - wall_origin_us_) / 1000.0;
    }
    if (!(pos >= 0.0) || !std::isfinite(pos)) pos = 0.0;
    position_ms_ = pos;
  }

  uint64_t last_audio_consumed_ = 0;

  void pause_at(double pos) {
    position_ms_ = pos;
    wall_origin_ms_ = pos;
    wall_origin_us_ = now_us();
    if (audio_stream_ && !SDL_AudioStreamDevicePaused(audio_stream_)) SDL_PauseAudioStreamDevice(audio_stream_);
  }

  void resume_playback() {
    playing_ = true;
    pending_resume_ = false;
    wall_origin_ms_ = position_ms_;
    wall_origin_us_ = now_us();
    if (audio_stream_ && !audio_active_) {
      SDL_ClearAudioStream(audio_stream_);
      audio_origin_ms_ = position_ms_;
      audio_put_bytes_ = 0;
    }
    if (audio_stream_ && SDL_AudioStreamDevicePaused(audio_stream_)) SDL_ResumeAudioStreamDevice(audio_stream_);
    if (core_) {
      std::lock_guard<std::mutex> lock(core_->mutex);
      core_->playing = true;
      core_->cv.notify_all();
    }
  }

  // What the person chose: a clip that is on its way to another place stands still, and is still playing.
  bool playing() const { return playing_ || pending_resume_; }

  void set_playing(bool playing) {
    if (failed_ || path_.empty()) return;
    if (seeking_ && !playing_) {  // the picture it waits for starts it, or does not
      pending_resume_ = playing;
      return;
    }
    if (playing_ == playing) return;
    if (!playing) {
      if (clock_started_) update_clock(now_us(), true);
      playing_ = false;
      pause_at(position_ms_);
      if (core_) {
        std::lock_guard<std::mutex> lock(core_->mutex);
        core_->playing = false;
        core_->cv.notify_all();
      }
      pending_resume_ = false;
    } else {
      if (!suspended_ && position_ms_ >= duration_ms_ - 0.5 && duration_ms_ > 0.0) {
        request_seek(0.0, SeekMode::exact, true);
        return;
      }
      resume_playback();
    }
  }

  void request_seek(double target_ms, SeekMode mode, bool resume_after, int delta = 0, double from_ms = 0.0) {
    if (failed_ || path_.empty() || suspended_ || !core_) return;
    const double span = duration_ms_ > 0.0 ? duration_ms_ : std::max(position_ms_, target_ms);
    const double target = clamp_seek_ms(target_ms, span);
    if (clock_started_ && playing_) update_clock(now_us(), true);
    position_ms_ = target;
    wall_origin_ms_ = target;
    wall_origin_us_ = now_us();
    if (audio_stream_) {
      SDL_ClearAudioStream(audio_stream_);
      audio_put_bytes_ = 0;
      audio_origin_ms_ = target;
      audio_active_ = false;
      last_audio_consumed_ = 0;
      last_audio_progress_us_ = now_us();
      if (playing_) SDL_PauseAudioStreamDevice(audio_stream_);
    }
    playing_ = false;
    pending_resume_ = resume_after;
    snap_on_frame_ = mode == SeekMode::step;
    seeking_ = true;
    ++epoch_;
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      core_->epoch = epoch_;
      core_->playing = false;
      while (!core_->video.empty()) {
        core_->free_slots.push_back(core_->video.front());
        core_->video.pop_front();
      }
      while (!core_->audio.empty()) {
        AudioChunk* chunk = core_->audio.front();
        core_->audio.pop_front();
        core_->audio_bytes_queued -= chunk->bytes.size();
        core_->free_audio.push_back(chunk);
      }
      core_->request_serial++;
      core_->request_mode = mode;
      core_->request_ms = target;
      core_->request_delta = delta;
      core_->request_from_ms = from_ms;
      core_->cv.notify_all();
    }
  }

  bool tick(int64_t now_us) {
    if (path_.empty() || suspended_ || !core_) return false;
    bool changed = false;
    if (stat_valid_ && now_us - stat_checked_us_ > 500000) {
      stat_checked_us_ = now_us;
      struct stat now_stat {};
      if (::stat(path_.c_str(), &now_stat) != 0 || now_stat.st_ino != file_stat_.st_ino || now_stat.st_dev != file_stat_.st_dev ||
          now_stat.st_mtime != file_stat_.st_mtime || now_stat.st_size != file_stat_.st_size) {
        failed_ = true;
        error_ = "the clip changed or was removed while it was playing";
        stop_worker(false);
        destroy_audio();
        BX_LOG_WARN("clip player: %s", error_.c_str());
        return true;
      }
    }

    bool core_failed = false;
    std::string core_error;
    bool duration_changed = false;
    bool hdr_changed = false;
    bool has_audio_spec = false;
    SDL_AudioFormat spec_format = SDL_AUDIO_S16;
    int spec_channels = 0, spec_freq = 0;
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      core_failed = core_->failed;
      core_error = core_->error;
      if (core_->duration_ms > duration_ms_ + 0.5) {
        duration_ms_ = core_->duration_ms;
        duration_changed = true;
      }
      if (core_->hdr != hdr_) {
        hdr_ = core_->hdr;
        hdr_changed = true;
      }
      if (core_->opened) {
        aspect_ = core_->aspect;
        frame_interval_ms_ = core_->frame_interval_ms;
        rotation_deg_ = core_->rotation_deg;
        has_audio_ = core_->has_audio;
      }
      has_audio_spec = core_->audio_spec_set;
      spec_format = core_->audio_format;
      spec_channels = core_->audio_channels;
      spec_freq = core_->audio_freq;
    }
    if (duration_changed || hdr_changed) changed = true;
    if (core_failed) {
      failed_ = true;
      seeking_ = false;
      error_ = core_error.empty() ? "the clip could not be decoded" : core_error;
      destroy_audio();
      stop_worker(false);
      return true;
    }

    if (duration_ms_ > 0.0 && playing_ && clock_started_) {
      update_clock(now_us, false);
      if (position_ms_ >= duration_ms_ - 0.5) {
        // A clip loops at the end; an exact seek to the start is cheap enough at the seam.
        request_seek(0.0, SeekMode::exact, true);
        changed = true;
      }
    }

    // Take due pictures and return the rest to the decoder.
    FrameSlot* newest = nullptr;
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      while (!core_->video.empty() && core_->video.front()->meta.epoch != epoch_) {
        core_->free_slots.push_back(core_->video.front());
        core_->video.pop_front();
      }
      if (!core_->video.empty() && frame_snaps(snap_on_frame_, core_->video.front()->meta.seek_result,
                                               core_->video.front()->pts_ms, position_ms_)) {
        newest = core_->video.front();
        core_->video.pop_front();
        snap_on_frame_ = false;
        position_ms_ = newest->pts_ms;
        wall_origin_ms_ = position_ms_;
        wall_origin_us_ = now_us;
        audio_active_ = false;
        audio_put_bytes_ = 0;
        audio_origin_ms_ = position_ms_;
      } else {
        size_t due = 0;
        for (FrameSlot* slot : core_->video) {
          if (slot->meta.epoch != epoch_ || !frame_is_due(slot->pts_ms, position_ms_)) break;
          ++due;
        }
        const size_t drop = frames_to_drop(due);
        for (size_t i = 0; i < drop; ++i) {
          core_->free_slots.push_back(core_->video.front());
          core_->video.pop_front();
        }
        if (due > drop) {
          newest = core_->video.front();
          core_->video.pop_front();
        }
      }
      if (newest) core_->current_pts_ms = newest->pts_ms;
      core_->cv.notify_all();
    }
    if (newest) {
      if (current_slot_) {
        std::lock_guard<std::mutex> lock(core_->mutex);
        core_->free_slots.push_back(current_slot_);
        core_->cv.notify_all();
      }
      current_slot_ = newest;
      ++current_version_;
      changed = true;
      if (!ready_) ready_ = true;
      frame_after_worker_ = true;
      if (newest->meta.seek_result) {
        seeking_ = false;
        if (pending_resume_) {
          pending_resume_ = false;
          resume_playback();
        }
        changed = true;
      }
    }

    // Open the audio device only once the clip is really going to make sound.
    if (!audio_stream_ && !audio_failed_ && has_audio_spec && (playing_ || pending_resume_)) {
      SDL_AudioSpec spec {};
      spec.format = spec_format;
      spec.channels = spec_channels;
      spec.freq = spec_freq;
      if (!audio_subsystem_) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
          audio_failed_ = true;
        } else {
          audio_subsystem_ = true;
        }
      }
      if (!audio_failed_) {
        audio_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (!audio_stream_) {
          audio_failed_ = true;
        } else {
          audio_format_ = spec_format;
          audio_channels_ = spec_channels;
          audio_freq_ = spec_freq;
          SDL_SetAudioStreamGain(audio_stream_, muted_ ? 0.0f : volume_);
          audio_put_bytes_ = 0;
          audio_active_ = false;
          audio_origin_ms_ = position_ms_;
          last_audio_consumed_ = 0;
          last_audio_progress_us_ = now_us;
          if (clock_started_ && playing_) SDL_ResumeAudioStreamDevice(audio_stream_);
        }
      }
    }

    if (!clock_started_ && ready_ && frame_after_worker_) {
      clock_started_ = true;
      wall_origin_ms_ = position_ms_;
      wall_origin_us_ = now_us;
      if (audio_stream_ && playing_ && SDL_AudioStreamDevicePaused(audio_stream_)) SDL_ResumeAudioStreamDevice(audio_stream_);
    }

    if (audio_stream_ && playing_ && clock_started_ && !audio_failed_) {
      if (SDL_AudioStreamDevicePaused(audio_stream_)) SDL_ResumeAudioStreamDevice(audio_stream_);
      audio_take_.clear();
      {
        std::lock_guard<std::mutex> lock(core_->mutex);
        while (!core_->audio.empty()) {
          AudioChunk* chunk = core_->audio.front();
          core_->audio.pop_front();
          core_->audio_bytes_queued -= chunk->bytes.size();
          if (chunk->epoch != epoch_) {
            core_->free_audio.push_back(chunk);
            continue;
          }
          audio_take_.push_back(chunk);
        }
        core_->cv.notify_all();
      }
      for (AudioChunk* chunk : audio_take_) {
        if (!audio_failed_ && chunk->format == audio_format_ && chunk->channels == audio_channels_ &&
            chunk->freq == audio_freq_ && !chunk->bytes.empty()) {
          const size_t sample_bytes = SDL_AUDIO_BYTESIZE(chunk->format);
          const size_t frame_bytes = static_cast<size_t>(chunk->channels) * sample_bytes;
          const double chunk_bps = static_cast<double>(chunk->freq) * chunk->channels * sample_bytes;
          const double chunk_ms = chunk_bps > 0.0 ? chunk->bytes.size() * 1000.0 / chunk_bps : 0.0;
          size_t offset = 0;
          double origin = chunk->pts_ms;
          if (!audio_active_ && frame_bytes > 0 && chunk_bps > 0.0) {
            const double pos_now = current_wall_ms(now_us);
            if (chunk->pts_ms + chunk_ms <= pos_now + 0.5) {
              offset = chunk->bytes.size();
            } else if (chunk->pts_ms < pos_now) {
              const double trim_ms = pos_now - chunk->pts_ms;
              size_t trim = static_cast<size_t>(std::ceil(trim_ms * chunk_bps / 1000.0));
              if (trim % frame_bytes != 0) trim += frame_bytes - (trim % frame_bytes);
              offset = std::min(trim, chunk->bytes.size());
              origin = chunk->pts_ms + static_cast<double>(offset) * 1000.0 / chunk_bps;
            }
            if (offset < chunk->bytes.size()) {
              audio_active_ = true;
              audio_origin_ms_ = origin;
              audio_put_bytes_ = 0;
              last_audio_consumed_ = 0;
              last_audio_progress_us_ = now_us;
              if (origin > position_ms_) {
                position_ms_ = origin;
                wall_origin_ms_ = origin;
                wall_origin_us_ = now_us;
              }
            }
          }
          if (offset < chunk->bytes.size()) {
            const int bytes = static_cast<int>(chunk->bytes.size() - offset);
            if (SDL_PutAudioStreamData(audio_stream_, chunk->bytes.data() + offset, bytes)) {
              audio_put_bytes_ += static_cast<uint64_t>(bytes);
            } else {
              audio_failed_ = true;
            }
          }
        }
        std::lock_guard<std::mutex> lock(core_->mutex);
        core_->free_audio.push_back(chunk);
        core_->cv.notify_all();
      }
    } else if (audio_failed_) {  // with no device yet, the opening sound waits for it (the worker caps the queue)
      std::lock_guard<std::mutex> lock(core_->mutex);
      while (!core_->audio.empty()) {
        AudioChunk* chunk = core_->audio.front();
        core_->audio.pop_front();
        core_->audio_bytes_queued -= chunk->bytes.size();
        core_->free_audio.push_back(chunk);
      }
      core_->cv.notify_all();
    }
    return changed;
  }

  bool frame(ClipFrameView& out) const {
    if (!current_slot_) return false;
    const FrameSlot& slot = *current_slot_;
    out.width = slot.width;
    out.height = slot.height;
    out.format = slot.format;
    out.full_range = slot.full_range;
    out.rotation_deg = rotation_deg_;
    out.y = slot.bytes.data();
    out.y_pitch = slot.y_pitch;
    out.u = slot.bytes.data() + slot.u_offset;
    out.u_pitch = slot.u_pitch;
    out.v = slot.format == ClipPixelFormat::iyuv ? slot.bytes.data() + slot.v_offset : nullptr;
    out.v_pitch = slot.v_pitch;
    out.pts_ms = slot.pts_ms;
    out.duration_ms = slot.duration_ms;
    return true;
  }

  uint32_t wait_ms(int64_t now_us) const {
    if (path_.empty() || failed_ || suspended_ || !core_) return 250;
    if (!ready_ || !clock_started_) return 10;
    if (seeking_ || pending_resume_) return 5;
    if (!playing_) return 250;
    if (duration_ms_ > 0.0 && position_ms_ >= duration_ms_ - 0.5) return 1;
    double next_pts = std::numeric_limits<double>::infinity();
    {
      std::lock_guard<std::mutex> lock(core_->mutex);
      for (FrameSlot* slot : core_->video) {
        if (slot->meta.epoch == epoch_) {
          next_pts = slot->pts_ms;
          break;
        }
      }
    }
    if (!std::isfinite(next_pts)) return 5;
    double wait = next_pts - position_ms_;
    if (wait < 0.0) wait = 0.0;
    if (wait > 1000.0) wait = 1000.0;
    const int capped = clip_wait_cap_ms(static_cast<int>(std::max(1.0, std::ceil(wait))), playing_, has_audio_);
    return static_cast<uint32_t>(std::max(1, capped));
  }
};

ClipPlayer::ClipPlayer() : impl_(std::make_unique<Impl>()) {}
ClipPlayer::~ClipPlayer() = default;

void ClipPlayer::open(const std::string& path) {
  impl_->close();
  impl_->path_ = path;
  impl_->start_worker(0.0, true);
}

void ClipPlayer::close() { impl_->close(); }
void ClipPlayer::suspend() { impl_->suspend(); }
void ClipPlayer::resume() { impl_->resume(); }
bool ClipPlayer::suspended() const { return impl_->suspended_; }
bool ClipPlayer::active() const { return !impl_->path_.empty(); }
bool ClipPlayer::tick(int64_t now_us) { return impl_->tick(now_us); }
uint32_t ClipPlayer::wait_ms(int64_t now_us) const { return impl_->wait_ms(now_us); }
bool ClipPlayer::frame(ClipFrameView& out) const { return impl_->frame(out); }
uint64_t ClipPlayer::frame_version() const { return impl_->current_version_; }

ClipPlayerState ClipPlayer::picture_state() const {
  if (impl_->failed_) return ClipPlayerState::failed;
  return impl_->ready_ ? ClipPlayerState::ready : ClipPlayerState::loading;
}

bool ClipPlayer::playing() const { return impl_->playing(); }

void ClipPlayer::toggle_play() { impl_->set_playing(!impl_->playing()); }
void ClipPlayer::set_playing(bool playing) { impl_->set_playing(playing); }

void ClipPlayer::seek_keyframe(double target_ms) {
  impl_->request_seek(target_ms, SeekMode::keyframe, false);
}

void ClipPlayer::seek_exact(double target_ms, bool resume_after) {
  impl_->request_seek(target_ms, SeekMode::exact, resume_after);
}

void ClipPlayer::seek_relative(double delta_ms) {
  const double span = impl_->duration_ms_;
  const double target = clamp_seek_ms(impl_->position_ms_ + delta_ms, span > 0.0 ? span : std::max(0.0, impl_->position_ms_));
  impl_->request_seek(target, SeekMode::exact, impl_->playing());
}

void ClipPlayer::seek_edge(bool end) {
  const double target = end ? impl_->duration_ms_ : 0.0;
  impl_->request_seek(target, SeekMode::exact, impl_->playing());
}

void ClipPlayer::step_frame(int delta) {
  if (delta == 0 || impl_->failed_ || impl_->path_.empty() || impl_->suspended_ || !impl_->core_) return;
  if (impl_->playing_) impl_->set_playing(false);
  impl_->request_seek(impl_->position_ms_, SeekMode::step, false, delta, impl_->current_slot_ ? impl_->current_slot_->pts_ms
                                                                                               : impl_->position_ms_);
}

void ClipPlayer::set_volume(float volume) {
  impl_->volume_ = std::clamp(volume, 0.0f, 1.0f);
  if (impl_->audio_stream_) SDL_SetAudioStreamGain(impl_->audio_stream_, impl_->muted_ ? 0.0f : impl_->volume_);
}

void ClipPlayer::set_muted(bool muted) {
  impl_->muted_ = muted;
  if (impl_->audio_stream_) SDL_SetAudioStreamGain(impl_->audio_stream_, impl_->muted_ ? 0.0f : impl_->volume_);
}

void ClipPlayer::toggle_mute() { set_muted(!impl_->muted_); }

double ClipPlayer::position_ms() const { return impl_->position_ms_; }
double ClipPlayer::duration_ms() const { return impl_->duration_ms_; }
float ClipPlayer::volume() const { return impl_->volume_; }
bool ClipPlayer::muted() const { return impl_->muted_; }
bool ClipPlayer::hdr() const { return impl_->hdr_; }
double ClipPlayer::aspect() const { return impl_->aspect_; }
const std::string& ClipPlayer::path() const { return impl_->path_; }

}  // namespace bx::ui
