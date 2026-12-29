// The Linux half of pipe.h: a Unix socket in the account's own runtime folder. Every slot waits on the one listening socket.
#pragma once

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "log.h"
#include "pipe_frame.h"

namespace bx {

using PipeHandle = int;

inline PipeHandle no_pipe() { return -1; }
inline void pipe_close(PipeHandle pipe) { ::close(pipe); }

// The socket's file. XDG_RUNTIME_DIR belongs to this account alone and goes with its session. Without one (a bare login) a
// folder under /tmp does the same work, once it is known to be ours and closed to everybody else: /tmp is open to all, and
// somebody else's folder there would hand them the protocol. Empty when there is no safe place.
inline std::string pipe_address(const std::string& name) {
  static const std::string kWindowsPrefix = "\\\\.\\pipe\\";
  if (!name.empty() && name.front() == '/') return name;
  const std::string leaf = name.rfind(kWindowsPrefix, 0) == 0 ? name.substr(kWindowsPrefix.size()) : name;
  if (leaf.empty() || leaf.find('/') != std::string::npos) return std::string();
  const char* runtime = std::getenv("XDG_RUNTIME_DIR");
  if (runtime && *runtime == '/') return std::string(runtime) + "/" + leaf + ".sock";
  const std::string folder = "/tmp/buffrx-" + std::to_string(::getuid());
  if (::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST) return std::string();
  struct stat found;
  if (::lstat(folder.c_str(), &found) != 0 || !S_ISDIR(found.st_mode) || found.st_uid != ::getuid() || (found.st_mode & 077) != 0)
    return std::string();
  return folder + "/" + leaf + ".sock";
}

inline bool socket_address(const std::string& path, sockaddr_un& address) {
  std::memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= sizeof(address.sun_path)) return false;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  return true;
}

// As much as a Windows pipe holds (the kernel doubles the figure it is given). The default is several times that, and it is
// how much a client can send ahead of the engine, or the engine can write to a client that has stopped reading.
inline void set_socket_buffer(int file) {
  const int bytes = 32 * 1024;
  ::setsockopt(file, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes));
}

