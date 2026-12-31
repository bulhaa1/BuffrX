#include "hotkeys.h"

#include <glib-unix.h>
#include <xcb/xcb.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <thread>
#include <utility>

#include "../../shared/fs.h"
#include "../../shared/l10n.h"
#include "../../shared/log.h"
#include "desktop_bus.h"
#include "gnome_keys.h"
#include "hyprland_keys.h"
#include "key_names.h"
#include "picked_screens.h"
#include "sway_keys.h"
#include "sway_keys_math.h"

namespace bx {
namespace {

// ---------------------------------------------------------------- X11
class X11Keys final : public GlobalKeys {
 public:
  X11Keys(Pressed pressed, Settled settled) : pressed_(std::move(pressed)), settled_(std::move(settled)) {
    connection_ = xcb_connect(nullptr, nullptr);
    if (xcb_connection_has_error(connection_)) return;
    root_ = xcb_setup_roots_iterator(xcb_get_setup(connection_)).data->root;
    watch_ = g_unix_fd_add(xcb_get_file_descriptor(connection_), static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR), on_ready, this);
  }
  ~X11Keys() override {
    if (watch_) g_source_remove(watch_);
    xcb_disconnect(connection_);  // the server lets go of every key with it
  }
  const char* name() const override { return "X11"; }

  void take(const std::vector<HotkeyBinding>& bindings) override {
    // One that is registered already comes back when a key another app had is tried again: it is not let go for that.
    if (std::none_of(bindings.begin(), bindings.end(), [](const HotkeyBinding& b) { return b.registered; })) let_go();
    std::vector<HotkeyBinding> settled = bindings;
    // After a pause the list still calls the keys registered, but none is held any more.
    if (std::exchange(released_, false)) {
      for (HotkeyBinding& binding : settled) binding.registered = false;
    }
    const bool alive = !xcb_connection_has_error(connection_);
    // While keys are held the map stays theirs: keys_moved reads the new one, and sees by the difference that they have to move.
    if (alive && held_.empty()) read_keys();
    grab_all(settled);
    wanted_ = settled;
    settled_(std::move(settled));
    // A press that came in between the questions above is in xcb's own queue, where the descriptor does not show it.
    if (alive && watch_) pump_now();
  }

  void let_go() override {
    for (const Held& held : held_) release(held.code, held.modifiers);
    held_.clear();
    released_ = true;
    xcb_flush(connection_);
  }

 private:
  struct Held {
    uint8_t code = 0;
    uint16_t modifiers = 0;
    std::string action;
    bool down = false;
    uint32_t released_at = 0;
  };
  // Caps Lock and Num Lock are modifiers to X11, and a chord must work with either on.
  static constexpr uint16_t kLocks[] = {0, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2};

  static uint16_t mask_of(uint32_t modifiers) {
    return static_cast<uint16_t>((modifiers & mod::control ? XCB_MOD_MASK_CONTROL : 0) | (modifiers & mod::alt ? XCB_MOD_MASK_1 : 0) |
                                 (modifiers & mod::shift ? XCB_MOD_MASK_SHIFT : 0) | (modifiers & mod::win ? XCB_MOD_MASK_4 : 0));
  }

  void read_keys() {
    codes_.clear();
    const xcb_setup_t* setup = xcb_get_setup(connection_);
    const auto count = static_cast<uint8_t>(setup->max_keycode - setup->min_keycode + 1);
    xcb_get_keyboard_mapping_reply_t* reply =
        xcb_get_keyboard_mapping_reply(connection_, xcb_get_keyboard_mapping(connection_, setup->min_keycode, count), nullptr);
    if (!reply) return;
    const xcb_keysym_t* symbols = xcb_get_keyboard_mapping_keysyms(reply);
    // The plain meaning of every key before any shifted one: '1' is the digit's key before it is somebody's shifted '!'.
    for (int column = 0; column < reply->keysyms_per_keycode; ++column) {
      for (int i = 0; i < count; ++i) codes_.emplace(symbols[i * reply->keysyms_per_keycode + column], static_cast<uint8_t>(setup->min_keycode + i));
    }
    std::free(reply);
  }
  uint8_t code_of(uint32_t keysym) const {
    const auto found = codes_.find(keysym);
    return keysym && found != codes_.end() ? found->second : 0;
  }

