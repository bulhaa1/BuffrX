// When the person last touched the keyboard or mouse on Linux, for rules that wait for an idle desktop.
#pragma once

#include <cstdint>

namespace bx {

// The tick of the last key press or mouse move anywhere on the desktop, on the engine's tick clock. False when
// this desktop does not say. A controller does not count, as Windows' GetLastInputInfo does not count one.
bool idle_watch_last_input(uint32_t& tick);

// ext-idle-notify-v1 version 2 added get_input_idle_notification, which ignores idle inhibitors; older compositors
// only have get_idle_notification.
inline uint32_t idle_notify_request_opcode(uint32_t notifier_version) { return notifier_version >= 2 ? 2u : 1u; }

// The last input tick from a Wayland idle notification: an idled event at event_ms says nothing was pressed or moved
// for timeout_ms before it. While not idle, input happened within the timeout, so now is the safe answer.
inline uint32_t idle_notification_input(bool idle, uint32_t idled_at_ms, uint32_t timeout_ms, uint32_t now_ms) {
  return idle ? static_cast<uint32_t>(idled_at_ms - timeout_ms) : now_ms;
}

// X11 and GNOME report how many milliseconds ago something was pressed or moved.
inline uint32_t idle_input_from_age(uint64_t now_ms, uint64_t idle_ms) {
  return static_cast<uint32_t>(now_ms > idle_ms ? now_ms - idle_ms : 0);
}

}  // namespace bx
