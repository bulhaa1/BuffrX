#include "ring_output.h"

#include <obs.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../shared/files.h"
#include "../shared/log.h"
#include "child_process.h"
#include "process_tuning.h"
#include "audio_leak.h"
#include "library.h"
#include "media.h"
#include "packet_hash.h"
#include "ring_disk.h"
#include "ring_publish.h"
#include "ring_save.h"
#include "save_muxer.h"
#include "ring_spill.h"
#include "ring_store.h"
#include "runtime_layout.h"
#include "timeline_retention.h"

namespace bx {

namespace {

constexpr int kMaxTracks = kMaxAudioTracks;
static_assert(kMaxAudioTracks <= MAX_AUDIO_MIXES && kMaxAudioTracks <= MAX_OUTPUT_AUDIO_ENCODERS,
              "libobs was built with fewer audio tracks than BuffrX offers");

// What obs-ffmpeg-mux.exe reads from its stdin ahead of every packet (plugins/obs-ffmpeg/ffmpeg-mux/ffmpeg-mux.h): the same layout,
// field for field, so the same muxer process writes the file and a clip is the one OBS's replay buffer would have written.
enum PacketType : int32_t { kPacketVideo = 0, kPacketAudio = 1 };
struct PacketInfo {
  int64_t pts;
  int64_t dts;
  uint32_t size;
  uint32_t index;
  PacketType type;
  bool keyframe;
};

// FFmpeg's enum values, spelled here so this file needs no FFmpeg header: they are what the muxer process takes on its command line.
enum : int { kPriBt709 = 1, kPriUnspec = 2, kPriSmpte170m = 6, kPriBt2020 = 9 };
enum : int { kTrcBt709 = 1, kTrcUnspec = 2, kTrcSmpte170m = 6, kTrcSrgb = 13, kTrcPq = 16, kTrcHlg = 18 };
enum : int { kSpcBt709 = 1, kSpcUnspec = 2, kSpcSmpte170m = 6, kSpcBt2020 = 9 };
enum : int { kRangeMpeg = 1, kRangeJpeg = 2 };
enum : int { kChromaUnspec = 0, kChromaLeft = 1, kChromaCenter = 2, kChromaTopLeft = 3 };

// libobs's encoder_packet as the ring's store holds it (ring_store.h): the encoder's buffer is shared, not copied.
struct ObsPacketOps {
  using Packet = encoder_packet;
  static Packet add_ref(const Packet& packet) {
    encoder_packet copy;
    obs_encoder_packet_ref(&copy, const_cast<encoder_packet*>(&packet));
    return copy;
  }
  static void release(Packet& packet) { obs_encoder_packet_release(&packet); }
  static PacketFields fields(const Packet& packet) {
    PacketFields fields;
    fields.pts = packet.pts;
    fields.dts = packet.dts;
    fields.dts_usec = packet.dts_usec;
    fields.sys_dts_usec = packet.sys_dts_usec;
    fields.timebase_num = packet.timebase_num;
    fields.timebase_den = packet.timebase_den;
    fields.track = static_cast<uint32_t>(packet.track_idx);
    fields.video = packet.type == OBS_ENCODER_VIDEO;
    fields.keyframe = packet.keyframe;
    fields.data = packet.data;
    fields.size = static_cast<uint32_t>(packet.size);
    return fields;
  }
};
using Store = ReplayStore<ObsPacketOps>;

// Everything a save needs to know about the encoders that made one epoch's packets, copied when the epoch's first picture arrives (the encoder is
// certainly running then). A save used to ask the live encoders when it wrote, which is wrong after an encoder swap (the old encoder is gone) and
// was fragile before it (a stopped audio encoder gives no header). For an epoch that is the only one, the values are what the live encoder gave.
struct AudioEpoch {
  std::string name;
  std::vector<uint8_t> extra;
  int bitrate = 0;
  int sample_rate = 0;
  int frame_size = 0;
  int priming = 0;
  int channels = 0;
};
struct EpochInfo {
  uint16_t id = 0;
  bool ok = false;
  std::string codec;
  std::string audio_codec;
  std::vector<uint8_t> video_extra;
  int bitrate = 0, codec_tag = 0, width = 0, height = 0;
  int pri = 0, trc = 0, spc = 0, range = 0, chroma = 0, max_luminance = 0;
  int fps_num = 0, fps_den = 1;  // the picture rate the packets' time base counts in: the canvas rate times the encoder's divisor
  std::vector<AudioEpoch> audio;
};

struct Ring {
  obs_output_t* output = nullptr;
  Store store;
  std::atomic<int64_t> save_ts{0};
  // The length the save was asked for (0: the whole ring). Taken by the muxer's thread so the clip is written once, at length.
  std::atomic<int> save_seconds{0};
  // How long ago the next asked save was pressed (0: now): the clip ends there.
  std::atomic<int> save_late_ms{0};
  // Optional track map for the next asked save, under save_mutex.
  std::vector<int> save_audio_map;
  // The backup copy standing in for track 1 (audio_leak.h). `save_*` is what was asked, in system time; the others
  // are the running save's, on the ring's clock, owned by its muxer thread.
  int save_spare_track = -1;
  std::vector<SpareSpan> save_spare_spans;
  int spare_track = -1;
  std::vector<SpareSpan> spare_spans;
  bool splicing = false;
  int64_t splice_dts = INT64_MIN;
  // Source track -> output index for the save in progress, or empty for every track as is.
  std::vector<int> track_out;
  std::atomic<bool> active{false};
  std::atomic<bool> capturing{false};
  std::atomic<bool> stopping{false};
  std::atomic<bool> muxing{false};
  int64_t stop_ts = 0;
  std::thread mux_thread;
  std::mutex path_mutex;
  std::mutex teardown_mutex;  // one teardown at a time: the save's thread and the packet thread can both reach it
  std::mutex save_mutex;      // one save start at a time: the packet thread and a "save now" ask can both reach it
  std::string path;  // the last save
  // The names this ring has handed out, lower case (Windows compares them that way), and when. A save publishes its
  // staged file by a rename that never replaces (ring_publish.h), so the name is the save's own from the first byte, and
  // once the save ends the host files the clip into its game's folder, which frees the root name while a trim can still
  // be reading the file it moved. A name therefore stays claimed for a while after it was used. Old claims are dropped,
  // so the set cannot grow for a session.
  std::map<std::string, int64_t> claimed_paths;
  // The last save's verdict, written before the `saved` signal: the signal says a save ended, not that it worked.
  std::mutex result_mutex;
  SaveOutcome last_result;
  std::atomic<uint64_t> save_seq{0};
  std::unique_ptr<MuxPipe> pipe;
  std::atomic<int> last_skipped{0};  // packets the last save left out because the disk part could not be read

  // Encoder swaps (plan 008). `keep_store` is set by the host just before it stops the output for a swap: the stop then leaves the footage, the
  // disk part and the spill thread alone, and the next start continues them as a new epoch. It is cleared by the start, or by the host when the
  // swap is given up, so that a later ordinary stop tears everything down as it always did.
  std::atomic<bool> keep_store{false};
  std::atomic<int64_t> keep_until_ms{0};  // the flag is good for this long only: a stop nobody restarts must not resume stale footage much later
  // libobs force-stops an output itself when its encoder fails, so `stopping` does not say who asked: the host says so before each of its own
  // stops. A stop nobody asked for is a dead encoder, and it leaves the footage (`fault_kept`) until the host has saved it (swap_cancel).
  std::atomic<bool> stop_asked{false};
  std::atomic<bool> fault_kept{false};
  std::atomic<bool> encoder_failed{false};  // the last start failed because the encoders would not initialize
  std::mutex epoch_mutex;
  std::vector<EpochInfo> epochs;  // every epoch since the ring started (a few hundred bytes each)
  uint16_t epoch_id = 0;          // the current one
  std::atomic<bool> epoch_pending{true};  // the next picture must capture the epoch's header
  std::atomic<int> epoch_swaps{0};
  std::atomic<int64_t> last_swap_gap_us{0};
  std::atomic<int64_t> last_swap_shift_us{0};

  // A probe of the Timeline dedupe spike (docs/review-timeline-mux-2026-11-02.md), off unless BUFFRX_RING_KEYLOG=<file> is set: one line a packet with the
  // hash packet_hash.h computes, so a Timeline chunk's packets can be matched to the ring's. Not used by the product.
  FILE* keylog = nullptr;
  HashCodec keylog_codec = HashCodec::other;

