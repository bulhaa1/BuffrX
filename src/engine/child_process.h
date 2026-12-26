// The programs this engine starts: one it talks to for a while, and one it runs once and waits for.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace bx {

// A helper program this engine talks to over its stdin and stdout, as the share helper is. It never outlives the engine: on Windows
// it is in a job that ends with the engine, on Linux its stdin closes with the engine and that is its signal to leave.
class PipedChild {
public:
  static std::unique_ptr<PipedChild> start(const std::string& exe);  // null when it could not be started
  ~PipedChild();                                                     // ends it when it is still running
  PipedChild(const PipedChild&) = delete;
  PipedChild& operator=(const PipedChild&) = delete;

  bool write(const std::string& text);
  void close_input();
  bool running() const;
  void finish(int wait_ms);                      // waits this long for it to leave, then ends it
  size_t read(char* buffer, size_t capacity);    // blocks; 0 when its output ended or the read was cancelled
  void cancel_read();                            // the read in progress returns 0

private:
  PipedChild();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct ChildResult {
  bool started = false;
  bool timed_out = false;  // it outlived its time and was ended
  int exit_code = -1;      // -1 when it was ended by a crash or a signal
};
// Runs a program, at a low priority unless told otherwise, with no window and no output, and waits for it. `command` is the program and its arguments, each
// one whole: nothing splits them at a space.
ChildResult run_child(const std::vector<std::string>& command, unsigned timeout_ms, bool low_priority = true);
#ifdef _WIN32
std::string child_command_line(const std::vector<std::string>& command);  // the same as the one line Windows takes
#endif

// The proxy this account is set to use, as one http:// address, or "" (the helper then looks at HTTP_PROXY itself).
std::string system_proxy();

}  // namespace bx
