// The last lines the engine said, kept in a file that survives the process.
//
// Nothing is written to disk while the engine works quietly, and an engine that is killed, crashes hard or hangs leaves
// a log that ends before the cause. A small ring of the last info-and-above lines lives in a memory-mapped file: the
// operating system owns those pages, so they reach the disk even when the process is ended with TerminateProcess. The next
// start reads them when the running marker says the last run did not exit cleanly, and writes them into the log.
//
// The ring is plain bytes with a small header, so the rules (wrap, order, a torn first line) are tested without a file.
// Cost per line: one copy of at most 240 bytes into already-resident pages. No system call, no flush.
#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "../shared/log.h"

namespace bx {

inline constexpr size_t kCrashRingBytes = 64 * 1024;
inline constexpr size_t kCrashRingHeader = 32;  // "BXR1", u32 size, u64 bytes ever written, 8 chars of run id, padding

inline void crash_ring_init(char* buffer, size_t size, const std::string& run) {
  std::memset(buffer, 0, size);
  std::memcpy(buffer, "BXR1", 4);
  const uint32_t stored = static_cast<uint32_t>(size);
  std::memcpy(buffer + 4, &stored, 4);
  std::memcpy(buffer + 16, run.data(), std::min<size_t>(run.size(), 8));
}

// One line, newline added, wrapping at the end of the body. The total is stored last so a reader that is cut off mid-write
// sees a count that never runs ahead of the bytes.
inline void crash_ring_append(char* buffer, size_t size, const char* line, size_t length) {
  const size_t body = size - kCrashRingHeader;
  length = std::min(length, static_cast<size_t>(240));
  uint64_t total = 0;
  std::memcpy(&total, buffer + 8, 8);
  size_t at = static_cast<size_t>(total % body);
  for (size_t i = 0; i < length; ++i) {
    buffer[kCrashRingHeader + at] = line[i] == '\n' ? ' ' : line[i];
    at = (at + 1) % body;
  }
  buffer[kCrashRingHeader + at] = '\n';
  total += length + 1;
  std::memcpy(buffer + 8, &total, 8);
}

// The lines in the order they were written, the oldest partly overwritten one dropped. Empty for a buffer that is not a ring.
inline std::string crash_ring_read(const char* buffer, size_t size, std::string* run = nullptr) {
  if (size <= kCrashRingHeader || std::memcmp(buffer, "BXR1", 4) != 0) return "";
  uint32_t stored = 0;
  std::memcpy(&stored, buffer + 4, 4);
  if (stored != size) return "";
  if (run) *run = std::string(buffer + 16, strnlen(buffer + 16, 8));
  uint64_t total = 0;
  std::memcpy(&total, buffer + 8, 8);
  const size_t body = size - kCrashRingHeader;
  std::string text;
  if (total <= body) {
    text.assign(buffer + kCrashRingHeader, static_cast<size_t>(total));
  } else {
    const size_t start = static_cast<size_t>(total % body);
    text.assign(buffer + kCrashRingHeader + start, body - start);
    text.append(buffer + kCrashRingHeader, start);
    const size_t newline = text.find('\n');  // the first line is the one the writer wrapped over
    text = newline == std::string::npos ? std::string() : text.substr(newline + 1);
  }
  return text;
}

// "<ms since the epoch> <level letter> [tag] text": formatted by hand, because this runs inside the log's lock on every line.
inline size_t crash_ring_format(char* out, size_t capacity, int64_t ms, LogLevel level, const char* tag, const std::string& text) {
  char digits[24];
  int count = 0;
  int64_t value = ms < 0 ? 0 : ms;
  do {
    digits[count++] = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value > 0 && count < 20);
  size_t used = 0;
  while (count > 0 && used < capacity) out[used++] = digits[--count];
  const char letters[] = {'d', 'i', 'n', 'w', 'e'};
  if (used + 3 < capacity) {
    out[used++] = ' ';
    out[used++] = letters[static_cast<int>(level)];
    out[used++] = ' ';
  }
  if (tag && *tag && used + 3 < capacity) {
    out[used++] = '[';
    for (const char* c = tag; *c && used + 2 < capacity; ++c) out[used++] = *c;
    out[used++] = ']';
    out[used++] = ' ';
  }
  for (size_t i = 0; i < text.size() && used < capacity; ++i) out[used++] = text[i];
  return used;
}

// A stored line as the log words it: "2026-11-15 18:03:00.123 [warn] text".
inline std::string crash_ring_line_text(const std::string& stored) {
  const size_t space = stored.find(' ');
  if (space == std::string::npos || space + 2 >= stored.size()) return stored;
  const int64_t ms = std::strtoll(stored.substr(0, space).c_str(), nullptr, 10);
  const char* names[] = {"debug", "info", "note", "warn", "error"};
  const char level = stored[space + 1];
  const char* name = level == 'd' ? names[0] : level == 'i' ? names[1] : level == 'n' ? names[2] : level == 'w' ? names[3] : names[4];
  return Log::stamp_text(ms) + " [" + name + "] " + stored.substr(space + 3);
}

// The file side: a 64 KB file mapped into the process. `load` reads what the last run left, `start` begins this run's ring.
class CrashRing {
public:
  static CrashRing& instance() {
    static CrashRing* ring = new CrashRing;
    return *ring;
  }

  // What the previous run's ring held, as log-worded lines. Read before `start` replaces it.
  static std::string load(const std::string& path, std::string* run = nullptr) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return "";
    std::string bytes(kCrashRingBytes, '\0');
    const size_t read = std::fread(&bytes[0], 1, bytes.size(), file);
    std::fclose(file);
    if (read != kCrashRingBytes) return "";
    const std::string stored = crash_ring_read(bytes.data(), bytes.size(), run);
    std::string out;
    size_t from = 0;
    while (from < stored.size()) {
      size_t to = stored.find('\n', from);
      if (to == std::string::npos) to = stored.size();
      if (to > from) out += crash_ring_line_text(stored.substr(from, to - from)) + "\n";
      from = to + 1;
    }
    return out;
  }

  bool start(const std::string& path, const std::string& run) {
    file_ = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return false;
    mapping_ = CreateFileMappingA(file_, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(kCrashRingBytes), nullptr);
    if (!mapping_) return fail();
    view_ = static_cast<char*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, kCrashRingBytes));
    if (!view_) return fail();
    crash_ring_init(view_, kCrashRingBytes, run);
    return true;
  }

  void append(int64_t ms, LogLevel level, const char* tag, const std::string& text) {
    if (!view_) return;
    char line[256];
    const size_t length = crash_ring_format(line, 240, ms, level, tag, text);
    crash_ring_append(view_, kCrashRingBytes, line, length);
  }

  // A clean exit: the mapping is released (the pages are written by the system) and the file removed, so it is not read as
  // the trace of a crash next time.
  void finish(const std::string& path) {
    if (view_) UnmapViewOfFile(view_);
    if (mapping_) CloseHandle(mapping_);
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    view_ = nullptr;
    mapping_ = nullptr;
    file_ = INVALID_HANDLE_VALUE;
    DeleteFileA(path.c_str());
  }

private:
  bool fail() {
    if (mapping_) CloseHandle(mapping_);
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    mapping_ = nullptr;
    file_ = INVALID_HANDLE_VALUE;
    return false;
  }
  HANDLE file_ = INVALID_HANDLE_VALUE;
  HANDLE mapping_ = nullptr;
  char* view_ = nullptr;
};

inline void crash_ring_sink(int64_t ms, LogLevel level, const char* tag, const std::string& text) {
  CrashRing::instance().append(ms, level, tag, text);
}

}  // namespace bx
