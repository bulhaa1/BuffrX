#include "sway_keys.h"

#include <glib-unix.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "sway_keys_math.h"

namespace bx {
namespace {

// A connection to this session's Sway, or -1. Short patience: the window thread asks.
int connect_sway() {
  char path[512] = {0};
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const int length = read_env("SWAYSOCK", path, sizeof(path));
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(address.sun_path)) return -1;
  std::memcpy(address.sun_path, path, static_cast<size_t>(length) + 1);
  const int made = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (made < 0) return -1;
  const timeval patience{0, 500000};
  setsockopt(made, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
  setsockopt(made, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
  if (connect(made, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) return made;
  close(made);
  return -1;
}

bool send_all(int to, const std::string& message) {
  return send(to, message.data(), message.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(message.size());
}

// One request on a connection of its own, so an answer is never mixed up with an event.
bool sway_request(uint32_t type, const std::string& payload, std::string& answer) {
  answer.clear();
  const int to = connect_sway();
  if (to < 0) return false;
  bool done = false;
  if (send_all(to, sway_message(type, payload))) {
    std::string arrived;
    char part[8192];
    for (ssize_t got; !done && (got = read(to, part, sizeof(part))) > 0;) {
      arrived.append(part, static_cast<size_t>(got));
      uint32_t kind = 0;
      bool broken = false;
      done = sway_take_message(arrived, kind, answer, broken);
      if (broken) break;
    }
  }
  close(to);
  return done;
}

}  // namespace

bool SwayKeys::here() {
  const int to = connect_sway();
  if (to >= 0) close(to);
  return to >= 0;
}

SwayKeys::SwayKeys(Settled settled) : settled_(std::move(settled)) {
  events_ = connect_sway();
  if (events_ < 0) return;
  // Workspace events carry "reload"; there is no event of its own for it.
  if (!send_all(events_, sway_message(kSwaySubscribe, "[\"workspace\"]"))) {
    stop_listening();
    return;
  }
  watch_ = g_unix_fd_add(events_, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR), on_event, this);
}

SwayKeys::~SwayKeys() {
  let_go();
  if (watch_) g_source_remove(watch_);
  watch_ = 0;
  stop_listening();
}

void SwayKeys::stop_listening() {
  if (events_ >= 0) close(events_);
  events_ = -1;
  arrived_.clear();
}

void SwayKeys::take(const std::vector<HotkeyBinding>& bindings) {
  let_go();
  wanted_ = bindings;
  released_ = false;
  bind();
}

// shortcut: Sway unbinds in the mode it is in, so a change made while the person is in a mode of theirs (resize) misses; a reload
// of Sway's configuration clears it.
void SwayKeys::let_go() {
  std::string answer;
  for (const std::string& combo : held_) {
    if (!sway_request(kSwayRunCommand, "unbindsym " + combo, answer)) break;  // Sway is gone, and its binds with it
  }
  held_.clear();
  released_ = true;
}

void SwayKeys::bind() {
  std::vector<HotkeyBinding> settled = wanted_;
  const std::string program = fs::launch_path();  // the AppImage itself when this runs from one
  std::string answer;
  bool answers = sway_request(kSwayGetConfig, "", answer);
  // shortcut: GET_CONFIG has the main file only, not what it includes; a key bound in an included file is not seen.
  const std::set<std::string> taken = sway_bound_combos(sway_config_text(answer));
  for (HotkeyBinding& binding : settled) {
    binding.registered = false;
    if (!binding.valid) continue;
    const std::string combo = sway_combo(binding.modifiers, binding.virtual_key);
    const std::string command = sway_exec(program, action_switch(binding.action));
    std::string why;
    if (combo.empty()) {
      binding.problem = "this keyboard has no such key";
    } else if (command.empty()) {
      binding.problem = "Sway cannot run BuffrX from a folder with quotes, \\ or $ in its name";
    } else if (taken.count(sway_combo_key(combo))) {
      binding.problem = "in use by your Sway config";
    } else if (std::find(held_.begin(), held_.end(), combo) != held_.end()) {
      binding.problem = "in use by another BuffrX hotkey";
    } else if (!answers || !(answers = sway_request(kSwayRunCommand, "bindsym --no-repeat " + combo + " " + command, answer))) {
      binding.problem = "Sway did not answer";
    } else if (!sway_succeeded(answer, why)) {
      binding.problem = "Sway refused this key";
      BX_LOG_WARN("Sway refused the hotkey %s: %.200s", combo.c_str(), why.c_str());
    } else {
      binding.registered = true;
      binding.problem.clear();
      held_.push_back(combo);
    }
  }
  settled_(std::move(settled));
}

gboolean SwayKeys::on_event(gint, GIOCondition, gpointer data) {
  auto& self = *static_cast<SwayKeys*>(data);
  char part[4096];
  const ssize_t got = recv(self.events_, part, sizeof(part), MSG_DONTWAIT);
  if (got < 0 && (errno == EAGAIN || errno == EINTR)) return G_SOURCE_CONTINUE;
  bool broken = got <= 0, reloaded = false;
  if (got > 0) {
    self.arrived_.append(part, static_cast<size_t>(got));
    uint32_t type = 0;
    std::string payload;
    while (sway_take_message(self.arrived_, type, payload, broken)) {
      if (type == kSwayWorkspaceEvent && sway_event_change(payload) == "reload") reloaded = true;
    }
  }
  if (reloaded) {
    // The binds went with the old configuration. Nothing is unbound: those keys may be the person's now.
    self.held_.clear();
    if (!self.released_) self.bind();
  }
  if (!broken) return G_SOURCE_CONTINUE;
  BX_LOG_WARN("Sway's event socket closed: hotkeys are not bound again after a reload of its configuration");
  self.watch_ = 0;
  self.stop_listening();
  return G_SOURCE_REMOVE;
}

}  // namespace bx
