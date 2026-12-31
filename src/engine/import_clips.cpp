#include "import_clips.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <thread>

#include "child_process.h"
#include "clip_check.h"
#include "library.h"
#include "library_layout.h"
#include "../shared/files.h"
#include "../shared/log.h"

namespace bx {

namespace {

constexpr int kDepth = 4;          // folders below an app's own that are read
constexpr size_t kMaxFiles = 50000;
constexpr const char* kNoGame = "Imported";  // the library folder for videos that name neither a game nor an app
constexpr size_t kProblems = 100;  // named one by one; the count is of all of them
constexpr const char* kTemporary = ".import.part";  // ".part" keeps the library from listing it

std::string lower(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

std::string trimmed(const std::string& text) {
  const size_t first = text.find_first_not_of(" \t\r\n");
  return first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

std::string read_text(const std::string& path) {
  fs::Info info;
  if (!fs::info(path, info) || info.dir || info.size > 16 * 1024 * 1024) return {};
  std::ifstream in(std::filesystem::path(reinterpret_cast<const char8_t*>(path.c_str())), std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
  return text;
}

std::string folder_key(const std::string& path) {
  std::string key = fs::path_key(fs::full_path(path));
  while (key.size() > 1 && key.back() == fs::kSep) key.pop_back();
  return key;
}

bool same_or_inside(const std::string& key, const std::string& root_key) {
  return !root_key.empty() && key.compare(0, root_key.size(), root_key) == 0 &&
         (key.size() == root_key.size() || key[root_key.size()] == fs::kSep);
}

void add_folder(std::vector<std::string>& folders, const std::string& path) {
  if (path.empty() || !fs::is_dir(path)) return;
  std::string native = native_path(path);
  while (native.size() > 3 && native.back() == fs::kSep) native.pop_back();
  for (const std::string& known : folders) {
    if (folder_key(known) == folder_key(native)) return;
  }
  folders.push_back(native);
}

std::string extension_of(const std::string& name) {
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? std::string() : lower(name.substr(dot));
}

std::string base_name(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// Words recorders use for their own folders and files, which name no game.
bool shelf_name(const std::string& name) {
  static const std::set<std::string> shelves = {
      "clips", "exported clips", "shared clips", "saved clips", "my clips", "captures", "recordings", "videos", "replays", "replay buffers",
      "buffers", "full sessions", "sessions", "edits", "edited", "exports", "highlights", "screen recordings", "uploads", "compressed",
      "timeline", "received", "screenshots", "clip", "capture", "recording", "video", "replay", "replay buffer", "session", "highlight",
      "screen recording", "screen", "display", "monitor", "window", "auto game capture", "game capture", "display capture", "window capture",
      "manual recording", "manual recordings", "untitled", "record", "obs", "output", "camera", "webcam", "vid", "img", "mov", "mvi", "pxl",
      "dji", "gopro", "bandicam", "vlc record", "whatsapp video", "medal", "medaltv", "segra", "rewind", "buffrx", "hasteclip"};
  const std::string key = lower(name);
  // "Display 1 (Primary)", "Monitor 2".
  const bool numbered = (key.rfind("display ", 0) == 0 || key.rfind("monitor ", 0) == 0) && key.size() > 8 && std::isdigit(static_cast<unsigned char>(key[8]));
  return numbered || shelves.count(key) != 0;
}

bool digit(const std::string& text, size_t at) { return at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])); }

// The first date in `text`: 2025-03-10, 2025.3.10, 20250310, 12_14_2017. False when there is none.
bool find_date(const std::string& text, size_t& from, size_t& to) {
  for (size_t at = 0; at < text.size(); ++at) {
    if (!digit(text, at) || (at > 0 && digit(text, at - 1))) continue;
    int number[3] = {}, length[3] = {};
    size_t end = at;
    for (int part = 0; part < 3; ++part) {
      if (part > 0) {
        if (end >= text.size() || std::string("-._").find(text[end]) == std::string::npos) break;
        ++end;
      }
      while (digit(text, end) && length[part] < 9) number[part] = number[part] * 10 + (text[end++] - '0'), ++length[part];
      if (length[part] == 0) break;
    }
    const auto day = [&](int month, int date) { return number[month] >= 1 && number[month] <= 12 && number[date] >= 1 && number[date] <= 31; };
    const auto year = [](int value) { return value >= 2000 && value < 2100; };
    const bool first = length[0] == 4 && year(number[0]) && length[1] <= 2 && length[2] <= 2 && (day(1, 2) || day(2, 1));
    const bool last = length[2] == 4 && year(number[2]) && length[0] <= 2 && length[1] <= 2 && (day(0, 1) || day(1, 0));
    const bool whole = length[0] == 8 && year(number[0] / 10000) && number[0] / 100 % 100 >= 1 && number[0] / 100 % 100 <= 12 &&
                       number[0] % 100 >= 1 && number[0] % 100 <= 31;
    if (!first && !last && !whole) continue;
    from = at;
    to = whole ? at + 8 : end;
    return true;
  }
  return false;
}

// "2025-03-10 03-49-05", "2025-03", "2025": a folder per day names no game. A game called "1942" is not a year this can be.
bool only_a_date(const std::string& name) {
  int digits = 0;
  for (char c : name) {
    if (std::isdigit(static_cast<unsigned char>(c))) ++digits;
    else if (std::string("-._ ").find(c) == std::string::npos) return false;
  }
  return digits >= 4 && name.rfind("20", 0) == 0 && (digits > 4 || name < "2040");
}

// "[cs2.exe] Counter-Strike 2" is Counter-Strike 2.
std::string without_program(const std::string& name) {
  const size_t end = name.find(']');
  if (name.empty() || name[0] != '[' || end == std::string::npos || end < 5 || lower(name.substr(end - 4, 4)) != ".exe") return name;
  const std::string rest = trimmed(name.substr(end + 1));
  return rest.empty() ? name : rest;
}

// The game a folder names, or "".
std::string folder_title(const std::string& name) {
  if (shelf_name(name) || only_a_date(name)) return {};
  size_t from = 0, to = 0;
  const std::string plain = without_program(name);
  if (shelf_name(plain)) return {};
  if (find_date(plain, from, to)) {
    const std::string title = import_title(plain);  // Outplayed keeps a folder per match: "VALORANT_09-08-2021_21-57-55"
    if (!title.empty() || from == 0) return title;
  }
  return plain;
}

// A piece of BuffrX's own Timeline, which is not a video of its own.
bool timeline_footage(const std::string& directory) {
  const size_t slash = directory.find_last_of("\\/");
  return slash != std::string::npos && lower(directory.substr(slash + 1)) == "media" &&
         fs::exists(directory.substr(0, slash) + fs::kSep + "index.json");
}

bool working_folder(const std::string& name) {
  static const std::set<std::string> folders = {"thumbs", "thumbnails", "cache", "temp", "tmp", "$recycle.bin", "system volume information"};
  return name.empty() || name[0] == '.' || folders.count(lower(name)) != 0;
}

bool drive_root(const std::string& path) {
  const std::string key = folder_key(path);
#ifdef _WIN32
  return key.size() <= 2;  // "c:", its separator already gone
#else
  return key == "/";
#endif
}

std::string gigabytes(int64_t bytes) { return std::to_string((bytes + (1ll << 30) - 1) >> 30) + " GB"; }

}  // namespace

const std::vector<ImportApp>& import_apps() {
  static const std::vector<ImportApp> apps = {
#ifdef _WIN32
      {"nvidia", "NVIDIA App", true},
      {"amd", "AMD Adrenalin", true},
      {"obs", "OBS Studio", true},
      {"medal", "Medal", true},
      {"steelseries", "SteelSeries Moments", true},
      {"outplayed", "Outplayed", true},
      {"xbox", "Xbox Game Bar", true},
      {"revidi", "Revidi", true},
      {"streamlabs", "Streamlabs Desktop", false},
      {"snipping", "Snipping Tool", false},
      {"rewind", "Rewind", false},
      {"hasteclip", "HasteClip", false},
      {"segra", "Segra", false},
#else
      {"obs", "OBS Studio", true},
#endif
  };
  return apps;
}

std::string ini_value(const std::string& text, const std::string& section, const std::string& key) {
  bool here = false;
  for (size_t at = 0; at < text.size();) {
    size_t end = text.find('\n', at);
    if (end == std::string::npos) end = text.size();
    const std::string line = trimmed(text.substr(at, end - at));
    at = end + 1;
    if (!line.empty() && line.front() == '[') {
      here = lower(line) == "[" + lower(section) + "]";
      continue;
    }
    const size_t equals = line.find('=');
    if (!here || equals == std::string::npos || lower(trimmed(line.substr(0, equals))) != lower(key)) continue;
    const std::string raw = trimmed(line.substr(equals + 1));
    std::string value;
    for (size_t i = 0; i < raw.size(); ++i) {
      // OBS doubles every backslash. A network path begins with two of them, written as four.
      if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') ++i;
      value.push_back(raw[i]);
    }
    return value;
  }
  return {};
}

std::vector<std::string> obs_profile_folders(const std::string& ini) {
  std::vector<std::string> folders;
  for (const auto& [section, key] : {std::pair{"SimpleOutput", "FilePath"}, {"AdvOut", "RecFilePath"}, {"AdvOut", "FFFilePath"}}) {
    const std::string folder = ini_value(ini, section, key);
    if (!folder.empty() && std::find(folders.begin(), folders.end(), folder) == folders.end()) folders.push_back(folder);
  }
  return folders;
}

std::vector<std::string> import_app_folders(const std::string& app, const ImportPlaces& places, const std::string& chosen) {
  std::vector<std::string> folders;
  add_folder(folders, chosen);
  if (!folders.empty()) return folders;
  const auto in_videos = [&](const char* name) {
    if (!places.videos.empty()) add_folder(folders, places.videos + fs::kSep + name);
  };
  if (app == "nvidia") {
    add_folder(folders, places.nvidia);
    if (folders.empty()) in_videos("NVIDIA");
  } else if (app == "amd") {
    add_folder(folders, places.amd);
    if (folders.empty()) in_videos("Radeon ReLive");
  } else if (app == "obs") {
    // Every profile, not only the one in use: old videos are where an old profile put them.
    bool installed = false;
    for (const std::string& config : places.obs_configs) {
      if (!fs::is_dir(config)) continue;
      installed = true;
      std::vector<std::string> bases = {config};
      const std::string moved = ini_value(read_text(config + fs::kSep + "global.ini"), "Locations", "Profiles");
      if (!moved.empty()) bases.push_back(native_path(moved) + fs::kSep + "obs-studio");
      for (const std::string& base : bases) {
        const std::string profiles = base + fs::kSep + "basic" + fs::kSep + "profiles";
        std::vector<fs::Entry> entries;
        fs::list(profiles, entries);
        for (const fs::Entry& entry : entries) {
          if (!entry.dir) continue;
          for (const std::string& folder : obs_profile_folders(read_text(profiles + fs::kSep + entry.name + fs::kSep + "basic.ini"))) {
            add_folder(folders, folder);
          }
        }
      }
    }
    if (installed && folders.empty()) add_folder(folders, places.videos);  // a profile that was never changed names no folder
  } else if (app == "streamlabs") {
    if (!places.streamlabs_config.empty()) {
      for (const std::string& folder : obs_profile_folders(read_text(places.streamlabs_config + fs::kSep + "basic.ini"))) add_folder(folders, folder);
    }
  } else if (app == "medal") {
    if (!places.medal_config.empty()) {
      Json settings;
      std::string error;
      if (Json::parse(read_text(places.medal_config + fs::kSep + "store" + fs::kSep + "settings.json"), settings, error)) {
        add_folder(folders, settings["recorder"]["clipFolder"].as_string());
      }
    }
    if (folders.empty() && !places.system_drive.empty()) add_folder(folders, places.system_drive + fs::kSep + "Medal");
    if (folders.empty()) in_videos("Medal");
  } else if (app == "xbox") {
    add_folder(folders, places.captures);
    if (folders.empty()) in_videos("Captures");
  } else if (app == "steelseries") {
    in_videos("SteelSeries Moments");
  } else if (app == "outplayed") {
    if (!places.videos.empty()) add_folder(folders, places.videos + fs::kSep + "Overwolf" + fs::kSep + "Outplayed");
  } else if (app == "revidi") {
    in_videos("Revidi");
  } else if (app == "snipping") {
    in_videos("Screen Recordings");
  } else if (app == "rewind") {
    in_videos("Rewind");
  } else if (app == "hasteclip") {
    in_videos("HasteClip");
  } else if (app == "segra") {
    in_videos("Segra");
  }
  if (!folders.empty()) return folders;
  // Not where it was told to be or where it starts out: the names it uses, at the top of each disk and in a Videos folder there.
  static const std::map<std::string, std::vector<const char*>> usual = {
      {"nvidia", {"Videos/NVIDIA", "ShadowPlay", "Videos/ShadowPlay"}},
      {"amd", {"Radeon ReLive", "Videos/Radeon ReLive"}},
      {"medal", {"Medal", "Videos/Medal"}},
      {"steelseries", {"SteelSeries Moments", "Videos/SteelSeries Moments"}},
      {"outplayed", {"Overwolf/Outplayed", "Outplayed", "Videos/Overwolf/Outplayed", "Videos/Outplayed"}},
      {"revidi", {"Revidi", "Videos/Revidi"}},
      {"hasteclip", {"HasteClip", "Videos/HasteClip"}},
      {"segra", {"Segra", "Videos/Segra"}}};
  const auto names = usual.find(app);
  if (names == usual.end()) return folders;
  for (const std::string& drive : places.drives) {
    for (const char* name : names->second) add_folder(folders, drive + fs::kSep + name);
  }
  return folders;
}

ImportKind import_kind(const std::string& name) {
  const std::string extension = extension_of(name);
  for (const char* video : {".mp4", ".mkv", ".mov", ".webm", ".avi", ".m4v"}) {
    if (extension == video) return ImportKind::video;
  }
  for (const char* video : {".flv", ".ts", ".m2ts", ".mts"}) {
    if (extension == video) return ImportKind::convert;
  }
  return ImportKind::none;
}

std::string import_title(const std::string& stem) {
  const std::string text = without_program(stem);
  size_t from = 0, to = 0;
  if (!find_date(text, from, to)) return {};
  // A date alone is a person's own name for a file ("Holiday 2024-05-01"). A recorder writes the time too.
  size_t time = to;
  while (time < text.size() && time < to + 3 && std::string(" -_.,T").find(text[time]) != std::string::npos) ++time;
  size_t end = time;
  while (digit(text, end)) ++end;
  const bool timed = end - time >= 4 || (end > time && digit(text, end + 1));
  if (!timed) return {};
  std::string title = text.substr(0, from);
  // SteelSeries writes the game as one word, its spaces as dashes: "Marvel-Rivals__2026-12-21__18-14-20".
  const bool slug = title.size() > 2 && title.compare(title.size() - 2, 2, "__") == 0;
  for (char& c : title) {
    if (c == '_' || (slug && c == '-')) c = ' ';
  }
  while (true) {
    const size_t last = title.find_last_not_of(" -.([");
    title = last == std::string::npos ? std::string() : trimmed(title.substr(0, last + 1));
    // "Overwatch replay" is Overwatch.
    const size_t word = title.find_last_of(' ');
    if (word == std::string::npos) break;
    const std::string tail = lower(title.substr(word + 1));
    if (tail != "replay" && tail != "clip" && tail != "recording" && tail != "highlight") break;
    if (shelf_name(title)) break;
    title.resize(word);
  }
  int letters = 0;
  for (unsigned char c : title) letters += std::isalpha(c) || c >= 0x80;
  return letters < 2 || shelf_name(title) ? std::string() : title;
}

std::string import_game_key(const std::string& name) {
  std::string key;
  for (size_t i = 0; i < name.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    if (name.compare(i, 3, "\xE2\x84\xA2") == 0) i += 2;                                            // the trade mark sign
    else if (name.compare(i, 2, "\xC2\xAE") == 0 || name.compare(i, 2, "\xC2\xA9") == 0) i += 1;  // registered, copyright
    else if (c >= 0x80 || std::isalnum(c)) key.push_back(static_cast<char>(std::tolower(c)));
  }
  return key.empty() ? lower(name) : key;
}

std::string import_group(const std::string& root, const std::string& directory, const std::string& name, const std::string& app) {
  const std::string root_key = folder_key(root);
  std::string at = directory;
  while (folder_key(at).size() > root_key.size()) {
    const std::string title = folder_title(base_name(at));
    if (!title.empty()) return media_folder_name(title);
    const size_t slash = at.find_last_of("\\/");
    if (slash == std::string::npos) break;
    at.resize(slash);
  }
  const std::string title = import_title(name.substr(0, name.find_last_of('.')));
  return media_folder_name(title.empty() ? app : title);
}

std::string import_file_name(const std::string& name, const std::string& app) {
  const size_t dot = name.find_last_of('.');
  std::string stem = name.substr(0, dot);
  std::string extension = extension_of(name);
  if (import_kind(name) == ImportKind::convert || extension == ".m4v") extension = ".mp4";
  // The library takes a dot before one of these words for a file still being written.
  for (size_t i = 0; i < stem.size(); ++i) {
    const std::string rest = lower(stem.substr(i, 5));
    if (stem[i] == '.' && (rest == ".part" || rest == ".trim")) stem[i] = '_';
  }
  if (recording_file_name(stem)) stem = app + " " + stem;
  return stem + extension;
}

std::vector<ImportFile> import_scan(const std::string& root, const std::string& app, bool flat, const std::vector<std::string>& skip,
                                    const std::atomic<bool>& cancel) {
  std::vector<ImportFile> files;
  std::set<std::string> skipped;
  for (const std::string& folder : skip) {
    if (!folder.empty()) skipped.insert(folder_key(folder));
  }
  const std::string root_key = folder_key(root);
  for (const std::string& key : skipped) {
    if (key != root_key && same_or_inside(root_key, key)) return files;  // inside a folder that is not this app's to give
  }
  const std::function<void(const std::string&, int)> read = [&](const std::string& directory, int depth) {
    if (cancel || files.size() >= kMaxFiles || skipped.count(folder_key(directory)) || timeline_footage(directory)) return;
    std::vector<fs::Entry> entries;
    fs::list(directory, entries);
    for (const fs::Entry& entry : entries) {
      if (entry.hidden) continue;
      if (entry.dir) {
        if (!flat && !entry.link && depth < kDepth && !working_folder(entry.name)) read(directory + fs::kSep + entry.name, depth + 1);
        continue;
      }
      if (entry.name[0] == '.' || entry.size <= 0 || import_kind(entry.name) == ImportKind::none) continue;
      if (files.size() >= kMaxFiles) return;
      files.push_back({directory + fs::kSep + entry.name, import_group(root, directory, entry.name, app), entry.size, entry.modified_ms});
    }
  };
  read(root, 0);
  return files;
}

void ImportLibrary::add(const ImportFile& file) {
  const std::string name = base_name(file.path);
  sizes_.emplace(file.size, file.modified_ms / 1000);
  names_.emplace(lower(name.substr(0, name.find_last_of('.'))), file.modified_ms / 1000);
}

bool ImportLibrary::has(const ImportFile& file, const std::string& name) const {
  const std::string stem = lower(name.substr(0, name.find_last_of('.')));
  // Only a converted file (FLV/TS) can have another size under the same name: a different video that merely shares a
  // name and a second with a library clip is still a new clip.
  const bool converted = import_kind(file.path) == ImportKind::convert;
  // Two seconds either way: that is how finely a USB drive keeps a time.
  for (int64_t second = file.modified_ms / 1000 - 2; second <= file.modified_ms / 1000 + 2; ++second) {
    if (sizes_.count({file.size, second}) || (converted && names_.count({stem, second}))) return true;
  }
  return false;
}

std::string import_target(const std::string& directory, const std::string& name, int64_t size, int64_t modified_ms,
                          bool converted) {
  const size_t dot = name.find_last_of('.');
  const std::string stem = name.substr(0, dot), extension = dot == std::string::npos ? std::string() : name.substr(dot);
  for (int copy = 0;; ++copy) {
    const std::string target = directory + fs::kSep + stem + (copy ? " (" + std::to_string(copy) + ")" : "") + extension;
    fs::Info there;
    if (!fs::info(target, there)) return target;
    // A converted file has another size, but keeps the original's time.
    if (!there.dir && (there.size == size || (converted && there.modified_ms / 2000 == modified_ms / 2000))) return {};
  }
}

ImportService::ImportService(std::string data_root, std::string engine_exe)
    : data_root_(std::move(data_root)), engine_exe_(std::move(engine_exe)) {}

void ImportService::launch(std::function<void()> work) {  // under mutex_
  ++running_;
  // The thread holds the service: a shutdown that stops waiting must not leave it writing into freed memory.
  std::thread([self = shared_from_this(), work = std::move(work)] {
    work();
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (--self->running_ == 0) self->idle_.notify_all();
  }).detach();
}

bool ImportService::scan(std::string& error) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || phase_ == "importing") {
      error = stopped_ ? "BuffrX is closing" : "an import is running";
      return false;
    }
    if (phase_ == "scanning") return true;
    phase_ = "scanning";
    ++scan_;
    error_.clear();
    cancel_ = false;
    launch([this] { run_scan(); });
  }
  publish();
  return true;
}