  // The disk tier (ring_spill.h). Asked for by the output's settings; made by the spill thread, so the buffer starts without waiting for the
  // reservation. `file` is made when the ring starts and opened by the spill thread; the three blocks are the writer's and the reader's.
  std::string spill_path;
  int64_t spill_bytes = 0;
  int64_t ram_limit = 0;
  std::unique_ptr<RingFile> file;
  uint8_t* blocks[3] = {nullptr, nullptr, nullptr};
  std::atomic<int> spill_state{0};  // 0 not (yet) on, 1 on, 2 asked for and unavailable
  std::mutex problem_mutex;
  std::string spill_problem;  // why, for the log and the notice
  std::thread spill_thread;
  std::mutex spill_mutex;
  std::condition_variable spill_cv;
  std::atomic<bool> spill_run{false};
};

// How long a dead encoder's footage waits for the host to save it. The host lets go of it sooner.
constexpr int64_t kFaultKeepMs = 60000;

// A swap asked the ring to keep its footage and the moment has not passed.
bool keeping(const Ring& ring) { return ring.keep_store.load() && static_cast<int64_t>(uptime_ms()) <= ring.keep_until_ms.load(); }

void join_mux(Ring& ring) {
  if (ring.mux_thread.joinable()) ring.mux_thread.join();
}

// The spill thread: reserves the file, then writes what is due. Low priority in every sense (CPU, I/O, memory): a game's own loading comes
// first, and a write that waits only leaves the footage in RAM a little longer.
void spill_main(Ring* ring) {
  buffrx::set_thread_background(true);
  std::string error;
  bool ready = ring->file != nullptr;
  for (uint8_t*& block : ring->blocks) {
    block = alloc_aligned_block();
    ready = ready && block != nullptr;
  }
  if (!ready) error = "the staging memory could not be had";
  if (ready && !ring->file->open(ring->spill_path, ring->spill_bytes, error)) ready = false;
  if (!ready) {
    {
      std::lock_guard<std::mutex> lock(ring->problem_mutex);
      ring->spill_problem = error;
    }
    ring->spill_state = 2;
    // A tier that never worked must not keep its reservation: the three 8 MB blocks (24 MiB) were
    // held for the whole buffer session, and a half-opened file held its handle.
    for (uint8_t*& block : ring->blocks) {
      free_aligned_block(block);
      block = nullptr;
    }
    // stop_spill may cancel this object concurrently. Keep its lifetime stable until
    // that thread has joined; the failed tier still gives back its file handle now.
    if (ring->file) ring->file->close();
    BX_LOG_WARN("the replay ring has no disk part (%s); it holds the footage in memory only", error.c_str());
    return;
  }
  if (ring->spill_run) {
    Store::DiskSetup setup;
    setup.io = ring->file.get();
    setup.file_bytes = ring->file->size();
    setup.ram_limit_bytes = ring->ram_limit;
    setup.block = ring->blocks[0];
    setup.window_a = ring->blocks[1];
    setup.window_b = ring->blocks[2];
    ring->store.enable_disk(setup);
    ring->spill_state = 1;
    BX_LOG_INFO("the replay ring keeps %lld MB in memory and the rest in a %lld MB file: %s", static_cast<long long>(ring->ram_limit / (1024 * 1024)),
                static_cast<long long>(ring->file->size() / (1024 * 1024)), ring->spill_path.c_str());
  }
  std::unique_lock<std::mutex> lock(ring->spill_mutex);
  while (ring->spill_run) {
    lock.unlock();
    const bool worked = ring->store.spill_due() && ring->store.spill_step();
    lock.lock();
    if (!ring->spill_run) break;
    // Nothing due: sleep until the packet thread says so. Due but the disk has no room or refused: look again soon.
    if (!worked) ring->spill_cv.wait_for(lock, std::chrono::milliseconds(ring->store.spill_due() ? 100 : 500));
  }
}

void stop_spill(Ring& ring) {
  if (!ring.spill_thread.joinable()) return;
  ring.spill_run = false;
  if (ring.file) ring.file->cancel();  // a disk that stopped answering must not hold up a rebuild
  ring.spill_cv.notify_all();
  ring.spill_thread.join();
}

// The ring's contents and its disk part go; the file is removed by Windows when its handle closes. No save may be running. The save's
// thread and the packet thread can both reach this (the save finished as the ring was deactivated), so the second one finds nothing left
// to do rather than racing the first.
void teardown(Ring& ring) {
  std::lock_guard<std::mutex> lock(ring.teardown_mutex);
  if (ring.keylog) {
    std::fclose(ring.keylog);
    ring.keylog = nullptr;
  }
  stop_spill(ring);
  ring.store.reset();  // before the blocks and the file: the store's writer and reader point at them
  ring.file.reset();
  for (uint8_t*& block : ring.blocks) {
    free_aligned_block(block);
    block = nullptr;
  }
  ring.spill_state = 0;
  ring.save_ts = 0;
  {
    std::lock_guard<std::mutex> epochs(ring.epoch_mutex);
    ring.epochs.clear();
    ring.epoch_id = 0;
    ring.epoch_pending = true;
  }
  ring.epoch_swaps = 0;
}

int chroma_location(video_format format, int spc) {
  switch (format) {
    case VIDEO_FORMAT_NV12:
    case VIDEO_FORMAT_I420:
    case VIDEO_FORMAT_I010:
    case VIDEO_FORMAT_P010:
      return spc == kSpcBt2020 ? kChromaTopLeft : kChromaLeft;  // 4:2:0
    case VIDEO_FORMAT_I422:
    case VIDEO_FORMAT_I210:
    case VIDEO_FORMAT_YUY2:
    case VIDEO_FORMAT_UYVY:
    case VIDEO_FORMAT_YVYU:
      return kChromaLeft;  // 4:2:2
    case VIDEO_FORMAT_I444:
    case VIDEO_FORMAT_I412:
    case VIDEO_FORMAT_YA2L:
      return kChromaCenter;  // 4:4:4
    default:
      return kChromaUnspec;
  }
}

// Reads the live encoders into an epoch record: the same values the muxer's command line took from them at save time, now taken once when the
// epoch begins. Packet thread, on the epoch's first picture.
void capture_video_params(EpochInfo& epoch, Ring& ring, obs_encoder_t* encoder) {
  obs_data_t* settings = obs_encoder_get_settings(encoder);
  const int bitrate = static_cast<int>(obs_data_get_int(settings, "bitrate"));
  int codec_tag = static_cast<int>(obs_data_get_int(settings, "codec_type"));
  obs_data_release(settings);
  // The muxer takes the four characters in the other byte order.
  codec_tag = ((codec_tag >> 24) & 0x000000FF) | ((codec_tag << 8) & 0x00FF0000) | ((codec_tag >> 8) & 0x0000FF00) |
              static_cast<int>((static_cast<uint32_t>(codec_tag) << 24) & 0xFF000000u);

  const video_output_info* info = video_output_get_info(obs_get_video());
  int pri = kPriUnspec, trc = kTrcUnspec, spc = kSpcUnspec;
  switch (info->colorspace) {
    case VIDEO_CS_601:
      pri = kPriSmpte170m;
      trc = kTrcSmpte170m;
      spc = kSpcSmpte170m;
      break;
    case VIDEO_CS_DEFAULT:
    case VIDEO_CS_709:
      pri = kPriBt709;
      trc = kTrcBt709;
      spc = kSpcBt709;
      break;
    case VIDEO_CS_SRGB:
      pri = kPriBt709;
      trc = kTrcSrgb;
      spc = kSpcBt709;
      break;
    case VIDEO_CS_2100_PQ:
      pri = kPriBt2020;
      trc = kTrcPq;
      spc = kSpcBt2020;
      break;
    case VIDEO_CS_2100_HLG:
      pri = kPriBt2020;
      trc = kTrcHlg;
      spc = kSpcBt2020;
      break;
  }
  const int range = info->range == VIDEO_RANGE_FULL ? kRangeJpeg : kRangeMpeg;
  const int max_luminance = trc == kTrcPq ? static_cast<int>(obs_get_video_hdr_nominal_peak_level()) : (trc == kTrcHlg ? 1000 : 0);

  epoch.codec = obs_encoder_get_codec(encoder) ? obs_encoder_get_codec(encoder) : "";
  epoch.bitrate = bitrate;
  epoch.width = static_cast<int>(obs_output_get_width(ring.output));
  epoch.height = static_cast<int>(obs_output_get_height(ring.output));
  epoch.pri = pri;
  epoch.trc = trc;
  epoch.spc = spc;
  epoch.range = range;
  epoch.chroma = chroma_location(info->format, spc);
  epoch.max_luminance = max_luminance;
  // The packets count in the encoder's own time base: one tick a picture it keeps, so a divisor widens the tick.
  epoch.fps_num = static_cast<int>(info->fps_num);
  epoch.fps_den = static_cast<int>(info->fps_den) * static_cast<int>(std::max<uint32_t>(1, obs_encoder_get_frame_rate_divisor(encoder)));
  epoch.codec_tag = codec_tag;
  uint8_t* data = nullptr;
  size_t size = 0;
  if (obs_encoder_get_extra_data(encoder, &data, &size) && data && size) epoch.video_extra.assign(data, data + size);
}

void capture_audio_params(EpochInfo& epoch, Ring& ring) {
  for (int track = 0; track < kMaxTracks; ++track) {
    obs_encoder_t* encoder = obs_output_get_audio_encoder(ring.output, static_cast<size_t>(track));
    if (!encoder) break;
    AudioEpoch audio;
    obs_data_t* settings = obs_encoder_get_settings(encoder);
    audio.bitrate = static_cast<int>(obs_data_get_int(settings, "bitrate"));
    obs_data_release(settings);
    audio.name = obs_encoder_get_name(encoder) ? obs_encoder_get_name(encoder) : "";
    audio.sample_rate = static_cast<int>(obs_encoder_get_sample_rate(encoder));
    audio.frame_size = static_cast<int>(obs_encoder_get_frame_size(encoder));
    audio.priming = static_cast<int>(obs_encoder_get_priming_samples(encoder));
    audio.channels = static_cast<int>(audio_output_get_channels(obs_get_audio()));
    uint8_t* data = nullptr;
    size_t size = 0;
    if (obs_encoder_get_extra_data(encoder, &data, &size) && data && size) audio.extra.assign(data, data + size);
    if (track == 0) epoch.audio_codec = obs_encoder_get_codec(encoder) ? obs_encoder_get_codec(encoder) : "";
    epoch.audio.push_back(std::move(audio));
  }
}

// The epoch the ring is in, recorded when its first picture arrives. Packet thread.
void begin_epoch_record(Ring& ring) {
  obs_encoder_t* video = obs_output_get_video_encoder(ring.output);
  EpochInfo epoch;
  {
    std::lock_guard<std::mutex> lock(ring.epoch_mutex);
    epoch.id = ring.epoch_id;
  }
  if (video) capture_video_params(epoch, ring, video);
  capture_audio_params(epoch, ring);
  epoch.ok = video != nullptr;
  std::lock_guard<std::mutex> lock(ring.epoch_mutex);
  ring.epochs.push_back(std::move(epoch));
}

bool find_epoch(Ring& ring, uint16_t id, EpochInfo& out) {
  std::lock_guard<std::mutex> lock(ring.epoch_mutex);
  for (const EpochInfo& epoch : ring.epochs) {
    if (epoch.id == id) {
      out = epoch;
      return true;
    }
  }
  return false;
}

// What an epoch began with, in the log: whether its header equals the one before (a join of parts wants it so), and how the clock joined.
void log_epoch_start(Ring& ring, const encoder_packet& packet) {
  EpochInfo now, before;
  uint16_t id = 0;
  {
    std::lock_guard<std::mutex> lock(ring.epoch_mutex);
    id = ring.epoch_id;
  }
  if (!find_epoch(ring, id, now)) return;
  if (id == 0) {
    BX_LOG_NOTE("ring epoch 0: %s %dx%d, time base %d/%d, header %zu bytes, first dts %lld us", now.codec.c_str(), now.width, now.height, now.fps_den, now.fps_num,
                now.video_extra.size(), static_cast<long long>(packet.dts_usec));
    return;
  }
  const bool had = find_epoch(ring, static_cast<uint16_t>(id - 1), before);
  const Store::EpochJoin join = ring.store.last_epoch_join();
  ring.last_swap_gap_us = join.gap_us;
  ring.last_swap_shift_us = join.shift_us;
  BX_LOG_NOTE("ring epoch %u: %s %dx%d, time base %d/%d, header %zu bytes (%s the one before), first dts %lld us, last dts before %lld us, clock shift %lld us, swap gap %lld us",
              static_cast<unsigned>(id), now.codec.c_str(), now.width, now.height, now.fps_den, now.fps_num, now.video_extra.size(),
              had && before.video_extra == now.video_extra ? "same as" : "differs from", static_cast<long long>(join.first_dts_us),
              static_cast<long long>(join.prev_last_dts_us), static_cast<long long>(join.shift_us), static_cast<long long>(join.gap_us));
}

void add_video_params(std::vector<std::string>& args, const EpochInfo& epoch) {
  args.push_back(epoch.codec);
  args.push_back(std::to_string(epoch.bitrate));
  args.push_back(std::to_string(epoch.width));
  args.push_back(std::to_string(epoch.height));
  args.push_back(std::to_string(epoch.pri));
  args.push_back(std::to_string(epoch.trc));
  args.push_back(std::to_string(epoch.spc));
  args.push_back(std::to_string(epoch.range));
  args.push_back(std::to_string(epoch.chroma));
  args.push_back(std::to_string(epoch.max_luminance));
  args.push_back(std::to_string(epoch.fps_num));
  args.push_back(std::to_string(epoch.fps_den));
  args.push_back(std::to_string(epoch.codec_tag));
}

void add_audio_params(std::vector<std::string>& args, const AudioEpoch& audio) {
  args.push_back(audio.name);
  args.push_back(std::to_string(audio.bitrate));
  args.push_back(std::to_string(audio.sample_rate));
  args.push_back(std::to_string(audio.frame_size));
  args.push_back(std::to_string(audio.priming));
  args.push_back(std::to_string(audio.channels));
}

EpochInfo mapped_epoch(const EpochInfo& epoch, const std::vector<int>& track_out) {
  if (track_out.empty()) return epoch;
  EpochInfo mapped = epoch;
  int count = 0;
  for (int out : track_out) count = std::max(count, out + 1);
  mapped.audio.assign(static_cast<size_t>(count), AudioEpoch{});
  for (size_t source = 0; source < track_out.size() && source < epoch.audio.size(); ++source) {
    const int out = track_out[source];
    if (out >= 0 && out < count) mapped.audio[static_cast<size_t>(out)] = epoch.audio[source];
  }
  return mapped;
}

// Bounds on one muxer save: a stalled disk or hung muxer process must not block every later clip save for good.
constexpr unsigned kMuxWriteTimeoutMs = 15000;
constexpr unsigned kMuxFinishTimeoutMs = 30000;

// The muxer process for one save: its command line is what OBS's own muxer builds (path, which streams, the codec parameters, the
// muxer settings), and the packets follow on its stdin. The codec parameters are the epoch's own (see EpochInfo). `packets`
// is at least how many will follow: the clip's index is given room for that many.
std::unique_ptr<MuxPipe> start_muxer(Ring& ring, const std::string& path, const EpochInfo& mapped, size_t packets) {
  char* exe = os_get_executable_path_ptr(kMuxerName);
  if (!exe) return nullptr;
  std::vector<std::string> args;
  args.emplace_back(exe);
  bfree(exe);
  args.push_back(path);
  args.push_back(mapped.ok ? "1" : "0");
  args.push_back(std::to_string(static_cast<int>(mapped.audio.size())));
  if (mapped.ok) add_video_params(args, mapped);
  if (!mapped.audio.empty()) {
    args.push_back(mapped.audio_codec);
    for (const AudioEpoch& audio : mapped.audio) add_audio_params(args, audio);
  }
  args.emplace_back("");  // the stream key: none for a file
  obs_data_t* settings = obs_output_get_settings(ring.output);
  const char* container = obs_data_get_string(settings, "extension");
  const char* muxer_settings = obs_data_get_string(settings, "muxer_settings");
  const std::string resolved = save_muxer_settings(container ? container : "", muxer_settings ? muxer_settings : "", packets);
  args.push_back(resolved);
  obs_data_release(settings);
  return MuxPipe::start(args);
}

bool write_packet_index(Ring& ring, const PacketFields& packet, uint32_t index) {
  PacketInfo info{};
  info.pts = packet.pts;
  info.dts = packet.dts;
  info.size = packet.size;
  info.index = index;
  info.type = packet.video ? kPacketVideo : kPacketAudio;
  info.keyframe = packet.keyframe;
  if (!ring.pipe->write(&info, sizeof(info), kMuxWriteTimeoutMs)) return false;
  if (!ring.pipe->write(packet.data, packet.size, kMuxWriteTimeoutMs)) return false;
  return true;
}

// Every writer of a save calls this before its first packet: which source tracks are written, and whether the
// backup copy stands in for track 1 over some stretches.
void set_audio_tracks(Ring& ring, const std::vector<int>& audio_map, const EpochInfo& epoch) {
  ring.track_out = audio_map.empty() ? std::vector<int>() : audio_track_remap(audio_map, epoch.audio.size());
  // Both tracks share one output header, so they must decode the same way.
  ring.splicing = !audio_map.empty() && !ring.spare_spans.empty() && ring.spare_track > 0 &&
                  static_cast<size_t>(ring.spare_track) < epoch.audio.size() &&
                  epoch.audio[static_cast<size_t>(ring.spare_track)].extra == epoch.audio.front().extra;
  ring.splice_dts = INT64_MIN;
  if (ring.splicing)
    BX_LOG_NOTE("the backup audio stands in over %zu stretches of this save", ring.spare_spans.size());
  else if (!ring.spare_spans.empty())
    BX_LOG_WARN("the backup audio could not stand in: track 1 is written as recorded");
}

bool write_packet(Ring& ring, const PacketFields& packet) {
  uint32_t index = packet.track;
  if (!packet.video && ring.splicing && (packet.track == 0 || packet.track == static_cast<uint32_t>(ring.spare_track))) {
    // Track 1 comes from one of the two by the moment, and never steps back where they change over.
    const bool from_spare = packet.track != 0;
    if (in_spare_spans(ring.spare_spans, packet.ring_us) != from_spare || packet.dts <= ring.splice_dts) return true;
    ring.splice_dts = packet.dts;
    return write_packet_index(ring, packet, 0);
  }
  if (!packet.video && !ring.track_out.empty()) {
    const int mapped = packet.track < ring.track_out.size() ? ring.track_out[packet.track] : -1;
    if (mapped < 0) return true;
    index = static_cast<uint32_t>(mapped);
  }
  return write_packet_index(ring, packet, index);
}

bool write_headers(Ring& ring, const EpochInfo& epoch) {
  if (!epoch.ok || epoch.video_extra.empty()) return false;
  PacketFields header;
  header.video = true;
  header.data = epoch.video_extra.data();
  header.size = static_cast<uint32_t>(epoch.video_extra.size());
  if (!write_packet(ring, header)) return false;
  for (size_t track = 0; track < epoch.audio.size(); ++track) {
    const AudioEpoch& audio = epoch.audio[track];
    if (audio.extra.empty()) return false;
    PacketFields audio_header;
    audio_header.video = false;
    audio_header.track = static_cast<uint32_t>(track);
    audio_header.data = audio.extra.data();
    audio_header.size = static_cast<uint32_t>(audio.extra.size());
    if (!write_packet_index(ring, audio_header, audio_header.track)) return false;
  }
  return true;
}

// The details of one save's name, taken on the packet thread when the save is asked for. Strings only: naming the file
// is a file system question (the folder, the names already there), and it runs on the save's own thread.
struct SaveName {
  std::string directory;  // the folder the clip goes in, Windows separators
  std::string stem;       // the configured name without its extension
  std::string suffix;     // the generated extension, with its dot
  uint64_t id = 0;        // this save's number, so its parts and its verdict cannot be taken for another save's
};

// Creates a file exclusively (CREATE_NEW): a name another writer already made refuses, and what this returns owns is the
// save's own. A save only ever creates its staging name (this save's process and number, ring_publish.h), so nothing
// another writer made is opened and the empty file a save that wrote nothing leaves behind is its own to remove.
bool create_exclusive(const std::string& path) {
  FILE* file = std::fopen(path.c_str(), "wbx");
  if (!file) return false;
  std::fclose(file);
  return true;
}

// A handed-out name stays claimed for this long after its save. The host files the clip into its game's folder as soon
// as the save ends, which frees the root name while a trim can still be reading the file it moved.
constexpr int64_t kClaimHoldMs = 120000;

// This save's tag in a staged name: its process and its own number, so no other save - in this process or another, before
// or after a restart - is writing the file this save writes.
std::string owner_tag(uint64_t save_id) {
  return std::to_string(static_cast<unsigned long>(process_id())) + "-" + std::to_string(save_id);
}

// The staged name for one attempt: the folder the person chose, cleaned and counted by the one function that hands out
// every clip's name (reserve_output_path), with the marker the library's listing drops (ring_publish.h) and this save's
// tag. libobs splits its paths on '/', so the separator is made one here.
std::string staged_name_for(const SaveName& name, int attempt) {
  std::string staged =
      reserve_output_path(name.directory, ring_staging_stem(name.stem, owner_tag(name.id), attempt), name.suffix);
  return forward_slashes(staged);
}

// The staging file this save writes and later publishes, created in the destination folder under a name of its own: the
// muxer or the join opens a file nothing else can have written, and a half-made clip is never listed. Empty when the
// folder cannot be written or every staged name was taken.
std::string stage_output(const SaveName& name) {
  for (int attempt = 0; attempt < kStageNameAttempts; ++attempt) {
    const std::string staged = staged_name_for(name, attempt);
    if (!staged.empty() && create_exclusive(staged)) return staged;
  }
  return std::string();
}

// Brings a finished packet part into the destination folder under this save's staging name (ring_publish.h). The move
// may cross a volume and never replaces, so a name that is somehow taken refuses and the next is tried; the part stays
// where it is on every refusal.
std::string stage_part(const std::string& part, const SaveName& name) {
  return ring_stage(
      part, [&name](int attempt) { return staged_name_for(name, attempt); },
      [](const std::string& from, const std::string& to) {
        return fs::move_file(from, to, fs::Move::anywhere);
      });
}

// True when the file holds at least one byte: footage, whatever the writer's verdict. A save that wrote nothing leaves an
// empty file, and an empty file is not a clip.
bool file_has_bytes(const std::string& path) {
  fs::Info info;
  return fs::info(path, info) && info.size != 0;
}

// Removes an empty file at a name this save created, when nothing wrote to it: a failed save leaves no 0-byte clip beside
// the clips. Only a name this save made is ever passed here, and a file with bytes in it is footage and stays.
void remove_empty_staged(const std::string& path) {
  if (!file_has_bytes(path)) fs::remove_file(path);
}

// Publishes this save's staged file under the configured name, at the first name no other file holds, and keeps that name
// as this ring's own for a while. Runs on the save's thread: every attempt asks the file system a question, and nothing
// about a save may ask the packet thread that. Empty when every name was refused; the staged file is untouched then.
std::string publish_staged_output(Ring& ring, const std::string& staged, const SaveName& name) {
  const int64_t now = static_cast<int64_t>(uptime_ms());
  for (auto it = ring.claimed_paths.begin(); it != ring.claimed_paths.end();) {
    if (now - it->second > kClaimHoldMs) it = ring.claimed_paths.erase(it);
    else ++it;
  }
  int wait_budget_ms = 3100;  // for the whole save, however many names are tried
  const std::string published = ring_publish(
      staged, name.directory, name.stem, name.suffix,
      [](const std::string& directory, const std::string& stem, const std::string& suffix) {
        return forward_slashes(reserve_output_path(directory, stem, suffix));  // libobs splits its paths on '/'
      },
      [&wait_budget_ms](const std::string& from, const std::string& to) {
        // MOVEFILE_REPLACE_EXISTING is never given: a file another writer put at the name keeps every byte it has.
        return rename_when_free(
            [&] { return fs::move_file(from, to, fs::Move::keep) ? 0ul : fs::last_error(); },
            [](int ms) { sleep_ms(static_cast<unsigned>(ms)); }, wait_budget_ms);
      },
      [&ring](const std::string& key) { return ring.claimed_paths.count(key) != 0; });
  if (!published.empty()) ring.claimed_paths[ring_name_key(published)] = now;
  return published;
}

// What a save wrote at its staging name becomes the clip when the writer finished, or the footage stays where it is.
// Publishing is the only step that names a file for the person: a writer that failed never publishes, because a truncated
// file under a clip's name would sit in the library as a clip while the verdict says the save failed. A failed writer's
// bytes stay at the staging name (hidden from the listing, owned by this save) and the verdict's path names them, so the
// footage is not lost. A clip no name could be freed for also stays at its staging name, named, and is a failed save.
// True when a name was published.
bool publish_or_keep(Ring& ring, const std::string& staged, const SaveName& name, bool writer_ok, std::string& path) {
  const SaveSettlement settled = ring_settle(
      staged, writer_ok, [](const std::string& candidate) { return file_has_bytes(candidate); }, remove_empty_staged,
      [&ring, &name](const std::string& source) { return publish_staged_output(ring, source, name); });
  path = settled.path;
  if (settled.kept) {
    BX_LOG_WARN("the save did not finish; its bytes stay at %s and are not published", path.c_str());
  } else if (!settled.published && !path.empty()) {
    BX_LOG_ERROR("the clip could not be published under a free name; it stays at %s", path.c_str());
  }
  return settled.published;
}

struct PartsOutcome {
  bool failed = false;
  bool wrote = false;       // an output was produced: a packet part's muxer ran, or the join wrote the clip
  int muxer_exit = 0;       // the exit code of a part's muxer that failed, 0 when every part finished cleanly
  size_t skipped = 0;       // records the clip lacks: chunk files that were gone, an unreadable disk part, parts that could not be joined
  bool unreadable = false;  // the gap came from the ring's disk part
  bool partial = false;     // the clip is one of several parts (a refused join) or leaves footage out
  // Where the footage ended up: the published name; else the staging name (a writer that failed, or no name could be
  // freed); or a packet part left where it was. The verdict never loses sight of a clip that no name could be freed for,
  // and a failed writer's bytes stay at a name the listing drops. Empty when nothing was written.
  std::string path;
};

// One packet part of a save in parts, through the same muxer process a plain save uses. False when the muxer, a packet or
// the muxer's own exit code failed; `outcome.wrote` says a process was created and `outcome.muxer_exit` carries its
// verdict (0 clean).
bool write_packet_part(Ring& ring, Store::SaveJob& job, const std::vector<uint32_t>& entries, const std::string& path,
                       PartsOutcome& outcome, const EpochInfo& epoch, const std::vector<int>& audio_map) {
  set_audio_tracks(ring, audio_map, epoch);
  const EpochInfo mapped = mapped_epoch(epoch, ring.track_out);
  ring.pipe = start_muxer(ring, path, mapped, entries.size());
  if (!ring.pipe) {
    BX_LOG_WARN("the ring could not start its muxer process for %s", path.c_str());
    return false;
  }
  outcome.wrote = true;
  bool ok = write_headers(ring, mapped);
  if (ok) {
    const SaveReport report = ring.store.run_part(job, entries, [&](const PacketFields& packet) { return write_packet(ring, packet); });
    outcome.skipped += report.skipped;
    outcome.unreadable = outcome.unreadable || report.unreadable;
    ok = report.ok;
  }
  // Waits for the muxer to finish the file, with a hard ceiling so one stuck process cannot block later saves.
  // Its exit code is its verdict on the file: a disk that filled as the last fragment was written took every
  // packet and still left a file that is not a clip.
  outcome.muxer_exit = ring.pipe->finish(kMuxFinishTimeoutMs);
  const bool timed_out = ring.pipe->timed_out();
  ring.pipe.reset();
  if (timed_out) {
    BX_LOG_ERROR("the muxer timed out writing %s and was ended so later saves can continue", path.c_str());
    ok = false;
  } else if (outcome.muxer_exit != 0) {
    BX_LOG_WARN("the muxer ended with code %d writing %s", outcome.muxer_exit, path.c_str());
    ok = false;
  }
  return ok;
}

// A finished packet part of a refused join becomes its own clip. The part is first brought into the destination folder
// under this save's staging name (across a volume when it must; the parts live beside the ring's own file), and published
// from there by a rename that never replaces: a file another writer put at the name keeps its own bytes and the save takes
// the next name. A part that cannot be staged or published stays where it is, is named by `path`, and is logged.
bool publish_join_part(Ring& ring, const std::string& source, const SaveName& name, std::string& path) {
  const std::string staged = stage_part(source, name);
  if (staged.empty()) {
    BX_LOG_ERROR("a part of the ring's clip could not be staged beside the clips; it stays at %s", source.c_str());
    path = source;
    return false;
  }
  return publish_or_keep(ring, staged, name, true, path);  // the part's own writer finished: it is a valid clip
}

// A save when some of the ring's footage is in Timeline chunk files (ring_parts.h): the packets the ring still has go through the muxer in parts, each
// starting on a keyframe, and the parts and the chunk files are joined by stream copy. When the join is refused every
// finished packet part is published as its own clip (chunk files stay the Timeline's), the newest is the verdict, and parts
// that are not adjacent are never glued together. Everything is written at `staged`, this save's own name in the
// destination folder, and published only once the writer is done, so the name the person asked for never holds a
// half-made clip.
PartsOutcome save_in_parts(Ring& ring, Store::SaveJob& job, const SaveName& name, const std::string& staged, const EpochInfo& epoch,
                           const std::vector<int>& audio_map) {
  PartsOutcome outcome;
  outcome.path = staged;
  // What was written at the staging name becomes the clip when the writer finished. A writer that failed never publishes:
  // its bytes stay at the staging name for recovery, and the verdict's path names them. A name that could not be freed
  // is a failed save, whatever the writer did: the file never reached the name the person chose.
  bool settled = false;  // the staging file was decided: published, kept for a failed writer, or a refused name
  bool refused = false;  // the join was refused: every finished part was settled on its own (never deleted with bytes)
  const auto settle = [&](bool writer_ok) {
    settled = true;
    if (!publish_or_keep(ring, staged, name, writer_ok, outcome.path)) outcome.failed = true;
  };
  const auto publish_part = [&](const std::string& source, std::string& where) {
    return publish_join_part(ring, source, name, where);
  };
  // Every Timeline session this save may read a chunk file from is guarded for the whole read (timeline_retention.h):
  // retention skips it and an explicit erase is refused, until this save is finished with the files - however long a
  // slow join takes, where the ring's renewed dedupe lease could have expired. A guard that could not be taken means
  // a removal already owns that session: the save does not open its chunks at all, and saves what the ring still
  // holds, rather than reading a file another pass is deleting.
  std::vector<TimelineReadGuard> guards;
  for (const auto& entry : job.chunks) {
    const std::string& session = entry.second.session_id;
    if (session.empty()) continue;
    if (std::any_of(guards.begin(), guards.end(),
                    [&session](const TimelineReadGuard& guard) { return guard.session_id() == session; })) {
      continue;
    }
    TimelineReadGuard guard = TimelineReadGuard::take(session);
    if (!guard.active()) BX_LOG_WARN("a replay save leaves out the timeline chunks of %s: that session is being removed", session.c_str());
    guards.push_back(std::move(guard));
  }
  const auto guarded = [&guards](const std::string& session) {
    return std::any_of(guards.begin(), guards.end(),
                       [&session](const TimelineReadGuard& guard) { return guard.active() && guard.session_id() == session; });
  };
  const SavePlan plan = ring.store.plan_save(job, [&guarded](const ChunkRec& chunk) {
    // A chunk of a session a removal already owns is not read; a chunk with no session (a store used without the
    // host) is judged by its file alone, as it always was.
    if (!chunk.session_id.empty() && !guarded(chunk.session_id)) return false;
    return fs::exists(chunk.file);
  });
  std::vector<uint32_t> all(job.entries.size());
  for (uint32_t i = 0; i < all.size(); ++i) all[i] = i;
  if (!plan.valid) {
    BX_LOG_WARN("the ring's chunk records do not fit its chunk files; saving what the ring holds");
    const bool wrote = write_packet_part(ring, job, all, staged, outcome, epoch, audio_map);
    outcome.partial = outcome.skipped > 0 || outcome.unreadable;
    settle(wrote);
    return outcome;
  }
  outcome.skipped = plan.lost;
  if (plan.parts.empty()) {
    // A valid plan can hold no part: every picture the snapshot names was taken out of RAM for a chunk file that is gone
    // (erased, or being erased), and only sound is left. There is nothing to write and nothing to concatenate - the
    // empty plan has no front part - so no clip is made. The verdict is a failure with the records it lacked, and the
    // settlement removes this save's own empty staging file; no chunk file is opened and no part is left behind.
    outcome.skipped = job.entries.size();
    BX_LOG_ERROR("a replay save has nothing it can read: its %zu records were left out, so no clip was made", outcome.skipped);
    settle(false);
    return outcome;
  }
  if (plan.parts.size() == 1 && !plan.parts[0].file) {
    const bool wrote = write_packet_part(ring, job, plan.parts[0].entries, staged, outcome, epoch, audio_map);
    outcome.partial = outcome.skipped > 0 || outcome.unreadable;
    settle(wrote);
    return outcome;
  }
  // The temporary parts live beside the ring file (the hidden .buffrx folder), else beside the clip. The save's own id
  // is in their names, so a part left behind by a save that failed cannot be taken for this one's.
  std::string folder = ring.spill_path;
  const size_t folder_end = folder.find_last_of("/\\");
  folder = folder_end == std::string::npos ? std::string() : folder.substr(0, folder_end);
  if (folder.empty()) folder = staged.substr(0, staged.find_last_of('/')) + "/.buffrx";
  os_mkdirs(folder.c_str());
  const size_t dot = staged.find_last_of('.');
  const std::string extension = dot == std::string::npos ? std::string(".mp4") : staged.substr(dot);
  std::vector<std::string> files, temps(plan.parts.size());
  for (size_t i = 0; i < plan.parts.size() && !outcome.failed; ++i) {
    const SavePart& part = plan.parts[i];
    if (part.file) {
      for (const uint32_t id : part.chunks) files.push_back(job.chunks.at(id).file);
      continue;
    }
    temps[i] = folder + "/part-" + std::to_string(process_id()) + "-" + std::to_string(name.id) + "-" + std::to_string(i) + extension;
    if (!write_packet_part(ring, job, part.entries, temps[i], outcome, epoch, audio_map)) outcome.failed = true;
    files.push_back(temps[i]);
  }
  if (!outcome.failed) {
    // The cut is the keyframe at the ring's front; a little past it, so the seek lands on that keyframe and not the one before.
    const double start = plan.parts.front().file ? plan.parts.front().start_in_first + 0.01 : 0.0;
    std::string error;
    if (media_concat(files, staged, start, 1e9, error)) {
      // The join is the writer here: no muxer process wrote this clip, and the verdict below reads a produced file, not
      // a process having run.
      outcome.wrote = true;
      settle(true);
    } else {
      refused = true;
      BX_LOG_ERROR("the replay ring could not join its chunk files with its packets (%s)", error.c_str());
      std::vector<SaveJoinPart> join_parts(plan.parts.size());
      size_t in_temps = 0;
      for (size_t i = 0; i < plan.parts.size(); ++i) {
        if (plan.parts[i].file) {
          join_parts[i].chunk = true;  // a Timeline chunk file belongs to the Timeline: never moved, published or deleted
          continue;
        }
        join_parts[i].path = temps[i];
        join_parts[i].has_bytes = file_has_bytes(temps[i]);
        join_parts[i].records = plan.parts[i].entries.size();
        in_temps += join_parts[i].records;
      }
      const JoinSettlement joined = ring_settle_join(join_parts, publish_part, remove_empty_staged);
      outcome.partial = true;
      const size_t elsewhere = job.entries.size() > in_temps ? job.entries.size() - in_temps : 0;
      outcome.skipped = joined.skipped + elsewhere;
      if (joined.verdict >= 0) {
        const size_t newest = static_cast<size_t>(joined.verdict);
        outcome.path = joined.parts[newest].path;
        if (joined.parts[newest].published) {
          settled = true;
        } else {
          outcome.failed = true;
          BX_LOG_ERROR("the newest part of the ring's clip could not be published; it stays at %s", outcome.path.c_str());
        }
      } else {
        outcome.failed = true;
        outcome.path.clear();
      }
      for (size_t i = 0; i < joined.parts.size(); ++i) {
        if (static_cast<int>(i) == joined.verdict || join_parts[i].chunk) continue;
        if (joined.parts[i].published) {
          BX_LOG_ERROR("the replay could not be joined; its earlier footage is the separate clip %s",
                       joined.parts[i].path.c_str());
        }
      }
    }
  }
  // A save whose writer gave up keeps every part with bytes in it: those bytes are the only copy of that footage until
  // a save is asked again, and a part beside the ring's file (the hidden .buffrx folder, under this save's own name) is
  // recoverable where a deleted file is not. A save that reached its staging file deletes its parts, whose bytes the
  // staging file now holds, and an empty part is never a clip and is removed. A refused join settled every part on its
  // own: published parts have moved and kept parts stay where they are, so its cleanup deletes nothing here.
  std::string newest_kept;
  if (!refused) {
    for (const std::string& temp : temps) {
      if (temp.empty()) continue;
      if (!outcome.failed || settled) fs::remove_file(temp);
      else if (file_has_bytes(temp)) newest_kept = temp;
      else remove_empty_staged(temp);
    }
  }
  if (outcome.failed && !settled) {
    // No staging file was decided: the staging file holds whatever the writer left there - kept when it has bytes,
    // removed when it is empty - and a kept part is named only when nothing more recent holds footage.
    std::string kept_stage;
    publish_or_keep(ring, staged, name, false, kept_stage);
    if (outcome.path.empty() || !file_has_bytes(outcome.path)) {
      outcome.path = kept_stage.empty() ? newest_kept : kept_stage;
    }
    if (!newest_kept.empty()) {
      BX_LOG_ERROR("the save failed; its packet parts are kept beside the ring's file for recovery, such as %s",
                   newest_kept.c_str());
    }
  }
  if (outcome.skipped > 0 || outcome.unreadable || outcome.partial) outcome.partial = true;
  if (outcome.unreadable) BX_LOG_ERROR("the disk part of the replay ring could not be read: %zu records were left out of %s, up to the next keyframe, so the clip has a gap", outcome.skipped, outcome.path.c_str());
  if (plan.lost > 0) BX_LOG_ERROR("%zu records of the replay ring were in chunk files that are gone: %s has a gap", plan.lost, outcome.path.c_str());
  return outcome;
}

// A save whose footage crosses encoder swaps (plan 008): one packet part per epoch, each through the muxer with its own epoch's header and
// codec parameters, joined by stream copy on the keyframes every part starts with. A part's streams start at zero on their own, so the swap's
// gap is not in the clip: the join continues where the previous part ended. When the join is refused (a color change between epochs) every
// finished part is published as its own clip and the newest is the verdict, so no epoch's footage is lost. `partial_input` marks footage
// that was already left out before this point (an older epoch, or chunk files, which cannot be planned across a swap).
PartsOutcome save_epochs(Ring& ring, Store::SaveJob& job, const SaveName& name, const std::string& staged, const std::vector<EpochPart>& parts,
                         bool partial_input, const std::vector<int>& audio_map) {
  PartsOutcome outcome;
  outcome.path = staged;
  outcome.partial = partial_input;
  BX_LOG_NOTE("a replay save crosses %zu encoder epochs (the first is epoch %u)", parts.size(), static_cast<unsigned>(parts.front().epoch));
  std::vector<EpochInfo> infos(parts.size());
  for (size_t i = 0; i < parts.size(); ++i) {
    if (!find_epoch(ring, parts[i].epoch, infos[i]) || !infos[i].ok) {
      BX_LOG_ERROR("the ring has no record of encoder epoch %u: its footage cannot be written", static_cast<unsigned>(parts[i].epoch));
      outcome.failed = true;
      publish_or_keep(ring, staged, name, false, outcome.path);
      return outcome;
    }
  }
  if (parts.size() == 1) {
    const bool wrote = write_packet_part(ring, job, parts[0].entries, staged, outcome, infos[0], audio_map);
    outcome.partial = outcome.partial || outcome.skipped > 0 || outcome.unreadable;
    if (!publish_or_keep(ring, staged, name, wrote, outcome.path)) outcome.failed = true;
    return outcome;
  }
  std::string folder = ring.spill_path;
  const size_t folder_end = folder.find_last_of("/\\");
  folder = folder_end == std::string::npos ? std::string() : folder.substr(0, folder_end);
  if (folder.empty()) folder = staged.substr(0, staged.find_last_of('/')) + "/.buffrx";
  os_mkdirs(folder.c_str());
  const size_t dot = staged.find_last_of('.');
  const std::string extension = dot == std::string::npos ? std::string(".mp4") : staged.substr(dot);
  std::vector<std::string> temps(parts.size());
  for (size_t i = 0; i < parts.size() && !outcome.failed; ++i) {
    temps[i] = folder + "/part-" + std::to_string(process_id()) + "-" + std::to_string(name.id) + "-e" + std::to_string(parts[i].epoch) + extension;
    if (!write_packet_part(ring, job, parts[i].entries, temps[i], outcome, infos[i], audio_map)) outcome.failed = true;
  }
  bool settled = false;
  bool refused = false;  // the join was refused: every finished part was settled on its own (never deleted with bytes)
  if (!outcome.failed) {
    std::string error;
    if (media_concat(temps, staged, 0.0, 1e9, error, nullptr, nullptr, true)) {
      outcome.wrote = true;
      settled = true;
      if (!publish_or_keep(ring, staged, name, true, outcome.path)) outcome.failed = true;
    } else {
      refused = true;
      BX_LOG_ERROR("the replay ring could not join its encoder epochs (%s)", error.c_str());
      std::vector<SaveJoinPart> join_parts(temps.size());
      size_t in_parts = 0;
      for (size_t i = 0; i < temps.size(); ++i) {
        join_parts[i].path = temps[i];
        join_parts[i].has_bytes = file_has_bytes(temps[i]);
        join_parts[i].records = parts[i].entries.size();
        in_parts += join_parts[i].records;
      }
      const JoinSettlement joined = ring_settle_join(
          join_parts, [&](const std::string& source, std::string& where) { return publish_join_part(ring, source, name, where); },
          remove_empty_staged);
      outcome.partial = true;
      outcome.skipped = joined.skipped + (job.entries.size() > in_parts ? job.entries.size() - in_parts : 0);
      if (joined.verdict >= 0) {
        const size_t newest = static_cast<size_t>(joined.verdict);
        outcome.path = joined.parts[newest].path;
        settled = joined.parts[newest].published;
        outcome.failed = !joined.parts[newest].published;
        if (outcome.failed) {
          BX_LOG_ERROR("the newest part of the ring's clip could not be published; it stays at %s", outcome.path.c_str());
        }
      } else {
        outcome.failed = true;
        outcome.path.clear();
      }
      for (size_t i = 0; i < joined.parts.size(); ++i) {
        if (static_cast<int>(i) == joined.verdict) continue;
        if (joined.parts[i].published) {
          BX_LOG_ERROR("the replay could not be joined; its earlier footage is the separate clip %s",
                       joined.parts[i].path.c_str());
        }
      }
    }
  }
  // As in save_in_parts: a save that reached its staging file deletes its parts; a failed one keeps those with bytes in
  // them. A refused join settled every part on its own: published parts have moved and kept parts stay where they are, so
  // its cleanup deletes nothing here.
  std::string newest_kept;
  if (!refused) {
    for (const std::string& temp : temps) {
      if (temp.empty()) continue;
      if (!outcome.failed || settled) fs::remove_file(temp);
      else if (file_has_bytes(temp)) newest_kept = temp;
      else remove_empty_staged(temp);
    }
  }
  if (outcome.failed && !settled) {
    std::string kept_stage;
    publish_or_keep(ring, staged, name, false, kept_stage);
    if (outcome.path.empty() || !file_has_bytes(outcome.path)) outcome.path = kept_stage.empty() ? newest_kept : kept_stage;
    if (!newest_kept.empty()) BX_LOG_ERROR("the save failed; its packet parts are kept beside the ring's file for recovery, such as %s", newest_kept.c_str());
  }
  if (outcome.skipped > 0 || outcome.unreadable) outcome.partial = true;
  return outcome;
}

// The verdict of a save is kept before the signal, so the host reads this save's result and never an older one's.
void finish_save(Ring& ring, const SaveOutcome& result) {
  {
    std::lock_guard<std::mutex> lock(ring.result_mutex);
    ring.last_result = result;
  }
  if (!save_produced_clip(result)) {
    if (result.path.empty()) {
      BX_LOG_WARN("the ring's save wrote no file at all (muxer exit %d): there is no clip to announce", result.muxer_exit);
    } else {
      BX_LOG_WARN("the ring's save of %s failed (muxer exit %d): a clip cannot be announced", result.path.c_str(), result.muxer_exit);
    }
  } else if (save_left_footage_out(result)) {
    BX_LOG_WARN("the ring wrote %s, and it leaves %zu records out", result.path.c_str(), result.skipped);
  } else {
    BX_LOG_INFO("the ring wrote %s", result.path.c_str());
  }
  // Signalled whether the save worked or not: the host clears its "a save is in flight" flag on this signal, and a failed
  // save that stayed silent refused every later clip. What it worked out is in `save_result`, not in this signal.
  calldata_t data{};
  signal_handler_signal(obs_output_get_signal_handler(ring.output), "saved", &data);
}

void mux_thread_main(Ring* ring, const SaveName& name, int seconds, int late_ms, std::vector<int> audio_map) {
  // The view of the ring is taken here, on this thread, so the packet thread is free the moment a save is asked for.
  // Naming the file happens here too: it is a file system question, and the packet thread's only job is the encoders.
  ring->track_out.clear();
  std::unique_ptr<Store::SaveJob> job = ring->store.begin_save(seconds, late_ms);
  const std::string staged = stage_output(name);
  {
    std::lock_guard<std::mutex> lock(ring->path_mutex);
    ring->path = staged;
  }
  if (staged.empty()) {
    // No staged name could be made: the folder refused the file. The save says so instead of writing over anything; the
    // signal below is the one every save sends, so the host clears its in-flight flag and its own path check reports it.
    BX_LOG_ERROR("the ring found no free name for a save in %s: no file was replaced", name.directory.c_str());
    job.reset();
    ring->muxing = false;
    ring->track_out.clear();
    finish_save(*ring, save_result(name.id, std::string(), false, false, 0, 0, false, false));
    if (!ring->active && !keeping(*ring)) teardown(*ring);  // the ring went down under this save: its memory goes now, and nothing may start another
    return;
  }
  ring->last_skipped = 0;
  if (!audio_map.empty() && snapshot_has_chunks(job->entries)) {
    BX_LOG_INFO("a replay save with Timeline chunk files ignores its audio track map");
    audio_map.clear();
    ring->spare_spans.clear();
  }
  for (SpareSpan& span : ring->spare_spans) {
    span.start -= job->sys_offset_us;
    span.end -= job->sys_offset_us;
  }
  // A snapshot of one epoch is today's save exactly. One that crosses an encoder swap is written a part per epoch (save_epochs); with chunk
  // files in it (the opt-in dedupe) only the newest epoch is, because a chunk plan across a swap is not built: said in the verdict.
  std::vector<EpochPart> eparts = epoch_parts(job->entries);
  bool epochs_cut_chunks = false;
  if (!eparts.empty() && snapshot_has_chunks(job->entries)) {
    BX_LOG_WARN("a replay save crosses an encoder swap with Timeline chunk files in it: only the newest encoder's footage is saved");
    eparts.erase(eparts.begin(), eparts.end() - 1);
    epochs_cut_chunks = true;
  }
  if (!eparts.empty()) {
    PartsOutcome outcome = save_epochs(*ring, *job, name, staged, eparts, epochs_cut_chunks, audio_map);
    {
      std::lock_guard<std::mutex> lock(ring->path_mutex);
      ring->path = outcome.path;
    }
    ring->last_skipped = static_cast<int>(std::min<size_t>(outcome.skipped, 1000000));
    const SaveOutcome result = save_parts_result(name.id, outcome.path, outcome.wrote, outcome.failed, outcome.muxer_exit,
                                                 outcome.skipped, outcome.unreadable, outcome.partial);
    job.reset();
    ring->muxing = false;
    ring->track_out.clear();
    finish_save(*ring, result);
    if (!ring->active && !keeping(*ring)) teardown(*ring);
    return;
  }
  EpochInfo epoch;
  const uint16_t snapshot_epoch = job->entries.empty() ? 0 : job->entries.front().epoch;
  if (!find_epoch(*ring, snapshot_epoch, epoch)) {
    BX_LOG_ERROR("the ring has no record of encoder epoch %u: nothing can be written", static_cast<unsigned>(snapshot_epoch));
    job.reset();
    ring->muxing = false;
    ring->track_out.clear();
    finish_save(*ring, save_result(name.id, std::string(), false, false, 0, 0, false, false));
    if (!ring->active && !keeping(*ring)) teardown(*ring);
    return;
  }
  if (snapshot_has_chunks(job->entries)) {
    PartsOutcome outcome = save_in_parts(*ring, *job, name, staged, epoch, audio_map);
    {
      std::lock_guard<std::mutex> lock(ring->path_mutex);
      // The published name, or the staging name the footage stayed at when no name could be freed.
      ring->path = outcome.path;
    }
    ring->last_skipped = static_cast<int>(std::min<size_t>(outcome.skipped, 1000000));
    const SaveOutcome result = save_parts_result(name.id, outcome.path, outcome.wrote, outcome.failed, outcome.muxer_exit,
                                                 outcome.skipped, outcome.unreadable, outcome.partial);
    job.reset();
    ring->muxing = false;
    ring->track_out.clear();
    finish_save(*ring, result);
    if (!ring->active && !keeping(*ring)) teardown(*ring);  // the ring went down under this save: its memory goes now, and nothing may start another
    return;
  }
  bool wrote_every_packet = true;
  bool unreadable = false;
  size_t skipped = 0;
  int muxer_exit = 0;
  set_audio_tracks(*ring, audio_map, epoch);
  const EpochInfo mapped = mapped_epoch(epoch, ring->track_out);
  ring->pipe = start_muxer(*ring, staged, mapped, job->entries.size());
  if (!ring->pipe) {
    BX_LOG_WARN("the ring could not start its muxer process for %s", staged.c_str());
    wrote_every_packet = false;
  } else {
    if (!write_headers(*ring, mapped)) {
      BX_LOG_WARN("the ring could not write the headers of %s", staged.c_str());
      wrote_every_packet = false;
    } else {
      const SaveReport report = ring->store.run_save(*job, [&](const PacketFields& packet) { return write_packet(*ring, packet); });
      skipped = report.skipped;
      unreadable = report.unreadable;
      if (!report.ok) {
        BX_LOG_WARN("the ring could not write a packet of %s", staged.c_str());
        wrote_every_packet = false;
      }
      if (report.unreadable) {
        BX_LOG_ERROR("the disk part of the replay ring could not be read: %zu packets were left out of %s, up to the next keyframe, so the clip has a gap",
                     report.skipped, staged.c_str());
      }
    }
    // Waits for the muxer to finish the file, with a hard ceiling so one stuck process cannot block later saves.
    // Its exit code is its verdict on the file: a disk that filled as the last fragment was written took every
    // packet and still left a file that is not a clip.
    muxer_exit = ring->pipe->finish(kMuxFinishTimeoutMs);
    if (ring->pipe->timed_out()) {
      BX_LOG_ERROR("the muxer timed out writing %s and was ended so later saves can continue", staged.c_str());
      wrote_every_packet = false;
    }
  }
  ring->pipe.reset();
  // The writer's verdict: every write reached it and its process ended cleanly. Only then may the file take the name the
  // person sees. A failed writer's bytes stay at the staging name (hidden from the listing and owned by this save) and the
  // verdict's path names them, so a truncated clip is never published or announced while a failure is reported.
  const bool writer_ok = wrote_every_packet && muxer_exit == 0;
  std::string kept;
  const bool published = publish_or_keep(*ring, staged, name, writer_ok, kept);
  ring->last_skipped = static_cast<int>(std::min<size_t>(skipped, 1000000));
  job.reset();  // the references to the RAM packets and the pin on the disk part
  {
    std::lock_guard<std::mutex> lock(ring->path_mutex);
    ring->path = kept;
  }
  ring->muxing = false;
  ring->track_out.clear();
  finish_save(*ring, save_result(name.id, kept, !kept.empty(), published, muxer_exit, skipped, unreadable, false));

  if (!ring->active && !keeping(*ring)) teardown(*ring);  // the ring went down under this save: its memory goes now, and nothing may start another
}

// A save: a thread of its own takes the view of the ring and writes it out. The snapshot used to be taken on the
// packet thread, the one libobs feeds encoded frames to; a ring holding a minute at a high rate made that thread stop
// long enough for the capture to stall, and a stalled game-capture hook can hold the game's own present. Nothing about
// a save may run on the thread that feeds the encoders, and that includes choosing the file's name: the configured
// name is made here, at the second the save was asked for, and the folder and the names already in it are asked on the
// save's own thread.
void start_save(Ring& ring) {
  if (!ring.active && !keeping(ring)) return;  // deactivated under the ask: a save must never start after the ring is down
  obs_data_t* settings = obs_output_get_settings(ring.output);
  const char* directory_setting = obs_data_get_string(settings, "directory");
  const char* format = obs_data_get_string(settings, "format");
  const char* extension = obs_data_get_string(settings, "extension");
  const bool spaces = obs_data_get_bool(settings, "allow_spaces");
  char* filename = os_generate_formatted_filename(extension, spaces, format);
  // The generated name carries its extension and may carry a folder of its own: the folder joined the directory, the
  // rest is the stem this save's staged name and then its published name are built from.
  std::string generated = filename ? filename : "";
  bfree(filename);
  std::string folder;
  const size_t name_slash = generated.find_last_of("/\\");
  if (name_slash != std::string::npos) {
    folder = generated.substr(0, name_slash);
    generated.erase(0, name_slash + 1);
  }
  const size_t dot = generated.find_last_of('.');
  const std::string stem = dot == std::string::npos ? generated : generated.substr(0, dot);
  const std::string suffix = dot == std::string::npos
                                 ? std::string(".") + (extension && *extension ? extension : "mp4")
                                 : generated.substr(dot);
  std::string directory = directory_setting ? directory_setting : "";
  directory = native_path(directory);
  while (!directory.empty() && directory.back() == fs::kSep) directory.pop_back();
  if (directory.empty()) directory = ".";
  if (!folder.empty()) {
    directory += fs::kSep + native_path(folder);
  }
  obs_data_release(settings);
  SaveName name;
  name.directory = std::move(directory);
  name.stem = stem.empty() ? std::string("Replay") : stem;
  name.suffix = suffix;
  name.id = ring.save_seq.fetch_add(1) + 1;
  ring.muxing = true;
  const int seconds = ring.save_seconds.exchange(0);
  const int late_ms = ring.save_late_ms.exchange(0);
  std::vector<int> audio_map = std::move(ring.save_audio_map);
  ring.save_audio_map.clear();
  ring.spare_track = ring.save_spare_track;
  ring.spare_spans = std::move(ring.save_spare_spans);
  ring.save_spare_spans.clear();
  ring.splicing = false;
  ring.mux_thread = std::thread([&ring, name, seconds, late_ms, audio_map = std::move(audio_map)]() {
    mux_thread_main(&ring, name, seconds, late_ms, audio_map);
  });
}

// Starts the save that was asked for, unless one is still being written (it then waits for the next packet). The
// packet thread comes here on the first packet after the ask, which is the usual way. The host's thread comes here
// for a "save now": a capture that froze delivers no packet to start the save on, and that is exactly when the
// ring is saved before a restart throws it away.
void begin_asked_save(Ring& ring) {
  std::lock_guard<std::mutex> lock(ring.save_mutex);
  if (!ring.save_ts || ring.muxing) return;
  join_mux(ring);
  ring.save_ts = 0;
  start_save(ring);
}

void deactivate(Ring& ring, int code) {
  // An audio packet can end the run before libobs's null packet arrives: the stop is still the encoder's death.
  const bool fault = !ring.stop_asked;
  if (fault) code = OBS_OUTPUT_ENCODE_ERROR;
  {
    // Under the save's lock: a "save now" from the host's thread either started before this (and is seen below as
    // muxing) or finds the ring inactive and starts nothing.
    std::lock_guard<std::mutex> lock(ring.save_mutex);
    if (!ring.active) return;  // the host ended this run while a packet was on its way
    // A death between a swap's ask and its stop is the swap's to finish: the footage is kept for the next encoder already.
    if (fault && !keeping(ring)) {
      ring.keep_until_ms = static_cast<int64_t>(uptime_ms()) + kFaultKeepMs;
      ring.keep_store = true;
      ring.fault_kept = true;
    }
    ring.active = false;
  }
  const bool stopping = ring.stopping.exchange(false);
  if (fault) begin_asked_save(ring);  // an accepted save waits for a packet that will not come; start it before signalling stop so full_stop() returns immediately
  if (code) obs_output_signal_stop(ring.output, code);
  else if (stopping) obs_output_end_data_capture(ring.output);
  if (fault) return;
  // An encoder swap (plan 008) stops the output to give it another encoder and starts it again, and the footage must stay for that, also
  // when the old encoder dies on its way down.
  if (keeping(ring)) return;
  ring.keep_store = false;
  // A save in flight is reading the ring, so its end waits for the muxer's thread, which tears the ring down itself when it sees the
  // ring is no longer active; otherwise memory goes back at once.
  if (ring.muxing) ring.save_ts = 0;
  else teardown(ring);
}

// ---------------------------------------------------------------- libobs callbacks

const char* ring_name(void*) { return "BuffrX replay ring"; }

void save_proc(void* data, calldata_t*) {
  auto* ring = static_cast<Ring*>(data);
  if (!ring->active) return;
  obs_encoder_t* video = obs_output_get_video_encoder(ring->output);
  if (video && obs_encoder_paused(video)) {
    BX_LOG_INFO("the ring was not saved: the encoders are paused");
    return;
  }
  ring->save_seconds = 0;
  ring->save_late_ms = 0;
  {
    std::lock_guard<std::mutex> lock(ring->save_mutex);
    ring->save_audio_map.clear();
    ring->save_spare_spans.clear();
  }
  ring->save_ts = static_cast<int64_t>(os_gettime_ns() / 1000ull);
}

// The save the host asks for: the last `seconds` of the ring, cut at a keyframe before it is written, so the muxer's file is
// already the length the person chose. A trim afterwards is then the exception (a keyframe a little early), not the rule.
void save_seconds_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  // A swap that failed twice writes the ring out while its output is down (keep_store): the footage is all there.
  if (!ring->active && !keeping(*ring)) return;
  obs_encoder_t* video = obs_output_get_video_encoder(ring->output);
  if (video && obs_encoder_paused(video)) {
    BX_LOG_INFO("the ring was not saved: the encoders are paused");
    return;
  }
  long long seconds = 0, now = 0;
  calldata_get_int(call, "seconds", &seconds);
  calldata_get_int(call, "now", &now);
  long long late_ms = 0;
  calldata_get_int(call, "late_ms", &late_ms);
  ring->save_late_ms = static_cast<int>(std::clamp<long long>(late_ms, 0, 60000));
  std::vector<int> audio_map;
  const char* map_text = nullptr;
  if (calldata_get_string(call, "audio_map", &map_text) && map_text && *map_text) {
    if (!parse_audio_map(map_text, audio_map)) {
      BX_LOG_WARN("the replay save's audio track map is not a list of track indices; every track is written");
      audio_map.clear();
    }
  }
  std::vector<SpareSpan> spare_spans;
  int spare_track = -1;
  const char* span_text = nullptr;
  if (calldata_get_string(call, "spare_spans", &span_text) && span_text && *span_text &&
      !parse_spare_spans(span_text, spare_track, spare_spans)) {
    BX_LOG_WARN("the replay save's backup stretches are not readable; track 1 is written as recorded");
  }
  ring->save_seconds = static_cast<int>(std::clamp<long long>(seconds, 0, 3600));
  {
    std::lock_guard<std::mutex> lock(ring->save_mutex);
    ring->save_audio_map = std::move(audio_map);
    ring->save_spare_track = spare_track;
    ring->save_spare_spans = std::move(spare_spans);
  }
  ring->save_ts = static_cast<int64_t>(os_gettime_ns() / 1000ull);
  if (now) begin_asked_save(*ring);
}

void last_replay_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  if (ring->muxing) return;
  std::lock_guard<std::mutex> lock(ring->path_mutex);
  calldata_set_string(call, "path", ring->path.c_str());
}