  // Every chord that is not held yet; `registered` and `problem` say how it went.
  void grab_all(std::vector<HotkeyBinding>& bindings) {
    const bool alive = !xcb_connection_has_error(connection_);
    for (HotkeyBinding& binding : bindings) {
      if (binding.registered || !binding.valid) continue;
      const uint8_t code = alive ? code_of(linux_key(binding.virtual_key).keysym) : 0;
      if (!code) {
        binding.problem = "this keyboard has no such key";
        continue;
      }
      const uint16_t modifiers = mask_of(binding.modifiers);
      if (!grab(code, modifiers)) {
        binding.problem = "in use by another app";
        continue;
      }
      binding.registered = true;
      binding.problem.clear();
      held_.push_back(Held{code, modifiers, binding.action});
    }
  }

  // Another keyboard, or another layout: the same keys may sit elsewhere now, and a grab is on the place.
  void keys_moved() {
    const std::map<uint32_t, uint8_t> before = codes_;
    read_keys();
    if (released_ || codes_ == before || wanted_.empty()) return;
    for (const Held& held : held_) release(held.code, held.modifiers);
    held_.clear();
    for (HotkeyBinding& binding : wanted_) binding.registered = false;
    grab_all(wanted_);
    xcb_flush(connection_);
    settled_(wanted_);
  }

  bool grab(uint8_t code, uint16_t modifiers) {
    for (const uint16_t lock : kLocks) {
      xcb_generic_error_t* refused = xcb_request_check(
          connection_, xcb_grab_key_checked(connection_, 1, root_, static_cast<uint16_t>(modifiers | lock), code, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC));
      if (!refused) continue;
      std::free(refused);
      release(code, modifiers);
      return false;
    }
    return true;
  }
  void release(uint8_t code, uint16_t modifiers) {
    for (const uint16_t lock : kLocks) xcb_ungrab_key(connection_, code, root_, static_cast<uint16_t>(modifiers | lock));
  }

  void pump() {
    while (xcb_generic_event_t* event = xcb_poll_for_event(connection_)) {
      handle(*event);
      std::free(event);
    }
  }
  void pump_now() {
    pump();
    if (!xcb_connection_has_error(connection_) || !watch_) return;
    BX_LOG_WARN("the X server is gone: no hotkeys until BuffrX starts again");
    g_source_remove(std::exchange(watch_, 0));
  }
  static gboolean on_ready(gint, GIOCondition, gpointer data) {
    auto& self = *static_cast<X11Keys*>(data);
    self.pump();
    if (!xcb_connection_has_error(self.connection_)) return G_SOURCE_CONTINUE;
    BX_LOG_WARN("the X server is gone: no hotkeys until BuffrX starts again");
    self.watch_ = 0;
    return G_SOURCE_REMOVE;
  }

  void handle(const xcb_generic_event_t& event) {
    const uint8_t kind = event.response_type & 0x7f;
    if (kind == XCB_MAPPING_NOTIFY) {
      if (reinterpret_cast<const xcb_mapping_notify_event_t&>(event).request != XCB_MAPPING_POINTER) keys_moved();
      return;
    }
    if (kind != XCB_KEY_PRESS && kind != XCB_KEY_RELEASE) return;
    const auto& key = reinterpret_cast<const xcb_key_press_event_t&>(event);  // both kinds have this layout
    constexpr uint16_t kChord = XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_SHIFT | XCB_MOD_MASK_4;
    for (Held& held : held_) {
      if (held.code != key.detail) continue;
      if (kind == XCB_KEY_RELEASE) {
        held.down = false;
        held.released_at = key.time;
      } else if ((key.state & kChord) == held.modifiers) {
        // A key that is held repeats as release and press at the same moment.
        const bool repeat = held.down || held.released_at == key.time;
        held.down = true;
        if (!repeat) {
          const std::string action = held.action;
          pressed_(action);
          return;  // the handler may have changed the list
        }
      }
    }
  }

