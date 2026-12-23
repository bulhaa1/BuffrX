#pragma once

#include <mutex>

namespace bx {

// One deadline-guarded gate for every libav call in the engine. It is recursive on purpose:
// media_export() holds it for the whole job and then calls media_keyframes, media_concat and
// media_probe underneath it on the same thread. A non-recursive mutex made those re-entries wait
// out their 180 s deadline and fail the export with "the media work is busy" (final review 3,
// finding 6). A different thread still waits for the gate, so the deadline stays meaningful.
inline std::recursive_timed_mutex& media_lock() {
  static std::recursive_timed_mutex lock;
  return lock;
}

}  // namespace bx