// What the last save came to: "saved" says a save ended, not that it worked. The host reads this on its own thread after
// the signal (never inside it), and a save whose muxer failed is a failure there even when a file of the right size is
// left behind.
void save_result_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  SaveOutcome result;
  {
    std::lock_guard<std::mutex> lock(ring->result_mutex);
    result = ring->last_result;
  }
  calldata_set_int(call, "id", static_cast<long long>(result.id));
  calldata_set_bool(call, "finished", result.finished);
  calldata_set_bool(call, "ok", result.ok);
  calldata_set_bool(call, "partial", result.partial);
  calldata_set_int(call, "skipped", static_cast<long long>(result.skipped));
  calldata_set_bool(call, "unreadable", result.unreadable);
  calldata_set_int(call, "muxer_exit", result.muxer_exit);
  calldata_set_string(call, "path", result.path.c_str());
}

// What the ring holds right now: bytes, packets, the span in milliseconds, the bytes received since it started, and the disk part's state.
void info_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  const StoreInfo info = ring->store.info();
  const int state = info.spill_failed ? 2 : (info.spill ? 1 : ring->spill_state.load());
  calldata_set_int(call, "bytes", info.bytes);
  calldata_set_int(call, "packets", static_cast<long long>(info.packets));
  calldata_set_int(call, "span_ms", info.span_us / 1000);
  calldata_set_int(call, "total_bytes", static_cast<long long>(info.total_bytes));
  calldata_set_int(call, "ram_bytes", info.ram_bytes);
  calldata_set_int(call, "disk_bytes", info.disk_bytes);
  calldata_set_int(call, "spilled_bytes", info.spilled_total);
  calldata_set_int(call, "state", state);
  calldata_set_int(call, "stalled", info.stalled ? 1 : 0);
  calldata_set_int(call, "backstop", info.backstop_events);
  calldata_set_int(call, "skipped", ring->last_skipped.load());
  calldata_set_int(call, "chunk_bytes", info.chunk_bytes);
  calldata_set_int(call, "deduped_bytes", info.deduped_total);
  calldata_set_int(call, "chunks_linked", info.chunks_linked);
  calldata_set_int(call, "chunks_waiting", info.chunks_waiting);
  {
    std::lock_guard<std::mutex> lock(ring->epoch_mutex);
    calldata_set_int(call, "epoch", ring->epoch_id);
  }
  calldata_set_bool(call, "save_waiting", ring->save_ts != 0 && !ring->muxing);
  calldata_set_int(call, "swaps", ring->epoch_swaps.load());
  calldata_set_int(call, "swap_gap_us", ring->last_swap_gap_us.load());
  calldata_set_int(call, "swap_shift_us", ring->last_swap_shift_us.load());
}

