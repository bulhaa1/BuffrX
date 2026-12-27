// The programs this engine starts: one it talks to for a while, and one it runs once and waits for.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace bx {

// A helper program this engine talks to over its stdin and stdout, as the share helper is. It never outlives the engine: on Windows
// it is in a job that ends with the engine, on Linux its stdin closes with the engine and that is its signal to leave.
class PipedChild {
public:
  // `command` is the program and its arguments, as in run_child. With `errors_too` what it writes to stderr arrives in between, else
  // it goes nowhere. Null when it could not be started.
  static std::unique_ptr<PipedChild> start(const std::vector<std::string>& command, bool errors_too = false);
  ~PipedChild();                                                     // ends it when it is still running
  PipedChild(const PipedChild&) = delete;
  PipedChild& operator=(const PipedChild&) = delete;

  bool write(const std::string& text);
  void close_input();
  bool running() const;
  void finish(int wait_ms);                      // waits this long for it to leave, then ends it
  size_t read(char* buffer, size_t capacity);    // blocks; 0 when its output ended or the read was cancelled
  void end();                                    // at once, from any thread
  void cancel_read();                            // the read in progress returns 0

private:
  PipedChild();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// A child process that takes a binary stream on stdin with bounded write and finish times (obs-ffmpeg-mux).
// Stdout and stderr go to NUL / /dev/null so an unread output pipe can never stall the writer; a hung child is killed on timeout.
class MuxPipe {
public:
  static std::unique_ptr<MuxPipe> start(const std::vector<std::string>& command);
  ~MuxPipe();
  MuxPipe(const MuxPipe&) = delete;
  MuxPipe& operator=(const MuxPipe&) = delete;

  bool write(const void* data, size_t size, unsigned timeout_ms);
  // Closes stdin and waits up to `timeout_ms` for the child to exit cleanly. Kills it on timeout and returns -1.
  int finish(unsigned timeout_ms);
  bool timed_out() const;

private:
  MuxPipe();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct ChildResult {
  bool started = false;
  bool timed_out = false;  // it outlived its time and was ended
  bool stopped = false;    // keep_going said no and it was ended
  int exit_code = -1;      // -1 when it was ended by a crash or a signal
};
// Runs a program, at a low priority unless told otherwise, with no window and no output, and waits for it. `command` is the program and its arguments, each
// one whole: nothing splits them at a space. `keep_going` is asked four times a second while it runs; false ends it.
ChildResult run_child(const std::vector<std::string>& command, unsigned timeout_ms, bool low_priority = true,
                      const std::function<bool()>& keep_going = {});
#ifdef _WIN32
std::string child_command_line(const std::vector<std::string>& command);  // the same as the one line Windows takes
#endif

// Starts a program that goes on after this one is gone, in this program's own folder. False when it could not be started.
bool start_detached(const std::vector<std::string>& command);
// Waits for a process this one did not start. False when it is still there after `timeout_ms`; true when there is no such process.
bool wait_process_exit(uint32_t pid, unsigned timeout_ms);

// The proxy this account is set to use, as one http:// address, or "" (the helper then looks at HTTP_PROXY itself).
std::string system_proxy();

}  // namespace bx
