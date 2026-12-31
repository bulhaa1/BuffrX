// The screens of this desktop, the card's hold on them, and the sound devices the system calls default. The engine only: the
// tests are built without libobs (src/platform/win/displays.cpp, src/platform/linux/displays.cpp).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct obs_data;
struct obs_source;

namespace bx {

struct Screen {
  std::string device;        // \\.\DISPLAY1 on Windows, the connector ("DP-1") on Linux
  int x = 0, y = 0;          // where the desktop puts it
  int width = 0, height = 0; // its size on the desktop
  uint32_t mode_width = 0, mode_height = 0;  // the pixels it is sent; 0 when they could not be read
  uint32_t desk_width = 0, desk_height = 0;  // the same for the desktop, while a fullscreen game has set a mode of its own; 0: no other
  int hz = 0;                // rounded; 0 when unknown
  bool primary = false;
};
// In the order the display capture counts them.
std::vector<Screen> screens();

// The screen under the window in front. "" when that cannot be known, as on Wayland.
std::string foreground_screen();

// The screens the running graphics device can copy from. False when the system has no such limit or did not answer. Call it
// inside obs_enter_graphics.
bool device_screens(std::vector<std::string>& out);

// The id of the device sound goes to, or comes from, when nothing is chosen. "" when there is none.
std::string default_audio_endpoint_id(bool input);

// What libobs calls a source here. The engine's rules use Windows' names everywhere ("monitor_capture", "window_capture",
// "wasapi_output_capture"); a name that is the same on every system is given back as it is.
const char* source_type(const char* name);
// obs_source_create with those names and with settings written the Windows way: what this system's source needs is added to them.
obs_source* create_source(const char* type, const char* name, obs_data* settings);

// One source that captures every screen after the desktop asks once for them (Wayland). Null where the engine tiles
// the screens itself (Windows, X11). The signature names the desk its kept answer belongs to.
obs_source* create_all_screens_source(bool cursor_visible, const std::string& desk_signature);

// Whether a window can be captured by its id. False on Wayland, where the person picks what is shown in the desktop's own dialog:
// there a game is captured with the screen it is on.
bool captures_window_by_id();
// Wayland only, nothing elsewhere. The desktop's answer to "which screen" is one session, and a new one may put the question on
// screen again, over a game. So a screen that was picked is kept, paused, while the engine drops and rebuilds its sources, and what
// the desktop gives to find it again is kept in `data_root` for the next start.
void begin_picked_screens(const std::string& data_root);
// The person wants another screen: the next source asks. With `only_failed`, just the ones that never gave a picture.
void pick_screens_again(bool only_failed);
// Asked with every tick, and said once each. `lost`: the picture ended because the desktop or its sound and picture server restarted,
// and both are back, so the capture is to be made again with the answer that was kept. `ended`: the person stopped it from the desktop.
// `refused`: the desktop's question was closed without a choice.
enum class PickedScreens { fine, lost, ended, refused };
PickedScreens picked_screens_now(bool locked);  // `locked`: the session is locked, or asleep
void end_picked_screens();  // before obs_shutdown

}  // namespace bx
