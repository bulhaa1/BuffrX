#include "../../engine/child_process.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <winhttp.h>

#include "../../engine/link_math.h"
#include "../../shared/files.h"
#include "../../shared/fs.h"

namespace bx {

struct PipedChild::Impl {
  HANDLE process = nullptr;
  HANDLE job = nullptr;
  HANDLE in = nullptr;
  HANDLE out = nullptr;
};

PipedChild::PipedChild() : impl_(new Impl) {}

std::unique_ptr<PipedChild> PipedChild::start(const std::vector<std::string>& arguments, bool errors_too) {
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE in_read = nullptr, in_write = nullptr, out_read = nullptr, out_write = nullptr;
  if (!CreatePipe(&in_read, &in_write, &inherit, 0)) return nullptr;
  if (!CreatePipe(&out_read, &out_write, &inherit, 0)) {
    // The first pair was opened and nothing will use it: both handles go back.
    CloseHandle(in_read);
    CloseHandle(in_write);
    return nullptr;
  }
  SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = in_read;
  startup.hStdOutput = out_write;
  startup.hStdError = errors_too ? out_write : nul;
  std::wstring command = utf8_to_wide(child_command_line(arguments));
  PROCESS_INFORMATION process{};
  // Suspended until it is in the job: killed with the engine, whatever way the engine ends.
  const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                      CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                                      nullptr, &startup, &process);
  CloseHandle(in_read);
  CloseHandle(out_write);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!started) {
    CloseHandle(in_write);
    CloseHandle(out_read);
    return nullptr;
  }
  HANDLE job = CreateJobObjectA(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    AssignProcessToJobObject(job, process.hProcess);
  }
  ResumeThread(process.hThread);
  CloseHandle(process.hThread);
  std::unique_ptr<PipedChild> child(new PipedChild());
  child->impl_->process = process.hProcess;
  child->impl_->job = job;
  child->impl_->in = in_write;
  child->impl_->out = out_read;
  return child;
}

PipedChild::~PipedChild() {
  close_input();
  finish(0);
  if (impl_->out) CloseHandle(impl_->out);
}

bool PipedChild::write(const std::string& text) {
  if (!impl_->in) return false;
  DWORD written = 0;
  return WriteFile(impl_->in, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
}

void PipedChild::close_input() {
  if (impl_->in) CloseHandle(impl_->in);
  impl_->in = nullptr;
}

bool PipedChild::running() const { return impl_->process && WaitForSingleObject(impl_->process, 0) == WAIT_TIMEOUT; }

void PipedChild::finish(int wait_ms) {
  if (impl_->process) {
    if (WaitForSingleObject(impl_->process, static_cast<DWORD>(wait_ms)) != WAIT_OBJECT_0) TerminateProcess(impl_->process, 1);
    CloseHandle(impl_->process);
  }
  if (impl_->job) CloseHandle(impl_->job);
  impl_->process = impl_->job = nullptr;
}

size_t PipedChild::read(char* buffer, size_t capacity) {
  DWORD bytes = 0;
  return ReadFile(impl_->out, buffer, static_cast<DWORD>(capacity), &bytes, nullptr) ? bytes : 0;
}

void PipedChild::end() {
  if (impl_->process) TerminateProcess(impl_->process, 1);
}

void PipedChild::cancel_read() { CancelIoEx(impl_->out, nullptr); }

struct MuxPipe::Impl {
  HANDLE process = nullptr;
  HANDLE job = nullptr;
  HANDLE in = nullptr;
  HANDLE write_event = nullptr;
  bool timed_out = false;
  bool finished = false;
};

MuxPipe::MuxPipe() : impl_(new Impl) {}

std::unique_ptr<MuxPipe> MuxPipe::start(const std::vector<std::string>& command) {
  if (command.empty()) return nullptr;
  static std::atomic<uint64_t> seq{0};
  const std::wstring pipe_name = L"\\\\.\\pipe\\buffrx-mux-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                 std::to_wstring(++seq);
  HANDLE in_write = CreateNamedPipeW(pipe_name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED,
                                     PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, nullptr);
  if (in_write == INVALID_HANDLE_VALUE) return nullptr;
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE in_read = CreateFileW(pipe_name.c_str(), GENERIC_READ, 0, &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (in_read == INVALID_HANDLE_VALUE) {
    CloseHandle(in_write);
    return nullptr;
  }
  HANDLE write_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!write_event) {
    CloseHandle(in_read);
    CloseHandle(in_write);
    return nullptr;
  }
  HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = in_read;
  startup.hStdOutput = nul;
  startup.hStdError = nul;
  std::wstring line = utf8_to_wide(child_command_line(command));
  PROCESS_INFORMATION info{};
  const BOOL started = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE,
                                      CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &info);
  CloseHandle(in_read);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!started) {
    CloseHandle(write_event);
    CloseHandle(in_write);
    return nullptr;
  }
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !AssignProcessToJobObject(job, info.hProcess)) {
      CloseHandle(job);
      job = nullptr;
    }
  }
  ResumeThread(info.hThread);
  CloseHandle(info.hThread);
  std::unique_ptr<MuxPipe> pipe(new MuxPipe());
  pipe->impl_->process = info.hProcess;
  pipe->impl_->job = job;
  pipe->impl_->in = in_write;
  pipe->impl_->write_event = write_event;
  return pipe;
}