// The Timeline dedupe's three calls (obs_host_dedupe.cpp): hand over a probed chunk, say whether the spill may rely on one, and list what the ring knows.
void link_chunk_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  void* probe = nullptr;
  if (!calldata_get_ptr(call, "probe", &probe) || !probe) return;
  calldata_set_int(call, "id", ring->store.add_chunk(*static_cast<ChunkProbe*>(probe)));
}

void chunk_usable_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  long long id = 0, usable = 0;
  calldata_get_int(call, "id", &id);
  calldata_get_int(call, "usable", &usable);
  ring->store.set_chunk_usable(static_cast<uint32_t>(id), usable != 0);
}

void chunk_states_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  void* out = nullptr;
  if (!calldata_get_ptr(call, "states", &out) || !out) return;
  std::vector<RingChunkState>& states = *static_cast<std::vector<RingChunkState>*>(out);
  states.clear();
  for (const Store::ChunkState& state : ring->store.chunk_states()) states.push_back(RingChunkState{state.id, state.file, state.linked, state.usable, state.at, state.count});
}

// The host's first move in an encoder swap (plan 008): asks the ring to keep its footage through the next stop. Refused (ok=false) while a save
// is being written or waits to start, and when the ring is not running: the host then does not stop it.
void swap_prepare_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  std::lock_guard<std::mutex> lock(ring->save_mutex);
  // A chunk-backed save does not yet have a planner that spans encoder epochs.
  // Keep the footage intact by refusing swaps while the experimental tier is on.
  const bool ok = ring->active && !ring->muxing && !ring->save_ts && !ring->stopping && !ring->store.dedupe_enabled();
  if (ok) {
    ring->keep_until_ms = static_cast<int64_t>(uptime_ms()) + 20000;
    ring->keep_store = true;
  }
  calldata_set_bool(call, "ok", ok);
}

