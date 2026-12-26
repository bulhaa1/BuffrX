// There is no dot over the game on Linux. Windows leaves the mark's window out of every capture; no Linux desktop has a way to ask
// for that, so a dot would be burned into the very recording it marks. The tray icon's red dot and the notices at the start and the
// end say it instead.
#include "../../engine/rec_mark.h"

namespace bx {

RecMark::~RecMark() = default;
bool RecMark::create() { return true; }
void RecMark::destroy() {}
void RecMark::set_recording(bool recording) { recording_ = recording; }

}  // namespace bx
