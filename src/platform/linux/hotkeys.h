// The global hotkeys of a Linux desktop. An X11 desktop lets a program take keys for itself; a Wayland one gives them out through
// its GlobalShortcuts portal, where the person has the last word on each key. Window thread, except where it says otherwise.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../../engine/hotkey_chord.h"

namespace bx {

class GlobalKeys {
 public:
  using Pressed = std::function<void(const std::string& action)>;
  // The bindings as they stand now, with `registered` and `problem` filled in. The portal's answer comes when the person has given it.
  using Settled = std::function<void(std::vector<HotkeyBinding>)>;
  virtual ~GlobalKeys() = default;
  virtual void take(const std::vector<HotkeyBinding>& bindings) = 0;
  virtual void let_go() = 0;
  virtual const char* name() const = 0;
};

// Which of the two this desktop has, or one that says on every row how a key is bound without either.
std::unique_ptr<GlobalKeys> open_global_keys(bool wayland, GlobalKeys::Pressed pressed, GlobalKeys::Settled settled);

}  // namespace bx
