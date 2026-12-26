#include "update_apply.h"

#include <string>

#include "../shared/fs.h"
#include "update_download.h"
#include "update_math.h"
#include "update_pending.h"

namespace bx {

int run_update_apply(const std::string& data_root, const std::string& app_root,
                     const std::string& running_version, bool autostart) {
  PendingUpdate pending;
  std::string error;
  if (!update_pending_read(data_root, pending, error)) {
    update_drop_apply_marker(data_root);
    return 1;
  }
  // The relaunch after a successful install runs this mode once more, on the new version: there is nothing
  // left to apply, and the marker and installer belong to the version that was just replaced.
  const Version running = parse_version(running_version);
  const Version ready = parse_version(pending.version);
  if (running.valid && ready.valid && compare_versions(running, ready) >= 0) {
    update_cleanup_applied(data_root, running_version);
    return 1;
  }
  if (update_install_exhausted(pending.install_attempts)) {
    pending.error = "the update did not install after three tries";
    update_pending_write(data_root, pending);
    update_drop_apply_marker(data_root);
    return 1;
  }
  if (!update_pending_verify(pending, error)) {
    // A file that no longer matches the release is deleted, never run.
    fs::remove_file(pending.setup);
    update_pending_clear(data_root);
    return 1;
  }
  // Counted before the run, because this process is gone by the time the installer finishes: a failed
  // install is seen by the next launch, and three of them end the attempts.
  pending.install_attempts += 1;
  if (!update_pending_write(data_root, pending)) return 1;
  const InstallOutcome started = spawn_update_installer(data_root, app_root, autostart);
  if (!started.ok) {
    pending.error = started.error;
    update_pending_write(data_root, pending);
    update_drop_apply_marker(data_root);
    return 1;
  }
  return 0;
}

}  // namespace bx
