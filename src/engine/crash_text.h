// The words of a crash report (crash_log.h), built inside a handler on either system.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>

#include "../shared/log.h"
#include "crash_log.h"

namespace bx {

// The report is built by hand: no C runtime, no allocation, no lock. These do the work.
inline void append(char* buffer, size_t size, size_t& used, const char* text) {
  while (*text && used + 1 < size) buffer[used++] = *text++;
  buffer[used] = '\0';
}

inline void append_hex(char* buffer, size_t size, size_t& used, uintptr_t value) {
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

inline void append_module_name(char* buffer, size_t size, size_t& used, const char* module, uintptr_t offset) {
  if (!module) {
    append(buffer, size, used, "an unknown module+0x");
    append_hex(buffer, size, used, offset);
    return;
  }
  append(buffer, size, used, module);
  append(buffer, size, used, "+0x");
  append_hex(buffer, size, used, offset);
}

inline void append_digits(char* buffer, size_t size, size_t& used, unsigned value, int width) {
  char digits[12] = {0};
  for (int i = width - 1; i >= 0; --i) {
    digits[i] = static_cast<char>('0' + value % 10);
    value /= 10;
  }
  append(buffer, size, used, digits);
}

// The stamp every line of the log starts with: date, time to the millisecond, run.
inline void append_stamp(char* buffer, size_t size, size_t& used, const ExitTraceTime& at, const char* run_id) {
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
}

// Formats the exit-trace line into buffer; returns the length written (without the terminator).
inline size_t format_exit_trace(char* buffer, size_t size, const ExitTraceTime& at, const char* run_id,
                         bool exit_or_terminate, const ExitTraceFrame* frames, int frame_count) {
  if (!buffer || size == 0) return 0;
  size_t used = 0;
  buffer[0] = '\0';
  append_stamp(buffer, size, used, at, run_id);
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

// Called when an exception escapes every handler and the process is about to end. It is handed the
// exception itself, so the log says what it was. A bare rethrow with no active exception is itself an
// exception, which re-enters this handler until the stack is gone and nothing is written.
[[noreturn]] inline void log_terminate() {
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
  std::abort();
}

}  // namespace bx
