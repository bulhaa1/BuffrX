#include "tray.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

#include <gio/gio.h>

#include <cstring>
#include <vector>

#include "../../engine/tray_menu.h"
#include "../../shared/log.h"
#include "desktop_bus.h"

// The program's own icon, the file the Windows build puts into its exe. Found through the compiler's include folder (src).
__asm__(
    ".pushsection .rodata\n"
    ".globl buffrx_icon_file\n.hidden buffrx_icon_file\nbuffrx_icon_file:\n"
    ".incbin \"../src-tauri/icons/icon.ico\"\n"
    ".globl buffrx_icon_file_end\n.hidden buffrx_icon_file_end\nbuffrx_icon_file_end:\n"
    ".popsection\n");
extern "C" const uint8_t buffrx_icon_file[], buffrx_icon_file_end[];

namespace bx {
namespace {

constexpr char kItemPath[] = "/StatusNotifierItem";
constexpr char kMenuPath[] = "/StatusNotifierItem/Menu";
constexpr char kItem[] = "org.kde.StatusNotifierItem";
constexpr char kMenu[] = "com.canonical.dbusmenu";
constexpr char kWatcher[] = "org.kde.StatusNotifierWatcher";

constexpr char kInterfaces[] = R"xml(<node>
<interface name="org.kde.StatusNotifierItem">
 <property name="Category" type="s" access="read"/><property name="Id" type="s" access="read"/>
 <property name="Title" type="s" access="read"/><property name="Status" type="s" access="read"/>
 <property name="WindowId" type="i" access="read"/><property name="ItemIsMenu" type="b" access="read"/>
 <property name="IconName" type="s" access="read"/><property name="IconPixmap" type="a(iiay)" access="read"/>
 <property name="OverlayIconName" type="s" access="read"/><property name="AttentionIconName" type="s" access="read"/>
 <property name="ToolTip" type="(sa(iiay)ss)" access="read"/><property name="Menu" type="o" access="read"/>
 <method name="Activate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
 <method name="SecondaryActivate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
 <method name="ContextMenu"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
 <method name="Scroll"><arg type="i" direction="in"/><arg type="s" direction="in"/></method>
 <signal name="NewTitle"/><signal name="NewIcon"/><signal name="NewToolTip"/><signal name="NewStatus"><arg type="s"/></signal>
</interface>
<interface name="com.canonical.dbusmenu">
 <property name="Version" type="u" access="read"/><property name="TextDirection" type="s" access="read"/>
 <property name="Status" type="s" access="read"/><property name="IconThemePath" type="as" access="read"/>
 <method name="GetLayout"><arg type="i" direction="in"/><arg type="i" direction="in"/><arg type="as" direction="in"/>
  <arg type="u" direction="out"/><arg type="(ia{sv}av)" direction="out"/></method>
 <method name="GetGroupProperties"><arg type="ai" direction="in"/><arg type="as" direction="in"/><arg type="a(ia{sv})" direction="out"/></method>
 <method name="GetProperty"><arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="out"/></method>
 <method name="Event"><arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="in"/><arg type="u" direction="in"/></method>
 <method name="EventGroup"><arg type="a(isvu)" direction="in"/><arg type="ai" direction="out"/></method>
 <method name="AboutToShow"><arg type="i" direction="in"/><arg type="b" direction="out"/></method>
 <method name="AboutToShowGroup"><arg type="ai" direction="in"/><arg type="ai" direction="out"/><arg type="ai" direction="out"/></method>
 <signal name="ItemsPropertiesUpdated"><arg type="a(ia{sv})"/><arg type="a(ias)"/></signal>
 <signal name="LayoutUpdated"><arg type="u"/><arg type="i"/></signal>
</interface></node>)xml";

struct Picture {
  int size = 0;
  std::vector<uint32_t> pixels;  // 0xAARRGGBB
};

Picture decode_png(const uint8_t* data, size_t bytes) {
  Picture picture;
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_PNG);
  AVCodecContext* decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
  AVPacket* packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  if (decoder && packet && frame && av_new_packet(packet, static_cast<int>(bytes)) == 0) {
    std::memcpy(packet->data, data, bytes);
    if (avcodec_open2(decoder, codec, nullptr) == 0 && avcodec_send_packet(decoder, packet) == 0 && avcodec_send_packet(decoder, nullptr) == 0 &&
        avcodec_receive_frame(decoder, frame) == 0 && frame->format == AV_PIX_FMT_RGBA && frame->width == frame->height) {
      picture.size = frame->width;
      for (int y = 0; y < frame->height; ++y) {
        const uint8_t* row = frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0];
        for (int x = 0; x < frame->width; ++x, row += 4)
          picture.pixels.push_back(uint32_t{row[3]} << 24 | uint32_t{row[0]} << 16 | uint32_t{row[1]} << 8 | row[2]);
      }
    }
  }
  av_frame_free(&frame);
  av_packet_free(&packet);
  avcodec_free_context(&decoder);
  return picture;
}

