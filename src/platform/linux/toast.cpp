// The notice card on Linux is the desktop's own notification, with BuffrX's sound. The desktop decides about fullscreen games: GNOME
// and KDE both hold ordinary notifications back over one.
#include "../../engine/toast.h"

#include <gio/gio.h>

#include <atomic>

#include "../../engine/play_sound.h"
#include "../../shared/log.h"
#include "desktop_bus.h"

namespace bx {
namespace {

// The card on screen, which the next one replaces.
std::atomic<uint32_t> g_shown{0};
guint g_closing = 0;  // the window thread's timer that takes it away

// A desktop leaves a "critical" card up until someone clicks it away, so BuffrX takes its own card back.
gboolean on_time_up(gpointer) {
  g_closing = 0;
  const uint32_t id = g_shown.exchange(0);
  if (id != 0) {
    if (GDBusConnection* bus = session_bus()) {
      g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                             "CloseNotification", g_variant_new("(u)", id), nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
    }
  }
  return G_SOURCE_REMOVE;
}

void on_shown(GObject* bus, GAsyncResult* result, gpointer hold_ms) {
  GVariant* answer = g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), result, nullptr);
  if (!answer) return;
  guint32 id = 0;
  g_variant_get(answer, "(u)", &id);
  g_shown = id;
  if (g_closing) g_source_remove(g_closing);
  g_closing = g_timeout_add(GPOINTER_TO_UINT(hold_ms), on_time_up, nullptr);
  g_variant_unref(answer);
}

void on_pressed(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer data) {
  guint32 id = 0;
  g_variant_get(parameters, "(u&s)", &id, nullptr);
  if (id != 0 && id == g_shown) (*static_cast<std::function<void()>*>(data))();
}

}  // namespace

bool fullscreen_app_running() { return false; }  // the desktop knows, and holds the card back itself

Toast::~Toast() { destroy(); }

bool Toast::create(std::function<void()> on_click, const std::string&) {
  on_click_ = std::move(on_click);
  GDBusConnection* bus = session_bus();
  if (!bus) return false;
  subscription_ = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.Notifications", "org.freedesktop.Notifications", "ActionInvoked",
                                                     "/org/freedesktop/Notifications", nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_pressed,
                                                     &on_click_, nullptr);
  return true;
}

void Toast::destroy() {
  if (g_closing) {
    g_source_remove(g_closing);
    g_closing = 0;
  }
  if (subscription_) {
    if (GDBusConnection* bus = session_bus()) g_dbus_connection_signal_unsubscribe(bus, subscription_);
  }
  subscription_ = 0;
}

void Toast::set_sound_resolver(std::function<SoundBytes(ToastChime)> resolver) { sound_resolver_ = std::move(resolver); }

void Toast::show(ToastKind kind, const std::string& title, const std::string& detail, ToastChime chime, bool sound_enabled,
                 const ToastColors&, bool show_over_fullscreen, bool panel_in_front, bool compact, bool capture_active,
                 bool sound_while_capturing, bool cards_enabled) {
  const ToastCardDecision decision = toast_card_decision(kind, false, show_over_fullscreen, panel_in_front, cards_enabled);
  const bool chimes = toast_chime_plays(decision, chime, sound_enabled, capture_active, sound_while_capturing);
  BX_LOG_INFO("notice \"%s\": card=%s chime=%s", title.c_str(),
              decision == ToastCardDecision::draw          ? "shown"
              : decision == ToastCardDecision::skip_hidden ? "suppressed (cards hidden)"
                                                           : "suppressed (panel in front)",
              chimes ? "played" : toast_plays_sound(chime) ? "silent" : "none asked");
  if (chimes) {
    SoundBytes sound = sound_resolver_ ? sound_resolver_(chime) : SoundBytes();
    if (!sound) {
      SoundEvent event = SoundEvent::saved;
      if (sound_event_of(chime, event)) sound = set_sound("wood", event);
    }
    play_sound(sound);
  }
  GDBusConnection* bus = session_bus();
  if (decision != ToastCardDecision::draw || !bus) return;
  GVariantBuilder actions, hints;
  g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
  g_variant_builder_add(&actions, "s", "default");
  g_variant_builder_add(&actions, "s", "Open BuffrX");
  g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
  // Over a game only what the person asked to see there, and warnings, as on Windows: "critical" is what a desktop lets through.
  const bool through = kind == ToastKind::warning || show_over_fullscreen;
  g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(through ? 2 : 1));
  g_variant_builder_add(&hints, "{sv}", "transient", g_variant_new_boolean(kind != ToastKind::warning));  // not kept in the list
  g_variant_builder_add(&hints, "{sv}", "suppress-sound", g_variant_new_boolean(TRUE));                   // it has its own
  g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string(kDesktopId));
  // Longer than on Windows: a desktop slides its cards in and out, and a warning is whole sentences.
  const gint32 hold_ms = compact ? 2500 : kind == ToastKind::update ? 8000 : kind == ToastKind::warning ? 10000 : 3500;
  g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify",
                         g_variant_new("(susssasa{sv}i)", "BuffrX", g_shown.load(), kDesktopId, title.c_str(), detail.c_str(), &actions,
                                       &hints, hold_ms),
                         G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, on_shown, GUINT_TO_POINTER(hold_ms));
}

}  // namespace bx