// The host gave the swap up: the next stop is an ordinary one again, and a ring that is already down lets its memory go.
void swap_cancel_proc(void* data, calldata_t*) {
  auto* ring = static_cast<Ring*>(data);
  ring->keep_store = false;
  ring->fault_kept = false;
  if (!ring->active && !ring->muxing) teardown(*ring);
}

// The host is about to stop the output: the stop that follows is not a fault.
void stop_asked_proc(void* data, calldata_t*) { static_cast<Ring*>(data)->stop_asked = true; }

// Ends the run now, as the encoder's death: an encoder that is stuck delivers no packet to end it on.
void end_now_proc(void* data, calldata_t*) { deactivate(*static_cast<Ring*>(data), OBS_OUTPUT_ENCODE_ERROR); }

void run_state_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  calldata_set_bool(call, "fault_kept", ring->fault_kept);
  calldata_set_bool(call, "encoder_failed", ring->encoder_failed);
}

// Why the disk part is unavailable, once it is (empty otherwise).
void problem_proc(void* data, calldata_t* call) {
  auto* ring = static_cast<Ring*>(data);
  std::lock_guard<std::mutex> lock(ring->problem_mutex);
  calldata_set_string(call, "text", ring->spill_problem.c_str());
}

void* ring_create(obs_data_t*, obs_output_t* output) {
  auto* ring = new Ring;
  ring->output = output;
  proc_handler_t* procs = obs_output_get_proc_handler(output);
  proc_handler_add(procs, "void save()", save_proc, ring);
  proc_handler_add(procs, "void save_seconds(int seconds, int now, int late_ms)", save_seconds_proc, ring);
  proc_handler_add(procs, "void get_last_replay(out string path)", last_replay_proc, ring);
  proc_handler_add(procs,
                   "void save_result(out int id, out bool finished, out bool ok, out bool partial, out int skipped, "
                   "out bool unreadable, out int muxer_exit, out string path)",
                   save_result_proc, ring);
  proc_handler_add(procs,
                   "void ring_info(out int bytes, out int packets, out int span_ms, out int total_bytes, out int ram_bytes, out int disk_bytes, "
                   "out int spilled_bytes, out int state, out int stalled, out int backstop, out int skipped, "
                   "out int chunk_bytes, out int deduped_bytes, out int chunks_linked, out int chunks_waiting, out int epoch, out int swaps, "
                   "out int swap_gap_us, out int swap_shift_us, out bool save_waiting)",
                   info_proc, ring);
  proc_handler_add(procs, "void spill_problem(out string text)", problem_proc, ring);
  proc_handler_add(procs, "void swap_prepare(out bool ok)", swap_prepare_proc, ring);
  proc_handler_add(procs, "void swap_cancel()", swap_cancel_proc, ring);
  proc_handler_add(procs, "void stop_asked()", stop_asked_proc, ring);
  proc_handler_add(procs, "void end_now()", end_now_proc, ring);
  proc_handler_add(procs, "void run_state(out bool fault_kept, out bool encoder_failed)", run_state_proc, ring);
  proc_handler_add(procs, "void link_chunk(ptr probe, out int id)", link_chunk_proc, ring);
  proc_handler_add(procs, "void chunk_usable(int id, int usable)", chunk_usable_proc, ring);
  proc_handler_add(procs, "void chunk_states(ptr states)", chunk_states_proc, ring);
  signal_handler_add(obs_output_get_signal_handler(output), "void saved()");
  return ring;
}

