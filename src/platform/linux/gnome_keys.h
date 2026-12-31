// GNOME up to 47 has no GlobalShortcuts portal (Ubuntu 24.04, Zorin OS 18, Debian 13 before 48). It does have shortcuts of the
// person's own that run a command: BuffrX adds one for each of its hotkeys (`buffrx --save`) while it runs, takes only those away
// again, and never touches another. They show in Settings > Keyboard under BuffrX's name.
#pragma once

#include <gio/gio.h>

#include <string>
#include <vector>

#include "hotkeys.h"

namespace bx {

class GnomeKeys final : public GlobalKeys {
 public:
  static bool here();  // this session is GNOME's and its settings can be written
  // The presses arrive as command lines, not through here, so there is no Pressed.
  GnomeKeys(std::string command, Settled settled);
  ~GnomeKeys() override;
  void take(const std::vector<HotkeyBinding>& bindings) override;
  void let_go() override;
  const char* name() const override { return "GNOME's custom shortcuts"; }

 private:
  void write_list(const std::vector<std::string>& mine);

  std::string command_;
  Settled settled_;
  GSettings* keys_ = nullptr;
};

}  // namespace bx
