// The recording mark's shape and when it shows, apart from the window that draws it.
#pragma once

namespace bx {

// The dot's alpha at a distance from the middle: solid in the core, gone at the rim, soft in
// between. Pure, so the shape of the mark can be tested without a screen.
inline double dot_falloff(double distance, double core, double radius) {
  if (distance <= core) return 1.0;
  const double edge = (distance - core) / (radius - core);
  if (edge >= 1.0) return 0.0;
  const double soft = 1.0 - edge;
  return soft * soft;
}

// What the dot marks: a manual recording, or a Timeline clip whose range is still open. Timeline writing
// by itself is not a recording - nothing has been asked to be kept yet - so it shows no dot.
inline bool recording_dot_visible(bool manual_active) { return manual_active; }

}  // namespace bx
