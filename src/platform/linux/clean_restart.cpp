// The new engine inherits one end of a pipe as descriptor 3: a byte in it means it is up, its end without one means it died.
#include "../../engine/clean_restart.h"

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <vector>

#include "../../engine/child_process.h"
#include "../../shared/fs.h"

extern char** environ;

namespace bx {
namespace {

constexpr int kReadyFd = 3;
constexpr const char* kReady = "fd:3";

bool fail(std::string& error, const char* operation, int code) {
  error = std::string(operation) + " (" + std::strerror(code) + ")";
  return false;
}

}  // namespace

void PendingSuccessor::abort() {
  if (pid_ == 0) return;
  ::kill(static_cast<pid_t>(pid_), SIGKILL);
  while (::waitpid(static_cast<pid_t>(pid_), nullptr, 0) < 0 && errno == EINTR) {
  }
  pid_ = 0;
}

void PendingSuccessor::commit() { pid_ = 0; }

bool launch_clean_successor(bool buffer, bool show, PendingSuccessor& out, std::string& error, const std::string& executable,
                            unsigned timeout_ms, const DisplayRecoveryChain& chain, bool record) {
  if (out.pid()) return fail(error, "successor already pending", EBUSY);
  error.clear();
  if (!valid_display_recovery_chain(chain)) return fail(error, "invalid display recovery chain", EINVAL);
  std::vector<std::string> command = {executable.empty() ? fs::executable_path() : executable, "--clean-restart",
                                      std::to_string(process_id()), kReady, buffer ? "1" : "0"};
  if (show) command.emplace_back("--show");
  if (record) command.emplace_back("--record");
  if (!chain.key.empty()) {
    command.insert(command.end(), {"--display-recovery", chain.key, std::to_string(chain.attempts)});
  }
  int ready[2] = {-1, -1};
  if (::pipe2(ready, O_CLOEXEC) != 0) return fail(error, "pipe", errno);
  // Never descriptor 3 itself: dup2 onto the same number would leave its close-on-exec flag set.
  const int writer = ::fcntl(ready[1], F_DUPFD_CLOEXEC, kReadyFd + 1);
  ::close(ready[1]);
  std::vector<char*> arguments;
  for (std::string& argument : command) arguments.push_back(argument.data());
  arguments.push_back(nullptr);
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_adddup2(&files, writer, kReadyFd);
  // A session of its own: a signal to the old engine's group (a closed terminal) must not end the new one.
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
  pid_t pid = -1;
  const int failed = writer < 0 ? EMFILE : ::posix_spawn(&pid, arguments[0], &files, &attributes, arguments.data(), environ);
  posix_spawnattr_destroy(&attributes);
  posix_spawn_file_actions_destroy(&files);
  if (writer >= 0) ::close(writer);
  if (failed) {
    ::close(ready[0]);
    return fail(error, "posix_spawn", failed);
  }
  out.pid_ = static_cast<uint32_t>(pid);
  const uint64_t until = uptime_ms() + timeout_ms;
  char byte = 0;
  ssize_t got = -1;
  for (;;) {
    const uint64_t now = uptime_ms();
    pollfd wait{ready[0], POLLIN, 0};
    const int woke = ::poll(&wait, 1, now < until ? static_cast<int>(until - now) : 0);
    if (woke < 0 && errno == EINTR) continue;
    if (woke > 0) got = ::read(ready[0], &byte, 1);
    if (got < 0 && woke > 0 && errno == EINTR) continue;
    break;
  }
  ::close(ready[0]);
  int status = 0;
  const bool exited = ::waitpid(pid, &status, WNOHANG) == pid;
  if (got == 1 && !exited) return true;
  if (exited) out.pid_ = 0;
  out.abort();
  if (got >= 0) {
    error = "successor exited before handoff";
    if (exited && WIFEXITED(status)) error += " (exit " + std::to_string(WEXITSTATUS(status)) + ")";
    return false;
  }
  return fail(error, "successor readiness wait", ETIMEDOUT);
}

bool wait_clean_predecessor(const CleanRestartArgs& args, std::string& error, unsigned timeout_ms) {
  error.clear();
  if (!args.pid || args.pid == process_id()) return fail(error, "invalid predecessor", EINVAL);
  if (args.readiness != kReady) return fail(error, "readiness", EINVAL);
  // The old engine is this one's parent until it leaves, so its number cannot belong to anybody else yet.
  if (::getppid() != static_cast<pid_t>(args.pid)) return fail(error, "predecessor is not the parent", ESRCH);
  const ssize_t told = ::write(kReadyFd, "1", 1);
  const int code = errno;
  ::close(kReadyFd);
  if (told != 1) return fail(error, "readiness", code);
  return wait_process_exit(args.pid, timeout_ms) || fail(error, "predecessor wait", ETIMEDOUT);
}

}  // namespace bx
