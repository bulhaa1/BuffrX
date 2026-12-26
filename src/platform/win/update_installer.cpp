#include <windows.h>

#include <string>

#include "../../engine/update_apply.h"
#include "../../engine/update_math.h"
#include "../../engine/update_pending.h"
#include "../../shared/fs.h"

namespace bx {

InstallOutcome spawn_update_installer(const std::string& data_root, const std::string& app_root, bool autostart) {
  InstallOutcome outcome;
  if (!fs::exists(update_installer_path(data_root))) {
    outcome.error = "the downloaded update is gone";
    return outcome;
  }
  const std::string launcher = app_root + fs::kSep + "BuffrX.exe";
  const std::string supervisor = update_dir(data_root) + fs::kSep + "BuffrX-Update.exe";
  if (!fs::copy_file(launcher, supervisor, true)) {
    outcome.error = "the update could not prepare its restart";
    return outcome;
  }
  // The launcher is statically linked and can wait outside the installation directory while Setup replaces it.
  const std::string command = "\"" + supervisor + "\" --update-supervisor \"" + app_root + "\" \"" + data_root +
                              "\" " + std::to_string(process_id()) + (autostart ? " 1" : " 0");
  const std::string ready_name = "Local\\BuffrX.Update.Ready." + std::to_string(process_id());
  HANDLE ready = CreateEventA(nullptr, TRUE, FALSE, ready_name.c_str());
  if (!ready) {
    outcome.error = "the update could not prepare its restart";
    return outcome;
  }
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::string mutable_command = command;
  if (!CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      app_root.c_str(), &startup, &process)) {
    CloseHandle(ready);
    outcome.error = "the update could not be started";
    return outcome;
  }
  CloseHandle(process.hThread);
  const DWORD wait = WaitForSingleObject(ready, 5000);
  CloseHandle(ready);
  if (wait != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    CloseHandle(process.hProcess);
    outcome.error = "the update could not prepare its restart";
    return outcome;
  }
  CloseHandle(process.hProcess);
  outcome.ok = true;
  return outcome;
}

}  // namespace bx
