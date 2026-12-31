// Files and folders for the shared engine code: the few operations it needs, with one version per system
// (src/platform/win/fs.cpp, src/platform/linux/fs.cpp). Paths are UTF-8. A path the engine builds uses kSep;
// one it is given may hold either separator on Windows, and only `/` separates on Linux.
#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace bx::fs {

#ifdef _WIN32
inline constexpr char kSep = '\\';
#else
inline constexpr char kSep = '/';
#endif

// Why the last call on this thread failed: `last_error` is the system's own number, for a log line.
unsigned long last_error();
bool error_is_exists(unsigned long error);
bool error_is_busy(unsigned long error);     // another program holds the file for a moment (Windows only)
bool error_is_missing(unsigned long error);  // the file or its folder is not there

bool exists(const std::string& path);
bool is_dir(const std::string& path);
bool make_dir(const std::string& path);    // one level; false when it is already there
bool remove_file(const std::string& path);
bool remove_dir(const std::string& path);  // an empty folder only

enum class Move {
  keep,      // refuses when `to` exists
  replace,   // takes the place of `to`
  anywhere,  // refuses when `to` exists, and copies when `to` is on another volume
};
bool move_file(const std::string& from, const std::string& to, Move how);
bool copy_file(const std::string& from, const std::string& to, bool replace);
// A second name for the same file, on one volume only. False when `to` exists or the file system has no such thing.
bool link_file(const std::string& from, const std::string& to);
bool can_link(const std::string& from_directory, const std::string& to_directory);  // whether link_file can work between them
bool set_modified(const std::string& path, int64_t modified_ms);

struct Info {
  bool dir = false;
  bool link = false;  // a symlink or a junction
  bool hidden = false;  // Windows' hidden or system attribute; false on Linux, where a leading dot says it
  int64_t size = 0;
  int64_t modified_ms = 0;  // since 1970, UTC
};
struct Entry : Info {
  std::string name;
};
bool info(const std::string& path, Info& out);
// Windows' hidden attribute, for a file that only BuffrX reads. Nothing on Linux: the library lists such files in the folder's `.hidden`.
void hide_file(const std::string& path);
// The folder's entries without "." and "..", in the system's order. False when the folder cannot be read;
// `out` then holds what was read before the failure.
bool list(const std::string& directory, std::vector<Entry>& out);

// The absolute path with `.` and `..` resolved, without asking the disk. Empty on failure.
std::string full_path(const std::string& path);
// What two spellings of one path share: Windows ignores case and the kind of separator, Linux neither.
std::string path_key(const std::string& path);
int64_t free_bytes(const std::string& path);  // what this user may still write there; 0 when unknown

// The first and last `bytes` of a file, its size and its write time, all read from one open file. False when it changed
// meanwhile. `modified_ticks` counts 100 ns from 1601 on both systems, so a value stored by one is right on the other.
struct Ends {
  uint64_t size = 0;
  uint64_t modified_ticks = 0;
  std::vector<uint8_t> head;
  std::vector<uint8_t> tail;  // empty when the head already holds the whole file
};
bool read_ends(const std::string& path, size_t bytes, Ends& out);

// Whether nobody holds the file open for writing. False when it is not there.
bool writer_closed(const std::string& path);

// A file of a fixed size mapped into the process: the system owns the pages, so what is written there reaches the disk even when the
// process is killed. What the file held is kept, up to that size.
class MappedFile {
public:
  MappedFile() = default;
  ~MappedFile() { close(); }
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;
  bool open(const std::string& path, size_t bytes);
  char* data() const { return view_; }
  void close();

private:
  char* view_ = nullptr;
#ifdef _WIN32
  void* file_ = nullptr;
  void* mapping_ = nullptr;
#else
  size_t bytes_ = 0;
#endif
};

// A file read from its start while somebody else may still be writing it, renaming it or removing it.
class SharedReader {
public:
  explicit SharedReader(const std::string& path);
  ~SharedReader();
  SharedReader(const SharedReader&) = delete;
  SharedReader& operator=(const SharedReader&) = delete;
  bool ok() const;
  int64_t size() const;                          // now, not when it was opened
  int64_t read(void* out, size_t bytes) const;   // 0 at what is its end for now, -1 on an error

private:
#ifdef _WIN32
  void* file_ = nullptr;
#else
  int file_ = -1;
#endif
};

// Creates `path`, which must not exist, and removes it again: whether this folder really takes a file.
bool probe_write(const std::string& path);
// Moves a file to the person's Recycle Bin or Trash. False, with the reason in the log, when that is not possible; the file is
// then still where it was, never deleted.
bool trash_file(const std::string& path);
// The same for several files, in one operation where the system has one. The caller looks at what is still there.
void trash_files(const std::vector<std::string>& paths);
// A path's length the way the system's own limit counts it: UTF-16 units on Windows, bytes on Linux.
size_t path_length(const std::string& path);

// Makes every missing level of `path`. True when the folder is there afterwards.
bool make_dirs(const std::string& path);

std::string launch_path();  // what starts this program again: its own file, or the AppImage it runs from
std::string executable_path();  // this program's own file; empty when the system does not say
std::string executable_dir();
bool videos_dir(std::string& out);      // the person's Videos folder
bool app_data_root(std::string& out);   // where BuffrX keeps its settings, index and logs; not created here

}  // namespace bx::fs

namespace bx {

void sleep_ms(unsigned milliseconds);
uint32_t process_id();
[[noreturn]] void end_process_now(int code);  // at once: no destructor, no exit handler, nothing that could wait
// Straight from the system: a thread blocked inside `std::cin` holds the lock that exit takes to flush the streams, and the
// process would never end. 0 when the input is closed.
size_t read_standard_input(char* out, size_t size);
// Which file a piece of code belongs to and where in it: "libobs.so+0x1234".
std::string code_location(const void* address);
std::tm local_now();
std::tm local_tm(std::time_t when);
std::string time_of_day_text(const std::tm& at);  // hours and minutes in this person's own format: "12:46 PM", "12:46"
bool random_bytes(void* out, size_t size);
uint64_t uptime_ms();  // a steady clock: GetTickCount64 on Windows, CLOCK_BOOTTIME on Linux; both count time asleep
uint32_t tick_ms();    // the low half of uptime_ms, for differences between two of them
// An environment variable, in the shape of the Windows call: its length, 0 when it is not set. A value that does not fit, or
// no buffer at all, answers the size it needs and writes nothing.
size_t read_env(const char* name, char* out, size_t size);
void write_env(const char* name, const char* value);  // null takes it away. At start only: other threads may be reading.
uint64_t awake_ms();   // the same without the time asleep: the difference between the two is a sleep

}  // namespace bx