bool ImportService::choose(const std::string& app, const std::string& folder, std::string& error) {
  if (!fs::is_dir(folder)) {
    error = "that folder is not there";
    return false;
  }
  const auto& apps = import_apps();
  const bool known = std::any_of(apps.begin(), apps.end(), [&](const ImportApp& entry) { return app == entry.id; });
  if (!known && app != "folder") {
    error = "no such app";
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (phase_ == "importing" || phase_ == "scanning") {
      error = "wait until this finishes";
      return false;
    }
    if (known) {
      const std::string path = data_root_ + fs::kSep + "import.json";
      Json saved;
      std::string ignored;
      if (!Json::parse(read_text(path), saved, ignored) || !saved.is_object()) saved = Json::object();
      saved.set(app, Json(folder));
      if (!write_file_atomic(path, saved.dump())) BX_LOG_WARN("the folder chosen for %s was not remembered", app.c_str());
    } else {
      add_folder(extra_folders_, folder);
    }
  }
  return scan(error);
}

void ImportService::run_scan() {
  const Settings where = settings ? settings() : Settings{};
  const ImportPlaces places = import_places();
  Json saved;
  std::string ignored;
  if (!Json::parse(read_text(data_root_ + fs::kSep + "import.json"), saved, ignored)) saved = Json::object();
  std::vector<std::string> extra;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    extra = extra_folders_;
  }
  std::vector<Found> found;
  for (const ImportApp& app : import_apps()) {
    Found entry;
    entry.id = app.id;
    entry.name = entry.shelf = app.name;
    const std::string chosen = saved[app.id].as_string();
    entry.folders = import_app_folders(app.id, places, chosen);
    entry.chosen = !chosen.empty() && !entry.folders.empty() && folder_key(entry.folders[0]) == folder_key(chosen);
    if (app.always || !entry.folders.empty()) found.push_back(std::move(entry));
  }
  for (size_t i = 0; i < extra.size(); ++i) {
    Found entry;
    entry.id = "folder" + std::to_string(i);
    entry.name = entry.shelf = base_name(extra[i]).empty() ? extra[i] : base_name(extra[i]);
    if (shelf_name(entry.name) || only_a_date(entry.name)) entry.shelf = kNoGame;
    entry.folders = {extra[i]};
    entry.chosen = true;
    found.push_back(std::move(entry));
  }
  // Two apps can save to one folder (OBS set to the Game Bar's). It is one row then, named after both.
  for (size_t i = 1; i < found.size();) {
    Found* first = nullptr;
    const size_t had = found[i].folders.size();
    for (size_t j = 0; j < i; ++j) {
      std::erase_if(found[i].folders, [&](const std::string& folder) {
        const bool same = std::any_of(found[j].folders.begin(), found[j].folders.end(),
                                      [&](const std::string& theirs) { return folder_key(theirs) == folder_key(folder); });
        if (same && !first) first = &found[j];
        return same;
      });
    }
    if (had == 0 || !found[i].folders.empty() || !first) {
      ++i;
      continue;
    }
    if (found[i].id.rfind("folder", 0) == 0) first->chosen = true;  // the person asked for it: it is listed, empty or not
    else first->also.push_back(found[i].name);
    found.erase(found.begin() + static_cast<std::ptrdiff_t>(i));
  }
  // Last, what no app claims: the folders of apps this list does not know.
  if (!places.videos.empty() && fs::is_dir(places.videos)) {
    Found entry;
    entry.id = "videos";
    entry.name = "Other videos";
    entry.shelf = kNoGame;
    entry.folders = {places.videos};
    found.push_back(std::move(entry));
  }
  // What a cancelled copy or a power cut left behind.
  std::vector<fs::Entry> entries;
  if (!where.clips_dir.empty()) fs::list(where.clips_dir, entries);
  for (const fs::Entry& entry : entries) {
    if (!entry.dir || entry.link) continue;
    std::vector<fs::Entry> inside;
    fs::list(where.clips_dir + fs::kSep + entry.name, inside);
    for (const fs::Entry& file : inside) {
      if (!file.dir && file.name.find(kTemporary) != std::string::npos) fs::remove_file(where.clips_dir + fs::kSep + entry.name + fs::kSep + file.name);
    }
  }
  // What the library has already, wherever it was filed and whatever it is called now.
  ImportLibrary library;
  std::map<std::string, std::string> games;  // a game's key and the folder it has
  const auto game_folder = [&](const std::string& name) { return games.emplace(import_game_key(name), name).first->second; };
  for (const fs::Entry& entry : entries) {
    if (entry.dir && !shelf_name(entry.name)) game_folder(entry.name);
  }
  for (const std::string& folder : where.own_folders) {
    for (const ImportFile& file : import_scan(folder, "", false, {}, cancel_)) library.add(file);
  }
  std::set<std::string> seen;  // one file is offered once, however many apps name its folder
  for (Found& entry : found) {
    std::map<std::string, size_t> groups;
    for (const std::string& folder : entry.folders) {
      std::vector<std::string> skip = where.own_folders;
      for (const Found& other : found) {
        if (&other == &entry) continue;
        for (const std::string& theirs : other.folders) {
          // Only a folder below this one is somebody else's; the one above it may be shared by everybody.
          if (folder_key(theirs) != folder_key(folder) && same_or_inside(folder_key(theirs), folder_key(folder))) skip.push_back(theirs);
        }
      }
      const bool flat = !entry.chosen && entry.id != "videos" && (folder_key(folder) == folder_key(places.videos) || drive_root(folder));
      const bool linked = fs::can_link(folder, where.clips_dir);
      for (ImportFile& file : import_scan(folder, entry.shelf, flat, skip, cancel_)) {
        if (!seen.insert(fs::path_key(file.path)).second) continue;
        file.group = game_folder(file.group);
        const std::string name = import_file_name(base_name(file.path), entry.shelf);
        const auto [at, added] = groups.emplace(lower(file.group), entry.groups.size());
        if (added) entry.groups.push_back({entry.id + "/" + file.group, file.group, {}});
        Group& group = entry.groups[at->second];
        if (library.has(file, name) ||
            import_target(where.clips_dir + fs::kSep + file.group, name, file.size, file.modified_ms,
                          import_kind(file.path) == ImportKind::convert).empty()) {
          ++group.already;
        } else {
          if (!linked || import_kind(file.path) == ImportKind::convert) group.space += file.size;
          group.files.push_back(std::move(file));
        }
      }
    }
    std::sort(entry.groups.begin(), entry.groups.end(), [](const Group& a, const Group& b) { return a.files.size() > b.files.size(); });
  }
  // Nobody chose that row: it is there only when it has something.
  std::erase_if(found, [](const Found& entry) {
    return entry.id == "videos" && std::none_of(entry.groups.begin(), entry.groups.end(), [](const Group& group) { return !group.files.empty(); });
  });
  // A folder the person just chose first, then the apps with something to import, then the rest.
  const auto rank = [&](const Found& entry) {
    if (entry.id.rfind("folder", 0) == 0) return 0;
    if (entry.id == "videos") return 2;
    if (std::any_of(entry.groups.begin(), entry.groups.end(), [](const Group& group) { return !group.files.empty(); })) return 1;
    return entry.folders.empty() ? 4 : 3;
  };
  std::stable_sort(found.begin(), found.end(), [&](const Found& a, const Found& b) { return rank(a) < rank(b); });
  const int64_t free = fs::free_bytes(where.clips_dir);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    room_ = free > 0 ? std::max<int64_t>(0, free - static_cast<int64_t>(where.min_free_gb) * (1ll << 30)) : -1;
    found_ = std::move(found);
    phase_ = "ready";
  }
  publish();
}

