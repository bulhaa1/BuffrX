// The desktop's own services over D-Bus. The engine only.
#pragma once

#include <gio/gio.h>

#include <functional>
#include <string>

namespace bx {

inline constexpr char kDesktopId[] = "app.buffrx.BuffrX";  // the name of the package's desktop file

GDBusConnection* session_bus();  // kept for the run; null when this session has none
GDBusConnection* system_bus();

// One portal question (org.freedesktop.portal.Desktop). The person may take their time: this blocks its thread until they answered
// or `timeout_ms` passed. `arguments` builds the call's arguments around the token it is given, which goes into the options as
// "handle_token". The answer's results belong to the caller; null when the person said no or there is no such portal.
GVariant* portal_ask(const char* interface, const char* method, const std::function<GVariant*(const char* token)>& arguments,
                     unsigned timeout_ms, std::string& error);

}  // namespace bx
