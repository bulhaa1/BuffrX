#include "../../engine/child_process.h"

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "../../shared/fs.h"

extern char** environ;

namespace bx {
namespace {

void close_fd(int& fd) {
  if (fd >= 0) close(fd);
  fd = -1;
}

}  // namespace

struct PipedChild::Impl {
  pid_t pid = -1;  // -1 once it was waited for: the number may belong to another program after that
  mutable std::mutex pid_mutex;
  int in = -1;     // a socket, not a pipe: a write to a helper that died is then an error, not a SIGPIPE that ends the engine
  int out = -1;
  int cancel = -1;

  bool alive() {
    std::lock_guard<std::mutex> lock(pid_mutex);
    if (pid > 0 && waitpid(pid, nullptr, WNOHANG) != 0) pid = -1;
    return pid > 0;
  }
};

PipedChild::PipedChild() : impl_(new Impl) {}

std::unique_ptr<PipedChild> PipedChild::start(const std::vector<std::string>& command, bool errors_too) {
  if (command.empty()) return nullptr;
  std::unique_ptr<PipedChild> child(new PipedChild());
  int in[2] = {-1, -1}, out[2] = {-1, -1};
  // Close-on-exec, all of it: a muxer started in the same moment must not hold the helper's stdin open.
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in) != 0) return nullptr;
  child->impl_->in = in[1];
  child->impl_->cancel = eventfd(0, EFD_CLOEXEC);
  if (child->impl_->cancel < 0 || pipe2(out, O_CLOEXEC) != 0) {
    close(in[0]);
    return nullptr;
  }
  child->impl_->out = out[0];
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_adddup2(&files, in[0], 0);
  posix_spawn_file_actions_adddup2(&files, out[1], 1);
  if (errors_too) posix_spawn_file_actions_adddup2(&files, out[1], 2);
  else posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
  std::vector<char*> arguments;
  for (const std::string& argument : command) arguments.push_back(const_cast<char*>(argument.c_str()));
  arguments.push_back(nullptr);
  // A helper left behind by a crashed engine is work nobody is waiting for: end it with this process.
  const std::string engine = "BUFFRX_END_WITH=" + std::to_string(getpid());
  std::vector<char*> variables;
  for (char** variable = environ; *variable; ++variable) variables.push_back(*variable);
  variables.push_back(const_cast<char*>(engine.c_str()));
  variables.push_back(nullptr);
  pid_t pid = -1;
  const int failed = posix_spawn(&pid, arguments[0], &files, nullptr, arguments.data(), variables.data());
  posix_spawn_file_actions_destroy(&files);
  close(in[0]);
  close(out[1]);
  if (failed) return nullptr;
  setpriority(PRIO_PROCESS, static_cast<id_t>(pid), 5);  // below the game and the engine
  child->impl_->pid = pid;
  return child;
}

PipedChild::~PipedChild() {
  close_input();
  finish(0);
  close_fd(impl_->out);
  close_fd(impl_->cancel);
}

