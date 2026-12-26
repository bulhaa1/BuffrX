// One short conversation with the sound server. PipeWire answers PulseAudio's protocol too, so this covers both.
#pragma once

#include <pulse/pulseaudio.h>

#include <functional>
#include <vector>

namespace bx {

using PulseQuestion = std::function<pa_operation*(pa_context*)>;

// Asks everything and waits for the answers, which arrive in the questions' own callbacks before this returns. False when there is
// no sound server or it did not answer in time.
bool pulse_ask(const std::vector<PulseQuestion>& questions, unsigned timeout_ms = 1000);

}  // namespace bx
