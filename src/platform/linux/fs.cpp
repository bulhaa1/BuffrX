#include "../../shared/fs.h"
#include "../../shared/l10n.h"

#include <dirent.h>
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <langinfo.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "../../shared/log.h"

namespace bx::fs {
namespace {

int64_t milliseconds(const timespec& time) { return static_cast<int64_t>(time.tv_sec) * 1000 + time.tv_nsec / 1000000; }

void fill(const struct stat& data, Info& out) {
  out.dir = S_ISDIR(data.st_mode);
  out.size = out.dir ? 0 : static_cast<int64_t>(data.st_size);
  out.modified_ms = milliseconds(data.st_mtim);
}

// Copies into a temporary beside `to`, so a copy that dies halfway never looks like the file.
bool copy_into(const std::string& from, const std::string& to, Move how) {
  const std::string temporary = to + "." + std::to_string(getpid()) + ".part";
  std::error_code error;
  if (!std::filesystem::copy_file(from, temporary, std::filesystem::copy_options::overwrite_existing, error)) {
    ::unlink(temporary.c_str());
    errno = error.value();
    return false;
  }
  const int file = ::open(temporary.c_str(), O_RDONLY | O_CLOEXEC);
  const bool synced = file >= 0 && ::fsync(file) == 0;
  if (file >= 0) ::close(file);
  if (synced && move_file(temporary, to, how)) return true;
  const int kept = errno;
  ::unlink(temporary.c_str());
  errno = kept;
  return false;
}

}  // namespace

unsigned long last_error() { return static_cast<unsigned long>(errno); }
bool error_is_exists(unsigned long error) { return error == EEXIST; }
bool error_is_busy(unsigned long) { return false; }  // an open file can be renamed and deleted here
bool error_is_missing(unsigned long error) { return error == ENOENT || error == ENOTDIR; }

// The name itself, not what it points at: a dangling link still occupies its name.
bool exists(const std::string& path) {
  struct stat data;
  return ::lstat(path.c_str(), &data) == 0;
}

bool is_dir(const std::string& path) {
  struct stat data;
  return ::stat(path.c_str(), &data) == 0 && S_ISDIR(data.st_mode);
}

bool make_dir(const std::string& path) { return ::mkdir(path.c_str(), 0777) == 0; }
void hide_file(const std::string&) {}
bool remove_file(const std::string& path) { return ::unlink(path.c_str()) == 0; }
bool remove_dir(const std::string& path) { return ::rmdir(path.c_str()) == 0; }

bool move_file(const std::string& from, const std::string& to, Move how) {
  if (how == Move::replace) return ::rename(from.c_str(), to.c_str()) == 0;
  if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return true;
  if (errno == EINVAL || errno == ENOSYS) {
    // A filesystem without the flag (some FUSE and network ones). shortcut: a name taken between these two calls would be
    // replaced; upgrade to link() and unlink() if such a folder is ever shared by two writers.
    if (exists(to)) {
      errno = EEXIST;
      return false;
    }
    if (::rename(from.c_str(), to.c_str()) == 0) return true;
  }
  if (errno != EXDEV || how != Move::anywhere) return false;
  if (!copy_into(from, to, Move::keep)) return false;
  if (::unlink(from.c_str()) == 0) return true;
  const int saved = errno;
  ::unlink(to.c_str());
  errno = saved;
  return false;
}

bool copy_file(const std::string& from, const std::string& to, bool replace) {
  if (!replace && exists(to)) {
    errno = EEXIST;
    return false;
  }
  return copy_into(from, to, replace ? Move::replace : Move::keep);
}

bool link_file(const std::string& from, const std::string& to) { return ::link(from.c_str(), to.c_str()) == 0; }

bool can_link(const std::string& from_directory, const std::string& to_directory) {
  struct stat from, to;
  return ::stat(from_directory.c_str(), &from) == 0 && ::stat(to_directory.c_str(), &to) == 0 && from.st_dev == to.st_dev;
}

bool set_modified(const std::string& path, int64_t modified_ms) {
  const struct timespec time = {static_cast<time_t>(modified_ms / 1000), static_cast<long>(modified_ms % 1000) * 1000000};
  const struct timespec times[2] = {time, time};
  return ::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
}

bool info(const std::string& path, Info& out) {
  struct stat data;
  if (::lstat(path.c_str(), &data) != 0) return false;
  out.link = S_ISLNK(data.st_mode);
  if (out.link && ::stat(path.c_str(), &data) != 0) return false;
  fill(data, out);
  return true;
}

bool list(const std::string& directory, std::vector<Entry>& out) {
  DIR* folder = ::opendir(directory.c_str());
  if (!folder) return false;
  int failed = 0;
  for (;;) {
    errno = 0;
    const dirent* found = ::readdir(folder);
    if (!found) {
      failed = errno;
      break;
    }
    Entry entry;
    entry.name = found->d_name;
    if (entry.name == "." || entry.name == "..") continue;
    struct stat data;
    if (::fstatat(dirfd(folder), found->d_name, &data, AT_SYMLINK_NOFOLLOW) != 0) continue;  // gone since the read
    entry.link = S_ISLNK(data.st_mode);
    // A link counts as what it points at; a dangling one stays listed as a file.
    if (entry.link) {
      struct stat target;
      if (::fstatat(dirfd(folder), found->d_name, &target, 0) == 0) data = target;
    }
    fill(data, entry);
    out.push_back(std::move(entry));
  }
  ::closedir(folder);
  errno = failed;
  return failed == 0;
}

std::string full_path(const std::string& path) {
  if (path.empty()) return std::string();
  std::error_code error;
  const std::filesystem::path absolute = std::filesystem::absolute(path, error);
  if (error) return std::string();
  return absolute.lexically_normal().string();
}

std::string path_key(const std::string& path) { return path; }

int64_t free_bytes(const std::string& path) {
  struct statvfs data;
  if (path.empty() || ::statvfs(path.c_str(), &data) != 0) return 0;
  return static_cast<int64_t>(data.f_bavail) * static_cast<int64_t>(data.f_frsize);
}

namespace {

bool read_at(int file, uint64_t offset, std::vector<uint8_t>& buffer) {
  size_t done = 0;
  while (done < buffer.size()) {
    const ssize_t got = ::pread(file, buffer.data() + done, buffer.size() - done, static_cast<off_t>(offset + done));
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return false;
    done += static_cast<size_t>(got);
  }
  return true;
}

bool measure(int file, uint64_t& size, uint64_t& ticks) {
  struct stat data;
  if (::fstat(file, &data) != 0) return false;
  size = static_cast<uint64_t>(data.st_size);
  ticks = (static_cast<uint64_t>(data.st_mtim.tv_sec) + 11644473600ull) * 10000000ull + static_cast<uint64_t>(data.st_mtim.tv_nsec / 100);
  return true;
}

std::string environment(const char* name) {
  const char* value = ::getenv(name);
  return value ? value : "";
}

// An XDG folder variable counts only when it holds an absolute path: the specification says to ignore any other.
std::string xdg_dir(const char* name, const char* below_home) {
  const std::string set = environment(name);
  if (!set.empty() && set.front() == '/') return set;
  const std::string home = environment("HOME");
  return home.empty() ? std::string() : home + below_home;
}

}  // namespace

bool read_ends(const std::string& path, size_t bytes, Ends& out) {
  const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (file < 0) return false;
  uint64_t size = 0;
  uint64_t ticks = 0;
  bool ok = measure(file, out.size, out.modified_ticks);
  if (ok) {
    out.head.resize(static_cast<size_t>(std::min<uint64_t>(out.size, bytes)));
    out.tail.resize(out.size > bytes ? static_cast<size_t>(std::min<uint64_t>(out.size - bytes, bytes)) : 0);
    ok = read_at(file, 0, out.head) && read_at(file, out.size - out.tail.size(), out.tail) && measure(file, size, ticks) &&
         size == out.size && ticks == out.modified_ticks;
  }
  ::close(file);
  return ok;
}

bool MappedFile::open(const std::string& path, size_t bytes) {
  close();
  const int file = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (file < 0) return false;
  // Every byte gets its place on the disk now: a write to a page with none is a SIGBUS once the disk is full.
  void* view = ::posix_fallocate(file, 0, static_cast<off_t>(bytes)) == 0
                   ? ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0)
                   : MAP_FAILED;
  ::close(file);
  if (view == MAP_FAILED) return false;
  view_ = static_cast<char*>(view);
  bytes_ = bytes;
  return true;
}

