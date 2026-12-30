// Videos from other clip apps: whose folder is whose, what each file is called here, and that an original is never touched.
// Real files in the test's own folder; no app's settings on this machine are read.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

#include "../src/engine/import_clips.h"
#include "../src/engine/ui/ui_format.h"
#include "../src/engine/ui/ui_share_math.h"
#include "../src/shared/files.h"
#include "../src/shared/fs.h"

void test_import_clips() {
  std::printf("import clips\n");
  using namespace bx;
  const std::string root = temp_directory() + fs::kSep + "import";
  const auto path = [&](std::string relative) {
    for (char& c : relative) if (c == '/') c = fs::kSep;
    return root + fs::kSep + relative;
  };
  const auto put = [&](const std::string& relative, const std::string& bytes) {
    const std::string file = path(relative);
    fs::make_dirs(file.substr(0, file.find_last_of(fs::kSep)));
    check(write_file_atomic(file, bytes), "a file for the import test is written");
    return file;
  };
  remove_tree(root);

  // OBS and Streamlabs write their folders with doubled backslashes, or with forward slashes.
  const std::string ini = "\xEF\xBB\xBF[General]\r\nName=Untitled\r\n\r\n[SimpleOutput]\r\nFilePath=C:\\\\Users\\\\Me\\\\Videos\r\n[AdvOut]\r\n"
                          "RecFilePath=E:/Captures\r\nFFFilePath=C:\\\\Users\\\\Me\\\\Videos\r\n";
  check(ini_value(ini, "SimpleOutput", "FilePath") == "C:\\Users\\Me\\Videos", "a doubled backslash is one");
  check(ini_value(ini, "AdvOut", "FilePath").empty(), "a key belongs to its own section");
  check(ini_value("[A]\nP=\\\\\\\\nas\\\\clips", "A", "P") == "\\\\nas\\clips", "a network path keeps its two leading backslashes");
  const auto folders = obs_profile_folders(ini);
  check(folders.size() == 2 && folders[1] == "E:/Captures", "each recording folder of a profile is named once");

  check(import_kind("a.MP4") == ImportKind::video && import_kind("a.mkv") == ImportKind::video && import_kind("a.m4v") == ImportKind::video,
        "the usual containers are taken as they are");
  check(import_kind("a.flv") == ImportKind::convert && import_kind("a.ts") == ImportKind::convert, "FLV and TS go into an MP4");
  check(import_kind("a.png") == ImportKind::none && import_kind("noext") == ImportKind::none && import_kind("a.mp4.tmp") == ImportKind::none,
        "anything else is not a video");
  check(import_file_name("Match.part.2.mp4", "OBS Studio") == "Match_part.2.mp4", "a name the library would hide is changed");
  check(import_file_name("Recording 2026-01-02.mkv", "OBS Studio") == "OBS Studio Recording 2026-01-02.mkv",
        "a name the library would file as its own recording is changed");
  check(import_file_name("a.flv", "OBS Studio") == "a.mp4" && import_file_name("a.m4v", "OBS Studio") == "a.mp4", "a converted file is an MP4");

  const std::string medal = path("Medal");
  check(import_group(medal, path("Medal/Clips/Rocket League"), "Medal") == "Rocket League", "the game's folder names the group");
  check(import_group(medal, path("Medal/Clips"), "Medal") == "Medal" && import_group(medal, medal, "Medal") == "Medal",
        "an app's own shelf is no game");
  check(import_group(medal, path("Medal/Timeline"), "Medal") != "Timeline", "a folder the library keeps for itself is never used");

  // What is found: an app's own folder, not BuffrX's, not another app's, and not what is still in a cache.
  const std::string clips = path("Videos/BuffrX");
  fs::make_dirs(clips);
  const std::string game = put("Videos/NVIDIA/Rocket League/Goal.mp4", "goal bytes");
  put("Videos/NVIDIA/Desktop/One.mkv", "desktop");
  put("Videos/NVIDIA/thumbs/Small.mp4", "thumb");
  put("Videos/NVIDIA/Rocket League/Empty.mp4", "");
  put("Videos/NVIDIA/Rocket League/Shot.png", "png");
  put("Videos/BuffrX/Rocket League/Ours.mp4", "ours");
  put("Videos/Loose.mp4", "obs");
  const std::atomic<bool> go{false};
  auto found = import_scan(path("Videos/NVIDIA"), "NVIDIA App", false, {clips}, go);
  check(found.size() == 2, "two videos: no thumbnail, no empty file, no picture");
  found = import_scan(path("Videos"), "OBS Studio", true, {clips}, go);
  check(found.size() == 1 && found[0].group == "OBS Studio", "a shared folder gives only the files lying in it");
  found = import_scan(path("Videos"), "Videos", false, {clips, path("Videos/NVIDIA")}, go);
  check(found.size() == 1, "a chosen folder is read below, without BuffrX's own and the other apps' folders");
  check(import_scan(clips, "OBS Studio", false, {clips}, go).empty() && import_scan(clips + fs::kSep + "Rocket League", "OBS Studio", false, {clips}, go).empty(),
        "an app that records into the library has nothing to import");

  // An app's folder: the person's choice, then its settings, then the default. One that is gone is not an answer.
  ImportPlaces places;
  places.videos = path("Videos");
  check(import_app_folders("nvidia", places, "") == std::vector<std::string>{path("Videos/NVIDIA")}, "without a setting the default folder is used");
  places.nvidia = path("Gone");
  check(import_app_folders("nvidia", places, "") == std::vector<std::string>{path("Videos/NVIDIA")}, "a setting that names a missing folder is passed over");
  check(import_app_folders("nvidia", places, clips) == std::vector<std::string>{clips}, "a chosen folder wins");
  check(import_app_folders("medal", places, "").empty(), "an app that is not here has no folder");
  put("Roaming/Medal/store/settings.json", "{\"recorder\":{\"clipFolder\":\"" + forward_slashes(path("MedalClips")) + "\"}}");
  fs::make_dirs(path("MedalClips"));
  places.medal_config = path("Roaming/Medal");
  check(import_app_folders("medal", places, "") == std::vector<std::string>{path("MedalClips")}, "Medal's own setting names its folder");
  put("Roaming/obs-studio/basic/profiles/Old/basic.ini", "[SimpleOutput]\nFilePath=" + forward_slashes(path("ObsOld")) + "\n");
  put("Roaming/obs-studio/basic/profiles/New/basic.ini", "[AdvOut]\nRecFilePath=" + forward_slashes(path("ObsNew")) + "\n");
  fs::make_dirs(path("ObsOld"));
  fs::make_dirs(path("ObsNew"));
  places.obs_configs = {path("Roaming/obs-studio")};
  check(import_app_folders("obs", places, "").size() == 2, "every OBS profile is read, not only the one in use");
  remove_tree(path("Roaming/obs-studio/basic"));
  check(import_app_folders("obs", places, "") == std::vector<std::string>{places.videos}, "an OBS nobody has set up records into Videos");

  // Where a file goes: a free name, or nothing when it is there already.
  const std::string there = path("Videos/BuffrX/Rocket League");
  check(import_target(there, "New.mp4", 5, 1000) == there + fs::kSep + "New.mp4", "a new file keeps its name");
  check(import_target(there, "Ours.mp4", 4, 1000).empty(), "the same name and size is the same video");
  check(import_target(there, "Ours.mp4", 99, 1000) == there + fs::kSep + "Ours (1).mp4", "another video of that name gets a free one");

  // The whole way through, with the service the engine runs.
  char data_root[1024] = "";
  const bool had_root = read_env("BUFFRX_DATA_ROOT", data_root, sizeof(data_root)) > 0;
  write_env("BUFFRX_DATA_ROOT", root.c_str());
  write_env("BUFFRX_TEST_IMPORT_ROOT", root.c_str());
  {
    const auto service = std::make_shared<ImportService>(root, "no-such-engine");
    int listed = 0;
    std::mutex events;
    service->emit = [&](const std::string& name, const Json&) {
      std::lock_guard<std::mutex> lock(events);
      if (name == "library.changed") ++listed;
    };
    service->settings = [&] { return ImportService::Settings{clips, {clips}, 0}; };
    const auto wait = [&](const char* state) {
      for (int i = 0; i < 500 && service->state()["state"].as_string() != state; ++i) sleep_ms(10);
      return service->state();
    };
    std::string error;
    check(!service->start({"nvidia/Rocket League"}, error), "nothing is imported before a search");
    check(service->choose("folder", path("Videos/NVIDIA"), error), "a folder can be chosen");
    Json state = wait("ready");
    std::string key;
    int offered = 0;
    for (const Json& app : state["apps"].items()) {
      for (const Json& group : app["groups"].items()) {
        offered += static_cast<int>(group["videos"].as_int());
        if (group["name"].as_string() == "Rocket League") key = group["key"].as_string();
      }
    }
    check(!key.empty() && offered >= 2, "the games in it are offered");
    check(!service->start({"nvidia/No such game"}, error), "a game that was not offered is refused");
    fs::Info before, after;
    fs::info(game, before);
    error.clear();
    check(service->start({key}, error), "one game is imported");
    state = wait("done");
    const std::string imported = there + fs::kSep + "Goal.mp4";
    check(state["added"].as_int() == 1 && fs::info(imported, after) && after.size == before.size, "it is in the library, in the game's folder");
    check(fs::exists(game) && after.modified_ms / 1000 == before.modified_ms / 1000, "the original stays, and the time it was made is kept");
    check(fs::remove_file(imported) && fs::exists(game), "deleting the import leaves the original");
    {
      std::lock_guard<std::mutex> lock(events);
      check(listed == 1, "the library lists itself again once");
    }
    check(!service->choose("nonsense", clips, error) && !service->choose("folder", path("Gone"), error), "an unknown app and a missing folder are refused");
    service->shutdown();
  }
  write_env("BUFFRX_TEST_IMPORT_ROOT", nullptr);
  check(import_places().videos.empty() && import_places().obs_configs.empty(), "a test engine never looks in the person's own folders");
  write_env("BUFFRX_DATA_ROOT", had_root ? data_root : nullptr);

  // Two names for one file, and the time a copy is given.
  const std::string second = path("second.mp4");
  check(fs::can_link(root, clips) == fs::link_file(game, second), "whether two folders can share a file is known beforehand");
  check(!fs::link_file(game, clips) && fs::set_modified(path("Videos/Loose.mp4"), 1700000000000), "a taken name is refused");
  fs::Info dated;
  check(fs::info(path("Videos/Loose.mp4"), dated) && dated.modified_ms == 1700000000000, "a file takes the time it is given");
  remove_tree(root);

  check(ui::import_app_line(false, 0, 0, 0) == "Not found" && ui::import_app_line(true, 0, 0, 3) == "Everything is imported" &&
            ui::import_app_line(true, 0, 0, 0) == "No videos" && ui::import_app_line(true, 1, 1024, 0).rfind("1 video, ", 0) == 0 &&
            ui::import_app_line(true, 2, 1024, 4).rfind("2 new videos, ", 0) == 0,
        "an app's line says what there is to import");
  check(ui::import_result_title(1) == "1 video imported" && ui::import_result_title(0) == "Nothing imported", "the result is counted");

  // The share sheet: what each press needs, and that a file made for one place never goes to another.
  constexpr int64_t mib = 1024 * 1024;
  using ui::share_need;
  using ui::share_serves;
  check(!share_need("copy", true, 900 * mib, 0, 20, false).fit, "Copy at Original sends the clip as it is, however large");
  check(share_need("copy", true, 9 * mib, 50, 20, false).fit && share_need("copy", true, 9 * mib, 50, 20, false).limit_mib == 50, "Copy fits the size picked");
  check(!share_need("post", true, 9 * mib, 0, 20, false).fit && share_need("post", true, 21 * mib, 0, 20, false).fit, "a post shrinks only what is over the limit");
  check(share_need("tiktok", true, 9 * mib, 0, 20, false).site && !share_need("youtube", true, 9 * mib, 0, 20, true).site, "a site gets its copy, YouTube the original");
  check(!share_need("reddit", false, 9 * mib, 20, 20, false).site && !share_need("copy", false, 9 * mib, 20, 20, false).fit, "a picture is never changed");
  check(!share_serves(share_need("copy", true, 9 * mib, 0, 20, false), false, true, 20), "the copy made for a site is not what Copy sends");
  check(!share_serves(share_need("copy", true, 9 * mib, 50, 20, false), true, false, 20) && share_serves(share_need("copy", true, 9 * mib, 0, 20, false), false, false, 50),
        "the limit matters only to a file made to fit it");
}
