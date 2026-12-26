// A window id as OBS's X11 window capture wants it.
#pragma once

#include <string>

namespace bx {

std::string x11_window_setting(const std::string& window_id);

}  // namespace bx
