// The main thread's wait on Linux. Its loop is GLib's: D-Bus answers, desktop signals and timers all arrive through it.
#pragma once

#include <cstdint>

namespace bx {

void wait_for_messages(uint32_t at_most_ms);  // until something arrives, wake_app is called, or the time is up
void wake_app();                              // from any thread

}  // namespace bx