void MappedFile::close() {
  if (view_) ::munmap(view_, bytes_);
  view_ = nullptr;
}

bool probe_write(const std::string& path) {
  const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (file < 0) return false;
  ::close(file);
  return ::unlink(path.c_str()) == 0;
}

size_t path_length(const std::string& path) { return path.size(); }

bool make_dirs(const std::string& path) {
  if (path.empty()) return false;
  if (is_dir(path)) return true;
  for (size_t i = 1; i < path.size(); ++i) {
    const bool last = i + 1 == path.size();
    if (path[i] != '/' && !last) continue;
    const std::string partial = path.substr(0, i + 1);
    if (!is_dir(partial) && !make_dir(partial) && !error_is_exists(last_error())) return false;
  }
  return is_dir(path);
}

SharedReader::SharedReader(const std::string& path) : file_(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {}
SharedReader::~SharedReader() {
  if (ok()) ::close(file_);
}
bool SharedReader::ok() const { return file_ >= 0; }
int64_t SharedReader::size() const {
  struct stat data;
  return ::fstat(file_, &data) == 0 ? static_cast<int64_t>(data.st_size) : 0;
}
int64_t SharedReader::read(void* out, size_t bytes) const {
  ssize_t got;
  do got = ::read(file_, out, bytes);
  while (got < 0 && errno == EINTR);
  return got;
}

std::string executable_path() {
  std::error_code error;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", error);
  if (error) return {};
  std::string found = path.string();
  // An update put a new file in the running one's place: the helpers start from that.
  constexpr std::string_view kReplaced = " (deleted)";
  if (found.ends_with(kReplaced) && !exists(found)) found.resize(found.size() - kReplaced.size());
  return found;
}

// An AppImage's own files are gone once its first process ends, so only the AppImage itself can start it again. APPIMAGE is
// also inherited from an AppImage that merely started this program: APPDIR says whether these are its files.
std::string launch_path() {
  const std::string own = executable_path();
  const std::string image = environment("APPIMAGE");
  const std::string folder = environment("APPDIR");
  return !image.empty() && !folder.empty() && own.rfind(folder + "/", 0) == 0 && exists(image) ? image : own;
}

std::string executable_dir() {
  const std::string path = executable_path();
  return path.empty() ? std::string(".") : path.substr(0, path.rfind('/'));
}

// XDG_VIDEOS_DIR="$HOME/Videos" in user-dirs.dirs: the desktop writes it in the person's own language.
bool videos_dir(std::string& out) {
  const std::string home = environment("HOME");
  std::ifstream file(xdg_dir("XDG_CONFIG_HOME", "/.config") + "/user-dirs.dirs");
  const std::string key = "XDG_VIDEOS_DIR=\"";
  for (std::string line; std::getline(file, line);) {
    const size_t end = line.rfind('"');
    if (line.rfind(key, 0) != 0 || end < key.size()) continue;
    std::string value = line.substr(key.size(), end - key.size());
    if (value.rfind("$HOME", 0) == 0) value = home + value.substr(5);
    while (value.size() > 1 && value.back() == '/') value.pop_back();
    // The specification turns a folder off by pointing it at the home folder itself.
    if (value.empty() || value.front() != '/' || value == home) break;
    out = value;
    return true;
  }
  if (home.empty()) return false;
  out = home + "/Videos";
  return true;
}

bool app_data_root(std::string& out) {
  const std::string base = xdg_dir("XDG_DATA_HOME", "/.local/share");
  if (base.empty()) return false;
  out = base + "/buffrx";
  return true;
}

namespace {

// The Trash's own notes keep a path percent-encoded, with `/` left as it is.
std::string percent_encoded(const std::string& path) {
  std::string out;
  for (const unsigned char c : path) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string("/-_.~").find(static_cast<char>(c)) != std::string::npos) {
      out.push_back(static_cast<char>(c));
    } else {
      char code[4];
      ::snprintf(code, sizeof(code), "%%%02X", c);
      out += code;
    }
  }
  return out;
}