// The sizes a tray draws: 16 to 64 pixels. The 256 pixel one would only be carried over the bus.
std::vector<Picture> program_icon() {
  std::vector<Picture> pictures;
  const uint8_t* file = buffrx_icon_file;
  const size_t bytes = static_cast<size_t>(buffrx_icon_file_end - buffrx_icon_file);
  const auto number = [&](size_t at) { return uint32_t{file[at]} | uint32_t{file[at + 1]} << 8 | uint32_t{file[at + 2]} << 16 | uint32_t{file[at + 3]} << 24; };
  for (size_t i = 0, count = bytes > 6 ? file[4] : 0; i < count && 22 + 16 * i <= bytes; ++i) {
    const size_t entry = 6 + 16 * i, length = number(entry + 8), start = number(entry + 12);
    if (file[entry] == 0 || start > bytes || length > bytes - start) continue;  // 0 means 256
    Picture picture = decode_png(file + start, length);
    if (picture.size > 0) pictures.push_back(std::move(picture));
  }
  return pictures;
}

class BusTray final : public TrayIcon {
 public:
  BusTray(GDBusConnection* bus, std::string tooltip, std::function<void(int)> on_command)
      : bus_(bus), tooltip_(std::move(tooltip)), on_command_(std::move(on_command)), icon_(program_icon()) {
    static const GDBusInterfaceVTable calls = {on_call, on_read, nullptr, {nullptr}};
    about_ = g_dbus_node_info_new_for_xml(kInterfaces, nullptr);
    if (!about_) return;
    item_ = g_dbus_connection_register_object(bus_, kItemPath, g_dbus_node_info_lookup_interface(about_, kItem), &calls, this, nullptr, nullptr);
    menu_ = g_dbus_connection_register_object(bus_, kMenuPath, g_dbus_node_info_lookup_interface(about_, kMenu), &calls, this, nullptr, nullptr);
    // A tray may start after BuffrX, or start again: each one that appears is told.
    watch_ = g_bus_watch_name_on_connection(bus_, kWatcher, G_BUS_NAME_WATCHER_FLAGS_NONE, on_watcher, on_no_watcher, this, nullptr);
  }
  ~BusTray() override {
    if (watch_) g_bus_unwatch_name(watch_);
    if (item_) g_dbus_connection_unregister_object(bus_, item_);
    if (menu_) g_dbus_connection_unregister_object(bus_, menu_);
    if (about_) g_dbus_node_info_unref(about_);
  }

  void tooltip(const std::string& text) override {
    if (text == tooltip_) return;
    tooltip_ = text;
    say(kItemPath, kItem, "NewToolTip", nullptr);
  }
  bool missing() const override { return missing_; }
  void activity(int level) override {
    if (level == level_) return;
    level_ = level;
    say(kItemPath, kItem, "NewIcon", nullptr);
  }
  void state(const TrayMenuState& state) override {
    // The running clock alone is no new menu: it is right again each time the menu opens (AboutToShow).
    const bool changed = state.buffer_state != state_.buffer_state || state.recording != state_.recording || state.quick_seconds != state_.quick_seconds;
    state_ = state;
    if (changed) say(kMenuPath, kMenu, "LayoutUpdated", g_variant_new("(ui)", ++revision_, 0));
  }

 private:
  void say(const char* path, const char* interface, const char* signal, GVariant* arguments) {
    g_dbus_connection_emit_signal(bus_, nullptr, path, interface, signal, arguments, nullptr);
  }

