// The hotkey actions and the bindings they ship with: one table for the engine's fresh config and
// the interface's Default / Reset buttons, so the two cannot drift apart again (they had).
#pragma once

#include <string>

namespace bx {

struct HotkeyDefault {
  const char* action;
  const char* keyboard;
  const char* pad;
};

// All shipped controller chords use VIEW (Select/Back) as a modifier so none collide with active
// gameplay inputs (LB+RB ultimates, LS+RS rage/super, face buttons). RB saves, LB expands the
// notification card right after, RS screenshots, Menu records, Y toggles the panel, X opens
// Timeline, and LS adds a marker. Quick clip stays unbound on a pad.
inline constexpr HotkeyDefault kHotkeyDefaults[] = {
    {"save_replay", "Alt+1", "Pad:RB+VIEW"},
    {"quick_clip", "Ctrl+Alt+1", ""},
    {"screenshot", "Alt+2", "Pad:VIEW+RS"},
    {"toggle_record", "Alt+3", "Pad:VIEW+MENU"},
    {"toggle_ui", "Alt+X", "Pad:Y+VIEW"},
    {"view_clip", "Alt+4", "Pad:X+VIEW"},
    {"add_marker", "Alt+5", "Pad:VIEW+LS"},
    {"expand_notification", "Alt+C", "Pad:LB+VIEW"},
};

inline std::string default_hotkey(const std::string& action, bool controller) {
  for (const HotkeyDefault& row : kHotkeyDefaults) {
    if (action == row.action) return controller ? row.pad : row.keyboard;
  }
  return std::string();
}

}  // namespace bx
