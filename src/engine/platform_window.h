// The engine's hidden window: the tray icon, the global hotkeys, session and power notifications.
//
// It lives in the engine process on purpose. Closing the UI must not stop capture, and capture must not
// depend on a window being open.
#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "hotkey_chord.h"

namespace bx {

// WTS_SESSION_LOCK and WTS_SESSION_UNLOCK, named here because this header cannot take wtsapi32.h.
constexpr unsigned long kWtsSessionLock = 0x7;
constexpr unsigned long kWtsSessionUnlock = 0x8;

// The command a WM_WTSSESSION_CHANGE wParam means: 100 the session locked, 101 it unlocked, 0 nothing.
// Only these two touch the buffer; a logoff, a disconnect or a logon is not a lock state.
inline int session_lock_command(unsigned long change) {
  if (change == kWtsSessionLock) return 100;
  if (change == kWtsSessionUnlock) return 101;
  return 0;
}

// What the tray menu shows, handed over by the engine's tick: the menu is drawn in the theme's colours and says what is
// running, so it is built from this snapshot and never asks the engine (the window thread must not wait for its lock).
struct TrayMenuState {
  std::string theme = "clutch";      // a themes.h id
  std::string buffer_state = "off";  // off, starting, on, stopping, waiting (games only holds it for a game)
  bool recording = false;            // a manual recording runs
  double running_seconds = 0;        // how long that recording or clip has run
  int quick_seconds = 20;
};

class PlatformWindow {
public:
  using ActionHandler = std::function<void(const std::string& action)>;
  using CommandHandler = std::function<void(int command)>;
  // Sleep and wake, from WM_POWERBROADCAST: false when the machine goes to sleep, true when it is back.
  // The handler must only queue work - a recovery rebuild takes seconds and the engine lock.
  using PowerHandler = std::function<void(bool resumed)>;
  // Called every 100 ms while the tray menu holds the thread (TrackPopupMenu's own loop still dispatches a
  // timer): the tick and the status keep going, exactly as they do through a panel drag.
  using ModalHeartbeat = std::function<void()>;

  ~PlatformWindow();

  // Creates the hidden window that receives hotkeys, tray messages and lock/display notifications.
  bool create(const std::string& title, ActionHandler on_action, CommandHandler on_command);

  // Registers every binding; chords held by another application are retried by retry_pending().
  void apply_hotkeys(const std::vector<HotkeyBinding>& bindings);
  // Re-registers any chord that could not be taken earlier. Called from the tick loop.
  void retry_pending();
  // While the interface records a new chord, every hotkey is let go, so pressing the old chord to
  // rebind it does not also save a clip. Resuming registers them all again.
  void suspend_hotkeys(bool suspended);
  // Read the keys and their registration state together. While recording or waiting for the
  // window thread, an unregistered chord is not a refusal by the system.
  std::vector<HotkeyBinding> hotkeys(bool* inactive = nullptr) const;
  // The panel can read back actual registration results once, including a later retry.
  bool take_hotkey_update() { return hotkey_update_.exchange(false); }

  void add_tray_icon(const std::string& tooltip);
  void update_tray_tooltip(const std::string& tooltip);
  bool tray_missing() const;  // the desktop shows no tray icons (stock GNOME); false on Windows
  void remove_tray_icon();
  void show_tray_menu();

  void notify(const std::string& title, const std::string& text, bool with_sound);

  // The tray icon wears a small dot while something runs: 0 none, 1 buffering (green), 2 recording (red). Window thread.
  void set_tray_activity(int level);
  // Any thread: the snapshot the next tray menu is built from. The font directory holds the interface's faces for its text.
  void set_tray_state(const TrayMenuState& state);
  void set_menu_font_dir(const std::string& dir) { menu_font_dir_ = dir; }
  void set_power_handler(PowerHandler handler) { power_handler_ = std::move(handler); }
  void set_modal_heartbeat(ModalHeartbeat handler) { modal_heartbeat_ = std::move(handler); }

#ifdef _WIN32
  HWND handle() const { return window_; }
#endif

  // The alpha's tray menu commands.
  enum MenuCommand {
    kMenuOpenUi = 1,
    kMenuSaveClip = 2,
    kMenuQuickClip = 3,
    kMenuScreenshot = 4,
    kMenuToggleRecording = 5,
    kMenuOpenClipsFolder = 6,
    kMenuQuit = 8,
    kMenuTrayPanel = 9,
    kMenuOpenEditor = 10,
    kMenuToggleBuffer = 11,
    kMenuTimeline = 13,
    kMenuQuitNow = 14,  // Windows is ending the session: quit with no confirmation box
    kDisplayChanged = 15,
  };

private:
#ifdef _WIN32
  static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
  LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
  void request_hotkey_update_locked();
  void apply_pending_hotkeys_locked();
  void register_hotkeys_locked(bool retry);
  std::optional<std::vector<HotkeyBinding>> pending_hotkeys_;

  // The themed tray menu: owner-drawn, so its colours are the theme's. The entries live here while the menu is up.
  struct MenuEntry {
    int command = 0;
    int kind = 0;  // TrayRow::Kind
    std::wstring text, right;
    bool checked = false, live = false, hot = false;  // live: the red square; hot: the right-hand text is in the recording colour
  };
  struct MenuPalette {
    COLORREF ground = 0, tile = 0, raised = 0, line = 0, fg = 0, muted = 0, acc = 0, on = 0, rec = 0;
  };
  void measure_menu_item(MEASUREITEMSTRUCT* item);
  void draw_menu_item(DRAWITEMSTRUCT* item);
  std::vector<MenuEntry> menu_entries_;
  MenuPalette menu_colors_;
  HFONT menu_font_ = nullptr, menu_bold_ = nullptr;
  int menu_dpi_ = 96;
  int menu_width_ = 0;
  bool menu_fonts_added_ = false;
  HWND window_ = nullptr;
  HICON tray_base_icon_ = nullptr, tray_dot_icon_ = nullptr;
  DWORD thread_ = 0;                  // the thread that owns window_ (and so the hotkeys)
#endif
  std::string menu_font_dir_;
  mutable std::mutex tray_state_mutex_;
  TrayMenuState tray_state_;

  ActionHandler on_action_;
  CommandHandler on_command_;
  PowerHandler power_handler_;
  ModalHeartbeat modal_heartbeat_;
  std::vector<HotkeyBinding> bindings_;
  std::atomic<bool> hotkey_update_{false};
  bool tray_added_ = false;
  int tray_level_ = 0;
  std::atomic<bool> suspended_{false};
  std::atomic<uint32_t> suspended_at_{0};  // a suspension the interface never ended (it closed) lapses after 2 min
  mutable std::mutex bindings_mutex_;  // bindings_ is read by pipe threads
  std::string tooltip_;
};

}  // namespace bx
