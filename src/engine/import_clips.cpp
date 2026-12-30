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
#include "library.h"
#include "library_layout.h"
#include "../shared/files.h"
#include "../shared/log.h"

namespace bx {

namespace {

constexpr int kDepth = 4;          // folders below an app's own that are read
constexpr size_t kMaxFiles = 50000;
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

// Folders the apps sort their own files into, which name no game.
bool shelf_name(const std::string& name) {
  static const std::set<std::string> shelves = {"clips", "exported clips", "shared clips", "captures", "recordings", "videos",
                                                "replays", "replay buffers", "full sessions", "sessions", "edits", "edited", "exports",
                                                "highlights", "screen recordings", "uploads"};
  return shelves.count(lower(name)) != 0;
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

std::string import_group(const std::string& root, const std::string& directory, const std::string& app) {
  const std::string root_key = folder_key(root);
  std::string at = directory;
  while (folder_key(at).size() > root_key.size()) {
    const std::string name = base_name(at);
    if (!shelf_name(name)) return media_folder_name(name);
    const size_t slash = at.find_last_of("\\/");
    if (slash == std::string::npos) break;
    at.resize(slash);
  }
  return media_folder_name(app);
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
    if (cancel || files.size() >= kMaxFiles || skipped.count(folder_key(directory))) return;
    std::vector<fs::Entry> entries;
    fs::list(directory, entries);
    std::string group;
    for (const fs::Entry& entry : entries) {
      if (entry.hidden) continue;
      if (entry.dir) {
        if (!flat && !entry.link && depth < kDepth && !working_folder(entry.name)) read(directory + fs::kSep + entry.name, depth + 1);
        continue;
      }
      if (entry.name[0] == '.' || entry.size <= 0 || import_kind(entry.name) == ImportKind::none) continue;
      if (files.size() >= kMaxFiles) return;
      if (group.empty()) group = import_group(root, directory, app);
      files.push_back({directory + fs::kSep + entry.name, group, entry.size, entry.modified_ms});
    }
  };
  read(root, 0);
  return files;
}

std::string import_target(const std::string& directory, const std::string& name, int64_t size, int64_t modified_ms) {
  const size_t dot = name.find_last_of('.');
  const std::string stem = name.substr(0, dot), extension = dot == std::string::npos ? std::string() : name.substr(dot);
  for (int copy = 0;; ++copy) {
    const std::string target = directory + fs::kSep + stem + (copy ? " (" + std::to_string(copy) + ")" : "") + extension;
    fs::Info there;
    if (!fs::info(target, there)) return target;
    // A converted file has another size, but keeps the original's time.
    if (!there.dir && (there.size == size || there.modified_ms / 2000 == modified_ms / 2000)) return {};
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
    entry.name = app.name;
    const std::string chosen = saved[app.id].as_string();
    entry.folders = import_app_folders(app.id, places, chosen);
    entry.chosen = !chosen.empty() && !entry.folders.empty() && folder_key(entry.folders[0]) == folder_key(chosen);
    if (app.always || !entry.folders.empty()) found.push_back(std::move(entry));
  }
  for (const std::string& folder : extra) {
    Found entry;
    entry.id = "folder" + std::to_string(found.size());
    entry.name = base_name(folder).empty() ? folder : base_name(folder);
    entry.folders = {folder};
    entry.chosen = true;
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
      const bool flat = !entry.chosen && (folder_key(folder) == folder_key(places.videos) || drive_root(folder));
      entry.needs_space = entry.needs_space || !fs::can_link(folder, where.clips_dir);
      for (ImportFile& file : import_scan(folder, entry.name, flat, skip, cancel_)) {
        if (!seen.insert(fs::path_key(file.path)).second) continue;
        const auto [at, added] = groups.emplace(lower(file.group), entry.groups.size());
        if (added) entry.groups.push_back({entry.id + "/" + file.group, file.group, {}, 0});
        Group& group = entry.groups[at->second];
        if (import_target(where.clips_dir + fs::kSep + file.group, import_file_name(base_name(file.path), entry.name), file.size, file.modified_ms).empty()) {
          ++group.already;
        } else {
          group.files.push_back(std::move(file));
        }
      }
    }
    std::sort(entry.groups.begin(), entry.groups.end(), [](const Group& a, const Group& b) { return a.files.size() > b.files.size(); });
  }
  // A folder the person just chose first, then the apps with something to import, then the rest.
  const auto rank = [&](const Found& entry) {
    if (entry.id.rfind("folder", 0) == 0) return 0;
    if (std::any_of(entry.groups.begin(), entry.groups.end(), [](const Group& group) { return !group.files.empty(); })) return 1;
    return entry.folders.empty() ? 3 : 2;
  };
  std::stable_sort(found.begin(), found.end(), [&](const Found& a, const Found& b) { return rank(a) < rank(b); });
  {
    std::lock_guard<std::mutex> lock(mutex_);
    found_ = std::move(found);
    phase_ = "ready";
  }
  publish();
}

bool ImportService::start(const std::vector<std::string>& keys, std::string& error) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || phase_ != "ready") {
      error = "look for videos first";
      return false;
    }
    std::vector<std::pair<std::string, ImportFile>> files;
    for (const Found& app : found_) {
      for (const Group& group : app.groups) {
        if (std::find(keys.begin(), keys.end(), group.key) == keys.end()) continue;
        for (const ImportFile& file : group.files) files.emplace_back(app.name, file);
      }
    }
    if (files.empty()) {
      error = "there is nothing new to import";
      return false;
    }
    phase_ = "importing";
    error_.clear();
    counts_.clear();
    total_ = static_cast<int>(files.size());
    position_ = 0;
    cancel_ = false;
    launch([this, files = std::move(files)]() mutable { run_import(std::move(files)); });
  }
  publish();
  return true;
}

