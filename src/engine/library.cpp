#include "library.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sys/stat.h>

#include "../shared/files.h"
#include "../shared/log.h"
#include "audio_layout.h"
#include "session_store.h"

namespace bx {
namespace {

// Set by library_init (under the engine lock) and read by commands that run outside it, so the paths
// are only ever read as a whole copy.
LibraryPaths g_paths;
std::mutex g_paths_mutex;
LibraryPaths paths_now() {
  std::lock_guard<std::mutex> lock(g_paths_mutex);
  return g_paths;
}

// Saves in flight (library_hold): compared the way the system compares paths.
std::vector<std::string> g_held;
std::mutex g_held_mutex;
std::string held_key(const std::string& file) { return fs::path_key(file); }

std::string lower(const std::string& value) {
  std::string out = value;
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool ensure_directory(const std::string& path) { return fs::make_dirs(path); }

bool has_extension(const std::string& file, const std::vector<std::string>& extensions) {
  const std::string lower_file = lower(file);
  for (const auto& extension : extensions) {
    if (lower_file.size() >= extension.size() &&
        lower_file.compare(lower_file.size() - extension.size(), extension.size(), extension) == 0) {
      return true;
    }
  }
  return false;
}

std::string stem_of(const std::string& file) {
  size_t slash = file.find_last_of("\\/");
  std::string name = slash == std::string::npos ? file : file.substr(slash + 1);
  size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}

uint64_t fnv1a(const std::string& text) {
  uint64_t hash = 1469598103934665603ULL;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}



}  // namespace

int thumbnail_budget(int visible_count, int listed_count) {
  // What the panel can draw, plus one screen of lookahead so a scroll does not stall, and never more
  // clips than exist. Zero visible means nothing is on screen, so nothing is decoded up front. It
  // lives here rather than beside library_annotate because it is pure policy: this file is the one
  // the test binary links, and library_media.cpp needs the FFmpeg DLLs.
  if (visible_count <= 0 || listed_count <= 0) return 0;
  return std::min(listed_count, visible_count + std::max(visible_count, 8));
}

bool annotate_should_skip(const std::string& path, uint64_t now_ms, bool held, bool writer_open, bool in_clips_root,
                          uint64_t modified_ms) {
  if (path.empty()) return true;  // nothing to open
  // A file a save is trimming and moving is never opened: FFmpeg holding it for a thumbnail made the
  // save's trim and move fail.
  if (held) return true;
  // Anything a writer still holds waits for the next listing, wherever it is: a save older than four
  // seconds can still be growing, and so can a recording chunk or an export.
  if (writer_open) return true;
  // A raw replay lands in the clips root (finished clips live in folders) and is still being written
  // for a moment before the save knows its path, so a fresh root file waits too.
  if (!in_clips_root) return false;
  const int64_t age_ms = static_cast<int64_t>(now_ms) - static_cast<int64_t>(modified_ms);
  return age_ms < 4000;
}

bool annotate_writer_probe_needed(uint64_t now_ms, uint64_t modified_ms) {
  // A writer moves the mtime on every write, and a save's trim or a chunk's mux is seconds long, so a file
  // whose mtime has not moved for a minute cannot be held by one: the listing lists it without opening it.
  // Before this, every clip of a 5,000-clip library was opened here and a cold listing took 16 s (overnight
  // N10, docs/overnight-2026-11-02.md).
  const int64_t age_ms = static_cast<int64_t>(now_ms) - static_cast<int64_t>(modified_ms);
  return age_ms < 60000;
}

LibraryPaths library_paths_from(const Config& config, const std::string& data_root) {
  LibraryPaths paths;
  paths.clips_dir = config.clips_dir;
  paths.screenshots_dir = config.screenshots_dir;
  paths.thumbnails_dir = data_root + fs::kSep + "thumbnails";
  paths.recordings_dir = recordings_base_dir(config);
  return paths;
}

void library_init(const LibraryPaths& paths) {
  LibraryPaths resolved = paths;
  if (resolved.recordings_dir.empty()) resolved.recordings_dir = resolved.clips_dir;
  {
    std::lock_guard<std::mutex> lock(g_paths_mutex);
    g_paths = resolved;
  }
  ensure_directory(resolved.clips_dir);
  ensure_directory(resolved.screenshots_dir);
  ensure_directory(resolved.thumbnails_dir);
  ensure_directory(resolved.recordings_dir);
}

void library_paths(LibraryPaths& out) { out = paths_now(); }

uint64_t library_file_key(const std::string& file) { return fnv1a(file); }

std::string media_folder_name(const std::string& title) {
  std::string text = title;
  // A trailing " - Something" is a renderer or class tag ("Counter-Strike 2 - Direct3D 11"), dropped
  // only when something precedes it.
  const size_t dash = text.rfind(" - ");
  if (dash != std::string::npos && dash > 0) text = text.substr(0, dash);
  std::string kept;
  for (unsigned char c : text) {
    if (c < 0x20 || c == 0x7f) continue;
    if (std::strchr("<>:\"/\\|?*", static_cast<char>(c)) != nullptr) continue;
    kept.push_back(static_cast<char>(c));
  }
  // Collapse whitespace runs and trim, then the 100-byte cut on a UTF-8 character boundary (never splitting
  // a multibyte Cyrillic, CJK or emoji character), then no trailing dot or space (Windows silently strips them,
  // so the folder would not be the one asked for).
  std::string collapsed;
  for (char c : kept) {
    const bool space = c == ' ' || c == '\t';
    if (space && (collapsed.empty() || collapsed.back() == ' ')) continue;
    collapsed.push_back(space ? ' ' : c);
  }
  if (collapsed.size() > 100) {
    size_t cut = 0;
    while (cut < collapsed.size()) {
      const unsigned char lead = static_cast<unsigned char>(collapsed[cut]);
      size_t step = 1;
      if ((lead & 0xE0) == 0xC0) step = 2;
      else if ((lead & 0xF0) == 0xE0) step = 3;
      else if ((lead & 0xF8) == 0xF0) step = 4;
      if (cut + step > 100 || cut + step > collapsed.size()) break;
      cut += step;
    }
    collapsed.resize(cut);
  }
  while (!collapsed.empty() && (collapsed.back() == ' ' || collapsed.back() == '.')) collapsed.pop_back();
  // A leading dot would make a hidden folder, which the library never lists: the clip would look lost.
  while (!collapsed.empty() && (collapsed.front() == '.' || collapsed.front() == ' ')) collapsed.erase(0, 1);
  if (collapsed.empty()) return "Unknown";
  static const char* const reserved[] = {"CON",  "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4",
                                         "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3",
                                         "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
  const std::string upper_base = [&] {
    std::string base = collapsed.substr(0, collapsed.find('.'));
    std::transform(base.begin(), base.end(), base.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return base;
  }();
  for (const char* name : reserved) {
    if (upper_base == name) return "Unknown";
  }
  // A game or program called "Timeline" or "Screenshots" would file its clips in a folder the library reads as something else
  // and never lists as a game's: they would look lost. The one rule for every name a folder is made from.
  if (layout_reserved_folder(collapsed)) return collapsed + " (game)";
  return collapsed;
}

std::string program_folder_name(const std::string& exe) {
  std::string name = exe;
  const size_t slash = name.find_last_of("\\/");
  if (slash != std::string::npos) name = name.substr(slash + 1);
  if (name.size() > 4 && lower(name.substr(name.size() - 4)) == ".exe") name.resize(name.size() - 4);
  return name.empty() ? std::string() : media_folder_name(name);
}

std::string timestamped_stem(const std::string& prefix, int year, int month, int day, int hour, int minute,
                             int second) {
  char text[64];
  std::snprintf(text, sizeof(text), " %04d-%02d-%02d %02d-%02d-%02d", year, month, day, hour, minute, second);
  return prefix + text;
}

std::string timestamped_stem_now(const std::string& prefix) {
  const std::tm now = local_now();
  return timestamped_stem(prefix, now.tm_year + 1900, now.tm_mon + 1, now.tm_mday, now.tm_hour, now.tm_min, now.tm_sec);
}

std::string format_capture_stem(const std::string& prefix, const std::string& format, int year, int month, int day,
                                int hour, int minute, int second) {
  if (format.empty() || format == "%CCYY-%MM-%DD %hh-%mm-%ss") {
    return timestamped_stem(prefix, year, month, day, hour, minute, second);
  }
  auto pad2 = [](int v) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02d", v);
    return std::string(buf);
  };
  auto pad4 = [](int v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d", v);
    return std::string(buf);
  };
  std::string out;
  out.reserve(format.size() + 32);
  for (size_t i = 0; i < format.size();) {
    if (format[i] != '%' || i + 1 >= format.size()) {
      out.push_back(format[i++]);
      continue;
    }
    if (format.compare(i, 5, "%CCYY") == 0) {
      out += pad4(year);
      i += 5;
    } else if (format.compare(i, 3, "%YY") == 0) {
      out += pad2(year % 100);
      i += 3;
    } else if (format.compare(i, 3, "%MM") == 0) {
      out += pad2(month);
      i += 3;
    } else if (format.compare(i, 3, "%DD") == 0) {
      out += pad2(day);
      i += 3;
    } else if (format.compare(i, 3, "%hh") == 0) {
      out += pad2(hour);
      i += 3;
    } else if (format.compare(i, 3, "%mm") == 0) {
      out += pad2(minute);
      i += 3;
    } else if (format.compare(i, 3, "%ss") == 0) {
      out += pad2(second);
      i += 3;
    } else if (format.compare(i, 3, "%#m") == 0) {
      out += std::to_string(minute);
      i += 3;
    } else if (format.compare(i, 3, "%#s") == 0) {
      out += std::to_string(second);
      i += 3;
    } else if (format.compare(i, 2, "%%") == 0) {
      out.push_back('%');
      i += 2;
    } else if (format.compare(i, 2, "%Y") == 0) {
      out += pad4(year);
      i += 2;
    } else if (format.compare(i, 2, "%m") == 0) {
      out += pad2(month);
      i += 2;
    } else if (format.compare(i, 2, "%d") == 0) {
      out += pad2(day);
      i += 2;
    } else if (format.compare(i, 2, "%H") == 0) {
      out += pad2(hour);
      i += 2;
    } else if (format.compare(i, 2, "%M") == 0) {
      out += pad2(minute);
      i += 2;
    } else if (format.compare(i, 2, "%S") == 0) {
      out += pad2(second);
      i += 2;
    } else {
      out.push_back(format[i++]);
    }
  }
  std::string cleaned;
  for (char c : out) {
    if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') continue;
    if (static_cast<unsigned char>(c) < 0x20) continue;
    cleaned.push_back(c);
  }
  while (!cleaned.empty() && (cleaned.back() == ' ' || cleaned.back() == '.')) cleaned.pop_back();
  while (!cleaned.empty() && cleaned.front() == ' ') cleaned.erase(0, 1);
  if (cleaned.empty()) return timestamped_stem(prefix, year, month, day, hour, minute, second);
  return cleaned;
}

std::string formatted_stem_now(const std::string& prefix, const std::string& format) {
  const std::tm now = local_now();
  return format_capture_stem(prefix, format, now.tm_year + 1900, now.tm_mon + 1, now.tm_mday, now.tm_hour, now.tm_min,
                             now.tm_sec);
}

std::string reserve_output_path(const std::string& directory, const std::string& stem, const std::string& extension) {
  ensure_directory(directory);
  // The stem can be a client's name for a clip or a screenshot, so it is stripped the way library_rename
  // strips a new name: a separator or a `..` in it would put the file outside the directory asked for.
  std::string cleaned;
  for (char c : stem) {
    if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') continue;
    if (static_cast<unsigned char>(c) < 0x20) continue;  // a pasted name brings no control characters along
    cleaned.push_back(c);
  }
  for (size_t dot = cleaned.find(".."); dot != std::string::npos; dot = cleaned.find("..")) cleaned.erase(dot, 2);
  // Windows drops a trailing space or dot and refuses the DOS device names, and a name stripped to nothing
  // would be a file called ".mp4": each of those was a save that failed, or a clip nobody could find.
  while (!cleaned.empty() && (cleaned.back() == ' ' || cleaned.back() == '.')) cleaned.pop_back();
  while (!cleaned.empty() && cleaned.front() == ' ') cleaned.erase(0, 1);
  if (cleaned.empty()) cleaned = "Clip";
  std::string device = cleaned.substr(0, cleaned.find('.'));
  for (char& c : device) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  if (device == "CON" || device == "PRN" || device == "AUX" || device == "NUL" ||
      (device.size() == 4 && (device.rfind("COM", 0) == 0 || device.rfind("LPT", 0) == 0) && device[3] >= '1' &&
       device[3] <= '9')) {
    cleaned = "_" + cleaned;
  }
  std::string candidate = directory + fs::kSep + cleaned + extension;
  int counter = 1;
  while (fs::exists(candidate)) {
    candidate = directory + fs::kSep + cleaned + " (" + std::to_string(counter++) + ")" + extension;
  }
  return candidate;
}

namespace {

// The same path written two ways is the same path: the library keeps Windows separators and a
// client may well send the forward slashes libobs asks for. Comparing the two forms literally
// refused a file that was in the library, which is how a command that worked from the panel
// failed from anywhere else.
// `..` is resolved before the comparison: a prefix test alone let "<clips>\..\..\anything" and a
// sibling folder named "<clips>-old" pass as library paths, and delete, rename and open trust this.
std::string normalise_path(const std::string& path) {
  std::string out = fs::path_key(fs::full_path(path));
  while (out.size() > 1 && out.back() == fs::kSep) out.pop_back();
  return out;
}

// One rule for "inside a folder", so delete, rename and the library check cannot drift apart. The
// separator after the root is what makes it a folder of its own: a prefix alone let "<root>-old"
// pass as "<root>".
bool path_inside_root(const std::string& path, const std::string& root) {
  const std::string normal_path = normalise_path(path);
  const std::string normal_root = normalise_path(root);
  return !normal_root.empty() && normal_path.size() > normal_root.size() + 1 &&
         normal_path.compare(0, normal_root.size(), normal_root) == 0 && normal_path[normal_root.size()] == fs::kSep;
}

}  // namespace

bool library_owns_path(const std::string& file) {
  const LibraryPaths paths = paths_now();
  return path_inside_root(file, paths.clips_dir) || path_inside_root(file, paths.screenshots_dir) ||
         path_inside_root(file, paths.recordings_dir) || path_inside_root(file, session_store_root());
}

std::string hidden_list(const std::string& text, std::vector<std::string> notes) {
  std::string out;
  for (size_t at = 0; at < text.size();) {
    const size_t end = std::min(text.find('\n', at), text.size());
    std::string line = text.substr(at, end - at);
    if (!line.empty() && line.back() == '\r') line.pop_back();  // a list edited with Windows line endings
    if (!line.empty() && !has_extension(line, {kAudioLayoutSuffix})) out += line + "\n";
    at = end + 1;
  }
  std::sort(notes.begin(), notes.end());
  for (const std::string& note : notes) out += note + "\n";
  return out;
}

namespace {

#ifndef _WIN32
// Linux has no hidden attribute, but Dolphin, GNOME Files and Nemo leave out what a folder's `.hidden` names.
void hide_notes(const std::string& directory, std::vector<std::string> notes, bool listed) {
  // A session's folder is removed with the session, and must be empty then.
  if ((notes.empty() && !listed) || path_inside_root(directory, session_store_root())) return;
  const std::string file = directory + fs::kSep + ".hidden";
  std::string now;
  if (listed) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return;  // someone's list that cannot be read is not written over
    now.assign(std::istreambuf_iterator<char>(in), {});
  }
  const std::string wanted = hidden_list(now, std::move(notes));
  if (wanted == now) return;
  if (wanted.empty()) fs::remove_file(file);
  else write_file_atomic(file, wanted);
}
#endif

std::vector<MediaItem> list_directory(const std::string& directory, const std::vector<std::string>& extensions,
                                      const std::string& folder = std::string()) {
  std::vector<MediaItem> items;
  if (directory.empty()) return items;
  std::vector<fs::Entry> entries;
  fs::list(directory, entries);
#ifndef _WIN32
  std::vector<std::string> notes;
  bool listed = false;
  for (const fs::Entry& entry : entries) {
    if (entry.name == ".hidden") listed = true;
    else if (has_extension(entry.name, {kAudioLayoutSuffix})) notes.push_back(entry.name);
  }
  hide_notes(directory, std::move(notes), listed);
#endif
  for (const fs::Entry& entry : entries) {
    if (entry.dir) continue;
    const std::string& name = entry.name;
#ifdef _WIN32
    // Older versions left their audio notes in plain sight beside the clips.
    if (!entry.hidden && has_extension(name, {kAudioLayoutSuffix})) {
      const std::string note = directory + fs::kSep + name;
      if (audio_sidecar_is_ours(note.substr(0, note.size() - std::strlen(kAudioLayoutSuffix)))) fs::hide_file(note);
      continue;
    }
#endif
    if (!has_extension(name, extensions)) continue;
    // A save's trim writes beside the clip before it replaces it; never list the half-made copy.
    if (lower(name).find(".trim.") != std::string::npos || lower(name).find(".part") != std::string::npos) continue;
    MediaItem item;
    item.file = directory + fs::kSep + name;
    if (library_is_held(item.file)) continue;  // the save pipeline is still trimming and moving it
    item.name = stem_of(item.file);
    item.size = entry.size;
    item.modified = entry.modified_ms / 1000;
    item.folder = folder;
    items.push_back(item);
  }
  std::sort(items.begin(), items.end(),
            [](const MediaItem& a, const MediaItem& b) { return a.modified > b.modified; });
  return items;
}

const std::vector<std::string>& video_extensions() {
  static const std::vector<std::string> extensions = {".mp4", ".mkv", ".mov", ".avi", ".webm"};
  return extensions;
}

}  // namespace

void library_hold(const std::string& file) {
  std::lock_guard<std::mutex> lock(g_held_mutex);
  g_held.push_back(held_key(file));
}

void library_release(const std::string& file) {
  std::lock_guard<std::mutex> lock(g_held_mutex);
  const auto found = std::find(g_held.begin(), g_held.end(), held_key(file));
  if (found != g_held.end()) g_held.erase(found);
}

bool library_is_held(const std::string& file) {
  std::lock_guard<std::mutex> lock(g_held_mutex);
  return std::find(g_held.begin(), g_held.end(), held_key(file)) != g_held.end();
}

namespace {

bool shared_folder_name(const std::string& folder) {
  return lower(folder) == "received" || lower(folder) == "shared with me";
}

// Clips from one directory: videos except manual recordings ("Recording ..."), which the Recordings
// tab owns even when older builds filed them in a game folder or at the clips root.
std::vector<MediaItem> clip_directory(const std::string& directory, const std::string& folder) {
  std::vector<MediaItem> items = list_directory(directory, video_extensions(), folder);
  items.erase(std::remove_if(items.begin(), items.end(),
                             [](const MediaItem& item) {
                               return recording_file_name(item.name) && !shared_folder_name(item.folder);
                             }),
              items.end());
  return items;
}

}  // namespace

std::vector<MediaItem> list_clips() {
  // The root (clips from builds before the folder layout) and one level of folders: a game folder,
  // Display Capture, Game Capture, Edits, Received. Recordings, Screenshots and the session store are
  // not clips and have their own listings.
  const LibraryPaths paths = paths_now();
  std::vector<MediaItem> items = clip_directory(paths.clips_dir, std::string());
  if (paths.clips_dir.empty()) return items;
  const std::string sessions = fs::path_key(session_store_root());
  const std::string screenshots = fs::path_key(paths.screenshots_dir);
  const std::string thumbnails = fs::path_key(paths.thumbnails_dir);
  std::vector<fs::Entry> entries;
  fs::list(paths.clips_dir, entries);
  for (const fs::Entry& entry : entries) {
    const std::string& name = entry.name;
    if (!entry.dir || name[0] == '.') continue;
    const std::string folder_path = paths.clips_dir + fs::kSep + name;
    const std::string folder_key = fs::path_key(folder_path);
    if (lower(name) == lower(kRecordingsFolder) || lower(name) == lower(kScreenshotsFolder) ||
        lower(name) == lower(kLegacySessionsFolder) || lower(name) == lower(kTimelineFolder) || folder_key == sessions ||
        folder_key == screenshots || folder_key == thumbnails) {
      continue;
    }
    const std::vector<MediaItem> inside = clip_directory(folder_path, name);
    items.insert(items.end(), inside.begin(), inside.end());
  }
  std::sort(items.begin(), items.end(),
            [](const MediaItem& a, const MediaItem& b) { return a.modified > b.modified; });
  return items;
}

std::vector<MediaItem> list_recordings() {
  const std::vector<std::string>& extensions = video_extensions();
  const LibraryPaths paths = paths_now();
  std::vector<MediaItem> items;
  std::set<std::string> seen;
  const auto add = [&](std::vector<MediaItem> found) {
    for (MediaItem& item : found) {
      const std::string key = held_key(item.file);
      if (!seen.insert(key).second) continue;
      item.recording = true;
      items.push_back(std::move(item));
    }
  };
  // New recordings: <recordings>\Recordings. Any name there is a recording, including one the person renamed.
  add(list_directory(paths.recordings_dir + fs::kSep + kRecordingsFolder, extensions, kRecordingsFolder));

  // Legacy recordings: older builds filed "Recording ..." under a game folder, Desktop or the clips root.
  // Those folders are still where the clips live; only the recording prefix is claimed here, and never
  // from Received/Shared with me (a friend's own file keeps the clip tab).
  if (!paths.clips_dir.empty()) {
    std::vector<MediaItem> legacy = list_directory(paths.clips_dir, extensions, std::string());
    const std::string recordings_key = held_key(paths.recordings_dir + fs::kSep + kRecordingsFolder);
    std::vector<fs::Entry> entries;
    fs::list(paths.clips_dir, entries);
    for (const fs::Entry& entry : entries) {
      const std::string& name = entry.name;
      if (!entry.dir || name[0] == '.') continue;
      if (lower(name) == lower(kRecordingsFolder) || lower(name) == lower(kScreenshotsFolder) ||
          lower(name) == lower(kLegacySessionsFolder) || lower(name) == lower(kTimelineFolder) ||
          shared_folder_name(name)) {
        continue;
      }
      const std::vector<MediaItem> inside = list_directory(paths.clips_dir + fs::kSep + name, extensions, name);
      legacy.insert(legacy.end(), inside.begin(), inside.end());
    }
    for (MediaItem& item : legacy) {
      if (!recording_file_name(item.name)) continue;
      if (held_key(item.file).rfind(recordings_key + fs::kSep, 0) == 0) continue;
      add({std::move(item)});
    }
  }

  std::string error;
  for (const SessionEntry& entry : session_store_load(error)) {
    // The Timeline's footage is temporary and its own store's; the recordings list is the person's.
    if (entry.kind == "timeline") continue;
    add(list_directory(session_media_dir(entry.id), extensions, kRecordingsFolder));
  }
  std::sort(items.begin(), items.end(),
            [](const MediaItem& a, const MediaItem& b) { return a.modified > b.modified; });
  return items;
}

void library_recordings_usage(int64_t& bytes, int& count) {
  const std::vector<MediaItem> items = list_recordings();
  bytes = 0;
  count = static_cast<int>(items.size());
  for (const MediaItem& item : items) bytes += item.size;
}

void library_sessions_usage(int64_t& bytes, int& count) {
  std::string error;
  const std::vector<SessionEntry> sessions = session_store_load(error);
  bytes = 0;
  count = static_cast<int>(sessions.size());
  for (const SessionEntry& entry : sessions) bytes += entry.bytes();
}

std::vector<MediaItem> list_screenshots() {
  const std::string root = paths_now().screenshots_dir;
  if (root.empty()) return {};
  std::vector<MediaItem> items = list_directory(root, {".png", ".jpg", ".jpeg"});
  std::vector<fs::Entry> entries;
  fs::list(root, entries);
  for (const fs::Entry& entry : entries) {
    if (!entry.dir || entry.name[0] == '.') continue;
    const auto inside = list_directory(root + fs::kSep + entry.name, {".png", ".jpg", ".jpeg"}, entry.name);
    items.insert(items.end(), inside.begin(), inside.end());
  }
  std::sort(items.begin(), items.end(), [](const MediaItem& a, const MediaItem& b) { return a.modified > b.modified; });
  return items;
}

namespace {

// The cached pictures of one file, keyed by its path: the card's thumbnail and the preview frames.
// A rename moves the file, so the old paths must go or nothing ever lists them again.
void delete_cached_images(const std::string& file) {
  char key[64];
  std::snprintf(key, sizeof(key), "%016llx.jpg", static_cast<unsigned long long>(fnv1a(file)));
  fs::remove_file(paths_now().thumbnails_dir + fs::kSep + key);
  for (int i = 0; i < kPreviewFrames; ++i) {
    std::snprintf(key, sizeof(key), "%016llx-f%d.jpg", static_cast<unsigned long long>(fnv1a(file)), i);
    fs::remove_file(paths_now().thumbnails_dir + fs::kSep + key);
  }
}

}  // namespace

bool library_delete(const std::string& file) {
  if (!library_can_remove(file)) return false;
  if (!retry_while_shared([&] { return fs::remove_file(file); })) return false;
  // Its thumbnail and preview frames, if any, go with it; the labels are this product's own, and a
  // stranger's file at that name is left alone (remove_audio_layout decides).
  delete_cached_images(file);
  remove_audio_layout(file);
  return true;
}

bool library_can_remove(const std::string& file) {
  if (!library_owns_path(file)) {
    BX_LOG_WARN("refusing to delete a file outside the library: %s", file.c_str());
    return false;
  }
  // A chunk is one piece of a session: deleting it on its own would leave an index pointing at a file
  // that is gone. Sessions are deleted whole, which the session screen does.
  if (path_inside_root(file, session_store_root())) {
    BX_LOG_WARN("refusing to delete one chunk of a session: %s", file.c_str());
    return false;
  }
  fs::Info info;
  return fs::info(file, info) && !info.dir;
}

bool library_trash(const std::string& file) {
  if (!library_can_remove(file)) return false;
  if (!fs::trash_file(file)) return false;
  delete_cached_images(file);
  // The track labels are a file of their own beside the clip. A clip in the Recycle Bin without its
  // labels still sounds right (the mix is the first track), so a refused sidecar never fails the delete;
  // a file somebody else put at that name is not this product's and is not moved.
  if (audio_sidecar_is_ours(file)) library_trash(file + kAudioLayoutSuffix);
  return true;
}

size_t library_trash_many(const std::vector<std::string>& files, std::vector<std::string>& trashed) {
  std::vector<std::string> valid;
  valid.reserve(files.size());
  for (const std::string& file : files) {
    if (library_can_remove(file)) valid.push_back(file);
  }
  if (valid.empty()) return 0;
  if (valid.size() == 1) {
    if (library_trash(valid.front())) {
      trashed.push_back(valid.front());
      return 1;
    }
    return 0;
  }

  std::vector<std::string> moving = valid;
  for (const std::string& file : valid) {
    if (audio_sidecar_is_ours(file)) moving.push_back(file + kAudioLayoutSuffix);
  }
  fs::trash_files(moving);

  size_t count = 0;
  for (const std::string& file : valid) {
    if (!fs::exists(file)) {
      delete_cached_images(file);
      trashed.push_back(file);
      ++count;
    }
  }
  if (count < valid.size()) {
    BX_LOG_WARN("batch recycle moved %zu of %zu files", count, valid.size());
  }
  return count;
}

void library_forget_cached_images(const std::string& file) {
  delete_cached_images(file);
}

bool library_rename(const std::string& file, const std::string& new_name, std::string& result_path) {
  if (!library_owns_path(file)) {
    BX_LOG_WARN("refusing to rename a file outside the library: %s", file.c_str());
    return false;
  }
  // A chunk is one piece of a session: renaming it on its own would leave an index pointing at a file
  // that is gone, exactly as deleting it would. A session has no name of its own to change.
  if (path_inside_root(file, session_store_root())) {
    BX_LOG_WARN("refusing to rename one chunk of a session: %s", file.c_str());
    return false;
  }
  std::string cleaned;
  for (char c : new_name) {
    // A control byte is refused, not stripped: a NUL ends the name at the Win32 call while the reply
    // would still carry it, so the file took a name the library's extension filter never lists.
    if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f) return false;
    if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') continue;
    cleaned.push_back(c);
  }
  size_t slash = file.find_last_of("\\/");
  const std::string directory = slash == std::string::npos ? std::string() : file.substr(0, slash);
  size_t dot = file.find_last_of('.');
  const std::string extension = dot == std::string::npos ? std::string() : file.substr(dot);
  // The caller may pass a name with an extension; keep the original extension regardless. Only a real one is taken off:
  // the ".5" of "Round 1.5" is part of the name.
  std::vector<std::string> known = video_extensions();
  if (!extension.empty()) known.push_back(lower(extension));
  if (has_extension(cleaned, known)) cleaned.erase(cleaned.find_last_of('.'));
  // A name that is only an extension (".mp4") leaves no base name, and the file would be called ".mp4".
  if (cleaned.empty()) return false;
  const std::string target = directory + fs::kSep + cleaned + extension;
  // A name the file already has is not a collision: the Rename sheet reopens with the stem in its field, so its second
  // press sends that same name and must answer the file. A change of case alone is a real rename, which MoveFileA
  // applies to the same file; only a different file already sitting at the target is refused.
  const bool same_name = fs::path_key(target) == fs::path_key(file);
  if (same_name && target == file) {
    result_path = file;
    return true;
  }
  if (!same_name && fs::exists(target)) return false;
  // A sidecar already at the target belongs to another file (or is a stranger's): the rename is refused
  // whole, so the clip keeps its own labels and that file is never replaced. A medialess orphan at the
  // target is still not ours to overwrite.
  if (!same_name && fs::exists(target + kAudioLayoutSuffix)) {
    BX_LOG_WARN("refusing a rename whose track labels would replace a file already there: %s", target.c_str());
    return false;
  }
  if (!retry_while_shared([&] { return fs::move_file(file, target, fs::Move::anywhere); })) return false;
  // The caches are keyed by the old path, so the new name starts without them and nothing else
  // would ever free the old ones.
  delete_cached_images(file);
  // The track labels follow the clip. A sidecar that cannot move leaves valid sound (the mix is track
  // 1) and generic labels, so the rename itself still succeeds.
  const std::string old_sidecar = file + kAudioLayoutSuffix;
  if (audio_sidecar_is_ours(file) &&
      !fs::move_file(old_sidecar, target + kAudioLayoutSuffix, fs::Move::keep)) {
    BX_LOG_WARN("the audio track labels did not follow the rename: %s", old_sidecar.c_str());
  }
  result_path = target;
  return true;
}

void library_storage_usage(int64_t& clips_bytes, int64_t& screenshots_bytes, int& clip_count, int& screenshot_count) {
  clips_bytes = 0;
  screenshots_bytes = 0;
  auto clips = list_clips();
  auto shots = list_screenshots();
  clip_count = static_cast<int>(clips.size());
  screenshot_count = static_cast<int>(shots.size());
  for (const auto& item : clips) clips_bytes += item.size;
  for (const auto& item : shots) screenshots_bytes += item.size;
}

int64_t volume_free_bytes(const std::string& path) { return fs::free_bytes(path); }

}  // namespace bx


