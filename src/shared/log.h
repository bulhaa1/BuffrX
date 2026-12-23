// Logging for BuffrX: one file beside the data root (notes and failures, note and above), plus stderr for
// everything when a console is attached.
//
// Levels exist because the engine's diagnostic value depends on being able to answer "why did that
// clip fail" without a debugger. What keeps the file useful and cheap:
//  - every line carries a date, a time to the millisecond and the run it belongs to; a new day gets a marker;
//  - the file rotates while the engine runs (past 1 MiB, four older files kept), so a long run cannot grow
//    without limit and a crash storm cannot push out the run before it;
//  - an identical line that repeats is written three times a minute, then counted, not repeated;
//  - the last lines of every level are kept in a small ring in memory and written out only when an error or a
//    stall happens, so the file stays small and a failure still arrives with the seconds before it;
//  - "detailed" mode (info lines in the file) turns itself off after a set time;
//  - a private prefix (the profile folder) is replaced before a line is written, so a log can be attached to
//    a public issue.
// Nothing here runs a timer or a thread of its own while the engine is quiet: a line costs one format, one
// hash and one write.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#endif

namespace bx {

// Note: an info line worth keeping in the file (a link made, a clip received and by which path).
enum class LogLevel { Debug, Info, Note, Warn, Error };

// Pure pieces of the log, kept apart from the file so a test can check each rule.
inline uint64_t log_hash(const std::string& text) {
  uint64_t hash = 1469598103934665603ull;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  return hash;
}

// Replaces every occurrence of `from` with `to`. An empty `from` changes nothing.
inline std::string log_replace_all(std::string text, const std::string& from, const std::string& to) {
  if (from.empty()) return text;
  size_t at = 0;
  while ((at = text.find(from, at)) != std::string::npos) {
    text.replace(at, from.size(), to);
    at += to.size();
  }
  return text;
}

// "+05:30" / "-08:00" from seconds east of UTC.
inline std::string log_offset_text(long seconds_east) {
  const char sign = seconds_east < 0 ? '-' : '+';
  const long magnitude = seconds_east < 0 ? -seconds_east : seconds_east;
  char text[16];
  std::snprintf(text, sizeof(text), "%c%02ld:%02ld", sign, magnitude / 3600, (magnitude % 3600) / 60);
  return text;
}

// Which file a line belongs to. The core story stays in engine.log; the areas that talk the most get their own file, so a
// problem in one of them is a small file to attach and its chatter cannot push the core story out. Routed by the line's own
// words (or an explicit tag), so no call site changes. Warnings and errors of the timeline and sharing are also copied to
// engine.log; the media files' (ffmpeg reading a damaged file) are not, since they say nothing about the engine's health.
enum class LogChannel { engine = 0, timeline = 1, media = 2, share = 3 };
inline bool log_starts_with(const std::string& text, const char* prefix) { return text.compare(0, std::strlen(prefix), prefix) == 0; }
inline LogChannel log_channel_for(const std::string& text, const char* tag, const char* area = nullptr) {
  // An explicit area (a source file's BX_LOG_AREA) wins, then a tag of the same name, then the line's own words.
  for (const char* name : {area, tag}) {
    if (!name || !*name) continue;
    if (!std::strcmp(name, "timeline")) return LogChannel::timeline;
    if (!std::strcmp(name, "media")) return LogChannel::media;
    if (!std::strcmp(name, "share")) return LogChannel::share;
  }
  // The timeline's lines do not all start with its name ("a chunk was not indexed", "recording session closed").
  if (text.find("imeline") != std::string::npos || text.find("chunk") != std::string::npos ||
      log_starts_with(text, "recording session") || log_starts_with(text, "a retention sweep")) {
    return LogChannel::timeline;
  }
  if (log_starts_with(text, "ffmpeg:")) return LogChannel::media;
  if (log_starts_with(text, "sharing") || log_starts_with(text, "link ") || log_starts_with(text, "share")) return LogChannel::share;
  return LogChannel::engine;
}
inline const char* log_channel_file(LogChannel channel) {
  switch (channel) {
    case LogChannel::timeline: return "timeline.log";
    case LogChannel::media: return "media.log";
    case LogChannel::share: return "share.log";
    default: return "";
  }
}
inline bool log_channel_mirrors_problems(LogChannel channel) { return channel == LogChannel::timeline || channel == LogChannel::share; }

// One identical line, how often it was let through in the current window and how many were held back.
struct LogRepeat {
  uint64_t hash = 0;
  int64_t window_ms = 0;
  uint32_t seen = 0;
  uint32_t held = 0;
};

// A small fixed table of the lines seen lately. `allowed` says whether this line is written; `flushed` is the count of
// lines held back in a window that just ended (the caller says so in the file before the line). Three of an identical
// line a minute are written; the rest are counted.
class LogRepeatTable {
public:
  static constexpr size_t kSlots = 48;
  static constexpr int64_t kWindowMs = 60 * 1000;
  static constexpr uint32_t kFree = 3;

