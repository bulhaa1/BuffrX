// Hands the engine over to a fresh copy of itself: the new one says it is up, the old one leaves, and only then does the new one
// start work.
#pragma once
#include "clean_restart_args.h"
#include <string>

namespace bx {
class PendingSuccessor {
 public:
  PendingSuccessor() = default;
  ~PendingSuccessor() { abort(); }
  PendingSuccessor(const PendingSuccessor&) = delete;
  PendingSuccessor& operator=(const PendingSuccessor&) = delete;
  void* handle() const { return process_; }  // Windows' process handle; null on Linux
  uint32_t pid() const { return pid_; }
  void abort();
  void commit();
 private:
  friend bool launch_clean_successor(bool, bool, PendingSuccessor&, std::string&, const std::string&, unsigned, const DisplayRecoveryChain&, bool);
  void* process_ = nullptr;
  uint32_t pid_ = 0;
};
// `executable`: this program when empty.
bool launch_clean_successor(bool buffer, bool show, PendingSuccessor& out, std::string& error,
                            const std::string& executable = {}, unsigned timeout_ms = 5000,
                            const DisplayRecoveryChain& chain = {}, bool record = false);
bool wait_clean_predecessor(const CleanRestartArgs& args, std::string& error, unsigned timeout_ms = 30000);
}