MuxPipe::~MuxPipe() {
  if (!impl_->finished) finish(0);
  if (impl_->write_event) CloseHandle(impl_->write_event);
  if (impl_->in) CloseHandle(impl_->in);
  if (impl_->process) CloseHandle(impl_->process);
  if (impl_->job) CloseHandle(impl_->job);
}

bool MuxPipe::write(const void* data, size_t size, unsigned timeout_ms) {
  if (!impl_->in || !impl_->process) return false;
  if (size == 0) return true;
  const auto* bytes = static_cast<const uint8_t*>(data);
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  size_t sent = 0;
  while (sent < size) {
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - sent, 1u << 20));
    ResetEvent(impl_->write_event);
    OVERLAPPED ov{};
    ov.hEvent = impl_->write_event;
    DWORD written = 0;
    if (WriteFile(impl_->in, bytes + sent, chunk, &written, &ov)) {
      if (written == 0) return false;
      sent += written;
      continue;
    }
    if (GetLastError() != ERROR_IO_PENDING) return false;
    const ULONGLONG now = GetTickCount64();
    const DWORD wait_ms = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
    HANDLE handles[2] = {impl_->write_event, impl_->process};
    const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, wait_ms);
    if (wait == WAIT_OBJECT_0) {
      if (!GetOverlappedResult(impl_->in, &ov, &written, FALSE) || written == 0) return false;
      sent += written;
      continue;
    }
    if (wait == WAIT_TIMEOUT) {
      impl_->timed_out = true;
      TerminateProcess(impl_->process, 1);
    }
    CancelIoEx(impl_->in, &ov);
    DWORD ignored = 0;
    GetOverlappedResult(impl_->in, &ov, &ignored, TRUE);
    return false;
  }
  return true;
}

int MuxPipe::finish(unsigned timeout_ms) {
  impl_->finished = true;
  if (impl_->in) {
    CloseHandle(impl_->in);
    impl_->in = nullptr;
  }
  if (!impl_->process) return -1;
  int exit_code = -1;
  if (WaitForSingleObject(impl_->process, timeout_ms) == WAIT_OBJECT_0) {
    DWORD code = 0;
    if (GetExitCodeProcess(impl_->process, &code)) exit_code = static_cast<int>(code);
  } else {
    impl_->timed_out = true;
    TerminateProcess(impl_->process, 1);
    WaitForSingleObject(impl_->process, 5000);
  }
  CloseHandle(impl_->process);
  impl_->process = nullptr;
  if (impl_->job) {
    CloseHandle(impl_->job);
    impl_->job = nullptr;
  }
  return exit_code;
}

bool MuxPipe::timed_out() const { return impl_->timed_out; }

