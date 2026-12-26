// Hyprland's shortcuts portal takes the names of our hotkeys but gives them no keys: a bind has to say which key means which name.
// BuffrX adds those binds to the running Hyprland itself and takes only its own away again. No file of the person's is changed.
#pragma once

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../engine/hotkey_chord.h"
#include "../../shared/fs.h"

namespace bx {

// The folder holding this session's Hyprland request and event sockets, empty when the session is not Hyprland.
inline std::string hyprland_folder() {
  char signature[256] = {0}, runtime[256] = {0};
  if (read_env("HYPRLAND_INSTANCE_SIGNATURE", signature, sizeof(signature)) <= 0 ||
      read_env("XDG_RUNTIME_DIR", runtime, sizeof(runtime)) <= 0)
    return std::string();
  return std::string(runtime) + "/hypr/" + signature;
}

// One request to Hyprland's request socket, waiting up to timeout_ms for its answer. False when it could not be sent.
inline bool hyprland_request(const std::string& folder, const std::string& request, int timeout_ms, std::string& answer) {
  answer.clear();
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const std::string path = folder + "/.socket.sock";
  if (path.size() >= sizeof(address.sun_path)) return false;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  const int to = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (to < 0) return false;
  const timeval patience{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
  setsockopt(to, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
  setsockopt(to, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
  bool ok = connect(to, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
  if (ok && send(to, request.data(), request.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(request.size())) {
    char part[8192];
    for (ssize_t got; (got = read(to, part, sizeof(part))) > 0 && answer.size() < (1u << 20);) {
      answer.append(part, static_cast<size_t>(got));
    }
  } else {
    ok = false;
  }
  close(to);
  while (!answer.empty() && (answer.back() == '\n' || answer.back() == ' ')) answer.pop_back();
  return ok;
}

class HyprlandKeys {
 public:
  static bool here();  // this session's compositor is Hyprland
  HyprlandKeys();
  ~HyprlandKeys();
  // These keys and no others of ours; none lets go of all. Any thread. Again by itself when Hyprland reloads its configuration, which drops them.
  void hold(std::vector<HotkeyBinding> bindings);

 private:
  void run();
  std::string folder_;
  int wake_ = -1;
  std::mutex mutex_;
  std::vector<HotkeyBinding> wanted_;
  bool end_ = false;
  std::thread thread_;
};

}  // namespace bx
