// The clipboard. A program without a window has two ways to it on Linux: the data-control protocol that KDE, Hyprland, Sway and the
// like give clipboard managers, and an X11 selection, which is X11's own way and reaches GNOME's Wayland clipboard through XWayland.
// Whoever pastes asks the owner for the bytes, so they are kept here until somebody else copies.
#include <fcntl.h>
#include <glib-unix.h>
#include <poll.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xcb/xcb.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "../../engine/platform.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "clipboard_offer.h"

namespace bx {
namespace {

using Offer = std::shared_ptr<const ClipboardOffer>;

// ---------------------------------------------------------------- data control
// Two protocols with the same messages under two names: ext-data-control-v1 and the wlroots one it replaces. The tables are what
// wayland-scanner would write, and are filled in once with the names the compositor has.
struct Control {
  wl_interface manager{}, device{}, source{}, offer{};
  std::string names[4];
  const wl_interface* source_type[1] = {&source};
  const wl_interface* device_types[2] = {&device, &wl_seat_interface};
  const wl_interface* offer_type[1] = {&offer};
  const wl_interface* nothing[2] = {nullptr, nullptr};
  wl_message manager_calls[3] = {{"create_data_source", "n", source_type}, {"get_data_device", "no", device_types}, {"destroy", "", nothing}};
  wl_message device_calls[2] = {{"set_selection", "?o", source_type}, {"destroy", "", nothing}};
  wl_message device_events[3] = {{"data_offer", "n", offer_type}, {"selection", "?o", offer_type}, {"finished", "", nothing}};
  wl_message source_calls[2] = {{"offer", "s", nothing}, {"destroy", "", nothing}};
  wl_message source_events[2] = {{"send", "sh", nothing}, {"cancelled", "", nothing}};
  wl_message offer_calls[2] = {{"receive", "sh", nothing}, {"destroy", "", nothing}};
  wl_message offer_events[1] = {{"offer", "s", nothing}};

  void name(const std::string& prefix, const std::string& suffix) {
    const char* parts[4] = {"manager", "device", "source", "offer"};
    for (int i = 0; i < 4; ++i) names[i] = prefix + parts[i] + suffix;
    manager = {names[0].c_str(), 1, 3, manager_calls, 0, nullptr};
    device = {names[1].c_str(), 1, 2, device_calls, 3, device_events};
    source = {names[2].c_str(), 1, 2, source_calls, 2, source_events};
    offer = {names[3].c_str(), 1, 2, offer_calls, 1, offer_events};
  }
};

// What a paste reads. On its own thread: the reader may be slow. One that stops reading is given up on after half a minute.
void write_to(int descriptor, Offer offer, std::string type) {
  std::thread([descriptor, offer = std::move(offer), type = std::move(type)] {
    fcntl(descriptor, F_SETFL, fcntl(descriptor, F_GETFL) | O_NONBLOCK);
    if (const std::string* bytes = offer->find(type)) {
      for (size_t at = 0; at < bytes->size();) {
        const ssize_t wrote = write(descriptor, bytes->data() + at, bytes->size() - at);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote < 0 && errno == EAGAIN) {
          pollfd room{descriptor, POLLOUT, 0};
          if (poll(&room, 1, 30000) > 0) continue;
          break;
        }
        if (wrote <= 0) break;
        at += static_cast<size_t>(wrote);
      }
    }
    close(descriptor);
  }).detach();
}

class WaylandClipboard {
 public:
  // Null when this is no Wayland session or its compositor keeps the clipboard to itself (GNOME).
  static std::unique_ptr<WaylandClipboard> open() {
    auto self = std::unique_ptr<WaylandClipboard>(new WaylandClipboard());
    self->display_ = wl_display_connect(nullptr);
    if (!self->display_) return nullptr;
    wl_registry* registry = wl_display_get_registry(self->display_);
    static const wl_registry_listener globals = {on_global, [](void*, wl_registry*, uint32_t) {}};
    wl_registry_add_listener(registry, &globals, self.get());
    wl_display_roundtrip(self->display_);
    if (self->seat_ && self->found_) {
      self->control_.name(self->ext_ ? "ext_data_control_" : "zwlr_data_control_", "_v1");
      auto* manager = static_cast<wl_proxy*>(wl_registry_bind(registry, self->found_, &self->control_.manager, 1));
      self->manager_ = manager;
      self->device_ = wl_proxy_marshal_flags(manager, 1, &self->control_.device, 1, 0, nullptr, self->seat_);
      wl_proxy_add_dispatcher(self->device_, on_device, nullptr, self.get());
    }
    wl_registry_destroy(registry);
    if (!self->device_) return nullptr;
    wl_display_flush(self->display_);
    self->watch_ = g_unix_fd_add(wl_display_get_fd(self->display_), static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR), on_ready, self.get());
    return self;
  }
  ~WaylandClipboard() {
    if (watch_) g_source_remove(watch_);
    if (display_) wl_display_disconnect(display_);
  }
  bool alive() const { return watch_ != 0; }

