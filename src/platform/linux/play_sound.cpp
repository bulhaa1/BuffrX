#include "../../engine/play_sound.h"

#include <pulse/error.h>
#include <pulse/simple.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>

#include "../../shared/fs.h"
#include "../../shared/log.h"

namespace bx {
namespace {

std::atomic<uint64_t> g_start{0};
std::atomic<uint64_t> g_end{0};
std::atomic<uint32_t> g_latest{0};

struct Wav {
  pa_sample_spec spec{};
  const uint8_t* data = nullptr;
  size_t size = 0;
};

uint32_t little(const uint8_t* at, int bytes) {
  uint32_t value = 0;
  for (int i = bytes - 1; i >= 0; --i) value = value << 8 | at[i];
  return value;
}

bool read_wav(const std::vector<uint8_t>& file, Wav& out) {
  if (file.size() < 12 || std::memcmp(file.data(), "RIFF", 4) != 0 || std::memcmp(file.data() + 8, "WAVE", 4) != 0) return false;
  for (size_t at = 12; at + 8 <= file.size();) {
    const uint8_t* chunk = file.data() + at;
    const size_t size = std::min<size_t>(little(chunk + 4, 4), file.size() - at - 8);
    if (std::memcmp(chunk, "fmt ", 4) == 0 && size >= 16) {
      const uint32_t kind = little(chunk + 8, 2) == 0xFFFE && size >= 26 ? little(chunk + 32, 2) : little(chunk + 8, 2);
      const uint32_t bits = little(chunk + 22, 2);
      out.spec.channels = static_cast<uint8_t>(std::min<uint32_t>(little(chunk + 10, 2), 255));
      out.spec.rate = little(chunk + 12, 4);
      out.spec.format = kind == 3 && bits == 32   ? PA_SAMPLE_FLOAT32LE
                        : kind == 1 && bits == 8  ? PA_SAMPLE_U8
                        : kind == 1 && bits == 16 ? PA_SAMPLE_S16LE
                        : kind == 1 && bits == 24 ? PA_SAMPLE_S24LE
                        : kind == 1 && bits == 32 ? PA_SAMPLE_S32LE
                                                  : PA_SAMPLE_INVALID;
    } else if (std::memcmp(chunk, "data", 4) == 0) {
      out.data = chunk + 8;
      out.size = size;
    }
    at += 8 + size + (size & 1);
  }
  if (!out.data || !pa_sample_spec_valid(&out.spec)) return false;
  out.size -= out.size % pa_frame_size(&out.spec);
  return out.size > 0;
}

void play(const SoundBytes& file, const Wav& wav, uint32_t turn) {
  int error = 0;
  pa_simple* stream =
      pa_simple_new(nullptr, "BuffrX", PA_STREAM_PLAYBACK, nullptr, "Notice", &wav.spec, nullptr, nullptr, &error);
  if (!stream) {
    BX_LOG_WARN("the notice sound could not be played: %s", pa_strerror(error));
    return;
  }
  // A twentieth of a second at a time, so a newer sound cuts this one off.
  const size_t step = std::max<size_t>(1, wav.spec.rate / 20) * pa_frame_size(&wav.spec);
  size_t at = 0;
  while (at < wav.size && g_latest == turn && pa_simple_write(stream, wav.data + at, std::min(step, wav.size - at), &error) >= 0) {
    at += std::min(step, wav.size - at);
  }
  if (g_latest == turn) pa_simple_drain(stream, &error);
  else pa_simple_flush(stream, &error);
  pa_simple_free(stream);
  (void)file;  // held until here: `wav` points into it
}

}  // namespace

std::pair<uint64_t, uint64_t> own_sound_window() { return {g_start.load(), g_end.load()}; }

void play_sound(const SoundBytes& file) {
  Wav wav;
  if (!file || !read_wav(*file, wav)) return;
  g_start = uptime_ms();
  g_end = g_start + pa_bytes_to_usec(wav.size, &wav.spec) / 1000 + 200;
  std::thread(play, file, wav, ++g_latest).detach();
}

}  // namespace bx
