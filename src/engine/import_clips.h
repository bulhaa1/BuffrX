// Bringing in videos other clip apps made: NVIDIA App, AMD, OBS, Medal and the rest.
//
// Finding them is a convenience and choosing a folder is the promise: each app's own setting names its folder, a default
// folder is the fallback, and any row can be pointed somewhere else. Nothing is scanned until the sheet asks for it.
//
// The originals are never moved, renamed or deleted. On one drive an import is a second name for the same bytes (a hard
// link: at once, no space, and it stays when the other app deletes its own); across drives it is a copy. FLV and TS, which
// OBS can write and the library cannot list, are put into an MP4 without encoding anything again.
//
// Files land in <clips>\<Game>\, where the library lists them. No lock of the engine is taken here.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../shared/json.h"

namespace bx {

class PipedChild;

// Where this system keeps what the search starts from (src/platform/<system>/import_places.cpp). An empty one is not known.
struct ImportPlaces {
  std::string videos;                    // the person's Videos folder
  std::string captures;                  // the Xbox Game Bar's folder
  std::string nvidia, amd;               // the folder each driver app has in its settings
  std::string medal_config;              // the folder that holds Medal's "store"
  std::vector<std::string> obs_configs;  // folders laid out like "obs-studio"
  std::string streamlabs_config;
  std::string system_drive;              // "C:"
};
ImportPlaces import_places();

struct ImportApp {
  const char* id;
  const char* name;
  bool always;  // listed even when nothing was found, so its folder can be chosen
};
const std::vector<ImportApp>& import_apps();

// The folders an app saves to, as its own settings or its defaults say, those that exist only. `chosen` is what the person
// picked for this app before and wins over everything.
std::vector<std::string> import_app_folders(const std::string& app, const ImportPlaces& places, const std::string& chosen);

// The recording folders an OBS profile (basic.ini) names. Streamlabs Desktop writes the same file.
std::vector<std::string> obs_profile_folders(const std::string& ini);
// One value of an INI file, with OBS's doubled backslashes undone. Empty when it is not there.
std::string ini_value(const std::string& text, const std::string& section, const std::string& key);

enum class ImportKind { none, video, convert };
ImportKind import_kind(const std::string& name);
// The game a file belongs to: the nearest folder above it, below `root`, that is not one of the apps' own shelves
// ("Clips", "Exported Clips"). `app` when there is none.
std::string import_group(const std::string& root, const std::string& directory, const std::string& app);
// The file's name in the library: never one the library hides (".part") or files as a manual recording ("Recording ...").
std::string import_file_name(const std::string& name, const std::string& app);

struct ImportFile {
  std::string path;
  std::string group;
  int64_t size = 0;
  int64_t modified_ms = 0;
};
// Every video under `root`. `skip` holds folders that belong to somebody else: BuffrX's own and the other apps'. A folder that
// is everybody's (Videos itself, a drive) is read without the folders in it when `flat`.
std::vector<ImportFile> import_scan(const std::string& root, const std::string& app, bool flat, const std::vector<std::string>& skip,
                                    const std::atomic<bool>& cancel);

// Where the file goes in `directory`, or "" when it is there already (the same name with the same size or time).
std::string import_target(const std::string& directory, const std::string& name, int64_t size, int64_t modified_ms);

class ImportService : public std::enable_shared_from_this<ImportService> {
public:
  ImportService(std::string data_root, std::string engine_exe);

  std::function<void(const std::string& name, const Json& data)> emit;  // set by main
  // The folder clips go to, folders to leave alone, and the space to keep free, read from the settings at each start.
  struct Settings {
    std::string clips_dir;
    std::vector<std::string> own_folders;
    int min_free_gb = 0;
  };
  std::function<Settings()> settings;

  // Looks for the apps and counts their videos, in the background. Refused while an import runs.
  bool scan(std::string& error);
  // The person chose a folder: for `app` (remembered), or a row of its own when `app` is "folder". Scans again.
  bool choose(const std::string& app, const std::string& folder, std::string& error);
  // Imports the groups named by their keys from the last scan.
  bool start(const std::vector<std::string>& keys, std::string& error);
  void cancel();
  Json state();
  void shutdown();

private:
  struct Group {
    std::string key, name;
    std::vector<ImportFile> files;  // new ones only
    int already = 0;
  };
  struct Found {
    std::string id, name;
    std::vector<std::string> folders;
    bool chosen = false, needs_space = false;
    std::vector<Group> groups;
  };
  enum class Done { linked, copied, converted, already, busy, failed, full, cancelled };

  void run_scan();
  void run_import(std::vector<std::pair<std::string, ImportFile>> files);  // each with its app's name
  Done bring(const ImportFile& file, const std::string& app, const Settings& where);
  bool copy(const std::string& from, const std::string& to);
  bool convert(const std::string& from, const std::string& to);
  void launch(std::function<void()> work);
  void publish();
  Json state_locked() const;

  std::string data_root_, engine_exe_;
  mutable std::mutex mutex_;
  std::condition_variable idle_;
  int running_ = 0;
  bool stopped_ = false;
  std::atomic<bool> cancel_{false};
  PipedChild* process_ = nullptr;  // the conversion while it runs, under mutex_

  std::string phase_ = "idle";  // idle, scanning, ready, importing, done
  std::string error_;
  std::vector<Found> found_;
  std::vector<std::string> extra_folders_;
  int total_ = 0, position_ = 0;
  std::map<Done, int> counts_;
  double file_progress_ = 0.0;
  std::string current_;
};

}  // namespace bx