  bool put(Offer offer) {
    wl_proxy* source = wl_proxy_marshal_flags(manager_, 0, &control_.source, 1, 0, nullptr);
    if (!source) return false;
    wl_proxy_add_dispatcher(source, on_source, nullptr, this);
    for (const auto& form : offer->forms) wl_proxy_marshal_flags(source, 0, nullptr, 1, 0, form.first.c_str());
    offers_[source] = std::move(offer);
    wl_proxy_marshal_flags(device_, 0, nullptr, 1, 0, source);
    wl_display_flush(display_);
    return wl_display_get_error(display_) == 0;
  }

  // Asked of the compositor, so a copy made elsewhere a moment ago already counts.
  bool holds() { return wl_display_roundtrip(display_) >= 0 && !offers_.empty(); }

 private:
  static void on_global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
    auto& self = *static_cast<WaylandClipboard*>(data);
    if (std::strcmp(interface, "wl_seat") == 0 && !self.seat_) {
      self.seat_ = static_cast<wl_proxy*>(wl_registry_bind(registry, name, &wl_seat_interface, 1));
    } else if (std::strcmp(interface, "ext_data_control_manager_v1") == 0) {
      self.found_ = name;
      self.ext_ = true;
    } else if (std::strcmp(interface, "zwlr_data_control_manager_v1") == 0 && !self.ext_) {
      self.found_ = name;
    }
  }
  static int on_device(const void*, void* target, uint32_t event, const wl_message*, wl_argument* arguments) {
    auto& self = *static_cast<WaylandClipboard*>(wl_proxy_get_user_data(static_cast<wl_proxy*>(target)));
    // What others copy is announced to every clipboard manager; it is not read, only let go of.
    if (event == 0 && arguments[0].o) {
      auto* offer = reinterpret_cast<wl_proxy*>(arguments[0].o);
      wl_proxy_add_dispatcher(offer, [](const void*, void*, uint32_t, const wl_message*, wl_argument*) { return 0; }, nullptr, nullptr);
      if (self.seen_) wl_proxy_marshal_flags(self.seen_, 1, nullptr, 1, WL_MARSHAL_FLAG_DESTROY);
      self.seen_ = offer;
    }
    return 0;
  }
  static int on_source(const void*, void* target, uint32_t event, const wl_message*, wl_argument* arguments) {
    auto* source = static_cast<wl_proxy*>(target);
    auto& self = *static_cast<WaylandClipboard*>(wl_proxy_get_user_data(source));
    if (event == 0) {
      const auto found = self.offers_.find(source);
      if (found != self.offers_.end() && found->second) write_to(arguments[1].h, found->second, arguments[0].s);
      else close(arguments[1].h);
    } else {  // somebody else copied
      self.offers_.erase(source);
      wl_proxy_marshal_flags(source, 1, nullptr, 1, WL_MARSHAL_FLAG_DESTROY);
    }
    return 0;
  }
  static gboolean on_ready(gint, GIOCondition condition, gpointer data) {
    auto& self = *static_cast<WaylandClipboard*>(data);
    if (!(condition & (G_IO_HUP | G_IO_ERR)) && wl_display_dispatch(self.display_) >= 0) {
      wl_display_flush(self.display_);
      return G_SOURCE_CONTINUE;
    }
    self.watch_ = 0;
    return G_SOURCE_REMOVE;
  }

  Control control_;
  wl_display* display_ = nullptr;
  wl_proxy *seat_ = nullptr, *manager_ = nullptr, *device_ = nullptr, *seen_ = nullptr;
  uint32_t found_ = 0;
  bool ext_ = false;
  guint watch_ = 0;
  std::map<wl_proxy*, Offer> offers_;
};