bool ImportService::start(const Json& wanted, std::string& error) {
  std::set<std::string> groups;
  for (const Json& key : wanted["groups"].items()) groups.insert(key.as_string());
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool retry = wanted["retry"].as_bool();
    if (stopped_ || phase_ != (retry ? "done" : "ready")) {
      error = "look for videos first";
      return false;
    }
    if (!retry && wanted["scan"].as_int(-1) != scan_) {
      error = "the list has changed since, look again";
      return false;
    }
    Work files;
    if (retry) files = std::move(left_);
    else {
      for (const Found& app : found_) {
        for (const Group& group : app.groups) {
          if (!groups.count(group.key)) continue;
          for (const ImportFile& file : group.files) files.emplace_back(app.shelf, file);
        }
      }
    }
    if (files.empty()) {
      error = "there is nothing new to import";
      return false;
    }
    phase_ = "importing";
    error_.clear();
    counts_.clear();
    games_.clear();
    problems_.clear();
    left_.clear();
    total_ = static_cast<int>(files.size());
    total_bytes_ = done_bytes_ = 0;
    for (const auto& [app, file] : files) total_bytes_ += file.size;
    position_ = 0;
    cancel_ = false;
    launch([this, files = std::move(files)]() mutable { run_import(std::move(files)); });
  }
  publish();
  return true;
}

