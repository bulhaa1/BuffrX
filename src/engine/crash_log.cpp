#include "crash_log.h"

#include "../shared/log.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>

// MinGW's TLS directory symbol; declared at global scope so it keeps external linkage.
extern "C" IMAGE_TLS_DIRECTORY _tls_used;

namespace bx {
namespace {

// What the handler saw.
std::atomic<DWORD> g_fault_code{0};
std::atomic<void*> g_fault_address{nullptr};
// The type of a C++ exception, as the runtime's own pointer to it, and its message. Read later,
// where the runtime is safe to use: the message is what says whether this is a deadlocked mutex
// or a bad allocation.
std::atomic<void*> g_fault_type{nullptr};
std::atomic<bool> g_has_message{false};
// The message of the exception, copied out with memcpy: the C runtime may not be called here.
char g_fault_message[256] = {0};

// The report file, opened once. The handler writes to it directly: the C runtime may not be used
// there, and the process is often gone before the tick can report anything.
std::atomic<HANDLE> g_report{INVALID_HANDLE_VALUE};
std::atomic<bool> g_clean_exit{false};
std::string g_report_path;
char g_run_id[16] = {0};
// First-chance exceptions are many (the graphics backend raises and catches some on every start), and each used to
// write a line with no time on it: 3859 of the 8550 lines in one log. A minute allows a few; the rest are only counted,
// and the tick says how many.
constexpr int kReportsPerMinute = 6;
std::atomic<ULONGLONG> g_window_start{0};
std::atomic<int> g_window_count{0};
std::atomic<int> g_not_written{0};

// Whether a piece of memory is really there to be read. The handler must not fault, so every
// pointer it follows is checked first.
bool readable(const void* address, size_t size) {
  if (!address) return false;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info)) return false;
  if (info.State != MEM_COMMIT) return false;
  if (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
  const uintptr_t start = reinterpret_cast<uintptr_t>(address);
  return start + size <= reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
}

// The report is built by hand: no C runtime, no allocation, no lock. These three do the work.
void append(char* buffer, size_t size, size_t& used, const char* text) {
  while (*text && used + 1 < size) buffer[used++] = *text++;
  buffer[used] = '\0';
}

void append_hex(char* buffer, size_t size, size_t& used, uintptr_t value) {
  char digits[24] = {0};
  int count = 0;
  if (!value) {
    digits[count++] = '0';
  } else {
    while (value && count < 20) {
      digits[count++] = "0123456789abcdef"[value & 0xF];
      value >>= 4;
    }
  }
  char reversed[24] = {0};
  for (int i = 0; i < count; ++i) reversed[i] = digits[count - 1 - i];
  append(buffer, size, used, reversed);
}

void append_module_name(char* buffer, size_t size, size_t& used, const char* module, uintptr_t offset) {
  if (!module) {
    append(buffer, size, used, "an unknown module+0x");
    append_hex(buffer, size, used, offset);
    return;
  }
  append(buffer, size, used, module);
  append(buffer, size, used, "+0x");
  append_hex(buffer, size, used, offset);
}

void append_module(char* buffer, size_t size, size_t& used, void* module, uintptr_t offset) {
  if (!module) {
    append_module_name(buffer, size, used, nullptr, offset);
    return;
  }
  char name[MAX_PATH] = {0};
  GetModuleFileNameA(static_cast<HMODULE>(module), name, sizeof(name));
  const char* leaf = name;
  for (const char* c = name; *c; ++c) {
    if (*c == '\\' || *c == '/') leaf = c + 1;
  }
  append_module_name(buffer, size, used, leaf, offset);
}

// Writes the report where it cannot be lost: the log file, opened for append, written with nothing
// but the operating system. The tick repeats the same words in the ordinary log.
void append_digits(char* buffer, size_t size, size_t& used, unsigned value, int width) {
  char digits[12] = {0};
  for (int i = width - 1; i >= 0; --i) {
    digits[i] = static_cast<char>('0' + value % 10);
    value /= 10;
  }
  append(buffer, size, used, digits);
}

void write_report(DWORD code, void* address) {
  const HANDLE report = g_report.load(std::memory_order_relaxed);
  if (report == INVALID_HANDLE_VALUE) return;
  const ULONGLONG now = GetTickCount64();
  const ULONGLONG started = g_window_start.load(std::memory_order_relaxed);
  if (now - started >= 60000) {
    g_window_start.store(now, std::memory_order_relaxed);
    g_window_count.store(0, std::memory_order_relaxed);
  }
  if (g_window_count.fetch_add(1, std::memory_order_relaxed) >= kReportsPerMinute) {
    g_not_written.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  char buffer[512] = {0};
  size_t used = 0;
  // The same stamp as every other line: date, time to the millisecond, run.
  SYSTEMTIME at{};
  GetLocalTime(&at);
  append(buffer, sizeof(buffer), used, "[");
  append_digits(buffer, sizeof(buffer), used, at.wYear, 4);
  append(buffer, sizeof(buffer), used, "-");
  append_digits(buffer, sizeof(buffer), used, at.wMonth, 2);
  append(buffer, sizeof(buffer), used, "-");
  append_digits(buffer, sizeof(buffer), used, at.wDay, 2);
  append(buffer, sizeof(buffer), used, " ");
  append_digits(buffer, sizeof(buffer), used, at.wHour, 2);
  append(buffer, sizeof(buffer), used, ":");
  append_digits(buffer, sizeof(buffer), used, at.wMinute, 2);
  append(buffer, sizeof(buffer), used, ":");
  append_digits(buffer, sizeof(buffer), used, at.wSecond, 2);
  append(buffer, sizeof(buffer), used, ".");
  append_digits(buffer, sizeof(buffer), used, at.wMilliseconds, 3);
  if (g_run_id[0]) {
    append(buffer, sizeof(buffer), used, " ");
    append(buffer, sizeof(buffer), used, g_run_id);
  }
  append(buffer, sizeof(buffer), used, "] [note] [exception] raised in the engine (code 0x");
  append_hex(buffer, sizeof(buffer), used, code);
  append(buffer, sizeof(buffer), used, ") in ");
  HMODULE module = nullptr;
  if (address) {
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(address), &module);
  }
  append_module(buffer, sizeof(buffer), used, module,
                reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module));
  append(buffer, sizeof(buffer), used, "\r\n");
  DWORD written = 0;
  WriteFile(report, buffer, static_cast<DWORD>(used), &written, nullptr);
}

