// Opt-in: telling a windowed game from any other window. Nothing about a window says "game"; where its program lives does: a game
// store puts every game in a library folder of its own (Steam's steamapps\common, Epic Games, GOG, Xbox, Riot, EA; Heroic on Linux).
//
// Only the program's path is read (the least access Windows has, QueryFullProcessImageName): no handle that could read the game's
// memory and no list of what it has loaded. That is on purpose, so BuffrX does nothing to a game that an anti-cheat has a reason to
// look at. A game kept somewhere else (a folder of its own) is not recognised: the person picks that one under Capture.
#pragma once

#include <cctype>
#include <string>

namespace bx {

inline bool path_looks_like_game(const std::string& path) {
  if (path.empty()) return false;
  std::string normal;
  normal.reserve(path.size());
  for (char c : path) normal.push_back(c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  // Whole folder names: "steamapps_backup" is not a library.
  static const char* const kLibraries[] = {"\\steamapps\\common\\", "\\epic games\\", "\\gog games\\", "\\gog galaxy\\games\\", "\\xboxgames\\",
                                           "\\riot games\\", "\\ea games\\", "\\origin games\\", "\\ubisoft game launcher\\games\\",
                                           "\\games\\heroic\\"};
  // What Steam runs Linux and Windows games with is kept among the games.
  static const char* const kTools[] = {"\\steamapps\\common\\proton", "\\steamapps\\common\\steamlinuxruntime"};
  for (const char* tool : kTools) {
    if (normal.find(tool) != std::string::npos) return false;
  }
  for (const char* library : kLibraries) {
    if (normal.find(library) != std::string::npos) return true;
  }
  return false;
}

}  // namespace bx
