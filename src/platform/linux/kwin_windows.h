// The windows of a KDE Plasma session on Wayland. KWin shares no window list over Wayland, but runs small scripts for any program of the
// session: one of BuffrX's tells it about each change, so nothing here asks again and again.
#pragma once

#include "wayland_windows.h"

namespace bx {

void start_kwin_windows();  // main thread; does nothing on another desktop
void end_kwin_windows();    // main thread, at the end: takes the script out of KWin

}  // namespace bx