  bool allowed(uint64_t hash, int64_t now_ms, uint32_t& flushed) {
    flushed = 0;
    size_t oldest = 0;
    for (size_t i = 0; i < kSlots; ++i) {
      LogRepeat& slot = slots_[i];
      if (slot.hash == hash && slot.seen > 0) {
        if (now_ms - slot.window_ms >= kWindowMs || now_ms < slot.window_ms) {
          flushed = slot.held;
          slot.window_ms = now_ms;
          slot.seen = 1;
          slot.held = 0;
          return true;
        }
        if (++slot.seen <= kFree) return true;
        ++slot.held;
        return false;
      }
      if (slots_[i].seen == 0) {
        oldest = i;
        break;
      }
      if (slots_[i].window_ms < slots_[oldest].window_ms) oldest = i;
    }
    LogRepeat& slot = slots_[oldest];
    slot = LogRepeat{hash, now_ms, 1, 0};
    return true;
  }

  // Every held-back count still open, cleared: said at shutdown, at rotation and when a file is opened.
  std::vector<uint32_t> take_held() {
    std::vector<uint32_t> out;
    for (LogRepeat& slot : slots_) {
      if (slot.held > 0) out.push_back(slot.held);
      slot = LogRepeat{};
    }
    return out;
  }

private:
  LogRepeat slots_[kSlots];
};

class Log {
public:
  static constexpr long kRotateBytes = 1024 * 1024;  // past this a file moves to .1 (on open, and while running)
  static constexpr int kKeepFiles = 4;               // .1 to .4 beside the live file
  static constexpr size_t kRecentLines = 96;         // the in-memory ring
  static constexpr size_t kRecentChars = 200;
  static constexpr int64_t kDumpGapMs = 60 * 1000;   // the ring is written out at most once a minute

  // Never destroyed: the console writer thread may still be inside it at exit.
  static Log& instance() {
    static Log* log = new Log;
    return *log;
  }

  // Called with false just before the live file is renamed (every other handle on it must close) and with true after
  // the new file exists. The crash handler's own handle is the one that needs it.
  using RotateHook = void (*)(bool reopened);
  void set_rotate_hook(RotateHook hook) {
    std::lock_guard<std::mutex> lock(mutex_);
    rotate_hook_ = hook;
  }

  // A private prefix and what stands in its place ("C:\Users\name" -> "%USERPROFILE%"), applied to every line. Give each
  // spelling the log may use (backslashes and the forward slashes libobs gets).
  void set_redactions(std::vector<std::pair<std::string, std::string>> pairs) {
    std::lock_guard<std::mutex> lock(mutex_);
    redactions_.clear();
    for (auto& pair : pairs) {
      if (!pair.first.empty()) redactions_.push_back(std::move(pair));
    }
  }

  void open(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    flush_repeats_locked();
    if (file_) std::fclose(file_);
    file_ = nullptr;
    path_ = path;
    for (Area& area : areas_) {
      if (area.file) std::fclose(area.file);
      area = Area{};
    }
    // Notes and failures, and bounded: the file keeps what explains a failure (note and above); info and debug lines go
    // to stderr only (and to the ring). On open, a file past the limit is rotated instead of deleted: what a crash left in
    // it is exactly what the next run is being read for.
    if (file_size(path) > rotate_bytes_) shift_files_locked();
    file_ = std::fopen(path.c_str(), "ab");
    bytes_ = file_ ? file_size(path) : 0;
    start_run_locked();
    last_day_ = -1;
    last_dump_ms_ = 0;
    detail_until_ms_ = 0;
  }

  // The first line of every file this run writes: what the run is (version, Windows, GPU...). Rewritten at the top of a
  // file the log rotates to, so each file says what it belongs to.
  void begin_run(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    header_ = redact_locked(text);
    write_header_locked();
  }