void ImportService::run_import(Work files) {
  const Settings where = settings ? settings() : Settings{};
  auto told = std::chrono::steady_clock::now();
  for (size_t i = 0; i < files.size(); ++i) {
    const auto& [app, file] = files[i];
    {
      std::lock_guard<std::mutex> lock(mutex_);
      current_ = base_name(file.path);
      current_bytes_ = file.size;
      file_progress_ = 0.0;
    }
    std::string why;
    const Done done = cancel_ ? Done::cancelled : bring(file, app, where, why);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (done == Done::cancelled || done == Done::full) left_.insert(left_.end(), files.begin() + static_cast<std::ptrdiff_t>(i), files.end());
      if (done == Done::cancelled) break;
      ++counts_[done];
      ++position_;
      done_bytes_ += file.size;
      current_bytes_ = 0;
      if (done == Done::linked || done == Done::copied || done == Done::converted) ++games_[file.group];
      if (done == Done::full) {
        error_ = "The clips drive is full.";
        if (where.min_free_gb > 0) error_ += " " + std::to_string(where.min_free_gb) + " GB stays free.";
        break;
      }
      if (done == Done::failed || done == Done::busy) {
        problems_.emplace_back(current_, why);
        left_.push_back(files[i]);
      }
    }
    if (done == Done::failed) BX_LOG_WARN("import: %s could not be brought in: %s", file.path.c_str(), why.c_str());
    if (std::chrono::steady_clock::now() - told > std::chrono::milliseconds(250)) {
      publish();
      told = std::chrono::steady_clock::now();
    }
  }
  int added = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    phase_ = "done";
    current_.clear();
    current_bytes_ = 0;
    added = counts_[Done::linked] + counts_[Done::copied] + counts_[Done::converted];
    BX_LOG_INFO("import: %d of %d videos (%d linked, %d copied, %d converted, %d already here, %d in use, %d failed)", added, total_,
                counts_[Done::linked], counts_[Done::copied], counts_[Done::converted], counts_[Done::already], counts_[Done::busy],
                counts_[Done::failed]);
  }
  publish();
  if (added > 0 && emit) emit("library.changed", Json::object());
}

