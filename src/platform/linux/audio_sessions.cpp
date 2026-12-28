// Who plays sound, for the picker. The sound server says it plays; how loud is known only by listening, which the watcher does for
// the streams that matter (audio_watch.cpp).
#include "../../engine/audio_sessions.h"

#include <algorithm>
#include <mutex>

#include "../../engine/app_paths.h"
#include "../../engine/capture_enum.h"
#include "../../shared/fs.h"
#include "pulse.h"
#include "pulse_streams.h"

namespace bx {

std::vector<AudioSessionEntry> audio_session_snapshot(std::string& error) {
  // At most 250 ms old and shared by every caller, as on Windows.
  static std::mutex mutex;
  static std::vector<AudioSessionEntry> kept;
  static uint64_t read_at = 0;
  std::lock_guard<std::mutex> lock(mutex);
  error.clear();
  const uint64_t now = uptime_ms();
  if (read_at != 0 && now - read_at < 250) return kept;

  PlayingStreams streams({});
  // The list puts its three questions itself; the last one here is answered after them, which is when the list is complete.
  const bool answered = pulse_ask({[&](pa_context* context) {
    streams.ask(context);
    return pa_context_get_server_info(context, [](pa_context*, const pa_server_info*, void*) {}, nullptr);
  }});
  if (!answered || !streams.answered()) {
    error = "PipeWire/PulseAudio did not answer";
    for (AudioSessionEntry& entry : kept) entry.active = false;  // the rows stay; nothing says they play now
    return kept;
  }
  std::vector<AudioSessionEntry> fresh;
  for (const PlayingStream& stream : streams.streams()) {
    if (!stream.exe.empty() && stream.pid) app_path_remember(stream.exe, process_image_path(stream.pid));
    // One line per program: one that plays two streams is one entry.
    auto found = std::find_if(fresh.begin(), fresh.end(), [&](const AudioSessionEntry& other) { return !stream.exe.empty() && other.exe == stream.exe; });
    if (found == fresh.end()) {
      AudioSessionEntry entry;
      entry.pid = stream.pid;
      entry.exe = stream.exe.empty() ? "unknown" : stream.exe;
      entry.system_sounds = stream.event_sound;
      fresh.push_back(entry);
      found = fresh.end() - 1;
    }
    found->active = found->active || stream.active;
  }
  std::sort(fresh.begin(), fresh.end(), [](const AudioSessionEntry& a, const AudioSessionEntry& b) { return a.exe < b.exe; });
  kept = fresh;
  read_at = now;
  return kept;
}

std::vector<std::string> list_audio_sessions(std::string& error) {
  std::vector<std::string> lines;
  for (const AudioSessionEntry& entry : audio_session_snapshot(error)) {
    lines.push_back("session " + std::to_string(lines.size()) + ": pid " + std::to_string(entry.pid) + " " + entry.exe + ", " +
                    (entry.active ? "active" : "inactive") + (entry.system_sounds ? ", system sounds" : ""));
  }
  return lines;
}

}  // namespace bx