// The log is about to be renamed (it rotates while the engine runs): this handle must not hold it open, and the handler
// finds a new one afterwards. Called under the log's lock, never from the handler.
void on_log_rotate(bool reopened) {
  if (!reopened) {
    const HANDLE old = g_report.exchange(INVALID_HANDLE_VALUE);
    if (old != INVALID_HANDLE_VALUE) CloseHandle(old);
    return;
  }
  if (g_report_path.empty()) return;
  g_report.store(CreateFileA(g_report_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
}

// The handler. Nothing here may touch the C runtime, and it must not walk the stack either: the
// graphics backend raises exceptions of its own while it works, and unwinding inside that handler
// is what brought the engine down - the fault ended up in ntdll's heap, with the log empty.
//
// What it does is the least: two stores, a report written with nothing but the operating system,
// and a return. The report is small on purpose - the code, the address and the module it is in.
LONG WINAPI on_fault(EXCEPTION_POINTERS* info) {
  if (!info || !info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
  const DWORD code = info->ExceptionRecord->ExceptionCode;
  // Windows sends every C++ DLL a thread-detach notice with this code. It is not a fault.
  if (code == 0x406D1388) return EXCEPTION_CONTINUE_SEARCH;
  g_fault_code.store(code, std::memory_order_relaxed);
  g_fault_address.store(info->ExceptionRecord->ExceptionAddress, std::memory_order_relaxed);
  // A C++ exception carries its type and its message in the object it was thrown with: the type
  // descriptor first, then the exception itself, whose first word is the text. Only the pointers
  // are taken here, and only when the memory is really there; the name and the text are read later,
  // where the runtime is safe to use. Reading them here faulted inside the handler, which is the
  // worst place to fault.
  if (code == 0xe06d7363 && info->ExceptionRecord->NumberParameters > 1) {
    const auto object = reinterpret_cast<const char*>(info->ExceptionRecord->ExceptionInformation[1]);
    if (object && readable(object, 2 * sizeof(void*))) {
      const void* type = *reinterpret_cast<const void* const*>(object);
      if (type && readable(type, 24)) g_fault_type.store(const_cast<void*>(type), std::memory_order_relaxed);
      const void* message = *reinterpret_cast<const void* const*>(object + sizeof(void*));
      if (message && readable(message, sizeof(void*))) {
        const char* text = *reinterpret_cast<const char* const*>(message);
        if (text && readable(text, 2)) {
          size_t length = 0;
          while (length < sizeof(g_fault_message) - 1 && text[length]) ++length;
          memcpy(g_fault_message, text, length);
          g_fault_message[length] = '\0';
          g_has_message.store(true, std::memory_order_relaxed);
        }
      }
    }
  }
  write_report(code, info->ExceptionRecord->ExceptionAddress);
  // Keep looking: the exception may be one libobs handles itself, and saying so is its business.
  return EXCEPTION_CONTINUE_SEARCH;
}

// Called when an exception escapes every handler and the process is about to end. It is handed the
// exception itself, so the log says what it was. A bare rethrow with no active exception is itself an
// exception, which re-enters this handler until the stack is gone and nothing is written.
void on_terminate() {
  char line[512] = {0};
  const std::exception_ptr failure = std::current_exception();
  if (failure) {
    try {
      std::rethrow_exception(failure);
    } catch (const std::exception& error) {
      std::snprintf(line, sizeof(line), "the engine is ending: %s", error.what());
    } catch (...) {
      std::snprintf(line, sizeof(line), "the engine is ending with an unknown error");
    }
  } else {
    std::snprintf(line, sizeof(line), "the engine is ending: std::terminate was called with no active exception");
  }
  BX_LOG_ERROR("%s", line);
}

// Runs at process detach even when the engine never reaches its own shutdown, so the log names the
// caller's return addresses. Nothing here allocates, locks, or uses the C runtime.
VOID NTAPI on_process_exit(PVOID, DWORD reason, PVOID reserved) {
  if (reason != DLL_PROCESS_DETACH) return;
  if (g_clean_exit.load(std::memory_order_relaxed)) return;
  const HANDLE report = g_report.load(std::memory_order_relaxed);
  if (report == INVALID_HANDLE_VALUE) return;
  SYSTEMTIME at{};
  GetLocalTime(&at);
  const ExitTraceTime time{at.wYear, at.wMonth, at.wDay, at.wHour, at.wMinute, at.wSecond, at.wMilliseconds};
  void* stack[24] = {nullptr};
  const USHORT captured = CaptureStackBackTrace(0, 24, stack, nullptr);
  char names[24][MAX_PATH] = {{0}};
  ExitTraceFrame frames[24] = {};
  int count = 0;
  for (USHORT i = 0; i < captured && count < 24; ++i) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(stack[i]);
    if (!address) continue;
    HMODULE module = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &module) && module) {
      GetModuleFileNameA(module, names[count], MAX_PATH);
      const char* leaf = names[count];
      for (const char* c = names[count]; *c; ++c) {
        if (*c == '\\' || *c == '/') leaf = c + 1;
      }
      frames[count].module = leaf;
      frames[count].offset = address - reinterpret_cast<uintptr_t>(module);
    } else {
      frames[count].module = nullptr;
      frames[count].offset = address;
    }
    ++count;
  }
  char buffer[8192] = {0};
  const size_t used = format_exit_trace(buffer, sizeof(buffer), time, g_run_id, reserved != nullptr, frames, count);
  if (!used) return;
  DWORD written = 0;
  WriteFile(report, buffer, static_cast<DWORD>(used), &written, nullptr);
  FlushFileBuffers(report);
}

