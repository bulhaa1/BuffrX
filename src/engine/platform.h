// What the engine asks of the system it runs on: single-instance control, folder actions, the clipboard, secrets, pickers and the
// interface launcher. The implementations are src/engine/platform.cpp (Windows) and src/platform/linux/platform.cpp. The tray icon
// and the global hotkeys are in platform_window.h.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "elevation_policy.h"

namespace bx {

// True when this process created the engine mutex, meaning it is the primary instance.
bool acquire_single_instance();
void release_single_instance();

void open_folder(const std::string& path);
void reveal_file(const std::string& path);
void open_file(const std::string& path);
bool open_url(const std::string& url);  // the caller has checked that it is a web address

// A failure the person has to see: a message box with the facts, and - when `url` is given - a Yes button
// that opens the page where the missing piece is installed. A failure that stops BuffrX must never exist
// only as a line in engine.log. BUFFRX_TEST_NO_DIALOGS=1 answers No at once, so a probe never waits on a click.
void fatal_notice(const std::string& text, const std::string& url = std::string());

// Whether the editor can run at all: it is a WebView2 window, and that runtime is a separate download
// Windows usually has. Cached for the run; false when BUFFRX_TEST_NO_WEBVIEW2 is set.
bool webview2_available();
// Says the editor needs the WebView2 runtime, with a Yes button that opens the download page. Shown before
// any window is hidden, so a machine without it is told why instead of watching the panel disappear.
void notice_editor_needs_webview2();

// Launches the editor process with the given clip files.
// `preview`: the clip plays first (the panel draws no video); Edit turns the window into the editor.
bool launch_editor(const std::vector<std::string>& files, const std::string& data_root, unsigned long& pid, bool preview = false, void* parent = nullptr);
// Starts the Timeline preview (buffrx-ui.exe --timeline <session>): the on-demand replay window, its own
// process so closing it frees the player's memory. `process` is the handle (the caller releases it) and `pid`
// what the writer's foreground exemption compares against.
bool launch_timeline(const std::string& session, void*& process, unsigned long& pid);
bool helper_running(void* process);
void end_helper(void* process);      // ends it when it did not leave by itself
void release_helper(void* process);  // the last use of what launch_timeline gave

// Puts text on the clipboard (CF_UNICODETEXT). `text` is UTF-8.
bool copy_text_to_clipboard(const std::string& text);
// The last text this process wrote to the clipboard, empty when it wrote none. A link this PC copied
// comes back through the clipboard watcher, and offering it to the person who just copied it is wrong.
std::string last_copied_text();
// Puts files on the clipboard as files (CF_HDROP), so they paste into Explorer, Discord or a chat.
bool copy_files_to_clipboard(const std::vector<std::string>& files);
// Puts a saved screenshot on the clipboard as both an image (CF_DIB) and a file (CF_HDROP), so one paste
// lands in Paint, Discord or a chat. Decodes the file with WIC; call off the window thread.
bool copy_screenshot_to_clipboard(const std::string& path, std::string& error);
// A secret sealed to this account (DPAPI on Windows; a key only this account can read on Linux), as base64 for a JSON
// file: another account, another machine or a copy of the file cannot open it. "" when sealing fails.
std::string protect_secret(const std::string& secret);
// Opens what protect_secret sealed. False for anything else, including a seal that was changed.
bool unprotect_secret(const std::string& sealed, std::string& secret);

// Points buffrx:// at this engine for the current user (HKCU\Software\Classes\buffrx), so a click on a
// BuffrX link starts it with "--open-link <url>". Rewritten only when it differs.
bool register_link_scheme(const std::string& engine_exe);

// Before the engine starts libobs: makes this program known to the desktop, with menu and link entries of its own when `own_files`.
// Nothing on Windows, where the installer does it.
void join_desktop(bool own_files);

// The system folder picker; "" when cancelled. Paths are UTF-8.
std::string pick_folder(const std::string& title, const std::string& start);
// The system picker for one program: only *.exe, "" when cancelled.
std::string pick_executable(const std::string& title, const std::string& start);
// The system picker for one sound file: WAV, MP3, OGG, OPUS, FLAC, M4A or AAC, "" when cancelled.
std::string pick_sound(const std::string& title, const std::string& start);

bool set_launch_on_startup(bool enabled, const std::string& exe_path);
bool on_battery_power();
// Asks the system not to fall asleep by itself while something moves. Windows ties it to the calling thread: say
// `false` on the thread that said `true`.
void keep_awake(bool on);
// The tick_ms of the last key press or mouse move anywhere on the desktop. False when the desktop does not say.
bool last_input_tick(uint32_t& tick);

// How much physical memory the machine has free, in MB, or -1 when Windows will not say. The
// capture needs a few hundred megabytes for its frame pool, and a machine with nothing left does
// not fail politely: libobs faults inside the graphics device's creation.
int64_t system_free_memory_mb();
uint64_t system_memory_bytes();  // all of it; 0 when the system does not say
double process_memory_mb();      // what this process holds in memory now; 0 when unknown
// Whether process loopback is available: it needs Windows 10 version 2004 (build 19041).
bool process_loopback_supported();

// Whether this process is running elevated. True when the engine was started with administrator
// rights, which is what an anti-cheat title and a game an installer launched as admin both need.
// Reported on status.get so the interface can show the state that is true rather than the setting
// that will apply at the next launch.
bool process_is_elevated();

// H6: the elevation of another process, read with query-limited rights and no write access. Never guesses:
// pid zero, a process that is gone, or one that refuses the handle itself (a protected, anti-cheat game) is `unknown`
// and leaves the hook alone. Only a process that opens but whose token is denied reads as `access_denied` (elevated).
TargetElevation process_target_elevation(uint32_t pid);

// R1: the game executable's identity, "<size>:<last-write FILETIME>", read with query-limited rights and no write
// access. Empty for pid zero, a process that is gone, or any read failure: an unknown stamp never skips the hook.
std::string process_image_stamp(uint32_t pid);

// R2: a read-only watch on the game's process while the hook is being judged. The only rights asked for are
// SYNCHRONIZE and PROCESS_QUERY_LIMITED_INFORMATION: no memory access, no write, no inject. The handle is closed
// after the verdict or when the target changes, never held for the whole game.
class ProcessExitWatch {
 public:
  ProcessExitWatch() = default;
  ProcessExitWatch(const ProcessExitWatch&) = delete;
  ProcessExitWatch& operator=(const ProcessExitWatch&) = delete;
  ~ProcessExitWatch() { close(); }