void ring_destroy(void* data) {
  auto* ring = static_cast<Ring*>(data);
  join_mux(*ring);
  teardown(*ring);
  delete ring;
}

bool ring_start(void* data) {
  auto* ring = static_cast<Ring*>(data);
  ring->encoder_failed = false;
  if (!obs_output_can_begin_data_capture(ring->output, 0)) return false;
  if (!obs_output_initialize_encoders(ring->output, 0)) {
    ring->encoder_failed = true;
    return false;
  }
  ring->stop_asked = false;
  // A forced stop that reached a ring already down leaves these set, and the first packet of this run would end it.
  ring->stopping = false;
  ring->stop_ts = 0;
  if (keeping(*ring) && !ring->fault_kept) {
    // The restart of an encoder swap: the footage, the disk part and its thread carry on, and what follows is a new epoch. A failure above
    // leaves the flag set so the host can start the old encoder again; the host clears it when it gives the swap up.
    {
      std::lock_guard<std::mutex> lock(ring->epoch_mutex);
      // No save is running during a prepared swap. Headers older than the ring's
      // oldest packet are no longer needed; prune in arrival order so uint16 wrap
      // does not accumulate stale records with the same id.
      const uint16_t oldest = ring->store.oldest_epoch();
      const auto first = std::find_if(ring->epochs.begin(), ring->epochs.end(),
                                      [oldest](const EpochInfo& epoch) { return epoch.id == oldest; });
      ring->epochs.erase(ring->epochs.begin(), first);
      ++ring->epoch_id;
      ring->epoch_pending = true;
      ring->store.begin_epoch(ring->epoch_id);
    }
    ring->epoch_swaps.fetch_add(1);
    ring->keep_store = false;
    ring->active = true;
    ring->capturing = true;
    obs_output_begin_data_capture(ring->output, 0);
    return true;
  }
  ring->keep_store = false;  // an ask that ran out of time is not a swap: this is a fresh buffer
  ring->fault_kept = false;
  join_mux(*ring);  // a save from before a restart
  teardown(*ring);
  {
    // A fresh ring has no save verdict: an older one must not be read as this buffer's.
    std::lock_guard<std::mutex> lock(ring->result_mutex);
    ring->last_result = SaveOutcome{};
  }
  obs_data_t* settings = obs_output_get_settings(ring->output);
  ring->store.configure(obs_data_get_int(settings, "max_time_sec") * 1000000ll, obs_data_get_int(settings, "max_size_mb") * (1024ll * 1024ll));
  {
    // The Timeline dedupe (obs_host_dedupe.cpp decides whether to): the ring hashes the video keyframes of the encoder's codec, and only that codec.
    obs_encoder_t* video = obs_output_get_video_encoder(ring->output);
    const bool dedupe = obs_data_get_bool(settings, "dedupe");
    ring->store.configure_dedupe(dedupe && video ? hash_codec_from_name(obs_encoder_get_codec(video)) : HashCodec::other);
  }
  ring->spill_bytes = obs_data_get_int(settings, "spill_bytes");
  ring->ram_limit = obs_data_get_int(settings, "ram_limit_mb") * (1024ll * 1024ll);
  const char* spill_path = obs_data_get_string(settings, "spill_path");
  ring->spill_path = spill_path ? spill_path : "";
  obs_data_release(settings);
  {
    std::lock_guard<std::mutex> lock(ring->problem_mutex);
    ring->spill_problem.clear();
  }
  if (ring->spill_bytes > 0 && ring->ram_limit > 0 && !ring->spill_path.empty()) {
    ring->file = std::make_unique<RingFile>();
    ring->spill_run = true;
    ring->spill_thread = std::thread(spill_main, ring);
  }
  {
    char key_path[1024] = {0};
    if (read_env("BUFFRX_RING_KEYLOG", key_path, sizeof(key_path)) > 0) {
      ring->keylog = std::fopen(key_path, "wb");
      obs_encoder_t* video = obs_output_get_video_encoder(ring->output);
      ring->keylog_codec = hash_codec_from_name(video ? obs_encoder_get_codec(video) : nullptr);
    }
  }
  ring->active = true;
  ring->capturing = true;
  obs_output_begin_data_capture(ring->output, 0);
  return true;
}

