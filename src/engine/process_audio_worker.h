// The capture behind one buffrx_process_audio source: the system's own way of hearing one program (src/platform/win and
// src/platform/linux, process_audio_worker.cpp). process_audio_source.cpp owns the source and its settings.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

struct obs_source;

namespace bx {

struct ProcessAudioStatus {
  std::atomic<uint32_t> pid{0};
  std::atomic<bool> ready{false};
  std::atomic<bool> failed{false};
  std::atomic<bool> permanent{false};  // a failure no retry can fix (unsupported, refused, the process is gone)
  std::atomic<uint64_t> last_sound_ms{0};
  mutable std::mutex mutex;
  std::string error;  // guarded by mutex

  void set_error(std::string text) {
    std::lock_guard<std::mutex> lock(mutex);
    error = std::move(text);
  }
  std::string get_error() const {
    std::lock_guard<std::mutex> lock(mutex);
    return error;
  }
  void mark_ready() {
    std::lock_guard<std::mutex> lock(mutex);
    error.clear();
    failed.store(false);
    permanent.store(false);
    ready.store(true);
  }
  void mark_stopped() { ready.store(false); }
  void mark_failed(std::string text, bool is_permanent = false) {
    std::lock_guard<std::mutex> lock(mutex);
    error = std::move(text);
    ready.store(false);
    permanent.store(is_permanent);
    failed.store(true);
  }
};

struct ProcessAudioTarget {
  uint32_t pid = 0;          // the root of the process tree; this process when `exclude` is set
  bool exclude = false;      // everything except that tree
  std::string exe;           // empty when the caller did not know it
  uint64_t created_ms = 0;   // 0 when the caller did not know it
  bool operator==(const ProcessAudioTarget&) const = default;
};

// Who a process turned out to be when it was opened. An empty name or a zero time could not be read.
struct ProcessIdentity {
  std::string exe;
  uint64_t created_ms = 0;
};
// Refuses a process that is not the identity the host planned, or is an infrastructure target. A blocked
// target is a permanent decision, never a retry storm or an access prompt.
bool process_audio_target_allowed(const ProcessAudioTarget& target, const ProcessIdentity& actual, std::string& error);

class ProcessAudioWorker {
 public:
  virtual ~ProcessAudioWorker() = default;  // stops the capture and waits for it: nothing of it reaches the source afterwards
};
// Null when it could not start; `status` says why. Everything after that is told through `status` too.
std::unique_ptr<ProcessAudioWorker> start_process_audio(obs_source* source, const ProcessAudioTarget& target,
                                                        const std::shared_ptr<ProcessAudioStatus>& status);

}  // namespace bx
