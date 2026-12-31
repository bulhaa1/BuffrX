#include "../../engine/update_apply.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../../engine/update_download.h"
#include "../../engine/update_pending.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"

extern char** environ;

namespace bx {
namespace {

constexpr uint64_t kParentWaitMs = 120000;
constexpr uint64_t kHealthyStartMs = 90000;  // its first start unpacks it, and a slow disk takes its time
constexpr uint64_t kSettledMs = 5000;

std::string folder_of(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string file_of(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// The file a shortcut or a launcher named: a symlink in ~/.local/bin must update the AppImage it points at.
std::string real_path(const std::string& path) {
  if (path.empty()) return {};
  char* resolved = ::realpath(path.c_str(), nullptr);
  if (!resolved) return {};
  std::string out(resolved);
  std::free(resolved);
  return out;
}

void helper_log(const std::string& data_root, const char* format, ...) {
  const std::string path = update_install_log(data_root);
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0) return;
  ::fchmod(fd, 0600);
  FILE* file = ::fdopen(fd, "a");
  if (!file) {
    ::close(fd);
    return;
  }
  std::va_list args;
  va_start(args, format);
  std::vfprintf(file, format, args);
  va_end(args);
  std::fputc('\n', file);
  std::fclose(file);
}

void sync_folder(const std::string& folder) {
  const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return;
  ::fsync(fd);
  ::close(fd);
}

bool process_gone(pid_t pid) {
  if (::kill(pid, 0) != 0) return errno == ESRCH;
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/%d/stat", static_cast<int>(pid));
  FILE* file = std::fopen(path, "r");
  if (!file) return true;
  char text[512] = {0};
  const size_t got = std::fread(text, 1, sizeof(text) - 1, file);
  std::fclose(file);
  text[got] = 0;
  const char* close = std::strrchr(text, ')');
  return close && close[1] == ' ' && (close[2] == 'Z' || close[2] == 'X');
}

bool wait_for_parent(pid_t parent) {
  const uint64_t until = uptime_ms() + kParentWaitMs;
  while (!process_gone(parent)) {
    if (uptime_ms() >= until) return false;
    sleep_ms(50);
  }
  return true;
}

// Starts one program with stdin out of the way and stdout/stderr in update/install.log, so a probe's
// pipes are never kept open by the restarted BuffrX. AppImage's old mount variables are dropped for targets.
bool spawn_process(const std::vector<std::string>& args, const std::string& log_path, bool strip_appimage, pid_t& pid,
                   std::string& error, const std::string& update_token = {}) {
  if (args.empty() || args[0].empty()) {
    error = "the program to start is missing";
    return false;
  }
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) {
    error = "the process could not be prepared";
    return false;
  }
  bool ok = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
            posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600) == 0 &&
            posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO) == 0;
  std::vector<std::string> owned = args;
  std::vector<char*> argv;
  argv.reserve(owned.size() + 1);
  for (std::string& arg : owned) argv.push_back(arg.data());
  argv.push_back(nullptr);

  const bool own_environment = strip_appimage || !update_token.empty();
  std::vector<std::string> env_owned;
  if (own_environment) {
    for (char** entry = environ; entry && *entry; ++entry) {
      if (strip_appimage && (std::strncmp(*entry, "APPIMAGE=", 9) == 0 || std::strncmp(*entry, "APPDIR=", 7) == 0 ||
                             std::strncmp(*entry, "OWD=", 4) == 0)) continue;
      if (std::strncmp(*entry, "BUFFRX_UPDATE_TOKEN=", sizeof("BUFFRX_UPDATE_TOKEN=") - 1) == 0) continue;
      env_owned.emplace_back(*entry);
    }
    if (!update_token.empty()) env_owned.push_back("BUFFRX_UPDATE_TOKEN=" + update_token);
  }
  std::vector<char*> envp;
  if (own_environment) {
    envp.reserve(env_owned.size() + 1);
    for (std::string& entry : env_owned) envp.push_back(entry.data());
    envp.push_back(nullptr);
  }
  if (ok) {
    const int result = posix_spawn(&pid, args[0].c_str(), &actions, nullptr, argv.data(), own_environment ? envp.data() : environ);
    if (result != 0) {
      error = std::string("could not start ") + file_of(args[0]) + ": " + std::strerror(result);
      ok = false;
    }
  } else {
    error = "the process could not be prepared";
  }
  posix_spawn_file_actions_destroy(&actions);
  return ok;
}

