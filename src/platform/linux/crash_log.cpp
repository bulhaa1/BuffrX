// A signal that ends the engine is written into the log with the stack it came from, and then takes its usual course, so the
// system's own crash collector (systemd-coredump, ABRT) still gets it.
#include "../../engine/crash_log.h"

#include <execinfo.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <string>

#include "../../engine/crash_text.h"
#include "../../shared/log.h"

namespace bx {
namespace {

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
std::atomic<int> g_report{-1};
std::atomic<bool> g_clean_exit{false};
std::atomic<bool> g_reported{false};
std::string g_report_path;
char g_run_id[16] = {0};
long g_utc_offset = 0;  // seconds, read when the handler is installed: localtime takes a lock

int open_report() { return ::open(g_report_path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600); }

void on_log_rotate(bool reopened) {
  const int old = g_report.exchange(-1);
  if (old >= 0) ::close(old);
  if (reopened && !g_report_path.empty()) g_report = open_report();
}

// The date from a count of days (the proleptic Gregorian calendar), so nothing here calls the C library's time functions.
ExitTraceTime stamp_now() {
  timespec now{};
  ::clock_gettime(CLOCK_REALTIME, &now);
  const long long seconds = static_cast<long long>(now.tv_sec) + g_utc_offset;
  const long long days = seconds / 86400 + 719468;
  const unsigned second = static_cast<unsigned>(seconds % 86400);
  const unsigned era = static_cast<unsigned>(days / 146097), day = static_cast<unsigned>(days % 146097);
  const unsigned year = (day - day / 1460 + day / 36524 - day / 146096) / 365;
  const unsigned of_year = day - (365 * year + year / 4 - year / 100);
  const unsigned part = (5 * of_year + 2) / 153;
  const unsigned month = part < 10 ? part + 3 : part - 9;
  return {year + era * 400 + (month <= 2 ? 1u : 0u), month, of_year - (153 * part + 2) / 5 + 1, second / 3600, second / 60 % 60,
          second % 60, static_cast<unsigned>(now.tv_nsec / 1000000)};
}

void write_all(int file, const char* text, size_t size) {
  while (size > 0) {
    const ssize_t part = ::write(file, text, size);
    if (part < 0 && errno == EINTR) continue;
    if (part <= 0) return;
    text += part;
    size -= static_cast<size_t>(part);
  }
}

void write_stack(int report) {
  void* stack[48];
  const int count = ::backtrace(stack, 48);
  ::backtrace_symbols_fd(stack, count, report);  // the one form that takes no memory
  ::fsync(report);
}

void on_signal(int signal, siginfo_t* info, void*) {
  const int report = g_report.load();
  if (report >= 0 && !g_reported.exchange(true)) {
    char buffer[256] = {0};
    size_t used = 0;
    append_stamp(buffer, sizeof(buffer), used, stamp_now(), g_run_id);
    append(buffer, sizeof(buffer), used, "] [error] [exception] the engine is ending: signal ");
    append_digits(buffer, sizeof(buffer), used, static_cast<unsigned>(signal), 2);
    append(buffer, sizeof(buffer), used, " at address 0x");
    append_hex(buffer, sizeof(buffer), used, signal == SIGABRT ? 0 : reinterpret_cast<uintptr_t>(info->si_addr));
    append(buffer, sizeof(buffer), used, ", called from:\n");
    write_all(report, buffer, used);
    write_stack(report);
  }
  // SA_RESETHAND has put the default back: the same signal again ends the process the way the system expects.
  ::raise(signal);
}

void on_exit() {
  const int report = g_report.load();
  if (report < 0 || g_clean_exit || g_reported.exchange(true)) return;
  char buffer[512] = {0};
  const size_t used = format_exit_trace(buffer, sizeof(buffer), stamp_now(), g_run_id, false, nullptr, 0);
  write_all(report, buffer, used);
  write_stack(report);
}

}  // namespace

void crash_log_mark_clean_exit() { g_clean_exit = true; }

void install_crash_handler() {
  const std::string& path = Log::instance().path();
  if (!path.empty()) {
    g_report_path = path;
    std::snprintf(g_run_id, sizeof(g_run_id), "%s", Log::instance().run_id().c_str());
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (::localtime_r(&now, &local)) g_utc_offset = local.tm_gmtoff;
    g_report = open_report();
    Log::instance().set_rotate_hook(&on_log_rotate);
  }
  void* warm[1];
  ::backtrace(warm, 1);  // the first call loads a library: not something to do inside the handler
  // A stack of its own, so running out of stack on this thread can be reported too.
  static char spare[64 * 1024];
  stack_t stack{};
  stack.ss_sp = spare;
  stack.ss_size = sizeof(spare);
  ::sigaltstack(&stack, nullptr);
  struct sigaction action{};
  action.sa_sigaction = on_signal;
  action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND | SA_NODEFER;
  sigemptyset(&action.sa_mask);
  for (const int signal : kSignals) ::sigaction(signal, &action, nullptr);
  std::set_terminate(log_terminate);
  std::atexit(on_exit);
}

void report_fault() {}  // Windows notes exceptions that somebody still handles; a signal is only ever the end

}  // namespace bx
