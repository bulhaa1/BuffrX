// Silences one AAC track of a finished file in place. The hidden backup copy records everything, removed and muted
// programs included; where one of them was heard, the copy kept in a Timeline chunk or an unremuxed recording is
// overwritten with silence. Offsets, sizes, timestamps and the track layout stay as they were, and no second file is
// needed, so it also works where a remux cannot (a full disk).
#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../shared/files.h"

namespace bx {

enum class SilenceResult {
  done,
  busy,    // the file or the FFmpeg gate is held: ask again
  failed,  // not a track this can rewrite; the file is as it was
};

// Where one packet of the track sits in the file, and its first bytes, to prove the offset before writing.
struct SilencePacket {
  int64_t offset = 0;
  uint32_t size = 0;
  std::vector<uint8_t> head;
};

// Raw AAC-LC frames that decode to silence. A decoder stops at the end marker and skips the zeros after it.
inline bool silent_aac_frame(int channels, std::vector<uint8_t>& frame) {
  if (channels == 2) frame = {0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0E};
  else if (channels == 1) frame = {0x00, 0x00, 0x00, 0x07};
  else return false;
  return true;
}

// Every packet is checked against the bytes on disk before the first write: offsets that are not the packets
// (a container that wraps them) change nothing. A packet a crash cut short is silenced as far as the file goes; one
// smaller than the silent frame holds no sound and is left.
inline SilenceResult overwrite_packets(const std::string& path, const std::vector<SilencePacket>& packets,
                                       const std::vector<uint8_t>& frame, std::string& error) {
  std::FILE* file = std::fopen(path.c_str(), "r+b");
  if (!file) {
    error = "the file could not be opened for writing";
    return errno == EACCES ? SilenceResult::busy : SilenceResult::failed;
  }
  std::vector<uint8_t> seen;
  for (const SilencePacket& packet : packets) {
    seen.assign(packet.head.size(), 0);
    if (file_seek(file, packet.offset, SEEK_SET) != 0) continue;
    const size_t read = std::fread(seen.data(), 1, seen.size(), file);
    if (std::memcmp(seen.data(), packet.head.data(), read) != 0) {
      std::fclose(file);
      error = "a packet is not where the container says it is";
      return SilenceResult::failed;
    }
  }
  file_seek(file, 0, SEEK_END);
  const int64_t length = file_tell(file);
  bool written = true;
  std::vector<uint8_t> silence;
  for (const SilencePacket& packet : packets) {
    const int64_t room = std::min<int64_t>(packet.size, length - packet.offset);
    if (room < static_cast<int64_t>(frame.size())) continue;
    silence.assign(static_cast<size_t>(room), 0);
    std::copy(frame.begin(), frame.end(), silence.begin());
    written = written && file_seek(file, packet.offset, SEEK_SET) == 0 &&
              std::fwrite(silence.data(), 1, silence.size(), file) == silence.size();
  }
  written = std::fclose(file) == 0 && written;
  if (written) return SilenceResult::done;
  error = "the file could not be written";
  return SilenceResult::failed;
}

// The 0-based `audio_ordinal` audio stream of a finished, closed file. Waits at most `wait` for the FFmpeg gate.
SilenceResult silence_audio_track(const std::string& path, int audio_ordinal, std::chrono::milliseconds wait,
                                  std::string& error);

// silence_audio_track, with a failure logged. False only while the file or FFmpeg is busy: try again.
bool silence_backup_track(const std::string& file, int track, std::chrono::milliseconds wait);

// For a file no later tick will come back to: waits out a busy file or FFmpeg, then says so in the log.
void silence_backup_finally(const std::string& file, int track);

// For a chunk a crash left behind (session_store_set_recovered_filter). No journal says what was heard in it, and
// its labels are never bound so no save can use its backup copy: the copy is always silenced. False while busy.
bool silence_recovered_backup(const std::string& file);

}  // namespace bx