  static void on_watcher(GDBusConnection* bus, const gchar*, const gchar* owner, gpointer self) {
    static_cast<BusTray*>(self)->missing_ = false;
    g_dbus_connection_call(bus, owner, "/StatusNotifierWatcher", kWatcher, "RegisterStatusNotifierItem", g_variant_new("(s)", kItemPath),
                           nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
                           [](GObject* source, GAsyncResult* result, gpointer) {
                             GError* error = nullptr;
                             GVariant* answer = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
                             if (answer) {
                               g_variant_unref(answer);
                               g_clear_error(&error);
                               BX_LOG_INFO("the tray icon is shown");
                               return;
                             }
                             BX_LOG_WARN("the tray took no icon: %s", error ? error->message : "no answer");
                             g_clear_error(&error);
                           },
                           nullptr);
  }
  static void on_no_watcher(GDBusConnection*, const gchar*, gpointer self) {
    static_cast<BusTray*>(self)->missing_ = true;
    BX_LOG_NOTE("this desktop shows no tray icons now (GNOME needs its AppIndicator extension for them)");
  }

  // Menu items are known by their command; a separator and the header, which nobody can press, by their place.
  static gint32 id_of(const TrayRow& row, size_t place) { return row.command ? row.command : 100 + static_cast<gint32>(place); }

  static GVariant* properties_of(const TrayRow& row) {
    GVariantBuilder all;
    g_variant_builder_init(&all, G_VARIANT_TYPE_VARDICT);
    const auto put = [&](const char* name, GVariant* value) { g_variant_builder_add(&all, "{sv}", name, value); };
    if (row.kind == TrayRow::separator) {
      put("type", g_variant_new_string("separator"));
      return g_variant_builder_end(&all);
    }
    put("label", g_variant_new_string((row.right.empty() ? row.text : row.text + "  \xC2\xB7  " + row.right).c_str()));
    put("enabled", g_variant_new_boolean(row.kind != TrayRow::header));
    if (row.kind == TrayRow::toggle) {
      put("toggle-type", g_variant_new_string("checkmark"));
      put("toggle-state", g_variant_new_int32(row.checked ? 1 : 0));
    }
    return g_variant_builder_end(&all);
  }

  GVariant* layout(gint32 parent, gint32 depth) const {
    GVariantBuilder children;
    g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
    const std::vector<TrayRow> rows = tray_rows(state_);
    GVariant* properties = nullptr;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (parent == 0 && depth != 0)
        g_variant_builder_add(&children, "v", g_variant_new("(i@a{sv}av)", id_of(rows[i], i), properties_of(rows[i]), nullptr));
      else if (parent == id_of(rows[i], i))
        properties = properties_of(rows[i]);
    }
    if (!properties) {
      GVariantBuilder root;
      g_variant_builder_init(&root, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add(&root, "{sv}", "children-display", g_variant_new_string("submenu"));
      properties = g_variant_builder_end(&root);
    }
    return g_variant_new("(u(i@a{sv}av))", revision_, parent, properties, &children);
  }

  GVariant* group(GVariant* ids) const {
    GVariantBuilder all;
    g_variant_builder_init(&all, G_VARIANT_TYPE("a(ia{sv})"));
    const std::vector<TrayRow> rows = tray_rows(state_);
    const gsize asked = g_variant_n_children(ids);
    for (size_t i = 0; i < rows.size(); ++i) {
      bool wanted = asked == 0;  // no ids means all of them
      for (gsize k = 0; k < asked && !wanted; ++k) {
        gint32 id = 0;
        g_variant_get_child(ids, k, "i", &id);
        wanted = id == id_of(rows[i], i);
      }
      if (wanted) g_variant_builder_add(&all, "(i@a{sv})", id_of(rows[i], i), properties_of(rows[i]));
    }
    return g_variant_new("(a(ia{sv}))", &all);
  }