// A socket with nobody behind it, or -1 with errno set.
inline int connect_socket(const std::string& path) {
  sockaddr_un address;
  if (!socket_address(path, address)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  const int file = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (file < 0) return -1;
  // Not blocking: a server with a full queue answers EAGAIN, and the caller's own deadline decides.
  if (::connect(file, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    const int error = errno;
    ::close(file);
    errno = error;
    return -1;
  }
  return file;
}

inline bool pipe_read_exact(PipeHandle pipe, void* buffer, size_t bytes) {
  auto* cursor = static_cast<unsigned char*>(buffer);
  while (bytes > 0) {
    const ssize_t got = ::recv(pipe, cursor, bytes, 0);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return false;
    cursor += got;
    bytes -= static_cast<size_t>(got);
  }
  return true;
}

inline bool pipe_write_exact(PipeHandle pipe, const void* buffer, size_t bytes) {
  auto* cursor = static_cast<const unsigned char*>(buffer);
  while (bytes > 0) {
    // MSG_NOSIGNAL: writing to a peer that has gone raises SIGPIPE otherwise, which ends the process.
    const ssize_t sent = ::send(pipe, cursor, bytes, MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR) continue;
    if (sent <= 0) return false;
    cursor += sent;
    bytes -= static_cast<size_t>(sent);
  }
  return true;
}

// The listening socket all the slots wait on, and the signal that ends their waits.
class PipeListener {
public:
  ~PipeListener() { close(); }

  bool open(const std::string& name) {
    close();
    path_ = pipe_address(name);
    sockaddr_un address;
    if (!socket_address(path_, address)) {
      BX_LOG_ERROR("the engine's socket has no usable place: \"%s\"", path_.c_str());
      return false;
    }
    stop_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    file_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (stop_ < 0 || file_ < 0) return failed();
    int bound = ::bind(file_, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (bound != 0 && errno == EADDRINUSE) {
      // The file outlives a server that was killed. Only one that refuses a connection is a leftover.
      const int probe = connect_socket(path_);
      const bool leftover = probe < 0 && errno == ECONNREFUSED;
      if (probe >= 0) ::close(probe);
      if (!leftover) {
        errno = EADDRINUSE;
        return failed();
      }
      ::unlink(path_.c_str());
      bound = ::bind(file_, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    }
    if (bound != 0) return failed();
    struct stat made;
    if (::chmod(path_.c_str(), 0600) == 0 && ::lstat(path_.c_str(), &made) == 0) {
      device_ = made.st_dev;
      node_ = made.st_ino;
      ours_ = true;
    }
    if (!ours_ || ::listen(file_, 4) != 0) return failed();
    return true;
  }

  // Ends every slot's wait, now and from here on.
  void cancel() {
    const uint64_t one = 1;
    if (stop_ >= 0 && ::write(stop_, &one, sizeof(one)) < 0) BX_LOG_WARN("the engine's socket could not be told to stop: %d", errno);
  }

  // Once no slot uses it any more.
  void close() {
    struct stat found;
    // Only the file this server made: another engine may have put its own there since.
    if (ours_ && ::lstat(path_.c_str(), &found) == 0 && found.st_dev == device_ && found.st_ino == node_) ::unlink(path_.c_str());
    ours_ = false;
    if (file_ >= 0) ::close(file_);
    if (stop_ >= 0) ::close(stop_);
    file_ = stop_ = -1;
  }

  int file() const { return file_; }
  int stop_signal() const { return stop_; }

private:
  bool failed() {
    BX_LOG_ERROR("the engine's socket \"%s\" could not be opened: %d", path_.c_str(), errno);
    close();
    return false;
  }

  std::string path_;
  int file_ = -1;
  int stop_ = -1;
  bool ours_ = false;
  dev_t device_ = 0;
  ino_t node_ = 0;
};

// One slot's end of the line. The slot's thread reads and is the only one that opens or closes the socket; any thread may
// write. `write_mutex_` keeps a writer off a socket that is being closed or replaced.
class PipeLine {
public:
  ~PipeLine() { close(); }

  bool create(PipeListener& listener) {
    listener_ = &listener;
    return listener.file() >= 0;
  }

  bool wait_for_client(bool) {
    close();
    for (;;) {
      if (!ready(listener_->file(), POLLIN, -1)) return false;
      const int file = ::accept4(listener_->file(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
      if (file < 0) {
        // Another slot took this client, or it left before it was served.
        if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED) continue;
        // Out of files or memory: the client stays in the queue, so without a pause this would spin.
        BX_LOG_WARN("a client could not be accepted: %d", errno);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        continue;
      }
      ucred peer{};
      socklen_t size = sizeof(peer);
      if (::getsockopt(file, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != ::getuid()) {
        BX_LOG_WARN("a client of another account was turned away");
        ::close(file);
        continue;
      }
      set_socket_buffer(file);
      std::lock_guard<std::mutex> lock(write_mutex_);
      file_ = file;
      return true;
    }
  }

  bool read_frame(std::string& payload, const std::atomic<bool>*) {
    unsigned char header[4];
    uint32_t length = 0;
    if (!read_all(header, sizeof(header)) || !frame_length(header, length)) return false;
    payload.resize(length);
    return length == 0 || read_all(&payload[0], length);
  }

  // A write that fails ends the connection it was for, here, while this socket is certainly still that one's.
  bool write_frame(const std::string& payload, uint32_t timeout_ms) {
    if (payload.size() > kMaxFrameBytes) return false;
    const std::string frame = frame_bytes(payload);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (file_ < 0) return false;
    for (size_t have = 0; have < frame.size();) {
      const ssize_t sent = ::send(file_, frame.data() + have, frame.size() - have, MSG_NOSIGNAL);
      if (sent > 0) {
        have += static_cast<size_t>(sent);
        continue;
      }
      if (sent < 0 && errno == EINTR) continue;
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (sent < 0 && errno == EAGAIN && left > 0 && ready(file_, POLLOUT, static_cast<int>(left))) continue;
      ::shutdown(file_, SHUT_RDWR);
      return false;
    }
    return true;
  }

  void drop_client() {}              // write_frame has already ended it
  void disconnect_client() { close(); }
  void cancel() { listener_->cancel(); }

  void close() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (file_ >= 0) ::close(file_);
    file_ = -1;
  }

private:
  // Waits until `file` can go on. False when the time is up or the server is stopping. A closed or failed connection
  // counts as ready: the call that follows says what happened to it.
  bool ready(int file, short events, int timeout_ms) const {
    for (;;) {
      pollfd waits[2] = {{file, events, 0}, {listener_->stop_signal(), POLLIN, 0}};
      const int count = ::poll(waits, 2, timeout_ms);
      if (count < 0 && errno == EINTR) continue;
      return count > 0 && waits[1].revents == 0;
    }
  }

  bool read_all(void* buffer, size_t bytes) const {
    auto* cursor = static_cast<unsigned char*>(buffer);
    while (bytes > 0) {
      const ssize_t got = ::recv(file_, cursor, bytes, 0);
      if (got > 0) {
        cursor += got;
        bytes -= static_cast<size_t>(got);
        continue;
      }
      if (got < 0 && errno == EINTR) continue;
      if (got == 0 || errno != EAGAIN || !ready(file_, POLLIN, -1)) return false;
    }
    return true;
  }

  PipeListener* listener_ = nullptr;
  int file_ = -1;
  std::mutex write_mutex_;
};

// A connection to the engine's socket called `name`, or no_pipe() once the time is up.
inline PipeHandle pipe_connect(const std::string& name, uint32_t timeout_ms) {
  const std::string path = pipe_address(name);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    const int file = connect_socket(path);
    if (file >= 0) {
      ::fcntl(file, F_SETFL, ::fcntl(file, F_GETFL) & ~O_NONBLOCK);
      set_socket_buffer(file);
      return file;
    }
    if (std::chrono::steady_clock::now() >= deadline) return no_pipe();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

}  // namespace bx
