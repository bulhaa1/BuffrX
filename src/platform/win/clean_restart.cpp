#include "../../engine/clean_restart.h"

#include <windows.h>

#include <vector>

#include "../../shared/files.h"

namespace bx {
namespace {
bool fail(std::string& error, const char* operation, DWORD code) {
  error = std::string(operation) + " (Win32 " + std::to_string(code) + ")";
  return false;
}
}
void PendingSuccessor::abort() {
  if (process_) {
    if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) {
      if (TerminateProcess(process_, 1)) WaitForSingleObject(process_, 5000);
    }
    CloseHandle(process_);
    process_ = nullptr;
    pid_ = 0;
  }
}
void PendingSuccessor::commit() {
  if (process_) CloseHandle(process_);
  process_ = nullptr;
  pid_ = 0;
}
bool launch_clean_successor(bool buffer, bool show, PendingSuccessor& out, std::string& error,
                            const std::string& executable, unsigned timeout_ms, const DisplayRecoveryChain& chain, bool record) {
  if (out.handle()) return fail(error, "successor already pending", ERROR_BUSY);
  error.clear();
  if (!valid_display_recovery_chain(chain)) return fail(error, "invalid display recovery chain", ERROR_INVALID_PARAMETER);
  std::vector<wchar_t> path(32768);
  DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (!length || length >= path.size()) return fail(error, "GetModuleFileNameW", GetLastError());
  std::wstring exe = executable.empty() ? std::wstring(path.data()) : utf8_to_wide(executable);
  std::wstring directory(path.data(), length);
  auto slash = directory.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return fail(error, "executable directory", ERROR_INVALID_NAME);
  directory.resize(slash);
  HANDLE event = nullptr;
  std::wstring name;
  for (unsigned i = 0; i < 100; ++i) {
    name = L"Local\\BuffrX-clean-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
           std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(i);
    event = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
    if (!event) return fail(error, "CreateEventW", GetLastError());
    if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    CloseHandle(event); event = nullptr;
  }
  if (!event) return fail(error, "readiness event collision", ERROR_ALREADY_EXISTS);
  std::wstring command = L"\"" + exe + L"\" --clean-restart " + std::to_wstring(GetCurrentProcessId()) +
                         L" " + name + (buffer ? L" 1" : L" 0") + (show ? L" --show" : L"") + (record ? L" --record" : L"");
  if (!chain.key.empty()) command += L" --display-recovery " + std::wstring(chain.key.begin(), chain.key.end()) + L" " + std::to_wstring(chain.attempts);
  STARTUPINFOW startup{}; startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr, directory.c_str(), &startup, &process)) {
    DWORD code = GetLastError(); CloseHandle(event); return fail(error, "CreateProcessW", code);
  }
  CloseHandle(process.hThread);
  out.process_ = process.hProcess; out.pid_ = process.dwProcessId;
  HANDLE handles[] = {event, process.hProcess};
  DWORD result = WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
  DWORD code = result == WAIT_FAILED ? GetLastError() : result;
  CloseHandle(event);
  const bool exited = WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0;
  if (exited) {
    DWORD exit_code = 0;
    GetExitCodeProcess(process.hProcess, &exit_code);
    out.abort();
    error = "successor exited before handoff (exit " + std::to_string(exit_code) + ")";
    return false;
  }
  if (result != WAIT_OBJECT_0) {
    out.abort();
    return fail(error, "successor readiness wait", code);
  }
  return true;
}
bool wait_clean_predecessor(const CleanRestartArgs& args, std::string& error, unsigned timeout_ms) {
  error.clear();
  if (!args.pid || args.pid == GetCurrentProcessId()) return fail(error, "invalid predecessor", ERROR_INVALID_PARAMETER);
  HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, args.pid);
  if (!process) return fail(error, "OpenProcess predecessor", GetLastError());
  HANDLE event = OpenEventA(EVENT_MODIFY_STATE, FALSE, args.readiness.c_str());
  if (!event) { DWORD code = GetLastError(); CloseHandle(process); return fail(error, "OpenEvent readiness", code); }
  if (!SetEvent(event)) { DWORD code = GetLastError(); CloseHandle(event); CloseHandle(process); return fail(error, "SetEvent readiness", code); }
  CloseHandle(event);
  DWORD result = WaitForSingleObject(process, timeout_ms);
  DWORD code = result == WAIT_FAILED ? GetLastError() : result;
  CloseHandle(process);
  if (result != WAIT_OBJECT_0) return fail(error, "predecessor wait", code);
  return true;
}
}