void ring_stop(void* data, uint64_t ts) {
  auto* ring = static_cast<Ring*>(data);
  if (ts == 0) {
    // A forced stop ends now: it is what is left when no packet comes any more, and libobs sends one to every output of an encoder that died.
    // A ring that never ran has no run to end, but libobs waits for its answer before it lets the output go.
    ring->stopping = true;
    ring->stop_ts = 0;
    ring->capturing = false;
    // When libobs forces a stop from full_stop() on an encoder death (stop_asked is false), it calls
    // ring_packet(nullptr) next. Let that call deactivate the ring (matching OBS's ffmpeg_mux_stop) so
    // end_data_capture_thread does not race ahead of full_stop() clearing encoder->callbacks.
    if (ring->active) {
      if (ring->stop_asked) deactivate(*ring, 0);
    } else if (!obs_output_active(ring->output)) {
      obs_output_end_data_capture(ring->output);
    }
    return;
  }
  if (ring->capturing) {
    // A swap's stop does not wait for a picture made after the ask: an encoder that is behind (the case a swap is for) hands over pictures that
    // are seconds old, and waiting for a new one kept the output up past the swap's patience. The next packet ends it.
    ring->stop_ts = keeping(*ring) ? 0 : static_cast<int64_t>(ts) / 1000;
    ring->stopping = true;
    ring->capturing = false;
  }
}

