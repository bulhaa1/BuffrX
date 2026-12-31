// The notice card on Linux is the desktop's own notification, with BuffrX's sound, a picture of what was saved and buttons for it.
// The desktop decides about fullscreen games: GNOME and KDE both hold ordinary notifications back over one.
// Everything about the card on screen belongs to the window thread; show() and toggle() only hand their work to it.
#include "../../engine/toast.h"

#include <gio/gio.h>

#include <cstdint>
#include <cstring>
#include <memory>

#include "../../engine/play_sound.h"
#include "../../shared/log.h"
#include "desktop_bus.h"
#include "notice_card.h"

namespace bx {
namespace {

constexpr char kName[] = "org.freedesktop.Notifications";
constexpr char kPath[] = "/org/freedesktop/Notifications";
constexpr guint kPosterWaitMs = 700;  // a card is not held back longer than this for its picture

struct Notice {
  ToastKind kind = ToastKind::info;
  std::string title, detail;
  NoticeData data;
  bool through = false;  // over a game too: "critical" is what a desktop lets through
  bool keep = false;     // stays in the desktop's list
  int hold_ms = 5000;
};

Toast* g_toast = nullptr;                // null before create() and after destroy()
std::shared_ptr<const Notice> g_notice;  // the newest one, on screen or on its way
uint64_t g_sequence = 0;                 // counts them: an answer about an older one is dropped
uint32_t g_shown = 0;                    // the desktop's number of the card on screen, which the next one replaces
bool g_sent = false;                     // g_notice was given to the desktop
bool g_markup = true;                    // until the desktop says otherwise
bool g_reply_pending = false;            // a Notify is on its way; its reply carries the new card's number
uint64_t g_reply_sequence = 0;           // which notice that reply belongs to
uint32_t g_replacing = 0;                // the old number that reply may close on the way
guint g_closing = 0, g_waiting = 0;      // the timers that take the card away, and that end the wait for its picture
guint g_pressed = 0, g_closed = 0;       // the subscriptions
GDBusConnection* g_bus = nullptr;        // the connection the subscriptions belong to

void on_window_thread(std::function<void()> work) {
  g_idle_add_full(
      G_PRIORITY_DEFAULT,
      [](gpointer data) -> gboolean {
        if (g_toast) (*static_cast<std::function<void()>*>(data))();
        return G_SOURCE_REMOVE;
      },
      new std::function<void()>(std::move(work)), [](gpointer data) { delete static_cast<std::function<void()>*>(data); });
}

void stop_timer(guint& timer) {
  if (timer) g_source_remove(timer);
  timer = 0;
}

void close_card() {
  stop_timer(g_closing);
  stop_timer(g_waiting);
  ++g_sequence;
  g_reply_pending = false;
  g_replacing = 0;
  g_notice.reset();
  const uint32_t id = std::exchange(g_shown, 0);
  GDBusConnection* bus = id ? session_bus() : nullptr;
  if (bus) g_dbus_connection_call(bus, kName, kPath, kName, "CloseNotification", g_variant_new("(u)", id), nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
}

// A desktop leaves a "critical" card up until someone clicks it away, so BuffrX takes its own card back.
void let_go_after(int ms) {
  stop_timer(g_closing);
  g_closing = g_timeout_add(static_cast<guint>(ms), [](gpointer) -> gboolean {
    g_closing = 0;
    close_card();
    return G_SOURCE_REMOVE;
  }, nullptr);
}

struct ShownReply {
  uint64_t sequence;
  int hold_ms;
};

void on_shown(GObject* bus, GAsyncResult* result, gpointer data) {
  const std::unique_ptr<ShownReply> reply(static_cast<ShownReply*>(data));
  if (reply->sequence == g_reply_sequence) g_reply_pending = false;
  GVariant* answer = g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), result, nullptr);
  if (!answer) {  // nothing shows notifications here (Game Mode): its key works for as long as it would have been up
    if (g_toast && g_notice && reply->sequence == g_sequence) let_go_after(reply->hold_ms);
    return;
  }
  guint32 id = 0;
  g_variant_get(answer, "(u)", &id);
  g_variant_unref(answer);
  const bool wanted = g_toast && g_notice;
  if (wanted && reply->sequence != g_sequence && !g_sent) {  // the newer card still waits for its picture: it replaces this one
    g_shown = id;
    return;
  }
  if (!wanted || reply->sequence != g_sequence) {  // hidden, ended, or a newer card was sent before this one had a number
    // Two cards sent in place of the same old one share its number: that is the newer card by now.
    if (id && !(wanted && id == g_replacing)) {
      g_dbus_connection_call(G_DBUS_CONNECTION(bus), kName, kPath, kName, "CloseNotification", g_variant_new("(u)", id), nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
    }
    return;
  }
  g_shown = id;
  g_replacing = 0;
  let_go_after(reply->hold_ms);
}

void bind_bus(GDBusConnection* bus);

void send(const std::shared_ptr<const Toast::Poster>& poster) {
  GDBusConnection* bus = session_bus();
  stop_timer(g_waiting);
  if (!g_notice || g_sent) return;
  if (!bus) {  // no session bus: keep the notice for its key, and let it expire as one with no card
    bind_bus(nullptr);
    g_sent = true;
    let_go_after(g_notice->hold_ms);
    return;
  }
  bind_bus(bus);
  g_sent = true;
  const Notice& notice = *g_notice;
  GVariantBuilder actions, hints;
  g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
  for (const auto& [id, label] : notice_actions(notice.data)) {
    g_variant_builder_add(&actions, "s", id.c_str());
    g_variant_builder_add(&actions, "s", label.c_str());
  }
  g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(notice.through ? 2 : 1));
  g_variant_builder_add(&hints, "{sv}", "transient", g_variant_new_boolean(!notice.keep));
  g_variant_builder_add(&hints, "{sv}", "suppress-sound", g_variant_new_boolean(TRUE));  // it has its own
  g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string(kDesktopId));
  if (poster && poster->valid()) {
    // Width, height, bytes a row, alpha, bits a colour, colours, and the rows as red, green, blue.
    std::vector<uint8_t> rows(static_cast<size_t>(poster->width) * poster->height * 3);
    for (size_t from = 0, to = 0; to < rows.size(); from += 4, to += 3) {
      rows[to] = poster->pixels[from + 2];
      rows[to + 1] = poster->pixels[from + 1];
      rows[to + 2] = poster->pixels[from];
    }
    g_variant_builder_add(&hints, "{sv}", "image-data",
                          g_variant_new("(iiibii@ay)", poster->width, poster->height, poster->width * 3, FALSE, 8, 3,
                                        g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, rows.data(), rows.size(), 1)));
  }
  const std::string body = notice_body(notice.detail, notice.data, g_toast->expand_key ? display_shortcut(g_toast->expand_key()) : std::string());
  g_replacing = g_shown;
  g_reply_sequence = g_sequence;
  g_reply_pending = true;
  g_dbus_connection_call(bus, kName, kPath, kName, "Notify",
                         g_variant_new("(susssasa{sv}i)", "BuffrX", g_shown, kDesktopId, tr_message(notice.title).c_str(),
                                       (g_markup ? notice_markup(body) : body).c_str(), &actions, &hints, notice.hold_ms),
                         G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, on_shown, new ShownReply{g_sequence, notice.hold_ms});
}