bool PipedChild::write(const std::string& text) {
  size_t sent = 0;
  while (impl_->in >= 0 && sent < text.size()) {
    const ssize_t part = send(impl_->in, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
    if (part < 0 && errno == EINTR) continue;
    if (part <= 0) return false;
    sent += static_cast<size_t>(part);
  }
  return impl_->in >= 0;
}

void PipedChild::close_input() { close_fd(impl_->in); }

bool PipedChild::running() const { return impl_->alive(); }

void PipedChild::finish(int wait_ms) {
  const uint64_t until = uptime_ms() + static_cast<uint64_t>(wait_ms);
  while (impl_->alive()) {
    if (uptime_ms() >= until) {
      std::lock_guard<std::mutex> lock(impl_->pid_mutex);
      if (impl_->pid <= 0) return;
      kill(impl_->pid, SIGKILL);
      while (waitpid(impl_->pid, nullptr, 0) < 0 && errno == EINTR) {
      }
      impl_->pid = -1;
      return;
    }
    sleep_ms(20);
  }
}

size_t PipedChild::read(char* buffer, size_t capacity) {
  for (;;) {
    pollfd waits[2] = {{impl_->out, POLLIN, 0}, {impl_->cancel, POLLIN, 0}};
    if (poll(waits, 2, -1) < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    if (waits[1].revents) return 0;
    const ssize_t bytes = ::read(impl_->out, buffer, capacity);
    if (bytes < 0 && errno == EINTR) continue;
    return bytes > 0 ? static_cast<size_t>(bytes) : 0;
  }
}

void PipedChild::end() {
  std::lock_guard<std::mutex> lock(impl_->pid_mutex);
  if (impl_->pid > 0) kill(impl_->pid, SIGKILL);
}

void PipedChild::cancel_read() {
  const uint64_t one = 1;
  if (::write(impl_->cancel, &one, sizeof(one)) < 0) return;  // already set: the read ends anyway
}

struct MuxPipe::Impl {
  pid_t pid = -1;
  int in = -1;
  bool timed_out = false;
  bool finished = false;
};

MuxPipe::MuxPipe() : impl_(new Impl) {}

std::unique_ptr<MuxPipe> MuxPipe::start(const std::vector<std::string>& command) {
  if (command.empty()) return nullptr;
  int in[2] = {-1, -1};
  // A Unix stream socket with CLOEXEC and NONBLOCK: a dead muxer gives EPIPE instead of SIGPIPE, and writes can be timed with poll().
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in) != 0) return nullptr;
  const int flags = fcntl(in[1], F_GETFL, 0);
  if (flags < 0 || fcntl(in[1], F_SETFL, flags | O_NONBLOCK) != 0) {
    close(in[0]);
    close(in[1]);
    return nullptr;
  }
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_adddup2(&files, in[0], 0);
  posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
  std::vector<char*> arguments;
  for (const std::string& argument : command) arguments.push_back(const_cast<char*>(argument.c_str()));
  arguments.push_back(nullptr);
  pid_t pid = -1;
  const int failed = posix_spawn(&pid, arguments[0], &files, nullptr, arguments.data(), environ);
  posix_spawn_file_actions_destroy(&files);
  close(in[0]);
  if (failed) {
    close(in[1]);
    return nullptr;
  }
  std::unique_ptr<MuxPipe> pipe(new MuxPipe());
  pipe->impl_->pid = pid;
  pipe->impl_->in = in[1];
  return pipe;
}

MuxPipe::~MuxPipe() {
  if (!impl_->finished) finish(0);
  close_fd(impl_->in);
}