  const std::string& run_id() const { return run_; }

  // For a test: the size at which the live file rotates (default one MiB).
  void set_rotate_limit(long bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    rotate_bytes_ = bytes > 0 ? bytes : kRotateBytes;
  }

  // The same replacement the log applies to its own lines, for text that comes from somewhere else (an older log file, a
  // marker) on its way into a bundle that leaves the machine.
  std::string redact(const std::string& text) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return redact_locked(text);
  }

  void write(LogLevel level, const char* format, ...) {
    va_list args;
    va_start(args, format);
    vwrite(level, nullptr, nullptr, format, args);
    va_end(args);
  }

  // A line that belongs to an area ("timeline", "media", "share") whatever its words: a source file says so once with
  // `#define BX_LOG_AREA "timeline"` before its includes, and every BX_LOG_* in it is routed there.
  void write_area(LogLevel level, const char* area, const char* format, ...) {
    va_list args;
    va_start(args, format);
    vwrite(level, nullptr, area, format, args);
    va_end(args);
  }

  // The same with a category in square brackets after the level, for lines that are looked up by subject:
  // [warn] [save] ...
  void write_tagged(LogLevel level, const char* tag, const char* area, const char* format, ...) {
    va_list args;
    va_start(args, format);
    vwrite(level, tag, area, format, args);
    va_end(args);
  }

  // Every info-and-above line, as it happens, for a sink that keeps the last few outside the process's memory (the crash
  // ring). Called under the log's lock: it must only copy.
  using RecentSink = void (*)(int64_t ms, LogLevel level, const char* tag, const std::string& text);
  void set_recent_sink(RecentSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    recent_sink_ = sink;
  }

  // Info lines in the file, for `minutes` (0 ends it). It ends by itself: a log left verbose is a log nobody reads.
  void set_detail(int minutes) {
    std::lock_guard<std::mutex> lock(mutex_);
    detail_until_ms_ = minutes > 0 ? wall_ms() + static_cast<int64_t>(minutes) * 60 * 1000 : 0;
    emit_locked(LogLevel::Note, "log",
                minutes > 0 ? "detailed log on for " + std::to_string(minutes) + " min (info lines are written to this file)"
                            : std::string("detailed log off"),
                wall_ms());
  }
  int detail_seconds_left() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const int64_t left = detail_until_ms_ - wall_ms();
    return detail_until_ms_ > 0 && left > 0 ? static_cast<int>(left / 1000) : 0;
  }

  // Writes what happened just before now (info and debug lines the file does not keep) when something went wrong. Said
  // at most once a minute. Errors do this by themselves; a caller that logs a stall at warn asks for it.
  void dump_recent(const char* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    dump_recent_locked(reason, wall_ms());
  }

  // Says what the repeat table still holds back. For shutdown.
  void flush_repeats() {
    std::lock_guard<std::mutex> lock(mutex_);
    flush_repeats_locked();
  }

  const std::string& path() const { return path_; }

  // The local clock for a time in milliseconds since the epoch: "2026-11-15 18:03:00.123". Public for the tail command.
  static std::string stamp_text(int64_t wall_ms_value) {
    const std::time_t seconds = static_cast<std::time_t>(wall_ms_value / 1000);
    const int millis = static_cast<int>(wall_ms_value % 1000);
    std::tm local = local_time(seconds);
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d.%03d", local.tm_year + 1900, local.tm_mon + 1,
                  local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec, millis);
    return buffer;
  }

  static int64_t wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  }

  static long utc_offset_seconds(std::time_t at) {
    std::tm local = local_time(at);
    std::tm gm{};
#ifdef _WIN32
    gmtime_s(&gm, &at);
#else
    gmtime_r(&at, &gm);
#endif
    gm.tm_isdst = local.tm_isdst;
    return static_cast<long>(at - std::mktime(&gm));
  }

