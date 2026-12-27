#include "game_layer.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../shared/files.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "processes.h"

#ifdef BUFFRX_ENGINE
#include <obs.h>
#include <util/platform.h>
#endif

namespace bx {
namespace {

struct LayerPaths {
  std::string data_home;
  std::string game_dir;
  std::string manifest_dir;
  std::string manifest_path;
  std::string script_path;
};

std::string env_value(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

bool layer_paths(LayerPaths& out) {
  const std::string home = game_layer_strip_slashes(env_value("HOME"));
  if (home.empty()) return false;
  const std::string xdg = env_value("XDG_DATA_HOME");
  out.data_home = !xdg.empty() && xdg.front() == '/' ? game_layer_strip_slashes(xdg) : home + "/.local/share";
  if (out.data_home.empty()) return false;
  out.game_dir = out.data_home + "/buffrx/game";
  out.manifest_dir = out.data_home + "/vulkan/implicit_layer.d";
  out.manifest_path = out.manifest_dir + "/buffrx_game_capture.json";
  out.script_path = home + "/.local/bin/buffrx-game";
  return true;
}

std::string parent_of(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

bool read_file(const std::string& path, std::string& out) {
  out.clear();
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return false;
  char buffer[8192];
  size_t got;
  while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) out.append(buffer, got);
  std::fclose(file);
  return true;
}

bool same_file_contents(const std::string& a, const std::string& b) {
  std::string left, right;
  return read_file(a, left) && read_file(b, right) && left == right;
}

bool copy_library(const std::string& from, const std::string& to, bool& changed) {
  changed = false;
  if (!fs::exists(from)) {
    BX_LOG_WARN("game layer library is missing from the runtime: %s", from.c_str());
    return false;
  }
  if (same_file_contents(from, to)) return true;
  if (!fs::make_dirs(parent_of(to)) || !fs::copy_file(from, to, true)) {
    BX_LOG_WARN("game layer library could not be copied to %s", to.c_str());
    return false;
  }
  changed = true;
  return true;
}

bool write_text_if_changed(const std::string& path, const std::string& text, bool& changed) {
  changed = false;
  std::string old;
  if (read_file(path, old) && old == text) return true;
  if (!fs::make_dirs(parent_of(path)) || !write_file_atomic(path, text)) {
    BX_LOG_WARN("game layer file could not be written: %s", path.c_str());
    return false;
  }
  changed = true;
  return true;
}

}  // namespace

bool game_layer_install() {
  LayerPaths paths;
  if (!layer_paths(paths)) {
    BX_LOG_WARN("game layer needs HOME to know where to put its files");
    return false;
  }
  const std::string packaged = fs::full_path(fs::executable_dir() + "/../lib/game");
  if (packaged.empty()) {
    BX_LOG_WARN("game layer could not find the folder of its own libraries");
    return false;
  }
  bool any_changed = false;
  bool copied_vk = false, copied_gl = false;
  if (!copy_library(packaged + "/libbuffrx_game_vk.so", paths.game_dir + "/libbuffrx_game_vk.so", copied_vk) ||
      !copy_library(packaged + "/libbuffrx_game_gl.so", paths.game_dir + "/libbuffrx_game_gl.so", copied_gl)) {
    return false;
  }
  any_changed = copied_vk || copied_gl;
  bool manifest_changed = false, script_changed = false;
  if (!write_text_if_changed(paths.manifest_path, game_layer_manifest_text(paths.game_dir), manifest_changed)) return false;
  if (!write_text_if_changed(paths.script_path, game_layer_script_text(paths.game_dir), script_changed)) return false;
  if (script_changed || ::access(paths.script_path.c_str(), X_OK) != 0) ::chmod(paths.script_path.c_str(), 0755);
  if (any_changed || manifest_changed || script_changed) BX_LOG_NOTE("game layer files are installed and up to date");
  return true;
}

void game_layer_remove() {
  LayerPaths paths;
  if (!layer_paths(paths)) return;
  bool existed = false;
  const std::string files[] = {paths.manifest_path, paths.script_path, paths.game_dir + "/libbuffrx_game_vk.so",
                               paths.game_dir + "/libbuffrx_game_gl.so"};
  for (const std::string& file : files) {
    if (!fs::exists(file)) continue;
    existed = true;
    if (!fs::remove_file(file) && fs::exists(file)) BX_LOG_WARN("game layer file could not be removed: %s", file.c_str());
  }
  fs::remove_dir(paths.game_dir);
  fs::remove_dir(paths.manifest_dir);
  fs::remove_dir(paths.data_home + "/vulkan");
  if (existed) BX_LOG_NOTE("game layer files are removed");
}

void game_layer_sync(bool enabled) {
  if (enabled) game_layer_install();
  else game_layer_remove();
}

#ifndef BUFFRX_ENGINE
std::vector<GameClient> game_layer_clients() { return {}; }
#else
namespace {
struct ModuleGameClient {
  int32_t pid;
  uint32_t window;
  int32_t width;
  int32_t height;
  uint32_t frames;
  uint32_t connected;
  uint64_t frame_ms;
  char exe[64];
};
using QueryClients = int (*)(ModuleGameClient*, int);
}  // namespace

std::vector<GameClient> game_layer_clients() {
  std::vector<GameClient> out;
  // The windows are listed before libobs starts too, for a chosen window's size.
  obs_module_t* module = obs_initialized() ? obs_get_module("linux-game-capture") : nullptr;
  if (!module) return out;
  void* library = obs_get_module_lib(module);
  if (!library) return out;
  const auto query = reinterpret_cast<QueryClients>(os_dlsym(library, "buffrx_game_clients"));
  if (!query) return out;
  ModuleGameClient raw[32];
  const int count = query(raw, 32);
  for (int i = 0; i < count; ++i) {
    GameClient client;
    client.pid = static_cast<uint32_t>(raw[i].pid);
    client.window = raw[i].window;
    client.width = raw[i].width;
    client.height = raw[i].height;
    client.frames = raw[i].frames;
    client.connected = raw[i].connected;
    client.frame_ms = raw[i].frame_ms;
    AutoProcessNode node;
    if (process_node(client.pid, node) && !node.exe.empty()) {
      client.exe = node.exe;
    } else {
      size_t length = 0;
      while (length < sizeof(raw[i].exe) && raw[i].exe[length] != '\0') ++length;
      client.exe.assign(raw[i].exe, length);
    }
    if (client.pid != 0 && !client.exe.empty()) out.push_back(std::move(client));
  }
  return out;
}
#endif

}  // namespace bx
