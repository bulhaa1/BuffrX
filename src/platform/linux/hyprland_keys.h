// Hyprland's shortcuts portal takes the names of our hotkeys but gives them no keys: a bind has to say which key means which name.
// BuffrX adds those binds to the running Hyprland itself and takes only its own away again. No file of the person's is changed.
#pragma once

#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../engine/hotkey_chord.h"

namespace bx {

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