void present(std::shared_ptr<const Notice> notice) {
  ++g_sequence;
  g_notice = std::move(notice);
  g_sent = false;
  stop_timer(g_waiting);
  stop_timer(g_closing);  // the card before this one; its end would take this one along
  if (g_notice->data.files.empty() || !g_toast->load_poster) return send(nullptr);
  g_waiting = g_timeout_add(kPosterWaitMs, [](gpointer) -> gboolean {
    g_waiting = 0;
    send(nullptr);
    return G_SOURCE_REMOVE;
  }, nullptr);
  g_toast->load_poster(g_notice->data.files.back().path, [sequence = g_sequence](std::shared_ptr<const Toast::Poster> poster) {
    if (g_toast && sequence == g_sequence) send(poster);
  });
}

void say(ToastKind kind, const std::string& title, const std::string& detail) {
  auto notice = std::make_shared<Notice>();
  notice->kind = kind;
  notice->title = title;
  notice->detail = detail;
  notice->hold_ms = notice_hold_ms(kind, kind != ToastKind::warning, 5);
  present(std::move(notice));
}

void act(const std::string& action) {
  if (!g_notice) return;
  const NoticeData data = g_notice->data;
  close_card();
  std::vector<std::string> files;
  for (const NoticeFile& file : data.files) files.push_back(file.path);
  if (action == "undo") {
    Json args = Json::object();
    args.set("session", Json(data.session));
    args.set("marker_id", Json(data.marker));
    if (g_toast->command) g_toast->command("markers.remove", args, [](bool ok, const Json&, const std::string& error) {
      if (g_toast) say(ok ? ToastKind::success : ToastKind::warning, ok ? N_("Marker removed") : N_("The marker is still there"), ok ? "" : error);
    });
  } else if (action == "copy" && !files.empty()) {
    Json args = Json::object();
    args.set("file", Json(files.front()));
    if (g_toast->command) g_toast->command("clips.copy", args, [](bool ok, const Json&, const std::string& error) {
      if (g_toast) say(ok ? ToastKind::success : ToastKind::warning, ok ? N_("Copied") : N_("Not copied"), ok ? "" : error);
    });
  } else if (action == "star" && !files.empty()) {
    if (g_toast->favorite && !g_toast->favorite(files.front(), false)) g_toast->favorite(files.front(), true);
  } else if (g_toast->open) {
    g_toast->open(files, action == "share" && !files.empty());
  }
}

