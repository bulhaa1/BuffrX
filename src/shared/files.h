// One atomic file write, shared by every place in the engine that replaces a file by writing a copy
// beside it and moving that copy into place.
#pragma once

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <atomic>
#include <cstdio>
#include <string>

#include "fs.h"

namespace bx {

// A path as libobs and FFmpeg take it: they split it on '/'. On Linux it already is.
inline std::string forward_slashes(std::string path) {
#ifdef _WIN32
  for (char& c : path) {
    if (c == '\\') c = '/';
  }
#endif
  return path;
}

// A path with Windows' own separator everywhere. The engine mixes the two: libobs builds `/` paths and the
// library joins its own with `\`, so a clip's path reaches a shell API as `C:/…/clips\Display Capture\x.mp4`.
// Explorer and ShellExecute accept that, but SHCreateItemFromParsingName - the Recycle Bin's way in - refuses
// it with E_INVALIDARG, which is what made "delete" fail and "copy" put an odd path on the clipboard.
// A `\\server\share` (UNC) path keeps its leading pair: only single separators are rewritten. On Linux a path is returned as
// it is: a `\` there is a letter of a name.
inline std::string native_path(std::string path) {
#ifdef _WIN32
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i] != '/') continue;
    const bool unc_head = i == 0 && path.size() > 1 && path[1] == '/';
    path[i] = '\\';
    if (unc_head) {
      path[1] = '\\';
      i = 1;
    }
  }
#endif
  return path;
}

// Seeking past 2 GiB: a `long` is 32 bits on Windows.
inline int file_seek(FILE* file, int64_t offset, int from) {
#ifdef _WIN32
  return _fseeki64(file, offset, from);
#else
  return ::fseeko(file, offset, from);
#endif
}
inline int64_t file_tell(FILE* file) {
#ifdef _WIN32
  return _ftelli64(file);
#else
  return ::ftello(file);
#endif
}

// What was written to an open file is on the disk itself when this returns true, not only in the system's memory.
inline bool file_flush_to_disk(FILE* file) {
#ifdef _WIN32
  return std::fflush(file) == 0 && _commit(_fileno(file)) == 0;
#else
  return std::fflush(file) == 0 && ::fsync(::fileno(file)) == 0;
#endif
}

// Sets an open file's length. The caller has flushed it.
inline bool file_truncate(FILE* file, int64_t length) {
#ifdef _WIN32
  return _chsize_s(_fileno(file), length) == 0;
#else
  return ::ftruncate(::fileno(file), length) == 0;
#endif
}

#ifdef _WIN32
// The engine's text is UTF-8, so a byte-by-byte widening would mangle any name outside ASCII. One rule for
// the whole boundary: a path handed to Win32, a Win32 string read back, a page's message.
inline std::wstring utf8_to_wide(const std::string& text) {
  if (text.empty()) return std::wstring();
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
  if (length <= 0) return std::wstring();
  std::wstring wide(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), length);
  return wide;
}

inline std::string wide_to_utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  if (length <= 0) return std::string();
  std::string out(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), length, nullptr, nullptr);
  return out;
}

// The same path as Windows' own UTF-16, for the APIs that take a wide string (WIC, the DLL directory).
inline std::wstring wide_path(const std::string& path) { return utf8_to_wide(path); }
#endif

// Runs a file operation, and runs it again for a moment if another reader holds the file. A clip is
// opened briefly by the engine itself - its length is read after a save, a thumbnail is decoded when a
// card scrolls into view - and FFmpeg opens without sharing delete, so a rename or a delete landing in
// that instant failed with "could not be renamed" although nothing was wrong. A virus scanner does the same to a new program file.
template <typename Operation>
bool retry_while_shared(Operation operation, int retries = 20) {
  for (int attempt = 0;; ++attempt) {
    if (operation()) return true;
    if (!fs::error_is_busy(fs::last_error()) || attempt >= retries) return false;
    sleep_ms(100);
  }
}

// Writes `text` to `path` through a unique temporary beside it, then moves it into place. Returns false
// when the temporary could not be made, the write came up short (a full disk) or the move failed; the
// temporary is deleted and whatever was at `path` is left untouched. Callers say why in their own words.
inline bool write_file_atomic(const std::string& path, const std::string& text) {
  // One temporary name per write: two writers of the same file (the tick publishing a session's index,
  // a retention sweep rewriting it after a delete) each opened `<path>.tmp`, so one truncated the
  // other's half-written file and the last move put that half in place.
  static std::atomic<uint32_t> sequence{0};
  const std::string temporary = path + "." + std::to_string(process_id()) + "." + std::to_string(++sequence) + ".tmp";
  FILE* file = std::fopen(temporary.c_str(), "wb");
  if (!file) return false;
  const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
  bool flushed = std::fflush(file) == 0;
#ifndef _WIN32
  // Some filesystems put the new name on disk before the bytes: a power cut would leave an empty file under the real name.
  flushed = flushed && ::fsync(::fileno(file)) == 0;
#endif
  if (std::fclose(file) != 0 || !written || !flushed) {
    fs::remove_file(temporary);
    return false;
  }
  // The move is retried for a moment, because a reader holding the file (a listing, a preview) refuses
  // it while it is open.
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (attempt > 0) sleep_ms(20);
    if (fs::move_file(temporary, path, fs::Move::replace)) return true;
  }
  fs::remove_file(temporary);
  return false;
}

}  // namespace bx