// ---------------------------------------------------------------- X11
class X11Clipboard {
 public:
  static std::unique_ptr<X11Clipboard> open() {
    auto self = std::unique_ptr<X11Clipboard>(new X11Clipboard());
    self->connection_ = xcb_connect(nullptr, nullptr);
    if (xcb_connection_has_error(self->connection_)) return nullptr;
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(self->connection_)).data;
    self->window_ = xcb_generate_id(self->connection_);
    xcb_create_window(self->connection_, 0, self->window_, screen->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, nullptr);
    self->clipboard_ = self->atom("CLIPBOARD");
    self->targets_ = self->atom("TARGETS");
    self->incr_ = self->atom("INCR");
    self->watch_ = g_unix_fd_add(xcb_get_file_descriptor(self->connection_), static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR), on_ready, self.get());
    return self;
  }
  ~X11Clipboard() {
    if (watch_) g_source_remove(watch_);
    xcb_disconnect(connection_);
  }
  bool alive() const { return watch_ != 0; }

  bool put(Offer offer) {
    offer_ = std::move(offer);
    types_.clear();
    for (const auto& form : offer_->forms) types_[atom(form.first.c_str())] = form.first;
    xcb_set_selection_owner(connection_, window_, clipboard_, XCB_CURRENT_TIME);
    xcb_get_selection_owner_reply_t* owner = xcb_get_selection_owner_reply(connection_, xcb_get_selection_owner(connection_, clipboard_), nullptr);
    const bool ours = owner && owner->owner == window_;
    std::free(owner);
    pump_now();  // what came in between is in xcb's own queue
    return ours;
  }

  bool holds() {
    xcb_get_selection_owner_reply_t* owner = xcb_get_selection_owner_reply(connection_, xcb_get_selection_owner(connection_, clipboard_), nullptr);
    const bool ours = owner && owner->owner == window_;
    std::free(owner);
    pump_now();
    return ours;
  }

 private:
  // A paste too large for one message: the reader takes a piece away and is given the next one, until an empty one ends it.
  struct Transfer {
    xcb_window_t to;
    xcb_atom_t property, type;
    Offer offer;
    const std::string* bytes;
    size_t at = 0;
    uint64_t touched_ms = 0;
  };
  static constexpr size_t kPiece = 192 * 1024;
  static constexpr uint64_t kTransferTimeoutMs = 60000;
  static constexpr size_t kMaxTransfers = 8;

  void prune_transfers(uint64_t now) {
    transfers_.erase(std::remove_if(transfers_.begin(), transfers_.end(),
                                    [now](const Transfer& transfer) { return now >= transfer.touched_ms && now - transfer.touched_ms > kTransferTimeoutMs; }),
                     transfers_.end());
    while (transfers_.size() >= kMaxTransfers) transfers_.erase(transfers_.begin());
  }

  xcb_atom_t atom(const char* name) {
    xcb_intern_atom_reply_t* reply = xcb_intern_atom_reply(connection_, xcb_intern_atom(connection_, 0, static_cast<uint16_t>(std::strlen(name)), name), nullptr);
    const xcb_atom_t made = reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
    std::free(reply);
    return made;
  }

  void answer(const xcb_selection_request_event_t& asked) {
    xcb_selection_notify_event_t done{};
    done.response_type = XCB_SELECTION_NOTIFY;
    done.time = asked.time;
    done.requestor = asked.requestor;
    done.selection = asked.selection;
    done.target = asked.target;
    done.property = asked.property ? asked.property : asked.target;  // an old program names none
    const auto type = types_.find(asked.target);
    if (offer_ && asked.target == targets_) {
      std::vector<xcb_atom_t> all = {targets_};
      for (const auto& one : types_) all.push_back(one.first);
      xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, asked.requestor, done.property, XCB_ATOM_ATOM, 32, static_cast<uint32_t>(all.size()), all.data());
    } else if (offer_ && type != types_.end()) {
      const std::string* bytes = offer_->find(type->second);
      if (!bytes) {
        done.property = XCB_ATOM_NONE;
      } else if (bytes->size() <= kPiece) {
        xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, asked.requestor, done.property, asked.target, 8, static_cast<uint32_t>(bytes->size()), bytes->data());
      } else {
        const uint64_t now = uptime_ms();
        prune_transfers(now);
        const uint32_t watch = XCB_EVENT_MASK_PROPERTY_CHANGE, size = static_cast<uint32_t>(bytes->size());
        xcb_change_window_attributes(connection_, asked.requestor, XCB_CW_EVENT_MASK, &watch);
        xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, asked.requestor, done.property, incr_, 32, 1, &size);
        transfers_.push_back(Transfer{asked.requestor, done.property, asked.target, offer_, bytes, 0, now});
      }
    } else {
      done.property = XCB_ATOM_NONE;  // not in that form
    }
    char event[32] = {};
    std::memcpy(event, &done, sizeof(done));
    xcb_send_event(connection_, 0, asked.requestor, 0, event);
  }

  void next_piece(const xcb_property_notify_event_t& taken) {
    if (taken.state != XCB_PROPERTY_DELETE) return;
    for (size_t i = 0; i < transfers_.size(); ++i) {
      Transfer& transfer = transfers_[i];
      if (transfer.to != taken.window || transfer.property != taken.atom) continue;
      const size_t length = std::min(kPiece, transfer.bytes->size() - transfer.at);
      xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, transfer.to, transfer.property, transfer.type, 8, static_cast<uint32_t>(length),
                          transfer.bytes->data() + transfer.at);
      transfer.at += length;
      transfer.touched_ms = uptime_ms();
      if (length == 0) transfers_.erase(transfers_.begin() + static_cast<ptrdiff_t>(i));
      return;
    }
  }

  void pump() {
    while (xcb_generic_event_t* event = xcb_poll_for_event(connection_)) {
      const uint8_t kind = event->response_type & 0x7f;
      if (kind == XCB_SELECTION_REQUEST) answer(reinterpret_cast<const xcb_selection_request_event_t&>(*event));
      else if (kind == XCB_PROPERTY_NOTIFY) next_piece(reinterpret_cast<const xcb_property_notify_event_t&>(*event));
      else if (kind == XCB_SELECTION_CLEAR) offer_.reset();  // somebody else copied; a paste under way keeps its own hold
      std::free(event);
    }
    xcb_flush(connection_);
  }
  void pump_now() {
    pump();
    if (xcb_connection_has_error(connection_) && watch_) g_source_remove(std::exchange(watch_, 0));
  }
  static gboolean on_ready(gint, GIOCondition, gpointer data) {
    auto& self = *static_cast<X11Clipboard*>(data);
    self.pump();
    if (!xcb_connection_has_error(self.connection_)) return G_SOURCE_CONTINUE;
    self.watch_ = 0;
    return G_SOURCE_REMOVE;
  }

  xcb_connection_t* connection_ = nullptr;
  xcb_window_t window_ = 0;
  xcb_atom_t clipboard_ = 0, targets_ = 0, incr_ = 0;
  guint watch_ = 0;
  Offer offer_;
  std::map<xcb_atom_t, std::string> types_;
  std::vector<Transfer> transfers_;
};