// The callback pointer sits between MinGW's own TLS list bounds so the loader calls it.
__attribute__((section(".CRT$XLB"), used)) PIMAGE_TLS_CALLBACK g_process_exit_callback = on_process_exit;

// MinGW only emits a TLS directory when its _tls_used symbol is referenced; the directory points at
// the .CRT$XLB list above.
__attribute__((used)) const void* const g_tls_directory = &::_tls_used;

}  // namespace

size_t format_exit_trace(char* buffer, size_t size, const ExitTraceTime& at, const char* run_id,
                         bool exit_or_terminate, const ExitTraceFrame* frames, int frame_count) {
  if (!buffer || size == 0) return 0;
  size_t used = 0;
  buffer[0] = '\0';
  // The same stamp as every other line: date, time to the millisecond, run.
  append(buffer, size, used, "[");
  append_digits(buffer, size, used, at.year, 4);
  append(buffer, size, used, "-");
  append_digits(buffer, size, used, at.month, 2);
  append(buffer, size, used, "-");
  append_digits(buffer, size, used, at.day, 2);
  append(buffer, size, used, " ");
  append_digits(buffer, size, used, at.hour, 2);
  append(buffer, size, used, ":");
  append_digits(buffer, size, used, at.minute, 2);
  append(buffer, size, used, ":");
  append_digits(buffer, size, used, at.second, 2);
  append(buffer, size, used, ".");
  append_digits(buffer, size, used, at.millis, 3);
  if (run_id && run_id[0]) {
    append(buffer, size, used, " ");
    append(buffer, size, used, run_id);
  }
  append(buffer, size, used, "] [note] [exit] the process is ending without BuffrX's shutdown (");
  // An exe's TLS callback sees a null reserved argument even on ExitProcess, so null says less than it seems.
  append(buffer, size, used, exit_or_terminate ? "the loader says the process is ending" : "ExitProcess or exit");
  append(buffer, size, used, "), called from: ");
  for (int i = 0; i < frame_count; ++i) {
    if (i > 0) append(buffer, size, used, ", ");
    const ExitTraceFrame frame = frames ? frames[i] : ExitTraceFrame{nullptr, 0};
    append_module_name(buffer, size, used, frame.module, frame.offset);
  }
  append(buffer, size, used, "\r\n");
  return used;
}

