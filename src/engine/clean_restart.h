#pragma once
#include "clean_restart_args.h"
#include <windows.h>
#include <string>

namespace bx {
class PendingSuccessor {
 public:
  PendingSuccessor() = default;
  ~PendingSuccessor() { abort(); }
  PendingSuccessor(const PendingSuccessor&) = delete;
  PendingSuccessor& operator=(const PendingSuccessor&) = delete;
  HANDLE handle() const { return process_; }
  DWORD pid() const { return pid_; }
  void abort();
  void commit();
 private:
  friend bool launch_clean_successor(bool, bool, PendingSuccessor&, std::string&, const wchar_t*, DWORD, const DisplayRecoveryChain&, bool);
  HANDLE process_ = nullptr;
  DWORD pid_ = 0;
};
bool launch_clean_successor(bool buffer, bool show, PendingSuccessor& out, std::string& error,
                            const wchar_t* executable = nullptr, DWORD timeout_ms = 5000,
                            const DisplayRecoveryChain& chain = {}, bool record = false);
bool wait_clean_predecessor(const CleanRestartArgs& args, std::string& error, DWORD timeout_ms = 30000);
}
