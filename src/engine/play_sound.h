// The engine's own short sounds: a notice's chime (toast.h, notice.h) and its preview in Settings.
#pragma once

#include <cstdint>
#include <utility>

#include "notice.h"

namespace bx {

// Plays one complete in-memory WAV and returns at once. A new sound takes the place of the one still playing.
void play_sound(const SoundBytes& wav);
// The uptime_ms window of the last sound play_sound started: {0, 0} before the first.
std::pair<uint64_t, uint64_t> own_sound_window();

}  // namespace bx