private:
  Log() = default;
  Log(const Log&) = delete;
  Log& operator=(const Log&) = delete;

  static constexpr size_t kConsoleLines = 512;

  struct Recent {
    int64_t ms = 0;
    uint64_t seq = 0;
    LogLevel level = LogLevel::Info;
    char text[kRecentChars + 1] = {};
  };

  static std::tm local_time(std::time_t seconds) {
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    return local;
  }

  static const char* level_tag(LogLevel level) {
    switch (level) {
      case LogLevel::Debug: return "debug";
      case LogLevel::Info: return "info";
      case LogLevel::Note: return "note";
      case LogLevel::Warn: return "warn";
      case LogLevel::Error: return "error";
    }
    return "info";
  }

  static long file_size(const std::string& path) {
    long size = 0;
    if (FILE* probe = std::fopen(path.c_str(), "rb")) {
      std::fseek(probe, 0, SEEK_END);
      size = std::ftell(probe);
      std::fclose(probe);
    }
    return size;
  }

  std::string redact_locked(std::string text) const {
    for (const auto& pair : redactions_) {
      if (text.find(pair.first) != std::string::npos) text = log_replace_all(std::move(text), pair.first, pair.second);
    }
    return text;
  }

  // Four old files at most: <path>.4 goes, .3 becomes .4 and so on, the live file becomes .1.
  static void shift_path(const std::string& path) {
    std::remove((path + "." + std::to_string(kKeepFiles)).c_str());
    for (int n = kKeepFiles - 1; n >= 1; --n) {
      std::rename((path + "." + std::to_string(n)).c_str(), (path + "." + std::to_string(n + 1)).c_str());
    }
    std::rename(path.c_str(), (path + ".1").c_str());
  }
  void shift_files_locked() { shift_path(path_); }

  // The files of the busy areas (timeline, media, sharing), opened by the first line that belongs to them: an area that says
  // nothing never has a file. They sit beside engine.log and rotate the same way.
  struct Area {
    std::FILE* file = nullptr;
    std::string path;
    long bytes = 0;
    int last_day = -1;
    bool failed = false;
    int writes = 0;
  };

  void area_header_locked(Area& area) {
    if (!area.file || header_.empty()) return;
    const std::time_t now = static_cast<std::time_t>(wall_ms() / 1000);
    const std::string line = compose(wall_ms(), LogLevel::Note, "run", header_ + ", utc " + log_offset_text(utc_offset_seconds(now)));
    std::fwrite(line.data(), 1, line.size(), area.file);
    area.bytes += static_cast<long>(line.size());
    area.last_day = local_time(now).tm_yday;
  }

  Area* area_open_locked(LogChannel channel) {
    Area& area = areas_[static_cast<int>(channel) - 1];
    if (area.failed || path_.empty()) return nullptr;
    // The shell appends to timeline.log too, so the size is read again now and then instead of only counted here.
    if (area.file && ++area.writes >= 32) {
      area.writes = 0;
      area.bytes = file_size(area.path);
    }
    if (area.file && area.bytes > rotate_bytes_) {
      std::fclose(area.file);
      area.file = nullptr;
      shift_path(area.path);
    }
    if (!area.file) {
      const size_t slash = path_.find_last_of("\\/");
      area.path = (slash == std::string::npos ? std::string() : path_.substr(0, slash + 1)) + log_channel_file(channel);
      if (file_size(area.path) > rotate_bytes_) shift_path(area.path);
      area.file = std::fopen(area.path.c_str(), "ab");
      if (!area.file) {
        area.failed = true;
        return nullptr;
      }
      area.bytes = file_size(area.path);
      area_header_locked(area);
    }
    return &area;
  }

  void area_write_locked(Area& area, const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), area.file);
    std::fflush(area.file);
    area.bytes += static_cast<long>(line.size());
  }

  // One line into the file of its area, with the day marker and the "left out N" note the engine file gets.
  void write_area_locked(LogChannel channel, int64_t now, uint32_t flushed, const std::string& line) {
    Area* area = area_open_locked(channel);
    if (!area) return;
    const int day = local_time(static_cast<std::time_t>(now / 1000)).tm_yday;
    if (area->last_day >= 0 && day != area->last_day) {
      char marker[64];
      std::snprintf(marker, sizeof(marker), "---- %.10s (utc %s) ----", stamp_text(now).c_str(),
                    log_offset_text(utc_offset_seconds(static_cast<std::time_t>(now / 1000))).c_str());
      area_write_locked(*area, compose(now, LogLevel::Note, "date", marker));
    }
    area->last_day = day;
    if (flushed > 0) {
      area_write_locked(*area, compose(now, LogLevel::Note, "repeat",
                                       "the line below was left out " + std::to_string(flushed) + " more times in the last minute"));
    }
    area_write_locked(*area, line);
  }

  void start_run_locked() {
    if (!run_.empty()) return;
    const uint64_t seed = static_cast<uint64_t>(wall_ms()) * 2654435761ull ^
                          static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    char text[16];
    std::snprintf(text, sizeof(text), "r%04x", static_cast<unsigned>((seed >> 16) & 0xFFFF));
    run_ = text;
  }

  // Rotation while the engine runs. The hook closes the crash handler's own handle first: Windows will not rename a file
  // that is open without delete sharing.
  void rotate_locked() {
    flush_repeats_locked();
    if (file_) std::fclose(file_);
    file_ = nullptr;
    if (rotate_hook_) rotate_hook_(false);
    shift_files_locked();
    file_ = std::fopen(path_.c_str(), "ab");
    bytes_ = 0;
    last_day_ = -1;
    if (rotate_hook_) rotate_hook_(true);
    write_header_locked();
  }

  void write_file_locked(const std::string& line) {
    if (!file_) return;
    std::fwrite(line.data(), 1, line.size(), file_);
    std::fflush(file_);
    bytes_ += static_cast<long>(line.size());
  }

  // "2026-11-15 18:03:00" for the second `ms` falls in, formatted once per second instead of once per line.
  const char* second_text(int64_t ms) const {
    const int64_t second = ms / 1000;
    if (second != stamp_second_) {
      const std::time_t seconds = static_cast<std::time_t>(second);
      std::tm local = local_time(seconds);
      std::snprintf(stamp_buffer_, sizeof(stamp_buffer_), "%04d-%02d-%02d %02d:%02d:%02d", local.tm_year + 1900, local.tm_mon + 1,
                    local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
      stamp_second_ = second;
    }
    return stamp_buffer_;
  }

  std::string compose(int64_t ms, LogLevel level, const char* tag, const std::string& text) const {
    std::string line;
    line.reserve(text.size() + 64);
    line += "[";
    line += second_text(ms);
    {
      const int millis = static_cast<int>(ms % 1000);
      const char digits[4] = {'.', static_cast<char>('0' + millis / 100), static_cast<char>('0' + (millis / 10) % 10),
                              static_cast<char>('0' + millis % 10)};
      line.append(digits, 4);
    }
    if (!run_.empty()) {
      line += " ";
      line += run_;
    }
    line += "] [";
    line += level_tag(level);
    line += "] ";
    if (tag && *tag) {
      line += "[";
      line += tag;
      line += "] ";
    }
    line += text;
    line += "\n";
    return line;
  }

  void write_header_locked() {
    if (!file_ || header_.empty()) return;
    const std::time_t now = static_cast<std::time_t>(wall_ms() / 1000);
    write_file_locked(compose(wall_ms(), LogLevel::Note, "run", header_ + ", utc " + log_offset_text(utc_offset_seconds(now))));
    last_day_ = local_time(now).tm_yday;
  }

  // A new day starts with a line saying so, so a file that spans a week reads in days.
  void day_marker_locked(int64_t ms) {
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    const int day = local_time(seconds).tm_yday;
    if (day == last_day_) return;
    const bool first = last_day_ < 0;
    last_day_ = day;
    if (first) return;  // the run header (or the first line) carries the date
    char text[64];
    std::snprintf(text, sizeof(text), "---- %.10s (utc %s) ----", stamp_text(ms).c_str(), log_offset_text(utc_offset_seconds(seconds)).c_str());
    write_file_locked(compose(ms, LogLevel::Note, "date", text));
  }

  void flush_repeats_locked() {
    uint32_t total = 0;
    int lines = 0;
    for (const uint32_t held : repeats_.take_held()) {
      total += held;
      ++lines;
    }
    if (total == 0 || !file_) return;
    write_file_locked(compose(wall_ms(), LogLevel::Note, "repeat",
                              std::to_string(total) + " more lines like the ones above were left out (" + std::to_string(lines) + " different)"));
  }

  LogLevel file_level_locked(int64_t now_ms) {
    if (detail_until_ms_ > 0 && now_ms >= detail_until_ms_) {
      detail_until_ms_ = 0;
      write_file_locked(compose(now_ms, LogLevel::Note, "log", "detailed log ended"));
    }
    return detail_until_ms_ > 0 ? LogLevel::Info : LogLevel::Note;
  }

  void record_locked(int64_t ms, LogLevel level, const char* tag, const std::string& text) {
    if (level == LogLevel::Debug) return;
    Recent& slot = recent_[recent_next_ % kRecentLines];
    slot.ms = ms;
    slot.seq = ++recent_seq_;
    slot.level = level;
    size_t used = 0;
    if (tag && *tag) {
      const size_t tag_length = std::min(std::strlen(tag), static_cast<size_t>(24));
      slot.text[used++] = '[';
      std::memcpy(slot.text + used, tag, tag_length);
      used += tag_length;
      slot.text[used++] = ']';
      slot.text[used++] = ' ';
    }
    const size_t length = std::min(text.size(), kRecentChars - used);
    std::memcpy(slot.text + used, text.data(), length);
    slot.text[used + length] = '\0';
    ++recent_next_;
    if (recent_sink_) recent_sink_(ms, level, tag, text);
  }

  void dump_recent_locked(const char* reason, int64_t now_ms) {
    if (!file_ || (last_dump_ms_ != 0 && now_ms - last_dump_ms_ < kDumpGapMs && now_ms >= last_dump_ms_)) return;
    // Only lines the file does not already hold, newer than the last dump and from the last two minutes.
    std::vector<const Recent*> lines;
    const size_t count = std::min(recent_next_, kRecentLines);
    for (size_t i = 0; i < count; ++i) {
      const Recent& slot = recent_[(recent_next_ - count + i) % kRecentLines];
      if (slot.seq > dumped_seq_ && slot.level < LogLevel::Note && now_ms - slot.ms < 120 * 1000) lines.push_back(&slot);
    }
    last_dump_ms_ = now_ms;
    if (lines.empty()) return;
    dumped_seq_ = recent_seq_;
    write_file_locked(compose(now_ms, LogLevel::Note, "recent",
                              "the " + std::to_string(lines.size()) + " lines before " + (reason ? reason : "this") + " that the log does not keep:"));
    for (const Recent* slot : lines) write_file_locked("  " + compose(slot->ms, slot->level, nullptr, slot->text));
  }

  void emit_locked(LogLevel level, const char* tag, const std::string& text, int64_t ms) {
    if (!file_) return;
    day_marker_locked(ms);
    write_file_locked(compose(ms, level, tag, text));
  }

  void vwrite(LogLevel level, const char* tag, const char* area, const char* format, va_list args) {
    char body[2048] = {};
    const int needed = std::vsnprintf(body, sizeof(body), format, args);
    // A line longer than the buffer is cut. The marker says so in the line itself, because a silent cut
    // made a stack or a path look complete when the rest of it was never written.
    const bool truncated = needed < 0 || needed >= static_cast<int>(sizeof(body));
    std::lock_guard<std::mutex> lock(mutex_);
    std::string text = redact_locked(body);
    if (truncated) text += " [truncated]";
    const int64_t now = wall_ms();
    if (level == LogLevel::Error) dump_recent_locked("an error", now);
    record_locked(now, level, tag, text);
    // The line is built once and shared by the file and the console.
    std::string line;
    if (file_ && level >= file_level_locked(now)) {
      uint32_t flushed = 0;
      if (repeats_.allowed(log_hash(text), now, flushed)) {
        line = compose(now, level, tag, text);
        const LogChannel channel = log_channel_for(text, tag, area);
        // A busy area writes to its own file; its warnings and errors also reach the engine file (media's do not).
        const bool own_file = channel != LogChannel::engine;
        if (own_file) write_area_locked(channel, now, flushed, line);
        if (!own_file || (level >= LogLevel::Warn && log_channel_mirrors_problems(channel))) {
          if (bytes_ > rotate_bytes_) rotate_locked();
          day_marker_locked(now);
          if (flushed > 0 && !own_file) {
            write_file_locked(compose(now, LogLevel::Note, "repeat",
                                      "the line below was left out " + std::to_string(flushed) + " more times in the last minute"));
          }
          write_file_locked(line);
        }
      }
    }
    // stderr is written by a thread of its own: a pipe nobody reads, or a console paused by a click,
    // blocks the write for good, and a write made here would hold this mutex and stop every thread
    // that logs - the window thread and the stall detector included (an AppHangB1 with a silent log).
    // The queue is bounded; a full one drops the new line. With no stderr at all (the engine started from the
    // tray) nothing is formatted and no thread is started.
    if (!console_attached()) return;
    if (line.empty()) line = compose(now, level, tag, text);
    if (console_.size() < kConsoleLines) {
      console_.push_back(std::move(line));
      if (!console_thread_started_) start_console_thread();
      console_ready_.notify_one();
    } else {
      ++console_dropped_;
    }
  }

  static bool console_attached() {
#ifdef _WIN32
    static const bool attached = [] {
      const intptr_t handle = _get_osfhandle(_fileno(stderr));
      return handle != -1 && handle != -2;
    }();
    return attached;
#else
    return true;
#endif
  }

  // Called with mutex_ held.
  void start_console_thread() {
    console_thread_started_ = true;
    std::thread([this] {
      std::unique_lock<std::mutex> lock(mutex_);
      for (;;) {
        console_ready_.wait(lock, [this] { return !console_.empty() || console_dropped_ > 0; });
        std::string text;
        if (console_dropped_ > 0) {
          text = "[log] " + std::to_string(console_dropped_) + " console lines dropped\n";
          console_dropped_ = 0;
        }
        while (!console_.empty()) {
          text += console_.front();
          console_.pop_front();
        }
        console_writing_ = true;
        lock.unlock();
        std::fputs(text.c_str(), stderr);
        lock.lock();
        console_writing_ = false;
        console_idle_.notify_all();
      }
    }).detach();
    // A probe reads the last lines a run prints: give the writer a moment at exit, never longer.
    std::atexit([] { instance().drain_console(std::chrono::milliseconds(300)); });
  }

  void drain_console(std::chrono::milliseconds wait) {
    std::unique_lock<std::mutex> lock(mutex_);
    console_idle_.wait_for(lock, wait, [this] { return console_.empty() && !console_writing_; });
  }

  mutable std::mutex mutex_;
  std::condition_variable console_ready_;
  std::condition_variable console_idle_;
  std::deque<std::string> console_;
  size_t console_dropped_ = 0;
  bool console_thread_started_ = false;
  bool console_writing_ = false;
  std::FILE* file_ = nullptr;
  std::string path_;
  Area areas_[3];
  std::string run_;
  std::string header_;
  long bytes_ = 0;
  long rotate_bytes_ = kRotateBytes;
  int last_day_ = -1;
  int64_t detail_until_ms_ = 0;
  int64_t last_dump_ms_ = 0;
  uint64_t dumped_seq_ = 0;
  uint64_t recent_seq_ = 0;
  size_t recent_next_ = 0;
  Recent recent_[kRecentLines];
  LogRepeatTable repeats_;
  std::vector<std::pair<std::string, std::string>> redactions_;
  RotateHook rotate_hook_ = nullptr;
  RecentSink recent_sink_ = nullptr;
  mutable int64_t stamp_second_ = -1;
  mutable char stamp_buffer_[24] = {};
};

}  // namespace bx