// The window thread's own.
std::unique_ptr<WaylandClipboard> g_wayland;
std::unique_ptr<X11Clipboard> g_x11;

std::mutex g_copied_mutex;
std::string g_copied;

// The connections live on the window thread, whoever copies: `put` is run there and waited for.
bool put_on_window_thread(Offer offer) {
  struct Job {
    Offer offer;
    std::mutex mutex;
    std::condition_variable done;
    bool finished = false, ok = false;
  };
  auto* job = new std::shared_ptr<Job>(std::make_shared<Job>());
  const std::shared_ptr<Job> kept = *job;
  kept->offer = std::move(offer);
  g_main_context_invoke_full(
      nullptr, G_PRIORITY_HIGH,
      [](gpointer data) -> gboolean {
        Job& job = **static_cast<std::shared_ptr<Job>*>(data);
        bool ok = false;
        if (g_wayland && !g_wayland->alive()) g_wayland.reset();
        if (g_x11 && !g_x11->alive()) g_x11.reset();
        if (!g_wayland && !g_x11 && !(g_wayland = WaylandClipboard::open())) g_x11 = X11Clipboard::open();
        if (g_wayland) ok = g_wayland->put(job.offer);
        else if (g_x11) ok = g_x11->put(job.offer);
        if (!ok) BX_LOG_WARN("this desktop has no clipboard BuffrX can write to");
        const std::lock_guard<std::mutex> lock(job.mutex);
        job.finished = true;
        job.ok = ok;
        job.done.notify_all();
        return G_SOURCE_REMOVE;
      },
      job, [](gpointer data) { delete static_cast<std::shared_ptr<Job>*>(data); });
  std::unique_lock<std::mutex> lock(kept->mutex);
  kept->done.wait_for(lock, std::chrono::seconds(3), [&] { return kept->finished; });
  return kept->ok;
}

}  // namespace

bool clipboard_is_ours() {
  return (g_wayland && g_wayland->alive() && g_wayland->holds()) || (g_x11 && g_x11->alive() && g_x11->holds());
}

bool copy_text_to_clipboard(const std::string& text) {
  {
    std::lock_guard<std::mutex> lock(g_copied_mutex);
    g_copied = text;
  }
  return put_on_window_thread(std::make_shared<ClipboardOffer>(text_offer(text)));
}

std::string last_copied_text() {
  std::lock_guard<std::mutex> lock(g_copied_mutex);
  return g_copied;
}

bool copy_files_to_clipboard(const std::vector<std::string>& files) {
  return !files.empty() && put_on_window_thread(std::make_shared<ClipboardOffer>(files_offer(files)));
}

bool copy_screenshot_to_clipboard(const std::string& path, std::string& error) {
  fs::Info info;
  FILE* file = fs::info(path, info) && info.size < (int64_t{256} << 20) ? std::fopen(path.c_str(), "rbe") : nullptr;
  std::string bytes(file ? static_cast<size_t>(info.size) : 0, '\0');
  const bool read = file && std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size() && !bytes.empty();
  if (file) std::fclose(file);
  if (!read) {
    error = "the screenshot could not be read back for the clipboard";
    return false;
  }
  if (put_on_window_thread(std::make_shared<ClipboardOffer>(picture_offer(path, std::move(bytes))))) return true;
  error = "the clipboard could not be set";
  return false;
}

}  // namespace bx
