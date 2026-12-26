// shortcut: no dot over the game yet. X11 and the layer-shell desktops can draw one and GNOME on Wayland cannot; it comes with the
// interface (M4), and until then the start and the end of a recording are said by a notice.
#include "../../engine/rec_mark.h"

namespace bx {

RecMark::~RecMark() = default;
bool RecMark::create() { return true; }
void RecMark::destroy() {}
void RecMark::set_recording(bool recording) { recording_ = recording; }

}  // namespace bx