  Pressed pressed_;
  Settled settled_;
  xcb_connection_t* connection_ = nullptr;
  xcb_window_t root_ = 0;
  guint watch_ = 0;
  std::map<uint32_t, uint8_t> codes_;
  std::vector<Held> held_;
  std::vector<HotkeyBinding> wanted_;  // as they were last settled
  bool released_ = false;  // everything in held_ was let go of
};

// ---------------------------------------------------------------- the GlobalShortcuts portal
constexpr char kPortal[] = "org.freedesktop.portal.Desktop";
constexpr char kPortalPath[] = "/org/freedesktop/portal/desktop";
constexpr char kShortcuts[] = "org.freedesktop.portal.GlobalShortcuts";
constexpr uint64_t kRepeatWaitMs = 1000;  // some desktops tell of a held key again and again; letting go ends the wait

uint32_t portal_version(GDBusConnection* bus) {
  GVariant* answer = g_dbus_connection_call_sync(bus, kPortal, kPortalPath, "org.freedesktop.DBus.Properties", "Get",
                                                 g_variant_new("(ss)", kShortcuts, "version"), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 5000,
                                                 nullptr, nullptr);
  if (!answer) return 0;
  GVariant* boxed = nullptr;
  g_variant_get(answer, "(v)", &boxed);
  const uint32_t version = g_variant_is_of_type(boxed, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(boxed) : 0;
  g_variant_unref(boxed);
  g_variant_unref(answer);
  return version;
}

const char* description_of(const std::string& action) {
  if (action == "save_replay") return tr("Save a clip");
  if (action == "quick_clip") return tr("Save a quick clip");
  if (action == "screenshot") return tr("Take a screenshot");
  if (action == "toggle_record") return tr("Start or stop recording");
  if (action == "toggle_ui") return tr("Open BuffrX");
  if (action == "view_clip") return tr("Open the Timeline");
  if (action == "expand_notification") return tr("Open the notification");
  return tr("Add a marker");
}

class PortalKeys final : public GlobalKeys {
 public:
  PortalKeys(GDBusConnection* bus, Pressed pressed, Settled settled) : bus_(bus), pressed_(std::move(pressed)), settled_(std::move(settled)) {
    heard_ = g_dbus_connection_signal_subscribe(bus_, kPortal, kShortcuts, "Activated", kPortalPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_activated,
                                                this, nullptr);
    let_go_ = g_dbus_connection_signal_subscribe(bus_, kPortal, kShortcuts, "Deactivated", kPortalPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                                                 on_deactivated, this, nullptr);
    watch_ = g_bus_watch_name_on_connection(bus_, kPortal, G_BUS_NAME_WATCHER_FLAGS_NONE, on_portal, on_portal_gone, this, nullptr);
    if (HyprlandKeys::here()) hyprland_ = std::make_unique<HyprlandKeys>();
  }
  ~PortalKeys() override {
    g_dbus_connection_signal_unsubscribe(bus_, heard_);
    g_dbus_connection_signal_unsubscribe(bus_, let_go_);
    g_bus_unwatch_name(watch_);
    if (again_) g_source_remove(again_);
    end_session();
    *alive_ = false;
  }
  const char* name() const override { return "the desktop's shortcuts portal"; }

  // The person answers in the desktop's own dialog, which may take minutes: asked from a thread of its own.
  void take(const std::vector<HotkeyBinding>& bindings) override {
    held_ = true;
    if (std::equal(bindings.begin(), bindings.end(), asked_.begin(), asked_.end(),
                   [](const HotkeyBinding& a, const HotkeyBinding& b) { return a.action == b.action && a.chord == b.chord; })) {
      if (hyprland_ && !asking_) hyprland_->hold(asked_);
      return;  // taken back after a pause: the desktop still has them
    }
    if (asking_) {
      next_ = bindings;
      return;
    }
    asked_ = wanted_ = bindings;
    end_session();
    asking_ = true;
    std::vector<HotkeyBinding> waiting = bindings;
    for (HotkeyBinding& binding : waiting) {
      binding.registered = false;
      if (binding.valid) binding.problem = "waiting for the desktop";
    }
    settled_(waiting);
    // Let go of: it may still wait for the person when BuffrX ends.
    std::thread([answer = new Answer{this, alive_, bindings, std::string()}] {
      ask(*answer);
      g_idle_add(on_answer, answer);
    }).detach();
  }
  // The desktop keeps them while the interface records a new one; a press is left unanswered.
  void let_go() override {
    held_ = false;
    if (hyprland_) hyprland_->hold({});
  }

 private:
  struct Answer {
    PortalKeys* keys;
    std::shared_ptr<bool> alive;  // whether `keys` is; the window thread's
    std::vector<HotkeyBinding> bindings;
    std::string session;
  };

  static void on_activated(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer data) {
    auto& self = *static_cast<PortalKeys*>(data);
    const gchar *session = nullptr, *id = nullptr;
    g_variant_get_child(parameters, 0, "&o", &session);
    g_variant_get_child(parameters, 1, "&s", &id);
    if (!self.held_ || !session || !id || self.session_ != session) return;
    if (!self.down_.repeated(id, uptime_ms(), kRepeatWaitMs)) self.pressed_(id);
  }
  static void on_deactivated(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer data) {
    const gchar* id = nullptr;
    g_variant_get_child(parameters, 1, "&s", &id);
    if (id) static_cast<PortalKeys*>(data)->down_.released(id);
  }

  // A portal that ended took the hotkeys along. They are asked for once it knows BuffrX again (desktop_bus.cpp).
  static void on_portal_gone(GDBusConnection*, const gchar*, gpointer data) {
    auto& self = *static_cast<PortalKeys*>(data);
    self.lost_ = self.lost_ || self.asking_ || !self.session_.empty();
    self.session_.clear();
  }
  static void on_portal(GDBusConnection*, const gchar*, const gchar*, gpointer data) {
    auto& self = *static_cast<PortalKeys*>(data);
    if (!std::exchange(self.lost_, false)) return;
    if (self.again_) g_source_remove(self.again_);
    self.again_ = g_timeout_add(2000, [](gpointer keys) -> gboolean {
      auto& gone = *static_cast<PortalKeys*>(keys);
      if (gone.asking_) return G_SOURCE_CONTINUE;  // a question the old portal took along runs out first
      gone.again_ = 0;
      const bool held = gone.held_;
      gone.asked_.clear();
      gone.take(std::vector<HotkeyBinding>(gone.wanted_));
      gone.held_ = held;
      return G_SOURCE_REMOVE;
    }, &self);
  }

  static gboolean on_answer(gpointer data) {
    const std::unique_ptr<Answer> answer(static_cast<Answer*>(data));
    if (!*answer->alive) {
      close_session(answer->session);
      return G_SOURCE_REMOVE;
    }
    PortalKeys& self = *answer->keys;
    self.asking_ = false;
    self.session_ = answer->session;
    self.settled_(answer->bindings);
    // Refused, or the dialog was closed: the next time the hotkeys are looked at, the desktop is asked again.
    if (std::none_of(answer->bindings.begin(), answer->bindings.end(), [](const HotkeyBinding& b) { return b.registered; })) self.asked_.clear();
    if (self.hyprland_ && self.held_) self.hyprland_->hold(answer->bindings);
    if (!self.next_.empty()) {
      const std::vector<HotkeyBinding> next = std::exchange(self.next_, {});
      self.take(next);
    }
    return G_SOURCE_REMOVE;
  }

  // On the asking thread.
  static void ask(Answer& answer) {
    if (!HyprlandKeys::here()) wait_for_screen_question();  // Hyprland asks nothing about keys
    std::string error;
    GVariant* made = portal_ask(
        kShortcuts, "CreateSession",
        [](const char* token) {
          GVariantBuilder options;
          g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
          g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
          g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string(token));
          return g_variant_new("(a{sv})", &options);
        },
        30000, error);
    if (made) {
      const gchar* handle = nullptr;
      if (g_variant_lookup(made, "session_handle", "&s", &handle)) answer.session = handle;
      g_variant_unref(made);
    }
    std::map<std::string, std::string> given;
    if (!answer.session.empty()) {
      GVariant* bound = portal_ask(
          kShortcuts, "BindShortcuts",
          [&answer](const char* token) {
            GVariantBuilder shortcuts, options;
            g_variant_builder_init(&shortcuts, G_VARIANT_TYPE("a(sa{sv})"));
            for (const HotkeyBinding& binding : answer.bindings) {
              GVariantBuilder about;
              g_variant_builder_init(&about, G_VARIANT_TYPE_VARDICT);
              g_variant_builder_add(&about, "{sv}", "description", g_variant_new_string(description_of(binding.action)));
              const std::string trigger = binding.valid ? portal_trigger(binding.modifiers, binding.virtual_key) : std::string();
              if (!trigger.empty()) g_variant_builder_add(&about, "{sv}", "preferred_trigger", g_variant_new_string(trigger.c_str()));
              g_variant_builder_add(&shortcuts, "(sa{sv})", binding.action.c_str(), &about);
            }
            g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
            return g_variant_new("(oa(sa{sv})sa{sv})", answer.session.c_str(), &shortcuts, "", &options);
          },
          600000, error);
      if (bound) {
        GVariantIter* list = nullptr;
        if (g_variant_lookup(bound, "shortcuts", "a(sa{sv})", &list)) {
          const gchar* id = nullptr;
          GVariant* about = nullptr;
          while (g_variant_iter_next(list, "(&s@a{sv})", &id, &about)) {
            const gchar* trigger = "";
            g_variant_lookup(about, "trigger_description", "&s", &trigger);
            given[id] = trigger;
            g_variant_unref(about);
          }
          g_variant_iter_free(list);
        }
        g_variant_unref(bound);
      }
    }
    for (HotkeyBinding& binding : answer.bindings) {
      const auto found = given.find(binding.action);
      // A name without a key does nothing when the key is pressed. On Hyprland that is every name: hyprland_keys.h binds them.
      binding.registered = found != given.end() && (!binding.valid || !found->second.empty() || HyprlandKeys::here());
      // The key is the desktop's to choose, so one it changed is what the row shows.
      if (binding.registered) binding.problem = found->second;
      else if (binding.valid) binding.problem = error.empty() ? "the desktop gave it no key" : "the desktop gave no hotkeys: " + error;
    }
    if (!error.empty()) BX_LOG_WARN("global shortcuts: %s", error.c_str());
  }

  static void close_session(const std::string& session) {
    if (session.empty()) return;
    if (GDBusConnection* bus = session_bus()) {
      g_dbus_connection_call(bus, kPortal, session.c_str(), "org.freedesktop.portal.Session", "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE,
                             5000, nullptr, nullptr, nullptr);
    }
  }
  void end_session() { close_session(std::exchange(session_, {})); }

  GDBusConnection* bus_;
  Pressed pressed_;
  Settled settled_;
  guint heard_ = 0, let_go_ = 0, watch_ = 0, again_ = 0;
  std::string session_;
  std::vector<HotkeyBinding> asked_, next_, wanted_;
  std::unique_ptr<HyprlandKeys> hyprland_;
  HeldKeys down_;
  bool held_ = true, asking_ = false, lost_ = false;
  const std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// ---------------------------------------------------------------- neither
// What a shortcut of the desktop's has to run: "buffrx" only where that is this program, else its whole path.
std::string command_here() {
  const std::string self = fs::launch_path();  // the AppImage itself when this runs from one
  std::error_code failed;
  if (std::filesystem::equivalent("/usr/bin/buffrx", self, failed)) return "buffrx";
  return shell_word(self);
}

class NoKeys final : public GlobalKeys {
 public:
  explicit NoKeys(Settled settled) : settled_(std::move(settled)) {}
  const char* name() const override { return "none"; }
  void take(const std::vector<HotkeyBinding>& bindings) override {
    std::vector<HotkeyBinding> settled = bindings;
    const std::string command = command_here();
    for (HotkeyBinding& binding : settled) {
      binding.registered = false;
      if (binding.valid) binding.problem = "this desktop gives apps no hotkeys: bind \"" + command + " " + action_switch(binding.action) + "\" in its settings";
    }
    settled_(std::move(settled));
  }
  void let_go() override {}

 private:
  Settled settled_;
};

}  // namespace

std::unique_ptr<GlobalKeys> open_global_keys(bool wayland, GlobalKeys::Pressed pressed, GlobalKeys::Settled settled) {
  if (!wayland) return std::make_unique<X11Keys>(std::move(pressed), std::move(settled));
  GDBusConnection* bus = session_bus();
  if (bus && portal_version(bus) > 0) return std::make_unique<PortalKeys>(bus, std::move(pressed), std::move(settled));
  if (SwayKeys::here()) return std::make_unique<SwayKeys>(std::move(settled));
  if (GnomeKeys::here()) return std::make_unique<GnomeKeys>(command_here(), std::move(settled));
  return std::make_unique<NoKeys>(std::move(settled));
}

}  // namespace bx
