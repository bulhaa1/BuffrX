// Where other recorders keep their settings on Linux. Reads only.
#include "../../engine/import_clips.h"

#include <cstdlib>

#include "../../shared/fs.h"

namespace bx {

namespace {

std::string environment(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

}  // namespace

ImportPlaces import_places() {
  ImportPlaces places;
  if (!environment("BUFFRX_DATA_ROOT").empty()) {
    // A test engine never reads the person's own folders: it gets a made-up set, or nothing.
    const std::string root = environment("BUFFRX_TEST_IMPORT_ROOT");
    if (root.empty()) return places;
    places.videos = root + "/Videos";
    places.obs_configs = {root + "/Roaming/obs-studio"};
    return places;
  }
  fs::videos_dir(places.videos);
  const std::string home = environment("HOME"), config = environment("XDG_CONFIG_HOME");
  places.obs_configs = {(config.empty() ? home + "/.config" : config) + "/obs-studio",
                        home + "/.var/app/com.obsproject.Studio/config/obs-studio"};  // the Flatpak
  return places;
}

}  // namespace bx
