// Pure Proton/Wine /proc/<pid>/cmdline parsing for src/platform/linux/processes.cpp.
#pragma once

#include <cctype>
#include <cstring>
#include <string>

namespace bx {

inline bool ends_with_exe(const std::string& text) {
  if (text.size() <= 4) return false;
  const size_t n = text.size();
  return text[n - 4] == '.' && std::tolower(static_cast<unsigned char>(text[n - 3])) == 'e' &&
         std::tolower(static_cast<unsigned char>(text[n - 2])) == 'x' &&
         std::tolower(static_cast<unsigned char>(text[n - 1])) == 'e';
}

namespace processes_detail {

inline std::string leaf_name(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

inline bool is_wine_loader(const std::string& token) {
  std::string base = leaf_name(token);
  for (char& c : base) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return base == "wine" || base == "wine64" || base == "wine-preloader" || base == "wine64-preloader" ||
         base == "proton";
}

// Extracts "Game.exe" from a single cmdline token such as "Z:\Games\Game.exe",
// "Z:\Games\Game.exe -dx11 -fullscreen", or "\"C:\Program Files\My Game\Game.EXE\" --flag".
inline std::string exe_in_token(const std::string& token) {
  if (token.size() <= 4) return std::string();
  for (size_t i = 0; i + 4 <= token.size(); ++i) {
    if (token[i] != '.') continue;
    if (std::tolower(static_cast<unsigned char>(token[i + 1])) != 'e' ||
        std::tolower(static_cast<unsigned char>(token[i + 2])) != 'x' ||
        std::tolower(static_cast<unsigned char>(token[i + 3])) != 'e') {
      continue;
    }
    const size_t after = i + 4;
    if (after < token.size() && token[after] != ' ' && token[after] != '\t' && token[after] != '"') continue;
    std::string path = token.substr(0, after);
    while (!path.empty() && (path.front() == '"' || path.front() == ' ' || path.front() == '\t')) path.erase(0, 1);
    const std::string name = leaf_name(path);
    if (ends_with_exe(name)) return name;
  }
  return std::string();
}

}  // namespace processes_detail

// Parses raw NUL-separated bytes of /proc/<pid>/cmdline. Returns the Windows ".exe" file name when
// the process is running a Wine/Proton executable, or "" for native Linux programs.
inline std::string wine_exe_from_cmdline(const std::string& raw_cmdline) {
  if (raw_cmdline.empty()) return std::string();
  const size_t first_nul = raw_cmdline.find('\0');
  const std::string argv0 = first_nul == std::string::npos ? raw_cmdline : raw_cmdline.substr(0, first_nul);
  if (const std::string found = processes_detail::exe_in_token(argv0); !found.empty()) return found;
  if (!processes_detail::is_wine_loader(argv0) || first_nul == std::string::npos) return std::string();
  size_t pos = first_nul + 1;
  while (pos < raw_cmdline.size()) {
    const size_t next = raw_cmdline.find('\0', pos);
    const std::string arg = next == std::string::npos ? raw_cmdline.substr(pos) : raw_cmdline.substr(pos, next - pos);
    if (!arg.empty() && arg[0] != '-') {
      if (const std::string found = processes_detail::exe_in_token(arg); !found.empty()) return found;
    }
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return std::string();
}

}  // namespace bx
