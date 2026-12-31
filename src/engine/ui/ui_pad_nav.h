// The pad's place in the interface: which buttons move it, and how a held direction repeats. Header
// only and free of ImGui, so the mapping and the repeat rule are unit-tested without a controller.
#pragma once

#include <cstdint>
#include <string>

#include "../gamepad.h"

namespace bx::ui {

enum class TrayZone { run, recent, buffer };

// The quick panel wraps in visual order. Recent always has a tab to focus, even with no saves.
inline TrayZone tray_step(TrayZone from, bool back, bool buffer_enabled) {
  if (from == TrayZone::buffer) return back ? TrayZone::recent : TrayZone::run;
  if (from == TrayZone::run) return back && buffer_enabled ? TrayZone::buffer : TrayZone::recent;
  return !back && buffer_enabled ? TrayZone::buffer : TrayZone::run;
}

enum class PadNav {
  none,
  up,
  down,
  left,
  right,
  accept,
  back,
  space,
  action_y,
  previous_pane,
  next_pane,
  prev_trigger,
  next_trigger,
  menu,
  help,
};

// One button, one intent. Anything else is none: the pad does not try to be a pointer.
inline PadNav pad_nav_for(uint32_t button) {
  switch (button) {
    case pad_up: return PadNav::up;
    case pad_down: return PadNav::down;
    case pad_left: return PadNav::left;
    case pad_right: return PadNav::right;
    case pad_a: return PadNav::accept;
    case pad_b: return PadNav::back;
    case pad_x: return PadNav::space;
    case pad_y: return PadNav::action_y;
    case pad_lb: return PadNav::previous_pane;
    case pad_rb: return PadNav::next_pane;
    case pad_lt: return PadNav::prev_trigger;
    case pad_rt: return PadNav::next_trigger;
    case pad_menu: return PadNav::menu;
    case pad_view: return PadNav::help;
    default: return PadNav::none;
  }
}

// VIEW is also the modifier for global controller hotkeys (VIEW+RB, VIEW+LB, VIEW+Y, etc.).
// Help only opens when VIEW is tapped and released alone, never when combined with another button.
inline bool pad_view_tap_opens_help(bool was_held, bool any_other_pressed) {
  return was_held && !any_other_pressed;
}

// A held direction moves once immediately, waits 260 ms so normal taps never double-step,
// then repeats briskly every 80 ms while held for snappy console-like navigation.
inline bool pad_nav_repeat_due(int64_t now_ms, int64_t first_at_ms, int64_t last_ms) {
  return now_ms - first_at_ms >= 260 && now_ms - last_ms >= 80;
}

// While a controller chord is being recorded every button is part of a chord, so A and B can save and cancel only when
// pressed alone, and only as they come up: until then B may still become B + VIEW. `held` is empty once all are let go.
enum class RecorderPress { none, chord, save, cancel, save_now, cancel_now };
inline RecorderPress recorder_press(RecorderPress before, const std::string& held, bool ready) {
  if (held.empty()) {
    return before == RecorderPress::save     ? RecorderPress::save_now
           : before == RecorderPress::cancel ? RecorderPress::cancel_now
                                             : RecorderPress::none;
  }
  if (held == "Pad:B") return RecorderPress::cancel;
  if (held == "Pad:A" && ready) return RecorderPress::save;
  return RecorderPress::chord;
}

// Picks the representative button on the Xbox controller diagram for a bound chord.
// VIEW-prefixed chords (VIEW+RB, VIEW+Y, etc.) display on their action button so VIEW stays the modifier.
inline uint32_t pad_diagram_slot(uint32_t combo) {
  if (combo == 0) return 0;
  constexpr uint32_t kDpad = pad_up | pad_down | pad_left | pad_right;
  const uint32_t non_view = combo & ~pad_view;
  const uint32_t pick_from = non_view ? non_view : combo;
  if (pick_from & kDpad) return kDpad;
  return pick_from & (~pick_from + 1u);  // lowest set bit
}

}  // namespace bx::ui
