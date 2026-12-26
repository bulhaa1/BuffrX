// What the checks ask of the system, the same on Windows and Linux.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../src/shared/fs.h"

namespace fs = bx::fs;
using bx::process_id;
using bx::sleep_ms;
using bx::uptime_ms;

// The system's own folder for throwaway files, with its separator at the end.
inline std::string temp_folder() {
#ifdef _WIN32
  const char* folder = std::getenv("TEMP");
#else
  const char* folder = std::getenv("TMPDIR");
  if (!folder || !*folder) folder = "/tmp";
#endif
  std::string path = folder ? folder : ".";
  if (path.back() != '\\' && path.back() != '/') path += fs::kSep;
  return path;
}

inline void remove_folder_tree(const std::string& folder) {
  std::vector<fs::Entry> entries;
  fs::list(folder, entries);
  for (const fs::Entry& entry : entries) {
    const std::string path = folder + fs::kSep + entry.name;
    if (entry.dir && !entry.link) remove_folder_tree(path);
    else fs::remove_file(path);
  }
  fs::remove_dir(folder);
}

// Null takes the variable away.
inline void set_env(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value ? value : "");
#else
  if (value) setenv(name, value, 1);
  else unsetenv(name);
#endif
}

inline std::string file_text(const std::string& path) {
  std::string text;
  if (FILE* file = std::fopen(path.c_str(), "rb")) {
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
    std::fclose(file);
  }
  return text;
}

inline std::string env_text(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

// A path below a test's own folder, written in the tests with Windows' separator.
inline std::string here(std::string path) {
#ifndef _WIN32
  for (char& c : path) {
    if (c == '\\') c = '/';
  }
#endif
  return path;
}

// Whether a file somebody has open refuses to be renamed and removed. It does on Windows; on Linux the name goes and the reader keeps
// what it was reading, so the checks of that refusal have nothing to check there.
#ifdef _WIN32
inline constexpr bool kOpenFileStays = true;
#else
inline constexpr bool kOpenFileStays = false;
#endif

// A file held open the way another program holds it.
class HeldFile {
public:
  enum class As { reader, writer, alone };  // reader and writer let others read and write; alone shares nothing (Windows only)
  HeldFile(const std::string& path, As as);
  ~HeldFile() { release(); }
  HeldFile(const HeldFile&) = delete;
  HeldFile& operator=(const HeldFile&) = delete;
  bool held() const { return file_ != nullptr; }
  void release();

private:
  void* file_ = nullptr;
};

bool set_file_time(const std::string& path, int64_t windows_ticks);  // 100 ns since 1601, what MediaIdentity keeps
void set_file_read_only(const std::string& path, bool read_only);
inline int64_t ticks_of_unix_ms(int64_t ms) { return (ms + 11644473600000LL) * 10000; }

// Every file below a folder, as whole paths.
inline void files_below(const std::string& folder, std::vector<std::string>& out) {
  std::vector<fs::Entry> entries;
  fs::list(folder, entries);
  for (const fs::Entry& entry : entries) {
    const std::string path = folder + fs::kSep + entry.name;
    if (entry.dir) files_below(path, out);
    else out.push_back(path);
  }
}

inline bool wait_for_file(const std::string& path, uint64_t ms) {
  for (const uint64_t until = uptime_ms() + ms; uptime_ms() < until; sleep_ms(10)) {
    if (fs::exists(path)) return true;
  }
  return fs::exists(path);
}