bool copy_verified_image(const std::string& source, const std::string& dest, const std::string& digest, std::string& error) {
  const int in = ::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (in < 0) {
    error = "the downloaded update is gone";
    return false;
  }
  const int out = ::open(dest.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0755);
  if (out < 0) {
    ::close(in);
    error = "the folder with the running AppImage cannot be written";
    return false;
  }
  bool ok = true;
  char buffer[64 * 1024];
  while (true) {
    const ssize_t got = ::read(in, buffer, sizeof(buffer));
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) {
      ok = false;
      break;
    }
    if (got == 0) break;
    size_t sent = 0;
    while (sent < static_cast<size_t>(got)) {
      const ssize_t put = ::write(out, buffer + sent, static_cast<size_t>(got) - sent);
      if (put < 0 && errno == EINTR) continue;
      if (put <= 0) {
        ok = false;
        break;
      }
      sent += static_cast<size_t>(put);
    }
    if (!ok) break;
  }
  if (ok && ::fchmod(out, 0755) != 0) ok = false;
  if (ok && ::fsync(out) != 0) ok = false;
  if (::close(out) != 0) ok = false;
  ::close(in);
  if (!ok) {
    ::unlink(dest.c_str());
    error = "the new AppImage could not be written";
    return false;
  }
  std::string hash_error;
  const std::string hex = sha256_file(dest, hash_error);
  if (hex.empty() || !digest_text_equals(digest, hex)) {
    ::unlink(dest.c_str());
    error = "the copied update did not check out";
    return false;
  }
  return true;
}

pid_t running_engine_pid(const std::string& data_root) {
  FILE* file = std::fopen((data_root + fs::kSep + "engine.running").c_str(), "rb");
  if (!file) return -1;
  char line[64] = {0};
  if (!std::fgets(line, sizeof(line), file)) {
    std::fclose(file);
    return -1;
  }
  std::fclose(file);
  char* end = nullptr;
  const long value = std::strtol(line, &end, 10);
  return end != line && value > 0 ? static_cast<pid_t>(value) : -1;
}

// The new image's own engine carries this marker in its environment: a second engine started by the person meanwhile
// has it too little and must not make a failed new image look healthy.
bool engine_has_token(pid_t pid, const std::string& token) {
  std::ifstream file("/proc/" + std::to_string(static_cast<int>(pid)) + "/environ", std::ios::binary);
  if (!file) return false;
  const std::string all((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  const std::string wanted = "BUFFRX_UPDATE_TOKEN=" + token;
  for (size_t at = 0; at < all.size();) {
    size_t end = all.find('\0', at);
    if (end == std::string::npos) end = all.size();
    if (end - at == wanted.size() && all.compare(at, end - at, wanted) == 0) return true;
    at = end + 1;
  }
  return false;
}

bool launch_target(const std::string& target, bool autostart, const std::string& log_path, pid_t& pid, std::string& error,
                   const std::string& update_token = {}) {
  std::vector<std::string> args = {target, "--update-resume"};
  args.push_back(autostart ? "--autostart" : "--show");
  return spawn_process(args, log_path, true, pid, error, update_token);
}

void restore_backup(const std::string& target, const std::string& backup) {
  if (::rename(backup.c_str(), target.c_str()) == 0) {
    sync_folder(folder_of(target));
    return;
  }
  ::unlink(target.c_str());
  if (::rename(backup.c_str(), target.c_str()) == 0) sync_folder(folder_of(target));
}

// Puts the new image at the target and keeps the old one as the backup. With a hard link as the backup one rename
// swaps them, so the target path is never empty. A filesystem that refuses links (FAT, some FUSE mounts) gets a copy.
bool put_in_place(const std::string& temp, const std::string& target, const std::string& backup, std::string& error) {
  if (::link(target.c_str(), backup.c_str()) == 0) {
    if (::rename(temp.c_str(), target.c_str()) == 0) return true;
    error = "the new AppImage could not be put in place";
    ::unlink(backup.c_str());  // both names are one file here: renaming the backup over the target would do nothing
  } else {
    std::error_code failed;
    if (!std::filesystem::copy_file(target, backup, failed)) error = "the running AppImage could not be copied aside";
    else if (::rename(temp.c_str(), target.c_str()) == 0) return true;
    else error = "the new AppImage could not be put in place";
    ::unlink(backup.c_str());
  }
  ::unlink(temp.c_str());
  return false;
}

}  // namespace

// Only the AppImage's own path can be replaced. A run from the extracted mount keeps its executable as
// the launch path, and a folder without write access refuses the probe before any process is started.
bool update_appimage_replaceable(std::string& error) {
  error.clear();
  const std::string path = real_path(fs::launch_path());
  const std::string self = real_path(fs::executable_path());
  if (path.empty() || path == self) {
    error = "this AppImage was started from a mount it cannot replace; get the update from the release page";
    return false;
  }
  fs::Info info;
  if (!fs::info(path, info) || info.dir || info.link) {
    error = "this AppImage is not a regular file BuffrX can replace; get the update from the release page";
    return false;
  }
  const std::string folder = folder_of(path), name = file_of(path);
  if (folder.empty() || name.empty()) {
    error = "this AppImage cannot be replaced; get the update from the release page";
    return false;
  }
  const std::string probe = folder + "/." + name + ".buffrx-write." + std::to_string(process_id()) + "." +
                            std::to_string(uptime_ms() % 1000000);
  const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) {
    error = "the folder with the running AppImage cannot be written; get the update from the release page";
    return false;
  }
  ::close(fd);
  ::unlink(probe.c_str());
  return true;
}