  GVariant* pictures() const {
    GVariantBuilder all;
    g_variant_builder_init(&all, G_VARIANT_TYPE("a(iiay)"));
    for (Picture picture : icon_) {
      if (level_ != 0) lay_tray_dot(picture.pixels.data(), picture.size, tray_dot_color(level_));
      for (uint32_t& pixel : picture.pixels) pixel = GUINT32_TO_BE(pixel);
      g_variant_builder_add(&all, "(ii@ay)", picture.size, picture.size,
                            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, picture.pixels.data(), picture.pixels.size() * 4, 1));
    }
    return g_variant_builder_end(&all);
  }

  static GVariant* on_read(GDBusConnection*, const gchar*, const gchar*, const gchar* interface, const gchar* name, GError**, gpointer data) {
    const BusTray& self = *static_cast<BusTray*>(data);
    const auto is = [name](const char* other) { return std::strcmp(name, other) == 0; };
    if (std::strcmp(interface, kMenu) == 0) {
      if (is("Version")) return g_variant_new_uint32(3);
      if (is("TextDirection")) return g_variant_new_string("ltr");
      if (is("Status")) return g_variant_new_string("normal");
      return g_variant_new_strv(nullptr, 0);  // IconThemePath
    }
    if (is("Category")) return g_variant_new_string("ApplicationStatus");
    if (is("Id") || is("Title")) return g_variant_new_string(is("Id") ? "buffrx" : "BuffrX");
    if (is("Status")) return g_variant_new_string("Active");
    if (is("WindowId")) return g_variant_new_int32(0);
    if (is("ItemIsMenu")) return g_variant_new_boolean(FALSE);
    if (is("IconPixmap")) return self.pictures();
    if (is("ToolTip")) return g_variant_new("(sa(iiay)ss)", "", nullptr, "BuffrX", self.tooltip_.c_str());
    if (is("Menu")) return g_variant_new_object_path(kMenuPath);
    return g_variant_new_string("");  // a named icon would hide the pictures, and the dot with them
  }

  static void on_call(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method, GVariant* arguments,
                      GDBusMethodInvocation* call, gpointer data) {
    BusTray& self = *static_cast<BusTray*>(data);
    const auto is = [method](const char* other) { return std::strcmp(method, other) == 0; };
    std::vector<int> pressed;
    const auto press = [&](gint32 id, const char* event) {
      if (id > 0 && id < 99 && std::strcmp(event, "clicked") == 0) pressed.push_back(id);
    };
    GVariant* answer = nullptr;
    if (is("Activate")) {
      pressed.push_back(PlatformWindow::kMenuTrayPanel);
    } else if (is("GetLayout")) {
      gint32 parent = 0, depth = 0;
      g_variant_get(arguments, "(iias)", &parent, &depth, nullptr);
      answer = self.layout(parent, depth);
    } else if (is("GetGroupProperties")) {
      GVariant* ids = g_variant_get_child_value(arguments, 0);
      answer = self.group(ids);
      g_variant_unref(ids);
    } else if (is("GetProperty")) {
      gint32 id = 0;
      const gchar* name = nullptr;
      g_variant_get(arguments, "(i&s)", &id, &name);
      const std::vector<TrayRow> rows = tray_rows(self.state_);
      for (size_t i = 0; i < rows.size() && !answer; ++i) {
        if (id_of(rows[i], i) != id) continue;
        GVariant* properties = g_variant_ref_sink(properties_of(rows[i]));
        if (GVariant* value = g_variant_lookup_value(properties, name, nullptr)) {
          answer = g_variant_new("(v)", value);
          g_variant_unref(value);
        }
        g_variant_unref(properties);
      }
      if (!answer) {
        g_dbus_method_invocation_return_error(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "no such property");
        return;
      }
    } else if (is("Event")) {
      gint32 id = 0;
      const gchar* event = nullptr;
      g_variant_get(arguments, "(i&svu)", &id, &event, nullptr, nullptr);
      press(id, event);
    } else if (is("EventGroup")) {
      GVariantIter* events = nullptr;
      g_variant_get(arguments, "(a(isvu))", &events);
      gint32 id = 0;
      const gchar* event = nullptr;
      while (g_variant_iter_next(events, "(i&svu)", &id, &event, nullptr, nullptr)) press(id, event);
      g_variant_iter_free(events);
      answer = g_variant_new("(ai)", nullptr);
    } else if (is("AboutToShow")) {
      answer = g_variant_new("(b)", self.state_.recording);  // only the recording's clock moves without a word
    } else if (is("AboutToShowGroup")) {
      answer = g_variant_new("(aiai)", nullptr, nullptr);
    }
    g_dbus_method_invocation_return_value(call, answer);
    // Last: a press may end the engine, and this icon with it.
    const std::function<void(int)> on_command = self.on_command_;
    for (const int command : pressed) on_command(command);
  }

  GDBusConnection* bus_;
  std::string tooltip_;
  std::function<void(int)> on_command_;
  const std::vector<Picture> icon_;
  GDBusNodeInfo* about_ = nullptr;
  guint item_ = 0, menu_ = 0, watch_ = 0;
  guint32 revision_ = 1;
  bool missing_ = false;
  int level_ = 0;
  TrayMenuState state_;
};

}  // namespace

std::unique_ptr<TrayIcon> open_tray_icon(const std::string& tooltip, std::function<void(int)> on_command) {
  GDBusConnection* bus = session_bus();
  if (!bus) return nullptr;
  return std::make_unique<BusTray>(bus, tooltip, std::move(on_command));
}

}  // namespace bx
