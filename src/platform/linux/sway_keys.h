// Sway has no GlobalShortcuts portal, but takes binds over its IPC socket. BuffrX adds its own to the running Sway, each running
// BuffrX's command line (`buffrx --save`), and takes only those away again. No file of the person's is changed.
#pragma once

#include <glib.h>

#include <string>
#include <vector>

#include "hotkeys.h"

namespace bx {

class SwayKeys final : public GlobalKeys {
 public:
  static bool here();  // this session's compositor is Sway, and its socket answers
  // The presses arrive as command lines, not through here, so there is no Pressed.
  explicit SwayKeys(Settled settled);
  ~SwayKeys() override;
  void take(const std::vector<HotkeyBinding>& bindings) override;
  void let_go() override;
  const char* name() const override { return "Sway"; }

 private:
  void bind();  // wanted_, and settled_ says how it went
  void stop_listening();
  static gboolean on_event(gint, GIOCondition, gpointer data);

  Settled settled_;
  int events_ = -1;
  guint watch_ = 0;
  std::string arrived_;
  std::vector<HotkeyBinding> wanted_;
  std::vector<std::string> held_;  // the combinations bound now
  bool released_ = false;
};

}  // namespace bx