InstallOutcome spawn_update_installer(const std::string& data_root, const std::string&, bool autostart) {
  InstallOutcome outcome;
  if (update_package_kind() != UpdatePackage::appimage) {
    outcome.error = "this install is updated by the system it came from";
    return outcome;
  }
  std::string error;
  if (!update_appimage_replaceable(error)) {
    outcome.error = error;
    return outcome;
  }
  PendingUpdate pending;
  if (!update_pending_read(data_root, pending, error)) {
    outcome.error = error.empty() ? "the downloaded update is gone" : error;
    return outcome;
  }
  if (!fs::exists(pending.setup)) {
    outcome.error = "the downloaded update is gone";
    return outcome;
  }
  const std::string self = fs::executable_path(), target = real_path(fs::launch_path());
  if (self.empty() || target.empty()) {
    outcome.error = "the update could not prepare its restart";
    return outcome;
  }
  fs::make_dir(update_dir(data_root));
  const std::string log_path = update_install_log(data_root);
  ::chmod(log_path.c_str(), 0600);
  const std::vector<std::string> args = {self, "--update-apply-helper", data_root, std::to_string(process_id()), target,
                                         autostart ? "1" : "0"};
  pid_t helper = 0;
  if (!spawn_process(args, log_path, false, helper, error)) {
    BX_LOG_WARN("the update helper did not start: %s", error.c_str());
    outcome.error = "the update could not be started";
    return outcome;
  }
  outcome.ok = true;
  return outcome;
}

