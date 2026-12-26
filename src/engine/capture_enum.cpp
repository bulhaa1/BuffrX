#include "capture_enum.h"

#include <algorithm>
#include <cctype>

#include "game_watch.h"

namespace bx {
namespace {

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

bool equal_ci(const std::string& a, const std::string& b) { return lower(a) == lower(b); }

}  // namespace

// The hash is escaped first, or a decoded id could not survive a second round trip: "#3A" in a real
// title must encode to "#223A", not pass through as a colon. Each scan resumes past the escape it
// just inserted — the escape itself contains the search character.
std::string encode_window_part(const std::string& part) {
  std::string out = part;
  for (size_t at = out.find('#'); at != std::string::npos; at = out.find('#', at + 3)) out.replace(at, 1, "#22");
  for (size_t at = out.find(':'); at != std::string::npos; at = out.find(':', at + 3)) out.replace(at, 1, "#3A");
  return out;
}

std::string decode_window_part(const std::string& value) {
  std::string out = value;
  for (size_t at = out.find("#3A"); at != std::string::npos; at = out.find("#3A", at)) out.replace(at, 3, ":");
  for (size_t at = out.find("#22"); at != std::string::npos; at = out.find("#22", at)) out.replace(at, 3, "#");
  return out;
}

std::string make_window_id(const std::string& title, const std::string& window_class, const std::string& exe) {
  return encode_window_part(title) + ":" + encode_window_part(window_class) + ":" + encode_window_part(exe);
}

// Splits a configured id into its three decoded parts. An id without the two separators is treated as
// a title alone, which is what a hand-written config usually means.
bool split_window_key(const std::string& key, WindowIdentity& out) {
  const size_t first = key.find(':');
  if (first == std::string::npos) {
    out.title = decode_window_part(key);
    return !key.empty();
  }
  const size_t second = key.find(':', first + 1);
  if (second == std::string::npos) {
    out.title = decode_window_part(key.substr(0, first));
    out.window_class = decode_window_part(key.substr(first + 1));
    return !out.title.empty() || !out.window_class.empty();
  }
  out.title = decode_window_part(key.substr(0, first));
  out.window_class = decode_window_part(key.substr(first + 1, second - first - 1));
  out.exe = decode_window_part(key.substr(second + 1));
  return true;
}

int window_match_rating(const WindowIdentity& current, const WindowIdentity& wanted) {
  if (!wanted.exe.empty() && !equal_ci(wanted.exe, current.exe)) return -1;
  if (!wanted.window_class.empty() && equal_ci(wanted.window_class, current.window_class) && equal_ci(wanted.exe, current.exe)) {
    return equal_ci(wanted.title, current.title) ? 0 : 1;
  }
  if (!wanted.title.empty() && equal_ci(wanted.title, current.title)) return 2;
  return -1;
}

bool game_fullscreen_rule(double ratio_x, double ratio_y, bool maximized_with_frame, bool exclusive_foreground) {
  // An exclusive game may use a lower resolution than the desktop, but not an arbitrary small window:
  // the shell's D3D state is system-wide, and "any foreground window" promoted Notepad to a game.
  return !maximized_with_frame &&
         ((ratio_x >= 0.9 && ratio_y >= 0.9) ||
          (exclusive_foreground && ratio_x >= 0.5 && ratio_y >= 0.5));
}

bool game_picker_window_allowed(const WindowInfo& window, const std::vector<std::string>& exclusions) {
  return window.hwnd != 0 && !window.minimized && !window.title.empty() && !window.label.empty() &&
         !equal_ci(window.label, "d3dproxywindow") && !window.exe.empty() && !equal_ci(window.exe, "unknown") &&
         !game_process_excluded(window.exe, exclusions);
}

bool capture_target_alive(const std::string& id, bool process_matters) {
  // The target we were told to capture: is it still there?
  if (id.empty()) return true;
  WindowIdentity wanted;
  if (!split_window_key(id, wanted)) return true;  // an id we cannot read: leave the target alone
  if (window_id_exists(id)) return true;
  if (!process_matters) return false;
  // The game capture hooks the process, not the window: another window of the same program is enough
  // to say the game is still running.
  if (wanted.exe.empty()) return false;
  for (const WindowInfo& window : enumerate_windows()) {
    if (equal_ci(window.exe, wanted.exe)) return true;
  }
  return false;
}

bool validate_capture_target(Config& config, std::string& reason) {
  const std::string saved_id = config.capture_mode == "game" ? config.game_title : config.window_id;
  if (config.capture_mode != "window" && config.capture_mode != "game") return true;
  if (config.capture_mode == "game" && config.game_title.empty()) return true;  // "any fullscreen game"

  bool exists = false;
  bool own = false;
  if (config.capture_mode == "game") {
    // A saved game target must be a window the game hook would take: fullscreen and not on the
    // never-a-game denylist. This is what keeps SearchHost.exe out.
    for (const auto& game : enumerate_game_windows()) {
      if (game.title == config.game_title) {
        exists = true;
        break;
      }
    }
    own = window_id_is_own_process(config.game_title);
  } else {
    exists = window_id_exists(config.window_id);
    own = window_id_is_own_process(config.window_id);
  }
  if (exists && !own) return true;

  reason = own ? "the saved capture target resolves to BuffrX itself"
               : "the saved capture target is not on screen right now";
  // A missing pinned window may be about to open. Keep its source so WGC can attach when it returns.
  WindowIdentity pinned;
  if (config.capture_mode != "window" || own || !split_window_key(saved_id, pinned) || pinned.exe.empty()) {
    config.capture_mode = "display";
  }
  return false;
}

}  // namespace bx