void crash_log_mark_clean_exit() {
  g_clean_exit.store(true, std::memory_order_relaxed);
}

void install_crash_handler() {
  // The report goes to the engine's own log, opened for append. The C runtime's file handle is not
  // used: the handler may not touch the runtime.
  const std::string& path = Log::instance().path();
  if (!path.empty()) {
    g_report_path = path;
    std::snprintf(g_run_id, sizeof(g_run_id), "%s", Log::instance().run_id().c_str());
    g_report.store(CreateFileA(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    Log::instance().set_rotate_hook(&on_log_rotate);
  }
  AddVectoredExceptionHandler(1, on_fault);
  std::set_terminate(on_terminate);
}

void report_fault() {
  const int skipped = g_not_written.exchange(0, std::memory_order_relaxed);
  if (skipped > 0) {
    BX_LOGT_NOTE("exception", "%d more first-chance exceptions were counted and not written (the first %d a minute are)", skipped,
                 kReportsPerMinute);
  }
  const DWORD code = g_fault_code.exchange(0, std::memory_order_relaxed);
  if (code == 0) return;
  void* address = g_fault_address.exchange(nullptr, std::memory_order_relaxed);
  void* type = g_fault_type.exchange(nullptr, std::memory_order_relaxed);
  char where[160] = {0};
  HMODULE module = nullptr;
  if (address) {
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(address), &module);
  }
  if (module) {
    char name[MAX_PATH] = {0};
    GetModuleFileNameA(module, name, sizeof(name));
    const char* leaf = name;
    for (const char* c = name; *c; ++c) {
      if (*c == '\\' || *c == '/') leaf = c + 1;
    }
    std::snprintf(where, sizeof(where), "%s+0x%llx", leaf,
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) -
                                                reinterpret_cast<uintptr_t>(module)));
  }
  // The name of the type: the runtime's descriptor holds it after two pointers, and it is a mangled
  // name that starts with ".?AV". "system_error" is a deadlocked mutex, "bad_alloc" is memory, and
  // anything else is a bug of ours.
  char type_name[160] = {0};
  if (type && readable(type, 24)) {
    const char* name = *reinterpret_cast<const char* const*>(reinterpret_cast<const char*>(type) + 16);
    if (name && readable(name, 2)) {
      size_t length = 0;
      while (length < sizeof(type_name) - 1 && name[length]) ++length;
      memcpy(type_name, name, length);
      type_name[length] = '\0';
    }
  }
  // A warning, not an error: this is a first-chance exception, and the graphics backend raises and catches some of its own
  // on every start (one 0xe06d7363 in KERNELBASE at each launch). One that really ends the process is reported by
  // on_terminate (an error) and by Windows' own crash log, so an error line here only made a healthy start look broken.
  if (type_name[0]) {
    BX_LOG_WARN("an exception was raised (code 0x%08lx) in %s: %s", code, where, type_name);
  } else if (code == 0xe06d7363UL) {
    // A C++ throw with no type visible (it came from a module, not this binary) has been caught by
    // whoever threw it: libobs's graphics backend raises one at every launch. Debug, or every healthy
    // start reads as half broken.
    BX_LOG_DEBUG("a caught exception was raised (code 0x%08lx) in %s", code, where);
  } else {
    BX_LOG_WARN("an exception was raised (code 0x%08lx) in %s", code, where);
  }
  if (g_has_message.exchange(false, std::memory_order_relaxed) && g_fault_message[0]) {
    BX_LOG_WARN("  the exception says: %s", g_fault_message);
    g_fault_message[0] = '\0';
  }
}

}  // namespace bx