bool own_dir(const std::string& path) {
  struct stat data;
  if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
  return ::lstat(path.c_str(), &data) == 0 && S_ISDIR(data.st_mode) && data.st_uid == ::getuid();
}

// The highest folder of `path` still on its volume: where that volume's own trash lives.
std::string volume_top(const std::string& path, dev_t device) {
  std::filesystem::path top = std::filesystem::path(path).parent_path();
  struct stat data;
  while (top.has_relative_path() && ::stat(top.parent_path().c_str(), &data) == 0 && data.st_dev == device) top = top.parent_path();
  return top.string();
}

}  // namespace

// The freedesktop.org Trash specification: prefer the volume's own trash (a rename), checking a sticky shared $top/.Trash/$uid
// and $top/.Trash-$uid, and fall back to $XDG_DATA_HOME/Trash across mounts/Btrfs subvolumes when the mount root is not writable.
bool trash_file(const std::string& path) {
  const std::string full = full_path(path);
  struct stat file;
  if (full.empty() || ::lstat(full.c_str(), &file) != 0) return false;
  const std::string base = xdg_dir("XDG_DATA_HOME", "/.local/share");
  const std::string home_trash = base.empty() ? std::string() : base + "/Trash";
  const auto ready_trash = [](const std::string& dir) {
    return !dir.empty() && own_dir(dir) && own_dir(dir + "/files") && own_dir(dir + "/info");
  };
  std::string trash;
  std::string noted = full;
  Move move_mode = Move::keep;
  struct stat home;
  const bool home_ready = !base.empty() && make_dirs(base) && ::stat(base.c_str(), &home) == 0;
  if (home_ready && home.st_dev == file.st_dev) {
    if (ready_trash(home_trash)) trash = home_trash;
  } else {
    const std::string top = volume_top(full, file.st_dev);
    const std::string prefix = top == "/" ? std::string() : top;
    const std::string uid = std::to_string(::getuid());
    const std::string relative = full.substr(top == "/" ? 1 : top.size() + 1);  // relative to the volume, which may be mounted elsewhere
    struct stat shared{};
    const std::string shared_root = prefix + "/.Trash";
    if (::lstat(shared_root.c_str(), &shared) == 0 && S_ISDIR(shared.st_mode) && (shared.st_mode & S_ISVTX) != 0 &&
        ready_trash(shared_root + "/" + uid)) {
      trash = shared_root + "/" + uid;
      noted = relative;
    } else if (ready_trash(prefix + "/.Trash-" + uid)) {
      trash = prefix + "/.Trash-" + uid;
      noted = relative;
    } else if (home_ready && ready_trash(home_trash)) {
      // Root-owned mounts (/mnt/games) and separate Btrfs subvolumes often deny mkdir at $top: copy into the home trash.
      trash = home_trash;
      noted = full;
      move_mode = Move::anywhere;
    }
  }
  if (trash.empty()) {
    BX_LOG_WARN("could not move a file to the Trash: %s (no writable trash folder, error %lu)", path.c_str(), last_error());
    return false;
  }
  const std::string name = full.substr(full.find_last_of('/') + 1);
  const size_t dot = name.find_last_of('.');
  const std::string stem = dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
  const std::string extension = name.substr(stem.size());
  const std::tm now = local_now();
  char when[32];
  std::strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%S", &now);
  const std::string note = "[Trash Info]\nPath=" + percent_encoded(noted) + "\nDeletionDate=" + when + "\n";
  for (int n = 1; n < 10000; ++n) {
    const std::string kept = n == 1 ? name : stem + "." + std::to_string(n) + extension;
    // The note comes first and is made with O_EXCL: that is what claims the name.
    const std::string info_path = trash + "/info/" + kept + ".trashinfo";
    const int info_file = ::open(info_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (info_file < 0 && errno == EEXIST) continue;
    if (info_file < 0) break;
    const bool written = ::write(info_file, note.data(), note.size()) == static_cast<ssize_t>(note.size());
    ::close(info_file);
    bool moved = written && move_file(full, trash + "/files/" + kept, move_mode);
    // A bind mount or Btrfs subvolume can share st_dev with home yet refuse a rename with EXDEV: copy into the home trash instead.
    if (!moved && written && move_mode == Move::keep && trash == home_trash && last_error() == static_cast<unsigned long>(EXDEV))
      moved = move_file(full, trash + "/files/" + kept, Move::anywhere);
    if (moved) return true;
    const unsigned long error = last_error();
    ::unlink(info_path.c_str());
    if (written && error_is_exists(error)) continue;
    errno = static_cast<int>(error);
    break;
  }
  BX_LOG_WARN("could not move a file to the Trash: %s (error %lu)", path.c_str(), last_error());
  return false;
}

void trash_files(const std::vector<std::string>& paths) {
  for (const std::string& path : paths) trash_file(path);
}

// A read lease is refused while anyone holds the file open for writing: the one question Linux answers directly.
bool writer_closed(const std::string& path) {
  const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (file < 0) return false;
  // Somebody opening the file while the lease is held makes the kernel signal us. The default SIGIO would end the
  // process; SIGURG is ignored by default.
  bool closed = ::fcntl(file, F_SETSIG, SIGURG) == 0 && ::fcntl(file, F_SETLEASE, F_RDLCK) == 0;
  if (closed) {
    ::fcntl(file, F_SETLEASE, F_UNLCK);
  } else if (errno != EAGAIN) {
    // No leases here (a network folder, somebody else's file): two seconds without a write is the best evidence left.
    struct stat data;
    timespec now;
    closed = ::fstat(file, &data) == 0 && ::clock_gettime(CLOCK_REALTIME, &now) == 0 &&
             milliseconds(now) - milliseconds(data.st_mtim) > 2000;
  }
  ::close(file);
  return closed;
}

}  // namespace bx::fs

