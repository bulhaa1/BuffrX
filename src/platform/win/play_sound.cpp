#include "../../engine/play_sound.h"

#include <windows.h>
#include <mmsystem.h>

#include <atomic>
#include <cstring>
#include <mutex>

namespace bx {

namespace {
std::atomic<uint64_t> g_own_sound_start{0};
std::atomic<uint64_t> g_own_sound_end{0};
}  // namespace

std::pair<uint64_t, uint64_t> own_sound_window() { return {g_own_sound_start.load(), g_own_sound_end.load()}; }

void play_sound(const SoundBytes& wav) {
  if (!wav || wav->empty()) return;
  // A WAV header names its own byte rate at offset 28; anything unreadable counts as two seconds.
  uint32_t byte_rate = 0;
  if (wav->size() > 44) std::memcpy(&byte_rate, wav->data() + 28, sizeof(byte_rate));
  const uint64_t length_ms = byte_rate ? (wav->size() - 44) * 1000ull / byte_rate : 2000;
  g_own_sound_start = GetTickCount64();
  g_own_sound_end = g_own_sound_start + length_ms + 200;
  static std::mutex mutex;
  static SoundBytes playing;
  std::lock_guard<std::mutex> lock(mutex);
  PlaySoundW(reinterpret_cast<LPCWSTR>(wav->data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
  playing = wav;
}

}  // namespace bx
