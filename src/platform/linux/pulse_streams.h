// The programs playing sound now, as the sound server lists them, with the process behind each.
#pragma once

#include <pulse/pulseaudio.h>

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace bx {

struct PlayingStream {
  uint32_t index = PA_INVALID_INDEX;  // the server's own number for it
  uint32_t pid = 0;                   // 0 when the server does not say or the program is gone
  std::string exe;                    // the program's file name, as everywhere in the engine
  bool active = false;                // it plays; false while it is paused
  bool turned_down = false;           // muted, or at zero in the desktop's mixer
  bool event_sound = false;           // the desktop's own click or bell
  std::string sink;                   // the output it plays to
  std::string monitor;                // the source that hears that output
};

// Reads the list over a connection the caller runs. Ask again whenever the server says something changed: a question that comes
// while the last one is being answered is put once more after it.
class PlayingStreams {
 public:
  explicit PlayingStreams(std::function<void()> ready) : ready_(std::move(ready)) {}
  PlayingStreams(const PlayingStreams&) = delete;
  PlayingStreams& operator=(const PlayingStreams&) = delete;

  void ask(pa_context* context);
  bool answered() const { return answered_; }
  const std::vector<PlayingStream>& streams() const { return streams_; }

 private:
  struct Sink {
    std::string name, monitor;
  };
  static void on_client(pa_context*, const pa_client_info* info, int end, void* data);
  static void on_sink(pa_context*, const pa_sink_info* info, int end, void* data);
  static void on_stream(pa_context* context, const pa_sink_input_info* info, int end, void* data);

  std::function<void()> ready_;
  bool asking_ = false, again_ = false, answered_ = false;
  std::map<uint32_t, uint32_t> client_pids_;  // the process the server itself saw at the other end
  std::map<uint32_t, uint32_t> client_claimed_pids_;  // the number the program gave for itself: checked before it counts
  std::map<uint32_t, Sink> sinks_;
  std::vector<PlayingStream> reading_, streams_;
};

// Opens a recording of exactly one of those streams. The caller has set the callbacks it wants.
bool hear_stream(pa_stream* recording, const PlayingStream& of, const pa_buffer_attr* attributes, pa_stream_flags_t flags);

}  // namespace bx