namespace bx {

void sleep_ms(unsigned duration) {
  timespec left{static_cast<time_t>(duration / 1000), static_cast<long>(duration % 1000) * 1000000};
  while (::nanosleep(&left, &left) != 0 && errno == EINTR) {
  }
}

std::string code_location(const void* address) {
  Dl_info info{};
  if (::dladdr(address, &info) == 0 || !info.dli_fname) info = {"unknown", nullptr, nullptr, nullptr};
  const char* slash = std::strrchr(info.dli_fname, '/');
  char offset[24];
  std::snprintf(offset, sizeof(offset), "+0x%llx",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(info.dli_fbase)));
  return (slash ? slash + 1 : info.dli_fname) + std::string(offset);
}

size_t read_standard_input(char* out, size_t size) {
  ssize_t got;
  do got = ::read(STDIN_FILENO, out, size);
  while (got < 0 && errno == EINTR);
  return got > 0 ? static_cast<size_t>(got) : 0;
}

void end_process_now(int code) { ::_exit(code); }
uint32_t process_id() { return static_cast<uint32_t>(::getpid()); }

std::tm local_now() {
  const time_t now = ::time(nullptr);
  std::tm out{};
  ::localtime_r(&now, &out);
  return out;
}

bool random_bytes(void* out, size_t size) {
  size_t done = 0;
  while (done < size) {
    const ssize_t got = ::getrandom(static_cast<uint8_t*>(out) + done, size - done, 0);
    if (got < 0 && errno != EINTR) return false;
    if (got > 0) done += static_cast<size_t>(got);
  }
  return true;
}

