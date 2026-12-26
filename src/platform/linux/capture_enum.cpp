// Wayland shows no program the other windows: there the person picks one in the desktop's own dialog (the ScreenCast portal), and
// these lists are empty. shortcut: X11 can list them (_NET_CLIENT_LIST); it comes with X11 capture, milestone M3.
#include "../../engine/capture_enum.h"

#include <filesystem>

namespace bx {

std::vector<WindowInfo> enumerate_windows() { return {}; }
std::vector<WindowInfo> enumerate_game_windows() { return {}; }
std::vector<WindowInfo> enumerate_game_windows(const std::vector<std::string>&) { return {}; }

bool foreground_window(ForegroundWindow& out) {
  out = ForegroundWindow{};
  return false;
}

uint32_t foreground_pid() { return 0; }
bool window_still_exists(uintptr_t) { return false; }
uint32_t window_pid(uintptr_t) { return 0; }
bool window_left_screen(uintptr_t) { return false; }
bool put_window_back(uintptr_t) { return false; }

std::string process_image_path(uint32_t pid) {
  std::error_code error;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", error);
  return error ? std::string() : path.string();
}

bool window_id_exists(const std::string&) { return false; }
bool window_id_available(const std::string&) { return false; }
bool window_id_is_own_process(const std::string&) { return false; }
bool find_window_size(const std::string&, int&, int&) { return false; }

bool window_monitor_device(const std::string&, std::string& device) {
  device.clear();
  return false;
}

}  // namespace bx
