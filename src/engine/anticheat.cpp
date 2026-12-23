#include "anticheat.h"

#include <windows.h>

#include <cctype>

namespace bx {

namespace {

std::string lower_name(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

bool starts_with(const std::string& text, const char* head) { return text.rfind(head, 0) == 0; }

}  // namespace

std::string anticheat_from_names(const std::vector<std::string>& names) {
  for (const std::string& raw : names) {
    const std::string name = lower_name(raw);
    if (starts_with(name, "easyanticheat")) return "Easy Anti-Cheat";
    if (name == "battleye" || starts_with(name, "beservice") || starts_with(name, "beclient")) return "BattlEye";
    if (starts_with(name, "eaanticheat")) return "EA Anti-Cheat";
    if (starts_with(name, "gameguard") || name == "gamemon.des") return "nProtect GameGuard";
    if (starts_with(name, "xigncode") || name == "x3.xem") return "XIGNCODE3";
    if (name == "equ8" || starts_with(name, "equ8_")) return "Equ8";
  }
  return std::string();
}

std::string anticheat_near(const std::string& exe_path) {
  if (exe_path.empty()) return std::string();
  std::string folder = exe_path;
  const std::string lower_path = lower_name(exe_path);
  if (lower_path.find("\\riot games\\") != std::string::npos || lower_path.find("/riot games/") != std::string::npos) return "Riot Vanguard";
  for (int level = 0; level < 4; ++level) {
    const size_t cut = folder.find_last_of("\\/");
    if (cut == std::string::npos || cut < 3) break;
    folder.resize(cut);
    // A folder shared by every program on the PC is not a game's: climbing into it found BattlEye's own data folder under
    // AppData\\Local and called an unrelated program protected.
    const size_t last = folder.find_last_of("\\/");
    const std::string leaf = lower_name(last == std::string::npos ? folder : folder.substr(last + 1));
    static const char* const kShared[] = {"local", "roaming", "locallow", "appdata", "users", "temp", "windows", "programdata", "program files",
                                          "program files (x86)", "steamapps", "common", "steam", "epic games", "games"};
    bool shared = leaf.size() <= 2;  // a drive root
    for (const char* name : kShared) shared = shared || leaf == name;
    if (shared) break;
    std::vector<std::string> names;
    WIN32_FIND_DATAA entry{};
    HANDLE find = FindFirstFileExA((folder + "\\*").c_str(), FindExInfoBasic, &entry, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) continue;
    do {
      names.emplace_back(entry.cFileName);
    } while (FindNextFileA(find, &entry));
    FindClose(find);
    const std::string found = anticheat_from_names(names);
    if (!found.empty()) return found;
  }
  return std::string();
}

}  // namespace bx