// A source file whose lines belong to an area says so before its includes: `#define BX_LOG_AREA "timeline"`.
#ifndef BX_LOG_AREA
#define BX_LOG_AREA nullptr
#endif
#define BX_LOG_DEBUG(...) ::bx::Log::instance().write_area(::bx::LogLevel::Debug, BX_LOG_AREA, __VA_ARGS__)
#define BX_LOG_INFO(...) ::bx::Log::instance().write_area(::bx::LogLevel::Info, BX_LOG_AREA, __VA_ARGS__)
#define BX_LOG_NOTE(...) ::bx::Log::instance().write_area(::bx::LogLevel::Note, BX_LOG_AREA, __VA_ARGS__)
#define BX_LOG_WARN(...) ::bx::Log::instance().write_area(::bx::LogLevel::Warn, BX_LOG_AREA, __VA_ARGS__)
#define BX_LOG_ERROR(...) ::bx::Log::instance().write_area(::bx::LogLevel::Error, BX_LOG_AREA, __VA_ARGS__)
// With a category: BX_LOGT_NOTE("save", "clip %s", name).
#define BX_LOGT_INFO(tag, ...) ::bx::Log::instance().write_tagged(::bx::LogLevel::Info, tag, BX_LOG_AREA, __VA_ARGS__)
#define BX_LOGT_NOTE(tag, ...) ::bx::Log::instance().write_tagged(::bx::LogLevel::Note, tag, BX_LOG_AREA, __VA_ARGS__)
#define BX_LOGT_WARN(tag, ...) ::bx::Log::instance().write_tagged(::bx::LogLevel::Warn, tag, BX_LOG_AREA, __VA_ARGS__)
#define BX_LOGT_ERROR(tag, ...) ::bx::Log::instance().write_tagged(::bx::LogLevel::Error, tag, BX_LOG_AREA, __VA_ARGS__)