// The helper runs from a copy of the old engine after the old process exits: it replaces the AppImage by
// renames in its own folder, starts the new image, and keeps the old file until the new one is healthy.
int run_update_apply_helper(const std::string& data_root, const std::string& parent_text, const std::string& target_arg,
                            bool autostart) {
  const pid_t parent = static_cast<pid_t>(std::strtol(parent_text.c_str(), nullptr, 10));
  const std::string target = real_path(target_arg);
  const std::string log_path = update_install_log(data_root);
  ::chmod(log_path.c_str(), 0600);
  if (target.empty()) {
    helper_log(data_root, "update helper: no target path");
    return 1;
  }
  if (parent > 0 && !wait_for_parent(parent)) {
    helper_log(data_root, "update helper: the running engine did not exit");
    return 1;
  }

  PendingUpdate pending;
  std::string error;
  bool healthy = false;
  if (!update_pending_read(data_root, pending, error)) {
    helper_log(data_root, "update helper: %s", error.c_str());
    update_drop_apply_marker(data_root);
  } else if (!update_pending_verify(pending, error)) {
    // A file that no longer matches the release is deleted, never run.
    fs::remove_file(pending.setup);
    update_pending_clear(data_root);
    helper_log(data_root, "update helper: %s", error.empty() ? "the update did not check out" : error.c_str());
  } else {
    const std::string folder = folder_of(target), name = file_of(target);
    const std::string backup = folder + "/." + name + ".buffrx-old";
    const std::string temp = folder + "/." + name + ".buffrx-new." + std::to_string(::getpid()) + "." +
                             std::to_string(uptime_ms() % 1000000);
    fs::Info info;
    if (folder.empty() || name.empty()) {
      error = "the running AppImage is no longer a file BuffrX can replace";
    } else if (!fs::exists(target) && fs::exists(backup)) {
      restore_backup(target, backup);
      error = "an earlier update did not finish; get the update from the release page";
    } else if (!fs::info(target, info) || info.dir || info.link) {
      error = "the running AppImage is no longer a file BuffrX can replace";
    } else if (fs::exists(backup)) {
      ::unlink(backup.c_str());  // target is there and healthy; the leftover backup is older
    }
    if (error.empty() && !copy_verified_image(pending.setup, temp, pending.sha256, error)) {
      // copy_verified_image already removed its partial file
    }
    if (error.empty() && put_in_place(temp, target, backup, error)) {
      sync_folder(folder);
      pid_t child = 0;
      std::string spawn_error;
      const std::string token = "update-" + std::to_string(static_cast<int>(::getpid())) + "-" + std::to_string(uptime_ms());
      if (!launch_target(target, autostart, log_path, child, spawn_error, token)) {
        error = "the new AppImage did not start: " + spawn_error;
        restore_backup(target, backup);
      } else {
        const uint64_t until = uptime_ms() + kHealthyStartMs;
        uint64_t seen_at = 0;  // a version that dies a moment after it is up has not started either
        while (uptime_ms() < until) {
          // Without FUSE an AppImage unpacks itself and starts BuffrX as a child; among all engines only the one with
          // this launch's token is this new image (a copy the person opened meanwhile is not proof it started).
          const pid_t engine = running_engine_pid(data_root);
          if (engine > 0 && engine != parent && !process_gone(engine) && engine_has_token(engine, token)) {
            if (!seen_at) seen_at = uptime_ms();
            if (uptime_ms() - seen_at >= kSettledMs) {
              healthy = true;
              break;
            }
          }
          int status = 0;
          const pid_t done = ::waitpid(child, &status, WNOHANG);
          if (done == child) {
            // Closed by the person in those seconds, it ended the way it should.
            if (seen_at && WIFEXITED(status) && WEXITSTATUS(status) == 0) healthy = true;
            else error = "the new version did not start";
            break;
          }
          sleep_ms(50);
        }
        // One that still runs after all that time is held up (by a question of the desktop's, say), not broken. The old
        // file stays beside it then: nothing has proved yet that the new one works. The next update clears it away.
        const bool proven = healthy;
        if (error.empty()) healthy = true;
        if (!healthy) {
          restore_backup(target, backup);
        } else {
          if (proven) ::unlink(backup.c_str());
          sync_folder(folder);
          helper_log(data_root, "update helper: BuffrX %s started", pending.version.c_str());
          update_cleanup_applied(data_root, pending.version);
          return 0;
        }
      }
    }
    if (!error.empty()) {
      PendingUpdate failed = pending;
      failed.error = error;
      update_pending_write(data_root, failed);
      update_drop_apply_marker(data_root);
      helper_log(data_root, "update helper: %s", error.c_str());
    }
  }

  // Whatever failed, the old file still works: start it again exactly as the old process was started.
  if (fs::exists(target)) {
    pid_t old = 0;
    std::string spawn_error;
    if (launch_target(target, autostart, log_path, old, spawn_error)) return 0;
    helper_log(data_root, "update helper: the old image did not start: %s", spawn_error.c_str());
  }
  return 1;
}

}  // namespace bx