void on_pressed(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer) {
  guint32 id = 0;
  const gchar* action = nullptr;
  g_variant_get(parameters, "(u&s)", &id, &action);
  if (id != 0 && id == g_shown && action) act(action);
}

// Put away by the person, or by the desktop when its own time was up.
void on_closed(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* parameters, gpointer) {
  guint32 id = 0, reason = 0;
  g_variant_get(parameters, "(uu)", &id, &reason);
  if (id == 0 || id != g_shown) return;
  if (notice_close_is_replacement(id, g_replacing, g_reply_pending)) return;  // the old card, replaced by the new one on its way
  g_shown = 0;
  if (!g_sent) return;  // the next one is on its way
  stop_timer(g_closing);
  g_notice.reset();
}

void on_capabilities(GObject* bus, GAsyncResult* result, gpointer) {
  GVariant* answer = g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), result, nullptr);
  if (!answer) return;
  gchar** able = nullptr;
  g_variant_get(answer, "(^as)", &able);
  g_markup = g_strv_contains(able, "body-markup");
  g_strfreev(able);
  g_variant_unref(answer);
}

// Points the card at the session bus it is on now: a bus that went away and came back has a new connection.
void bind_bus(GDBusConnection* bus) {
  if (g_bus == bus) return;
  if (g_bus && !g_dbus_connection_is_closed(g_bus)) {
    if (g_pressed) g_dbus_connection_signal_unsubscribe(g_bus, g_pressed);
    if (g_closed) g_dbus_connection_signal_unsubscribe(g_bus, g_closed);
  }
  g_bus = bus;
  g_pressed = g_closed = 0;
  if (!bus) return;
  g_pressed = g_dbus_connection_signal_subscribe(bus, kName, kName, "ActionInvoked", kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_pressed, nullptr, nullptr);
  g_closed = g_dbus_connection_signal_subscribe(bus, kName, kName, "NotificationClosed", kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_closed, nullptr, nullptr);
  g_dbus_connection_call(bus, kName, kPath, kName, "GetCapabilities", nullptr, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, on_capabilities, nullptr);
}

}  // namespace

bool fullscreen_app_running() { return false; }  // the desktop knows, and holds the card back itself

Toast::~Toast() { destroy(); }

bool Toast::create(const std::string&) {
  g_toast = this;
  bind_bus(session_bus());  // without a bus the notice still exists for its key and its timer
  return true;
}

void Toast::destroy() {
  if (g_toast != this) return;
  close_card();
  g_toast = nullptr;
  bind_bus(nullptr);
}

void Toast::disable() {
  if (g_toast == this && g_notice) close_card();
}

void Toast::toggle(bool) {
  on_window_thread([] {
    if (g_notice) act(notice_key_action(g_notice->data));
  });
}

void Toast::set_sound_resolver(std::function<SoundBytes(ToastChime)> resolver) { sound_resolver_ = std::move(resolver); }

void Toast::show(ToastKind kind, const std::string& title, const std::string& detail, ToastChime chime, bool sound_enabled,
                 const ToastColors&, bool show_over_fullscreen, bool panel_in_front, bool compact, bool capture_active,
                 bool sound_while_capturing, bool cards_enabled, int seconds, NoticeData data) {
  // A card that offers something (undo, the saves of a game) is shown over the panel too, as on Windows.
  if (data.expandable() || data.recap()) panel_in_front = false;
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
  if (decision != ToastCardDecision::draw) return;
  auto notice = std::make_shared<Notice>();
  notice->kind = kind;
  notice->title = title;
  notice->detail = detail;
  notice->data = std::move(data);
  // Over a game only what the person asked to see there, and warnings, as on Windows.
  notice->through = kind == ToastKind::warning || show_over_fullscreen;
  notice->keep = kind == ToastKind::warning;
  notice->hold_ms = notice_hold_ms(kind, compact, seconds, notice->data.recap());
  on_window_thread([notice] { present(notice); });
}

}  // namespace bx