void ring_packet(void* data, encoder_packet* packet) {
  auto* ring = static_cast<Ring*>(data);
  if (!ring->active) return;
  if (!packet) {  // the encoder failed
    deactivate(*ring, OBS_OUTPUT_ENCODE_ERROR);
    return;
  }
  if (ring->stopping && packet->sys_dts_usec >= ring->stop_ts) {
    deactivate(*ring, 0);
    return;
  }
  if (ring->keylog) {
    if (packet->type == OBS_ENCODER_VIDEO) {
      const VclDigest digest = vcl_digest(ring->keylog_codec, packet->data, packet->size, 0);
      std::fprintf(ring->keylog, "v %lld %d %zu %u %016llx\n", static_cast<long long>(packet->dts_usec), packet->keyframe ? 1 : 0, packet->size,
                   digest.ok ? digest.bytes : 0u, static_cast<unsigned long long>(digest.ok ? digest.hash : 0));
    } else {
      std::fprintf(ring->keylog, "a %d %lld %zu %016llx\n", static_cast<int>(packet->track_idx), static_cast<long long>(packet->dts_usec), packet->size,
                   static_cast<unsigned long long>(payload_hash(packet->data, packet->size)));
    }
    std::fflush(ring->keylog);  // a probe: the file must be whole when the engine is stopped in a hurry
  }
  // The first picture of an epoch records the encoders' header and parameters (EpochInfo), before the packet is in the ring: a save that
  // sees the packet finds its epoch.
  const bool epoch_first = packet->type == OBS_ENCODER_VIDEO && ring->epoch_pending.exchange(false);
  if (epoch_first) begin_epoch_record(*ring);
  encoder_packet kept;
  obs_encoder_packet_ref(&kept, packet);
  ring->store.push(kept);
  if (epoch_first) log_epoch_start(*ring, *packet);
  if (ring->store.spill_due()) ring->spill_cv.notify_one();
  // While the last save is still being written this one waits for it.
  if (ring->save_ts && packet->sys_dts_usec >= ring->save_ts && !ring->muxing) begin_asked_save(*ring);
}

uint64_t ring_total_bytes(void* data) { return static_cast<Ring*>(data)->store.info().total_bytes; }

void ring_defaults(obs_data_t* settings) {
  obs_data_set_default_int(settings, "max_time_sec", 15);
  obs_data_set_default_int(settings, "max_size_mb", 0);
  obs_data_set_default_int(settings, "spill_bytes", 0);
  obs_data_set_default_int(settings, "ram_limit_mb", 0);
  obs_data_set_default_string(settings, "spill_path", "");
  obs_data_set_default_bool(settings, "dedupe", false);
  obs_data_set_default_string(settings, "format", "%CCYY-%MM-%DD %hh-%mm-%ss");
  obs_data_set_default_string(settings, "extension", "mp4");
  obs_data_set_default_bool(settings, "allow_spaces", true);
}

}  // namespace

void register_ring_output() {
  obs_output_info info{};
  info.id = "buffrx_ring";
  info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_CAN_PAUSE;
  info.get_name = ring_name;
  info.create = ring_create;
  info.destroy = ring_destroy;
  info.start = ring_start;
  info.stop = ring_stop;
  info.encoded_packet = ring_packet;
  info.get_total_bytes = ring_total_bytes;
  info.get_defaults = ring_defaults;
  obs_register_output(&info);
}

}  // namespace bx
