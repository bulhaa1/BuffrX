#include "test_support.h"

#ifdef _WIN32
#include <windows.h>

HeldFile::HeldFile(const std::string& path, As as) {
  const DWORD access = as == As::writer ? GENERIC_WRITE : GENERIC_READ;
  const DWORD share = as == As::reader ? FILE_SHARE_READ | FILE_SHARE_WRITE : 0;
  HANDLE file = CreateFileA(path.c_str(), access, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file != INVALID_HANDLE_VALUE) file_ = file;
}

void HeldFile::release() {
  if (file_) CloseHandle(file_);
  file_ = nullptr;
}

bool set_file_time(const std::string& path, int64_t ticks) {
  HANDLE file = CreateFileA(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const FILETIME time{static_cast<DWORD>(ticks), static_cast<DWORD>(static_cast<uint64_t>(ticks) >> 32)};
  const bool ok = SetFileTime(file, nullptr, nullptr, &time) != 0;
  CloseHandle(file);
  return ok;
}

void set_file_read_only(const std::string& path, bool read_only) {
  SetFileAttributesA(path.c_str(), read_only ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL);
}

#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

HeldFile::HeldFile(const std::string& path, As as) {
  file_ = std::fopen(path.c_str(), as == As::writer ? "r+be" : "rbe");
}

void HeldFile::release() {
  if (file_) std::fclose(static_cast<FILE*>(file_));
  file_ = nullptr;
}

bool set_file_time(const std::string& path, int64_t ticks) {
  const int64_t unix_ticks = ticks - 116444736000000000LL;
  const timespec at{static_cast<time_t>(unix_ticks / 10000000), static_cast<long>(unix_ticks % 10000000 * 100)};
  const timespec times[2] = {at, at};
  return ::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
}

// The folder as well: a file is replaced by a rename, and what may be renamed is the folder's to say.
void set_file_read_only(const std::string& path, bool read_only) {
  const std::string folder = path.substr(0, path.find_last_of('/'));
  if (!read_only) ::chmod(folder.c_str(), 0700);
  ::chmod(path.c_str(), read_only ? 0400 : 0600);
  if (read_only) ::chmod(folder.c_str(), 0500);
}
#endif
