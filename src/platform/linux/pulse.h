// One short conversation with the sound server. PipeWire answers PulseAudio's protocol too, so this covers both.
#pragma once

#include <pulse/pulseaudio.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bx {

using PulseQuestion = std::function<pa_operation*(pa_context*)>;

// Asks everything and waits for the answers, which arrive in the questions' own callbacks before this returns. False when there is
// no sound server or it did not answer in time.
bool pulse_ask(const std::vector<PulseQuestion>& questions, unsigned timeout_ms = 1000);

// One persistent connection that follows the default sink/source and survives a PipeWire or PulseAudio restart. The
// generation and restart counters advance on the sound server's own thread; reading them opens no connection and takes no lock.
void pulse_watch_start();
void pulse_watch_stop();
bool pulse_watch_running();
uint64_t pulse_watch_generation();
uint64_t pulse_watch_restarts();
bool pulse_watch_has_defaults();
// Returns false until the watcher has heard the server's current defaults.
bool pulse_watch_defaults(std::string& out_sink, std::string& out_source);

}  // namespace bx
