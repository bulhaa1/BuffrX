// Pure formatting checks for the process-exit trace line (crash_log.h).
// Included by engine_tests.cpp after check(), like the other *_tests.h headers; call
// test_exit_trace() from main().
#pragma once

#include <cstdio>
#include <cstring>
#include <string>

#include "../src/engine/crash_text.h"

void test_exit_trace() {
  using namespace bx;
  std::printf("exit trace\n");

  const ExitTraceTime at{2026, 12, 19, 13, 5, 7, 42};
  const ExitTraceFrame frames[] = {{"buffrx-engine.exe", 0x1234}, {"ntdll.dll", 0xab}};
  const std::string stamp = "[2026-12-19 13:05:07.042 run7] [note] [exit] the process is ending without BuffrX's shutdown ";

  char buffer[512] = {0};
  const std::string exit_line = stamp +
                                "(the loader says the process is ending), called from: buffrx-engine.exe+0x1234, ntdll.dll+0xab\r\n";
  const size_t exit_used = format_exit_trace(buffer, sizeof(buffer), at, "run7", true, frames, 2);
  check(std::string(buffer) == exit_line, "exit trace formats timestamp, run, reason and frames");
  check(exit_used == exit_line.size() && std::strlen(buffer) == exit_used,
        "exit trace returns the written length and terminates the buffer");

  const std::string unload_line = stamp +
                                  "(ExitProcess or exit), called from: buffrx-engine.exe+0x1234, ntdll.dll+0xab\r\n";
  const size_t unload_used = format_exit_trace(buffer, sizeof(buffer), at, "run7", false, frames, 2);
  check(std::string(buffer) == unload_line, "a null reserved argument names ExitProcess");
  check(unload_used == unload_line.size(), "ExitProcess line length matches");

  const std::string zero_line = stamp + "(the loader says the process is ending), called from: \r\n";
  const size_t zero_used = format_exit_trace(buffer, sizeof(buffer), at, "run7", true, nullptr, 0);
  check(std::string(buffer) == zero_line, "zero frames still end the line with CRLF");
  check(zero_used == zero_line.size(), "zero-frame line length matches");

  const std::string no_run_line =
      "[2026-12-19 13:05:07.042] [note] [exit] the process is ending without BuffrX's shutdown "
      "(the loader says the process is ending), called from: an unknown module+0x10\r\n";
  const ExitTraceFrame unknown_frame[] = {{nullptr, 0x10}};
  format_exit_trace(buffer, sizeof(buffer), at, "", true, unknown_frame, 1);
  check(std::string(buffer) == no_run_line, "an empty run id and unknown module still format");

  char exact[512] = {0};
  const size_t exact_size = exit_line.size() + 1;
  const size_t exact_used = format_exit_trace(exact, exact_size, at, "run7", true, frames, 2);
  check(exact_used == exit_line.size() && exact_used + 1 == exact_size &&
            exact[exact_used - 2] == '\r' && exact[exact_used - 1] == '\n',
        "the line ends with CRLF when the whole line fits");

  char small[64];
  std::memset(small, 'Z', sizeof(small));
  const size_t cut = format_exit_trace(small, 16, at, "run7", true, frames, 2);
  check(cut == 15 && std::strlen(small) == cut && small[15] == '\0',
        "truncation stops at the caller buffer end and terminates");
  check(std::strncmp(small, "[2026-12-19 13:", 15) == 0, "truncation keeps the prefix");
  check(small[16] == 'Z' && small[63] == 'Z', "truncation writes nothing past the caller size");

  char tiny[4] = {'a', 'b', 'c', 'd'};
  check(format_exit_trace(tiny, 1, at, "run7", true, frames, 2) == 0 && tiny[0] == '\0' && tiny[1] == 'b',
        "a one-byte buffer only gets its terminator");
  tiny[0] = 'a';
  check(format_exit_trace(tiny, 0, at, "run7", true, frames, 2) == 0 && tiny[0] == 'a',
        "a zero-byte buffer is left untouched");
  check(format_exit_trace(nullptr, 10, at, "run7", true, frames, 2) == 0, "a null buffer is refused");
}
