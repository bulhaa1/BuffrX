#include "hyprland_keys.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "desktop_bus.h"
#include "key_names.h"

namespace bx {
namespace {

int connect_to(const std::string& path) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) return -1;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  const int made = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (made < 0) return -1;
  const timeval patience{1, 0};
  setsockopt(made, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
  setsockopt(made, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
  if (connect(made, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) return made;
  close(made);
  return -1;
}

std::string ask(const std::string& folder, const std::string& request) {
  std::string answer;
  return hyprland_request(folder, request, 1000, answer) ? answer : std::string("no answer");
}

}  // namespace

bool HyprlandKeys::here() { return !hyprland_folder().empty(); }

HyprlandKeys::HyprlandKeys() : folder_(hyprland_folder()) {
  wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  thread_ = std::thread([this] { run(); });
}

HyprlandKeys::~HyprlandKeys() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    wanted_.clear();
    end_ = true;
  }
  eventfd_write(wake_, 1);
  thread_.join();
  close(wake_);
}

void HyprlandKeys::hold(std::vector<HotkeyBinding> bindings) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    wanted_ = std::move(bindings);
  }
  eventfd_write(wake_, 1);
}

// A thread of its own: Hyprland says every change of window here, which is nothing to wake the engine for.
void HyprlandKeys::run() {
  int events = connect_to(folder_ + "/.socket2.sock");
  std::vector<HotkeyBinding> held;
  std::string line;
  for (;;) {
    pollfd ready[2] = {{wake_, POLLIN, 0}, {events, POLLIN, 0}};
    if (poll(ready, 2, -1) < 0 && errno != EINTR) break;
    bool again = false, end = false;
    if (ready[1].revents) {
      char part[4096];
      const ssize_t got = read(events, part, sizeof(part));
      if (got <= 0) {  // Hyprland is gone, or was too slow to say anything: poll skips a closed one
        close(events);
        events = -1;
      }
      for (ssize_t i = 0; i < got; ++i) {
        if (part[i] != '\n') {
          if (line.size() < 32) line += part[i];
          continue;
        }
        if (line.rfind("configreloaded>>", 0) == 0) again = true;
        line.clear();
      }
    }
    eventfd_t woken = 0;
    if (eventfd_read(wake_, &woken) == 0) again = true;
    if (!again) continue;
    std::vector<HotkeyBinding> wanted;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      wanted = wanted_;
      end = end_;
    }
    if (!wanted.empty() || !held.empty()) {
      std::string answer = ask(folder_, hyprland_lua(wanted, kDesktopId));
      // The configuration language before Lua has other words for it.
      if (answer != "ok") answer = ask(folder_, hyprland_keywords(held, wanted, kDesktopId));
      if (answer.find_first_not_of("ok\n ") != std::string::npos) BX_LOG_WARN("Hyprland refused the hotkeys: %.200s", answer.c_str());
      held = std::move(wanted);
    }
    if (end) break;
  }
  if (events >= 0) close(events);
}

}  // namespace bx
