#include "../../engine/update_apply.h"

namespace bx {

// A Linux package is updated by the package manager that installed it. shortcut: the AppImage replaces its own file; that comes with
// the packages, milestone M6.
InstallOutcome spawn_update_installer(const std::string&, const std::string&, bool) {
  return {false, "this install is updated by the system it came from"};
}

}  // namespace bx