void ImportService::run_import(std::vector<std::pair<std::string, ImportFile>> files) {
  const Settings where = settings ? settings() : Settings{};
  auto told = std::chrono::steady_clock::now();
  for (const auto& [app, file] : files) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      current_ = base_name(file.path);
      file_progress_ = 0.0;
    }
    const Done done = cancel_ ? Done::cancelled : bring(file, app, where);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (done == Done::cancelled) break;
      ++counts_[done];
      ++position_;
      if (done == Done::full) {
        error_ = "The clips drive is full. " + std::to_string(where.min_free_gb) + " GB stays free.";
        break;
      }
    }
    if (done == Done::failed) BX_LOG_WARN("import: %s could not be brought in (%lu)", file.path.c_str(), fs::last_error());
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
    added = counts_[Done::linked] + counts_[Done::copied] + counts_[Done::converted];
    BX_LOG_INFO("import: %d of %d videos (%d linked, %d copied, %d converted, %d already here, %d in use, %d failed)", added, total_,
                counts_[Done::linked], counts_[Done::copied], counts_[Done::converted], counts_[Done::already], counts_[Done::busy],
                counts_[Done::failed]);
  }
  publish();
  if (added > 0 && emit) emit("library.changed", Json::object());
}

ImportService::Done ImportService::bring(const ImportFile& file, const std::string& app, const Settings& where) {
  if (!fs::writer_closed(file.path)) return fs::exists(file.path) ? Done::busy : Done::failed;
  const std::string directory = where.clips_dir + fs::kSep + file.group;
  if (!fs::make_dirs(directory)) return Done::failed;
  const std::string target = import_target(directory, import_file_name(base_name(file.path), app), file.size, file.modified_ms);
  if (target.empty()) return Done::already;
  const bool converts = import_kind(file.path) == ImportKind::convert;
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
  Json apps = Json::array();
  for (const Found& entry : found_) {
    Json app = Json::object();
    app.set("id", Json(entry.id));
    app.set("name", Json(entry.name));
    app.set("chosen", Json(entry.chosen));
    app.set("needs_space", Json(entry.needs_space));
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
      row.set("already", Json(group.already));
      groups.push(row);
    }
    app.set("groups", groups);
    apps.push(app);
  }
  json.set("apps", apps);
  json.set("total", Json(total_));
  json.set("done", Json(position_));
  json.set("file", Json(current_));
  json.set("file_progress", Json(file_progress_));
  const auto count = [&](Done done) {
    const auto found = counts_.find(done);
    return found == counts_.end() ? 0 : found->second;
  };
  json.set("added", Json(count(Done::linked) + count(Done::copied) + count(Done::converted)));
  json.set("already", Json(count(Done::already)));
  json.set("busy", Json(count(Done::busy)));
  json.set("failed", Json(count(Done::failed)));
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
  cancel();
  std::unique_lock<std::mutex> lock(mutex_);
  stopped_ = true;
  if (!idle_.wait_for(lock, std::chrono::seconds(10), [this] { return running_ == 0; })) BX_LOG_WARN("an import was still running at shutdown");
}

}  // namespace bx