  bool open(uint32_t pid);
  bool exited(uint32_t& code);
  void close();

 private:
  void* handle_ = nullptr;
};

// Watches OS network interface/address changes (Wi-Fi <-> Ethernet, VPN, hotspot) so sharing can
// re-probe paths immediately instead of waiting for timeouts. Calls `on_change` on Windows via
// NotifyIpInterfaceChange; on Linux `poll_changed()` checks the active interface address fingerprint.
class NetworkChangeWatch {
 public:
  NetworkChangeWatch() = default;
  NetworkChangeWatch(const NetworkChangeWatch&) = delete;
  NetworkChangeWatch& operator=(const NetworkChangeWatch&) = delete;
  ~NetworkChangeWatch() { stop(); }

  void start(void (*on_change)(void*), void* context);
  bool poll_changed();
  void stop();

 private:
#ifdef _WIN32
  void* module_ = nullptr;
  void* handle_ = nullptr;
  void* cancel_ = nullptr;
  void* state_ = nullptr;
#else
  uint64_t signature_ = 0;
#endif
};

inline constexpr unsigned long kElevationStarted = 0, kElevationDeclined = 1223;  // ERROR_SUCCESS, ERROR_CANCELLED
// Ask Windows to start this executable with its original arguments and an administrator token.
// Returns ERROR_SUCCESS, ERROR_CANCELLED if the user declined, or another Win32 error.
unsigned long relaunch_as_administrator();
// Full image paths of the processes owning visible top-level windows, each once.
std::vector<std::string> window_process_paths();

std::string executable_path();
std::string executable_directory();

}  // namespace bx
