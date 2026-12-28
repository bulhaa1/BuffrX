// The pure rules behind round 3D: full-path identity follows the platform's case rules.
// Included by engine_tests.cpp after check(), like the other *_cases.h headers; call test_linux_r3() from main().
#pragma once

#include <cstdio>
#include <set>
#include <string>

#include "../src/engine/ui/ui_library_math.h"

inline void test_linux_r3() {
  using namespace bx::ui;
  std::printf("linux round 3d path identity\n");

#ifdef _WIN32
  const std::string windows = "C:\\Clips\\Game\\Replay One.mp4";
  check(library_path_key(windows) == "c:\\clips\\game\\replay one.mp4",
        "Windows path key lowercases and keeps backslashes");
  check(library_path_key("C:/Clips/Game/Replay One.mp4/") == "c:\\clips\\game\\replay one.mp4",
        "Windows path key folds slashes and trims trailing separators");
  check(library_path_key("C:\\") == "c:\\", "Windows path key keeps a drive root");
#else
  const std::string linux = "/Clips/Game/Replay One.mp4";
  check(library_path_key(linux) == linux, "Linux path key preserves case and slash direction");
  check(library_path_key(linux) != library_path_key("/clips/game/replay one.mp4"),
        "Linux paths that differ only in case are distinct");
  check(library_path_key(linux + "/") == linux, "Linux path key trims a trailing slash");
  check(library_path_key("/") == "/", "Linux path key keeps the root slash");
  check(library_path_key("C:\\Clips\\Game\\Replay One.mp4") == "C:\\Clips\\Game\\Replay One.mp4",
        "Linux path key preserves backslashes and case");
  std::set<std::string> favorites;
  favorite_set(favorites, linux, true);
  check(favorite_has(favorites, linux) && !favorite_has(favorites, "/clips/game/replay one.mp4"),
        "Linux favorites distinguish paths by case");
  std::set<std::string> legacy;
  legacy.insert("\\home\\user\\videos\\clip.mp4");
  check(favorite_has(legacy, "/home/user/videos/clip.mp4"), "Linux favorites find legacy lowercased backslash keys");
  check(!favorite_toggle(legacy, "/home/user/videos/clip.mp4") && legacy.empty(),
        "toggling off a legacy favorite removes it");
  legacy.insert("\\clips\\a.mp4");
  favorite_set(legacy, "/Clips/A.mp4", true);
  check(legacy.count("\\clips\\a.mp4") == 0 && legacy.count("/Clips/A.mp4") == 1,
        "turning a legacy favorite on migrates it to the exact key");
  check(favorite_has(legacy, "/Clips/A.mp4") && !favorite_has(legacy, "/clips/a.mp4"),
        "Linux favorites keep case-different paths distinct");
  favorite_set(legacy, "/Clips/A.mp4", false);
  check(legacy.empty(), "turning an exact favorite off leaves no legacy key");
  legacy.insert("\\clips\\old.mp4");
  favorite_rename(legacy, "/Clips/Old.mp4", "/Clips/New.mp4");
  check(legacy.count("\\clips\\old.mp4") == 0 && legacy.count("/Clips/New.mp4") == 1,
        "renaming a legacy favorite migrates it to the new exact key");
  legacy.insert("\\clips\\gone.mp4");
  favorite_remove(legacy, "/Clips/Gone.mp4");
  check(legacy.count("\\clips\\gone.mp4") == 0, "removing a legacy favorite clears the old key");
#endif
}
