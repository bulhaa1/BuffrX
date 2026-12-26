// The controllers, read by the kernel's own input devices, come with the hotkeys. Until then none is there.
#include "../../engine/gamepad_poll.h"

namespace bx {

PadPoller::~PadPoller() = default;
void PadPoller::set_action_sink(ActionSink sink) { action_sink_ = std::move(sink); }
void PadPoller::set_capture_sink(CaptureSink sink) { capture_sink_ = std::move(sink); }
void PadPoller::set_nav_sink(NavSink sink) { nav_sink_ = std::move(sink); }
void PadPoller::set_navigating(bool) {}
void PadPoller::set_bindings(std::vector<PadBinding>) {}
void PadPoller::set_capturing(bool) {}
void PadPoller::set_paused(bool) {}
void PadPoller::shutdown() {}

}  // namespace bx
