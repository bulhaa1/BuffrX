// Where each program lives, so the interface can show its own icon. Windows lists give a program's file name only;
// the full path is read at the same moment (OpenProcess + QueryFullProcessImageName) and noted here. The notes are
// kept in app_paths.json in the data root so a program that is closed still has its icon on the next start. Only
// programs the person has seen listed or playing are in it; it is never sent anywhere.
#pragma once

#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>

#include "../shared/json.h"

namespace bx {

// "C:\Games\Halo\HaloInfinite.EXE" or "Halo.exe" -> "haloinfinite.exe": the file name, lower case.
inline std::string app_path_key(const std::string& exe) {
  const size_t slash = exe.find_last_of("\\/");
  std::string key = slash == std::string::npos ? exe : exe.substr(slash + 1);
  for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return key;
}

namespace app_paths_detail {
struct Store {
  std::mutex mutex;
  std::map<std::string, std::string> paths;  // key -> full path
  std::string file;
};
inline Store& store() {
  static Store instance;
  return instance;
}
// Called with the lock held.
inline void save(Store& s) {
  if (s.file.empty()) return;
  Json out = Json::object();
  for (const auto& item : s.paths) out.set(item.first, Json(item.second));
  const std::string text = out.dump();
  if (FILE* file = std::fopen(s.file.c_str(), "wb")) {
    std::fwrite(text.data(), 1, text.size(), file);
    std::fclose(file);
  }
}
}  // namespace app_paths_detail

// Notes a program's full path. Writes the file only when the note is new or changed. A path that does not name an
// executable file ("system", "unknown", a bare name) is ignored.
inline void app_path_remember(const std::string& exe, const std::string& full_path) {
  const std::string key = app_path_key(exe.empty() ? full_path : exe);
  if (key.empty() || full_path.find_first_of("\\/") == std::string::npos) return;
  auto& s = app_paths_detail::store();
  std::lock_guard<std::mutex> lock(s.mutex);
  auto found = s.paths.find(key);
  if (found != s.paths.end() && found->second == full_path) return;
  s.paths[key] = full_path;
  app_paths_detail::save(s);
}

// The remembered full path of a program (by file name, any case); empty when it has not been seen.
inline std::string app_path_of(const std::string& exe) {
  const std::string key = app_path_key(exe);
  auto& s = app_paths_detail::store();
  std::lock_guard<std::mutex> lock(s.mutex);
  auto found = s.paths.find(key);
  return found == s.paths.end() ? std::string() : found->second;
}

// Points the notes at their file and reads what an earlier run left there.
inline void app_paths_use_file(const std::string& file) {
  auto& s = app_paths_detail::store();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.file = file;
  std::string text;
  if (FILE* in = std::fopen(file.c_str(), "rb")) {
    char buffer[4096];
    size_t got;
    while ((got = std::fread(buffer, 1, sizeof(buffer), in)) > 0 && text.size() < (1u << 20)) text.append(buffer, got);
    std::fclose(in);
  }
  Json parsed;
  std::string error;
  if (text.empty() || !Json::parse(text, parsed, error)) return;
  for (const auto& item : parsed.fields()) {
    const std::string path = item.second.as_string();
    if (!path.empty() && s.paths.find(item.first) == s.paths.end()) s.paths[item.first] = path;
  }
}

}  // namespace bx