ImportService::Done ImportService::bring(const ImportFile& file, const std::string& app, const Settings& where, std::string& why) {
  if (!fs::exists(file.path)) {
    why = "It is not there any more.";
    return Done::failed;
  }
  if (!fs::writer_closed(file.path)) {
    why = "Another app has it open.";
    return Done::busy;
  }
  // A recording that a crash cut off has no list of its frames. Nothing plays it, so it does not become a clip.
  const std::string extension = extension_of(file.path);
  if (extension == ".mp4" || extension == ".mov" || extension == ".m4v") {
    const ClipCheck check = check_clip_file(file.path);
    if (!check.ok && !check.has_video_track && check.reason == "no video track in the MP4 file") {
      why = "It is damaged or was never finished.";
      return Done::failed;
    }
  }
  const std::string directory = where.clips_dir + fs::kSep + file.group;
  if (!fs::make_dirs(directory)) {
    why = "The clips folder cannot be written to.";
    return Done::failed;
  }
  const bool converts = import_kind(file.path) == ImportKind::convert;
  const std::string target =
      import_target(directory, import_file_name(base_name(file.path), app), file.size, file.modified_ms, converts);
  if (target.empty()) return Done::already;
  if (!converts && fs::link_file(file.path, target)) return Done::linked;

  const int64_t space = fs::free_bytes(directory);
  if (space > 0 && space - file.size < static_cast<int64_t>(where.min_free_gb) * (1ll << 30)) {
    BX_LOG_WARN("import: %s needs %s and only %s is free", file.path.c_str(), gigabytes(file.size).c_str(), gigabytes(space).c_str());
    return Done::full;
  }
  const std::string temporary = target + kTemporary + (converts ? ".mp4" : "");
  const bool made = converts ? convert(file.path, temporary) : copy(file.path, temporary);
  if (made) {
    // The original's time, or an old video would be the newest clip in the library.
    fs::set_modified(temporary, file.modified_ms);
    if (retry_while_shared([&] { return fs::move_file(temporary, target, fs::Move::keep); })) return converts ? Done::converted : Done::copied;
  }
  fs::remove_file(temporary);
  why = converts ? "It is damaged or was never finished." : made ? "The clips folder cannot be written to." : "It could not be read to the end.";
  return cancel_ ? Done::cancelled : Done::failed;
}

