// The Windows half of pipe.h: a named pipe, one instance for each slot, every transfer overlapped.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

#include "pipe_frame.h"

namespace bx {

using PipeHandle = HANDLE;

inline PipeHandle no_pipe() { return INVALID_HANDLE_VALUE; }
inline void pipe_close(PipeHandle pipe) { CloseHandle(pipe); }

// Windows' PIPE_REJECT_REMOTE (0x8). llvm-mingw's winbase.h, which is the toolchain here, does not
// define it; the SDK does, with this value.
constexpr DWORD kPipeRejectRemote = 0x00000008;

// The reader waits in slices so it can notice a dropped client even if closing the handle does not
// signal its completion event.
constexpr DWORD kReaderPollMs = 250;
// The full name of the pipe called `name`.
inline std::string pipe_address(const std::string& name) {
  return name.rfind("\\\\.\\pipe\\", 0) == 0 ? name : "\\\\.\\pipe\\" + name;
}

inline bool pipe_read_exact(HANDLE pipe, void* buffer, DWORD bytes) {
  auto* cursor = static_cast<unsigned char*>(buffer);
  DWORD remaining = bytes;
  while (remaining > 0) {
    DWORD read = 0;
    if (!ReadFile(pipe, cursor, remaining, &read, nullptr) || read == 0) return false;
    cursor += read;
    remaining -= read;
  }
  return true;
}

inline bool pipe_write_exact(HANDLE pipe, const void* buffer, DWORD bytes) {
  auto* cursor = static_cast<const unsigned char*>(buffer);
  DWORD remaining = bytes;
  while (remaining > 0) {
    DWORD written = 0;
    if (!WriteFile(pipe, cursor, remaining, &written, nullptr) || written == 0) return false;
    cursor += written;
    remaining -= written;
  }
  return true;
}

// One overlapped transfer on a pipe opened with FILE_FLAG_OVERLAPPED. timeout_ms of INFINITE waits
// in kReaderPollMs slices and gives up when the client is marked closed; any other value is a
// deadline that drops the operation with CancelIoEx. The OVERLAPPED and its event belong to the
// caller and must stay valid for the whole operation.
inline bool pipe_overlapped_transfer(HANDLE pipe, void* buffer, DWORD bytes, DWORD* transferred, OVERLAPPED& overlapped,
                                     HANDLE event, DWORD timeout_ms, bool is_write,
                                     const std::atomic<bool>* abort) {
  ResetEvent(event);
  overlapped.Offset = 0;
  overlapped.OffsetHigh = 0;
  overlapped.hEvent = event;
  DWORD done = 0;
  const BOOL started = is_write ? WriteFile(pipe, buffer, bytes, &done, &overlapped)
                                : ReadFile(pipe, buffer, bytes, &done, &overlapped);
  if (!started) {
    if (GetLastError() != ERROR_IO_PENDING) return false;
    for (;;) {
      const DWORD wait = WaitForSingleObject(event, timeout_ms == INFINITE ? kReaderPollMs : timeout_ms);
      if (wait == WAIT_OBJECT_0) break;
      if (wait == WAIT_TIMEOUT) {
        if (timeout_ms != INFINITE || (abort && abort->load())) {
          CancelIoEx(pipe, &overlapped);
          // Windows owns the buffer and the OVERLAPPED until the cancelled transfer has ended.
          GetOverlappedResult(pipe, &overlapped, &done, TRUE);
          return false;
        }
        continue;
      }
      return false;
    }
    if (!GetOverlappedResult(pipe, &overlapped, &done, FALSE)) return false;
  }
  *transferred = done;
  return true;
}

inline bool pipe_read_frame_overlapped(HANDLE pipe, std::string& payload, OVERLAPPED& overlapped, HANDLE event,
                                       const std::atomic<bool>* abort) {
  unsigned char header[4];
  size_t have = 0;
  while (have < 4) {
    DWORD got = 0;
    if (!pipe_overlapped_transfer(pipe, header + have, 4 - static_cast<DWORD>(have), &got, overlapped, event, INFINITE,
                                  false, abort)) {
      return false;
    }
    if (got == 0) return false;
    have += got;
  }
  uint32_t length = 0;
  if (!frame_length(header, length)) return false;
  payload.resize(length);
  have = 0;
  while (have < length) {
    DWORD got = 0;
    if (!pipe_overlapped_transfer(pipe, &payload[have], length - static_cast<DWORD>(have), &got, overlapped, event,
                                  INFINITE, false, abort)) {
      return false;
    }
    if (got == 0) return false;
    have += got;
  }
  return true;
}

inline bool pipe_write_frame_overlapped(HANDLE pipe, const std::string& payload, OVERLAPPED& overlapped, HANDLE event,
                                        DWORD timeout_ms) {
  if (payload.size() > kMaxFrameBytes) return false;
  std::string frame = frame_bytes(payload);
  size_t have = 0;
  while (have < frame.size()) {
    DWORD got = 0;
    if (!pipe_overlapped_transfer(pipe, &frame[have], static_cast<DWORD>(frame.size() - have), &got, overlapped, event,
                                  timeout_ms, true, nullptr)) {
      return false;
    }
    if (got == 0) return false;
    have += got;
  }
  return true;
}

// What every slot listens on. Windows has nothing to hold here: each slot makes its own instance from the name.
class PipeListener {
public:
  bool open(const std::string& name) {
    address_ = pipe_address(name);
    return true;
  }
  void cancel() {}
  void close() {}
  const std::string& address() const { return address_; }

private:
  std::string address_;
};

// One slot's end of the line.
class PipeLine {
public:
  // Never a connection from another PC over \\<pc>\pipe\<name>: the protocol hands out live link
  // tokens, so a remote reader must not get in. The pipe keeps Windows' default DACL, which is
  // this account, SYSTEM and Administrators; an SDDL DACL of our own denied the local client,
  // because the owner SID the object gets is not always the one the ACE placeholder resolves to.
  bool create(PipeListener& listener) {
    pipe_ = CreateNamedPipeA(listener.address().c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                             PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | kPipeRejectRemote, PIPE_UNLIMITED_INSTANCES,
                             64 * 1024, 64 * 1024, 0, nullptr);
    if (pipe_ == INVALID_HANDLE_VALUE) return false;
    read_event_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    write_event_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    connect_event_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (read_event_ && write_event_ && connect_event_) return true;
    close();
    return false;
  }