bool MuxPipe::write(const void* data, size_t size, unsigned timeout_ms) {
  if (impl_->in < 0 || impl_->pid <= 0) return false;
  if (size == 0) return true;
  const auto* bytes = static_cast<const uint8_t*>(data);
  const uint64_t deadline = uptime_ms() + timeout_ms;
  size_t sent = 0;
  while (sent < size) {
    const uint64_t now = uptime_ms();
    if (now >= deadline) {
      impl_->timed_out = true;
      kill(impl_->pid, SIGKILL);
      return false;
    }
    const int wait_ms = static_cast<int>(deadline - now);
    pollfd ready{impl_->in, POLLOUT, 0};
    const int polled = poll(&ready, 1, wait_ms);
    if (polled < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (polled == 0) {
      impl_->timed_out = true;
      kill(impl_->pid, SIGKILL);
      return false;
    }
    const ssize_t part = send(impl_->in, bytes + sent, size - sent, MSG_NOSIGNAL);
    if (part < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return false;
    }
    if (part == 0) return false;
    sent += static_cast<size_t>(part);
  }
  return true;
}

int MuxPipe::finish(unsigned timeout_ms) {
  impl_->finished = true;
  close_fd(impl_->in);
  if (impl_->pid <= 0) return -1;
  const uint64_t deadline = uptime_ms() + timeout_ms;
  int status = 0;
  for (;;) {
    const pid_t left = waitpid(impl_->pid, &status, WNOHANG);
    if (left == impl_->pid) {
      impl_->pid = -1;
      return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    if (left < 0 && errno != EINTR) {
      impl_->pid = -1;
      return -1;
    }
    if (uptime_ms() >= deadline) {
      impl_->timed_out = true;
      kill(impl_->pid, SIGKILL);
      while (waitpid(impl_->pid, &status, 0) < 0 && errno == EINTR) {
      }
      impl_->pid = -1;
      return -1;
    }
    sleep_ms(5);
  }
}

bool MuxPipe::timed_out() const { return impl_->timed_out; }

// posix_spawn, never fork: the engine holds gigabytes of clip in memory, and a fork makes every page of it copy on its next write.
ChildResult run_child(const std::vector<std::string>& command, unsigned timeout_ms, bool low_priority,
                      const std::function<bool()>& keep_going) {
  ChildResult result;
  if (command.empty()) return result;
  std::vector<char*> arguments;
  for (const std::string& argument : command) arguments.push_back(const_cast<char*>(argument.c_str()));
  arguments.push_back(nullptr);
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
  // A group of its own, so ending it ends what it started as well.
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
  posix_spawnattr_setpgroup(&attributes, 0);
  // A job outliving its engine is work nobody is waiting for: a BuffrX job asks the kernel to end it with this process
  // (prepare_main_thread, app_loop.cpp).
  const std::string engine = "BUFFRX_END_WITH=" + std::to_string(getpid());
  std::vector<char*> variables;
  for (char** variable = environ; *variable; ++variable) variables.push_back(*variable);
  variables.push_back(const_cast<char*>(engine.c_str()));
  variables.push_back(nullptr);
  pid_t pid = -1;
  const int failed = posix_spawnp(&pid, arguments[0], &files, &attributes, arguments.data(), variables.data());
  posix_spawnattr_destroy(&attributes);
  posix_spawn_file_actions_destroy(&files);
  if (failed) return result;
  result.started = true;
  if (low_priority) setpriority(PRIO_PROCESS, static_cast<id_t>(pid), 5);  // below the game and the engine

  const uint64_t until = uptime_ms() + timeout_ms;
  uint64_t asked = uptime_ms();
  int status = 0;
  for (;;) {
    const pid_t left = waitpid(pid, &status, WNOHANG);
    if (left == pid) break;
    if (left < 0 && errno != EINTR) return result;  // nothing to wait for any more, and no exit code to tell
    const uint64_t now = uptime_ms();
    if (!result.timed_out && !result.stopped) {
      if (now >= until) {
        result.timed_out = true;
      } else if (keep_going && now - asked >= 250) {
        asked = now;
        result.stopped = !keep_going();
      }
      if (result.timed_out || result.stopped) kill(-pid, SIGKILL);
    }
    sleep_ms(10);
  }
  if (WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
  return result;
}

bool start_detached(const std::vector<std::string>& command) {
  if (command.empty()) return false;
  std::vector<char*> arguments;
  for (const std::string& argument : command) arguments.push_back(const_cast<char*>(argument.c_str()));
  arguments.push_back(nullptr);
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
  pid_t pid = -1;
  const int failed = posix_spawnp(&pid, arguments[0], nullptr, &attributes, arguments.data(), environ);
  posix_spawnattr_destroy(&attributes);
  if (failed) return false;
  // Somebody has to collect it when it ends while this process still runs.
  std::thread([pid] {
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
    }
  }).detach();
  return true;
}

bool wait_process_exit(uint32_t pid, unsigned timeout_ms) {
  const int process = static_cast<int>(syscall(SYS_pidfd_open, static_cast<pid_t>(pid), 0));
  if (process < 0) return errno == ESRCH;
  const uint64_t until = uptime_ms() + timeout_ms;
  int woke = -1;
  do {
    const uint64_t now = uptime_ms();
    pollfd wait{process, POLLIN, 0};
    woke = poll(&wait, 1, now < until ? static_cast<int>(until - now) : 0);
  } while (woke < 0 && errno == EINTR);
  close(process);
  return woke > 0;
}

// The desktop's proxy setting reaches programs as *_proxy environment variables, which the helper reads itself.
std::string system_proxy() {
  const auto normalize = [](const char* raw) {
    if (!raw) return std::string();
    std::string value(raw);
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    size_t first = 0, last = value.size();
    while (first < last && space(value[first])) ++first;
    while (last > first && space(value[last - 1])) --last;
    value = value.substr(first, last - first);
    if (value.empty()) return std::string();
    const size_t scheme_end = value.find("://");
    if (scheme_end == std::string::npos) return "http://" + value;
    if (scheme_end == 0 || scheme_end + 3 == value.size()) return std::string();
    std::string scheme;
    for (size_t i = 0; i < scheme_end; ++i) {
      const char c = value[i];
      scheme.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    }
    if (scheme != "http" && scheme != "https") return std::string();
    return value;
  };
  for (const char* name : {"HTTPS_PROXY", "https_proxy", "HTTP_PROXY", "http_proxy", "ALL_PROXY", "all_proxy"}) {
    const std::string proxy = normalize(std::getenv(name));
    if (!proxy.empty()) return proxy;
  }
  return std::string();
}

}  // namespace bx