bool ImportService::copy(const std::string& from, const std::string& to) {
  const fs::SharedReader reader(from);
  const int64_t size = reader.ok() ? reader.size() : 0;
  FILE* out = size > 0 ? std::fopen(to.c_str(), "wb") : nullptr;
  if (!out) return false;
  std::vector<char> buffer(4 * 1024 * 1024);
  int64_t copied = 0;
  bool ok = true;
  auto told = std::chrono::steady_clock::now();
  while (ok && copied < size && !cancel_) {
    const int64_t read = reader.read(buffer.data(), buffer.size());
    ok = read > 0 && std::fwrite(buffer.data(), 1, static_cast<size_t>(read), out) == static_cast<size_t>(read);
    copied += std::max<int64_t>(read, 0);
    if (std::chrono::steady_clock::now() - told > std::chrono::milliseconds(250)) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        file_progress_ = static_cast<double>(copied) / static_cast<double>(size);
      }
      publish();
      told = std::chrono::steady_clock::now();
    }
  }
  // On the disk before it gets its name: a power cut must not leave zeros that pass for an imported video.
  ok = file_flush_to_disk(out) && ok;
  return std::fclose(out) == 0 && ok && copied == size;
}

bool ImportService::convert(const std::string& from, const std::string& to) {
  const std::string job = data_root_ + fs::kSep + "import-job.json";
  Json spec = Json::object();
  spec.set("input", Json(forward_slashes(from)));
  spec.set("output", Json(forward_slashes(to)));
  if (!write_file_atomic(job, spec.dump())) return false;
  const std::unique_ptr<PipedChild> process = PipedChild::start({engine_exe_, "--media-export", job}, true);
  std::string said;
  if (process) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      process_ = process.get();
      if (cancel_) process->end();
    }
    char buffer[512];
    while (const size_t read = process->read(buffer, sizeof(buffer))) said.append(buffer, read);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      process_ = nullptr;
    }
    process->finish(10000);
  }
  fs::remove_file(job);
  const bool ok = said.find("EXPORT_OK") != std::string::npos;
  if (!ok) {
    const size_t why = said.find("EXPORT_FAIL ");
    BX_LOG_WARN("import: %s was not converted: %s", from.c_str(), why == std::string::npos ? "the export stopped" : trimmed(said.substr(why + 12)).c_str());
    fs::remove_file(to + ".part");
    fs::remove_file(to + ".part.mp4");
    return false;
  }
  FILE* file = std::fopen(to.c_str(), "r+b");
  if (!file) return false;
  const bool flushed = file_flush_to_disk(file);
  return std::fclose(file) == 0 && flushed;
}