  // Waits for the next client on the slot's instance.
  //
  // After a client has been served, the instance is disconnected first, because that is what makes
  // it available again: until the server says so, Windows considers it still taken by the client
  // that has just gone, and a new client is told the pipe is busy. No client can land in the
  // window between the two calls, for exactly that reason - the instance is not free yet.
  //
  // DisconnectNamedPipe throws away what the client never read, and returns at once. No FlushFileBuffers before it: that
  // one waits until the client has read everything, and a client that was dropped for not reading never does. The slot would
  // stay in that wait for good, and with every slot stuck the engine is alive and answers nobody.
  //
  // The very first wait does NOT disconnect: the instance was created a moment ago and a client
  // may have connected to it already, and disconnecting then would throw that client away.
  // Disconnects the departing client under the slot's write lock (no FlushFileBuffers: a dropped client never reads).
  void disconnect_client() {
    if (pipe_ != INVALID_HANDLE_VALUE) DisconnectNamedPipe(pipe_);
  }

  bool wait_for_client(bool) {
    for (;;) {
      ResetEvent(connect_event_);
      connect_ov_.hEvent = connect_event_;
      DWORD error = 0;
      if (ConnectNamedPipe(pipe_, &connect_ov_)) return true;
      error = GetLastError();
      if (error == ERROR_PIPE_CONNECTED) return true;  // a client arrived while the old one was going
      if (error == ERROR_IO_PENDING) {
        WaitForSingleObject(connect_event_, INFINITE);
        DWORD transferred = 0;
        if (GetOverlappedResult(pipe_, &connect_ov_, &transferred, FALSE)) return true;
        error = GetLastError();
      }
      if (error != ERROR_NO_DATA) return false;
      // A client connected and left before this wait started. The instance is still closing, so it
      // must be disconnected before it can listen again; otherwise the slot retires for good.
      if (!DisconnectNamedPipe(pipe_)) return false;
    }
  }

  bool read_frame(std::string& payload, const std::atomic<bool>* abort) {
    return pipe_read_frame_overlapped(pipe_, payload, read_ov_, read_event_, abort);
  }
  bool write_frame(const std::string& payload, uint32_t timeout_ms) {
    return pipe_write_frame_overlapped(pipe_, payload, write_ov_, write_event_, timeout_ms);
  }

  // Wakes the slot's thread from a read. The pending CONNECT is left alone on purpose: a slot that lost its connect would
  // be gone for good, and the pool would shrink by one every time a client went quiet - until no client could connect at
  // all and the server looked dead.
  void drop_client() {
    CancelIoEx(pipe_, &read_ov_);
    CancelIoEx(pipe_, &write_ov_);
  }

  // The server is going: wakes the slot's thread from whatever it waits on. The handle itself belongs to that thread:
  // closing it here would pull the pipe out from under a connect that is still in flight, which is an access violation,
  // not a shutdown.
  void cancel() {
    CancelIoEx(pipe_, &connect_ov_);
    drop_client();
  }

  // The slot's thread only, as it retires, under the slot's write lock. Closing the handle ends the connection.
  void close() {
    if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
    pipe_ = INVALID_HANDLE_VALUE;
    for (HANDLE* event : {&read_event_, &write_event_, &connect_event_}) {
      if (*event) CloseHandle(*event);
      *event = nullptr;
    }
  }

private:
  std::atomic<HANDLE> pipe_{INVALID_HANDLE_VALUE};
  OVERLAPPED read_ov_{};
  OVERLAPPED write_ov_{};
  // The pending connect, kept here so that stopping the server can cancel it: a thread blocked in ConnectNamedPipe with a
  // local OVERLAPPED cannot be woken at all.
  OVERLAPPED connect_ov_{};
  HANDLE read_event_ = nullptr;
  HANDLE write_event_ = nullptr;
  HANDLE connect_event_ = nullptr;
};

// A connection to the pipe called `name`, or no_pipe() once the time is up.
inline PipeHandle pipe_connect(const std::string& name, uint32_t timeout_ms) {
  const std::string address = pipe_address(name);
  const DWORD started = GetTickCount();
  while (GetTickCount() - started < timeout_ms) {
    HANDLE pipe = CreateFileA(address.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) return pipe;
    // A busy pipe is waited on, which is the cheap path; a name with no server yet gets a short
    // sleep, so the loop does not spin while the engine is still starting.
    if (GetLastError() == ERROR_PIPE_BUSY) {
      WaitNamedPipeA(address.c_str(), 100);
    } else {
      Sleep(50);
    }
  }
  return INVALID_HANDLE_VALUE;
}

}  // namespace bx
