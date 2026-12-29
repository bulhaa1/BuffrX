// Window enumeration for the capture pickers and the persisted-target check.
//
// This replaces what used to be done by creating a temporary libobs capture source and reading its
// property list — the path that crashed inside win-capture.dll. Pure Win32, no libobs, so it is
// unit-testable and safe to call from anywhere in the engine. The ids it builds are byte-compatible
// with what libobs's window and game property lists handed out, so saved configs and the wire
// format keep working: "title:class:exe" with ':' escaped to "#3A" and '#' to "#22".
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "config.h"

namespace bx {

struct WindowInfo {
  std::string title;   // "title:class:exe" as the capture sources want it
  std::string label;   // human-readable window title
  std::string exe;     // owning process image name, "unknown" when it cannot be read
  uintptr_t hwnd = 0;      // the window itself, for a caller that follows it instead of looking its program up again
  bool minimized = false;  // out of the way in the taskbar: listed, but it hands over no picture until restored
  bool included_windowed = false;  // admitted by the Games only windowed-game rules
};

struct WindowIdentity {
  std::string title;
  std::string window_class;
  std::string exe;
};

std::string encode_window_part(const std::string& part);
std::string decode_window_part(const std::string& value);
std::string make_window_id(const std::string& title, const std::string& window_class, const std::string& exe);
// Splits a configured id into its three decoded parts. False for an empty one.
bool split_window_key(const std::string& key, WindowIdentity& out);

// How well a live window answers a configured id: 0 is best, -1 is no match. A nonempty configured exe must agree, class and exe
// must agree unless a title fallback applies (a legacy title-only id or the same executable), and the title only breaks the tie:
// the same shape of match libobs performs when it resolves a configured window id.
int window_match_rating(const WindowIdentity& current, const WindowIdentity& wanted);

// Top-level windows the user could pick from: visible, not a tool or child window, with a title. A
// minimised window is listed (it is still one of the user's open apps) and marked as such. Includes
// our own process's windows, as libobs's list did.
std::vector<WindowInfo> enumerate_windows();
bool game_picker_window_allowed(const WindowInfo& window, const std::vector<std::string>& exclusions);

// Fullscreen game windows. Games only callers also pass their inclusion list to admit windowed games.
std::vector<WindowInfo> enumerate_game_windows();
std::vector<WindowInfo> enumerate_game_windows(const std::vector<std::string>& included);

// The original fullscreen rule, decided without Win32 so it can be tested (classify_fullscreen in fullscreen_math.h is
// what game detection uses now, and it keeps this rule's cases): the client
// area fills at least 0.9 of its monitor on both axes, and the window is not an ordinary maximized
// window (maximized and still framed — a browser or an editor filling a screen whose taskbar hides).
// OBS's game capture skips that same shape of window. Windows can also report exclusive Direct3D on the
// foreground window even when its client area uses a lower resolution than the desktop.
bool game_fullscreen_rule(double ratio_x, double ratio_y, bool maximized_with_frame, bool exclusive_foreground = false);

// The window in the foreground, as game detection needs it: its game-capture id ("title:class:exe",
// which is what game_capture's "window" setting must be given), its plain title and exe, and whether
// it passes the fullscreen rules (fullscreen_math.h). False when there is no foreground window.
struct ForegroundWindow {
  std::string id;
  std::string title;
  std::string exe;
  bool fullscreen = false;
  bool capturable = false;
  bool exclusive = false;  // only for the foreground window, and only when fullscreen: D3D full screen or a changed mode
  uintptr_t hwnd = 0;  // the window itself, so "is it still there" is one IsWindow call
};
// Cheap enough to call every tick: the process name is read once per window and process, not per call.
bool foreground_window(ForegroundWindow& out);
uint32_t foreground_pid();  // the process of that window; 0 when there is none or it cannot be known
// Whether that window still exists (it may have been recreated, so a caller falls back to its executable).
bool window_still_exists(uintptr_t hwnd);
uint32_t window_pid(uintptr_t hwnd);  // 0 when it is gone
// Whether it is minimized or hidden: some exclusive games hide their window rather than minimize it when another takes the display.
bool window_left_screen(uintptr_t hwnd);
// Puts a window that left the screen back in front. False when it had not left, or is gone.
bool put_window_back(uintptr_t hwnd);
// Brings a process's ordinary window in front of the one that covers it. False when it has none, or it is in front already.
bool uncover_window(uint32_t pid);
// Where a process's program lives, from the least access the system has: enough to read the path, never its memory. Empty when it
// cannot be read.
std::string process_image_path(uint32_t pid);

// A configured id still resolves to a live, capturable window.
bool window_id_exists(const std::string& id);
// A recovery attempt needs a visible, non-minimized target.
bool window_id_available(const std::string& id);

// Is the target we were told to capture still there? `process_matters` is true for the game capture,
// which hooks the process rather than the window: another window of the same program is enough to
// say the game is alive. False for the window capture, which is that one window and nothing else.
bool capture_target_alive(const std::string& id, bool process_matters);

// And that window belongs to this process: capturing the engine's own hidden windows is never what
// a saved config meant.
bool window_id_is_own_process(const std::string& id);

// Best-effort client size of a configured window id, before the capture source exists.
bool find_window_size(const std::string& wanted_id, int& width, int& height);

// The monitor a configured window sits on (its GDI device name on Windows, its connector on X11), for the log: a window capture's picture comes
// from the card that drives that screen, which is not always the card the device was built on.
bool window_monitor_device(const std::string& wanted_id, std::string& device);

// Load-time reality check for the persisted capture target. Unavailable targets return false and fill
// `reason`. A well-formed pinned window stays selected while it is missing. Invalid targets,
// missing game targets and targets that resolve to this process fall back to the display.
bool validate_capture_target(Config& config, std::string& reason);

}  // namespace bx