void ImportService::cancel() {
  std::lock_guard<std::mutex> lock(mutex_);
  cancel_ = true;
  if (process_) process_->end();
}

Json ImportService::state_locked() const {
  Json json = Json::object();
  json.set("state", Json(phase_));
  if (!error_.empty()) json.set("error", Json(error_));
  json.set("scan", Json(scan_));
  Json apps = Json::array();
  for (const Found& entry : found_) {
    Json app = Json::object();
    app.set("id", Json(entry.id));
    app.set("name", Json(entry.name));
    app.set("chosen", Json(entry.chosen));
    Json also = Json::array();
    for (const std::string& other : entry.also) also.push(Json(other));
    app.set("also", also);

    Json folders = Json::array();
    for (const std::string& folder : entry.folders) folders.push(Json(folder));
    app.set("folders", folders);
    Json groups = Json::array();
    for (const Group& group : entry.groups) {
      int64_t bytes = 0;
      for (const ImportFile& file : group.files) bytes += file.size;
      Json row = Json::object();
      row.set("key", Json(group.key));
      row.set("name", Json(group.name));
      row.set("videos", Json(static_cast<int>(group.files.size())));
      row.set("bytes", Json(bytes));
      row.set("space", Json(group.space));
      row.set("already", Json(group.already));
      groups.push(row);
    }
    app.set("groups", groups);
    apps.push(app);
  }
  json.set("apps", apps);
  json.set("total", Json(total_));
  json.set("done", Json(position_));
  json.set("total_bytes", Json(total_bytes_));
  json.set("done_bytes", Json(done_bytes_ + static_cast<int64_t>(file_progress_ * static_cast<double>(current_bytes_))));
  json.set("file", Json(current_));
  if (phase_ == "ready") json.set("room", Json(room_));
  json.set("file_progress", Json(file_progress_));
  const auto count = [&](Done done) {
    const auto found = counts_.find(done);
    return found == counts_.end() ? 0 : found->second;
  };
  json.set("added", Json(count(Done::linked) + count(Done::copied) + count(Done::converted)));
  json.set("already", Json(count(Done::already)));
  json.set("busy", Json(count(Done::busy)));
  json.set("failed", Json(count(Done::failed)));
  Json games = Json::array(), problems = Json::array();
  for (const auto& [name, videos] : games_) {
    Json row = Json::object();
    row.set("name", Json(name));
    row.set("videos", Json(videos));
    games.push(std::move(row));
  }
  for (size_t i = 0; i < problems_.size() && i < kProblems; ++i) {
    Json row = Json::object();
    row.set("name", Json(problems_[i].first));
    row.set("reason", Json(problems_[i].second));
    problems.push(std::move(row));
  }
  json.set("games", std::move(games));
  json.set("problems", std::move(problems));
  json.set("left", Json(static_cast<int64_t>(left_.size())));
  return json;
}

Json ImportService::state() {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_locked();
}

void ImportService::publish() {
  if (emit) emit("import.changed", state());
}

void ImportService::shutdown() {
  std::unique_lock<std::mutex> lock(mutex_);
  stopped_ = true;  // under the same lock as the cancel: a scan starting in between would clear it
  cancel_ = true;
  if (process_) process_->end();
  if (!idle_.wait_for(lock, std::chrono::seconds(10), [this] { return running_ == 0; })) BX_LOG_WARN("an import was still running at shutdown");
}

}  // namespace bx