std::string child_command_line(const std::vector<std::string>& command) {
  std::string line;
  for (size_t i = 0; i < command.size(); ++i) {
    const std::string& argument = command[i];
    if (i > 0) line += ' ';
    if (i > 0 && !argument.empty() && argument.find_first_of(" \t\"") == std::string::npos) {
      line += argument;
      continue;
    }
    // The program's own reading of a quoted argument (CommandLineToArgvW): backslashes are plain until a quote follows them.
    line += '"';
    size_t backslashes = 0;
    for (const char c : argument) {
      if (c == '"') line.append(backslashes + 1, '\\');
      backslashes = c == '\\' ? backslashes + 1 : 0;
      line += c;
    }
    line.append(backslashes, '\\');
    line += '"';
  }
  return line;
}

ChildResult run_child(const std::vector<std::string>& arguments, unsigned timeout_ms, bool low_priority,
                      const std::function<bool()>& keep_going) {
  ChildResult result;
  std::wstring command = utf8_to_wide(child_command_line(arguments));
  // What it prints goes nowhere, and it must not land on a console.
  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  HANDLE sink = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = startup.hStdError = sink;
  startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION info{};
  const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                      CREATE_NO_WINDOW | (low_priority ? BELOW_NORMAL_PRIORITY_CLASS : 0), nullptr, nullptr,
                                      &startup, &info);
  if (sink != INVALID_HANDLE_VALUE) CloseHandle(sink);
  if (!started) return result;
  result.started = true;
  CloseHandle(info.hThread);

  // A child outliving its engine is work nobody is waiting for: the job ends it with this process.
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !AssignProcessToJobObject(job, info.hProcess)) {
      CloseHandle(job);
      job = nullptr;
    }
  }

  const ULONGLONG until = GetTickCount64() + timeout_ms;
  bool left = false;
  while (!left && !result.timed_out && !result.stopped) {
    const ULONGLONG now = GetTickCount64();
    const DWORD rest = now >= until ? 0 : static_cast<DWORD>(until - now);
    left = WaitForSingleObject(info.hProcess, keep_going ? std::min<DWORD>(rest, 250) : rest) == WAIT_OBJECT_0;
    if (left) break;
    result.timed_out = GetTickCount64() >= until;
    result.stopped = !result.timed_out && keep_going && !keep_going();
  }
  if (!left) {
    TerminateProcess(info.hProcess, 1);
    WaitForSingleObject(info.hProcess, 5000);
  }
  DWORD code = 0;
  GetExitCodeProcess(info.hProcess, &code);
  result.exit_code = static_cast<int>(code);
  CloseHandle(info.hProcess);
  if (job) CloseHandle(job);
  return result;
}

bool start_detached(const std::vector<std::string>& command) {
  std::wstring line = utf8_to_wide(child_command_line(command));
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr,
                      utf8_to_wide(fs::executable_dir()).c_str(), &startup, &process)) {
    return false;
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return true;
}

bool wait_process_exit(uint32_t pid, unsigned timeout_ms) {
  HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!process) return true;
  const bool gone = WaitForSingleObject(process, timeout_ms) == WAIT_OBJECT_0;
  CloseHandle(process);
  return gone;
}

// Settings > Network > Proxy, or a school's or an office's policy.
// shortcut: a PAC script setting (lpszAutoConfigUrl) is not evaluated; use WinHttpGetProxyForUrl if a
// network that only offers a PAC script and blocks direct HTTPS turns up.
std::string system_proxy() {
  WINHTTP_CURRENT_USER_IE_PROXY_CONFIG config{};
  if (!WinHttpGetIEProxyConfigForCurrentUser(&config)) return std::string();
  std::string setting;
  if (config.lpszProxy) {
    for (const wchar_t* c = config.lpszProxy; *c; ++c) setting += *c < 128 ? static_cast<char>(*c) : '?';
  }
  if (config.lpszProxy) GlobalFree(config.lpszProxy);
  if (config.lpszProxyBypass) GlobalFree(config.lpszProxyBypass);
  if (config.lpszAutoConfigUrl) GlobalFree(config.lpszAutoConfigUrl);
  return proxy_from_windows(setting);
}

}  // namespace bx