namespace {

uint64_t clock_ms(clockid_t clock) {
  timespec now{};
  ::clock_gettime(clock, &now);
  return static_cast<uint64_t>(now.tv_sec) * 1000 + static_cast<uint64_t>(now.tv_nsec / 1000000);
}

}  // namespace

std::tm local_tm(std::time_t when) {
  std::tm at{};
  ::localtime_r(&when, &at);
  return at;
}

std::string time_of_day_text(const std::tm& at) {
  // The person's own locale, read without setlocale: that one is the whole process's, and it would turn the decimal point of every
  // number the engine writes into a comma.
  static const bool twelve_hour = [] {
    const locale_t user = ::newlocale(LC_TIME_MASK, "", static_cast<locale_t>(0));
    if (!user) return false;
    const std::string format = ::nl_langinfo_l(T_FMT, user);
    ::freelocale(user);
    return format.find("%p") != std::string::npos || format.find("%r") != std::string::npos || format.find("%I") != std::string::npos;
  }();
  char text[16];
  if (twelve_hour) {
    std::snprintf(text, sizeof(text), "%d:%02d %s", at.tm_hour % 12 == 0 ? 12 : at.tm_hour % 12, at.tm_min, at.tm_hour < 12 ? "AM" : "PM");
  } else {
    std::snprintf(text, sizeof(text), "%d:%02d", at.tm_hour, at.tm_min);
  }
  return text;
}

uint64_t uptime_ms() { return clock_ms(CLOCK_BOOTTIME); }
uint32_t tick_ms() { return static_cast<uint32_t>(uptime_ms()); }

size_t read_env(const char* name, char* out, size_t size) {
  const char* value = std::getenv(name);
  if (!value) return 0;
  const size_t length = std::strlen(value);
  if (length >= size) return length + 1;
  std::memcpy(out, value, length + 1);
  return length;
}

void write_env(const char* name, const char* value) {
  if (value) setenv(name, value, 1);
  else unsetenv(name);
}

uint64_t awake_ms() { return clock_ms(CLOCK_MONOTONIC); }

std::vector<std::string> l10n::system_languages() {
  // gettext's order: LANGUAGE is a list, and it counts only when the locale is not the C one.
  std::vector<std::string> out;
  std::string locale;
  for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
    const char* value = std::getenv(name);
    if (!value || !*value) continue;
    locale = value;
    break;
  }
  if (locale.empty() || locale == "C" || locale == "POSIX" || locale.rfind("C.", 0) == 0) return out;
  std::string one;
  const char* list = std::getenv("LANGUAGE");
  for (const char* c = list ? list : "";; ++c) {
    if (*c && *c != ':') { one += *c; continue; }
    if (!one.empty()) out.push_back(one);
    one.clear();
    if (!*c) break;
  }
  out.push_back(locale);
  return out;
}

}  // namespace bx
