#include "audio_silence.h"

#include "../shared/log.h"
#include "audio_layout.h"

#include <mutex>
#include <thread>

#include "media_gate.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace bx {

SilenceResult silence_audio_track(const std::string& path, int audio_ordinal, std::chrono::milliseconds wait,
                                  std::string& error) {
  std::unique_lock<std::recursive_timed_mutex> gate(media_lock(), std::defer_lock);
  if (!gate.try_lock_for(wait)) {
    error = "another media job is running";
    return SilenceResult::busy;
  }
  AVFormatContext* input = nullptr;
  AVDictionary* options = nullptr;
  av_dict_set(&options, "ignore_editlist", "1", 0);  // every sample of the track, trimmed ones included
  const int opened = avformat_open_input(&input, path.c_str(), nullptr, &options);
  av_dict_free(&options);
  if (opened < 0) {
    error = "the file could not be opened";
    return SilenceResult::failed;
  }
  std::vector<SilencePacket> packets;
  std::vector<uint8_t> frame;
  int target = -1;
  {
    int ordinal = 0;
    for (unsigned i = 0; i < input->nb_streams; ++i) {
      const AVCodecParameters* par = input->streams[i]->codecpar;
      if (par->codec_type == AVMEDIA_TYPE_AUDIO && ordinal++ == audio_ordinal && par->codec_id == AV_CODEC_ID_AAC &&
          silent_aac_frame(par->ch_layout.nb_channels, frame)) {
        target = static_cast<int>(i);
      } else {
        input->streams[i]->discard = AVDISCARD_ALL;
      }
    }
  }
  bool indexed = target >= 0;
  int ended = AVERROR_EOF;
  AVPacket* packet = indexed ? av_packet_alloc() : nullptr;
  if (packet) {
    while ((ended = av_read_frame(input, packet)) >= 0) {
      if (packet->stream_index == target && packet->size > 0) {
        if (packet->pos < 0) indexed = false;
        else
          packets.push_back(SilencePacket{packet->pos, static_cast<uint32_t>(packet->size),
                                          {packet->data, packet->data + std::min(packet->size, 16)}});
      }
      av_packet_unref(packet);
    }
    av_packet_free(&packet);
  }
  avformat_close_input(&input);
  if (!indexed || packets.empty()) {
    error = "there is no AAC track to silence";
    return SilenceResult::failed;
  }
  const SilenceResult written = overwrite_packets(path, packets, frame, error);
  if (written == SilenceResult::done && ended != AVERROR_EOF) {
    error = "the file could not be read to its end";
    return SilenceResult::failed;
  }
  return written;
}

bool silence_backup_track(const std::string& file, int track, std::chrono::milliseconds wait) {
  std::string error;
  const SilenceResult result = silence_audio_track(file, track, wait, error);
  if (result == SilenceResult::failed) {
    BX_LOG_WARN("the backup track of %s may still hold a removed or muted program's sound: %s", file.c_str(),
                error.c_str());
  }
  return result != SilenceResult::busy;
}

void silence_backup_finally(const std::string& file, int track) {
  constexpr std::chrono::seconds kDeadline{10};
  const auto until = std::chrono::steady_clock::now() + kDeadline;
  while (!silence_backup_track(file, track, kDeadline)) {
    if (std::chrono::steady_clock::now() >= until) {
      BX_LOG_WARN("the backup track of %s may still hold a removed or muted program's sound: it stayed in use",
                  file.c_str());
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

bool silence_recovered_backup(const std::string& file) {
  AudioLayout layout;
  if (!read_pending_audio_layout(file, layout)) return true;
  for (size_t i = 0; i < layout.tracks.size(); ++i) {
    if (layout.tracks[i].sources == std::vector<std::string>{"spare"})
      return silence_backup_track(file, static_cast<int>(i), std::chrono::milliseconds(200));
  }
  return true;
}

}  // namespace bx
