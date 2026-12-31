#include "game_layer.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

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
  std::string manifest32_path;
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
  out.manifest32_path = out.manifest_dir + "/buffrx_game_capture_32.json";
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

bool ensure_symlink(const std::string& link_path, const std::string& target, bool& changed) {
  char existing[4096];
  const ssize_t len = ::readlink(link_path.c_str(), existing, sizeof(existing) - 1);
  if (len >= 0) {
    existing[len] = '\0';
    if (target == existing) return true;
    if (::unlink(link_path.c_str()) != 0) return false;
  } else if (errno != ENOENT) {
    return false;
  }
  if (!fs::make_dirs(parent_of(link_path))) return false;
  if (::symlink(target.c_str(), link_path.c_str()) != 0) return false;
  changed = true;
  return true;
}

// True on Arch / SteamOS where /usr/lib64 is a symlink to lib (so 64-bit $LIB is "lib" and 32-bit is "lib32").
// False on Fedora / openSUSE where /usr/lib64 is a real directory (so 64-bit $LIB is "lib64" and 32-bit is "lib").
bool host_lib_is_64bit() {
  struct stat st{};
  if (::lstat("/usr/lib64", &st) == 0) return S_ISLNK(st.st_mode);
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

  // Install 32-bit libraries, Vulkan manifest and $LIB symlinks when the runtime includes 32-bit builds.
  bool has_32 = false;
  if (fs::exists(packaged + "/32/libbuffrx_game_vk.so") && fs::exists(packaged + "/32/libbuffrx_game_gl.so")) {
    bool copied_vk32 = false, copied_gl32 = false, manifest32_changed = false;
    if (copy_library(packaged + "/32/libbuffrx_game_vk.so", paths.game_dir + "/32/libbuffrx_game_vk.so", copied_vk32) &&
        copy_library(packaged + "/32/libbuffrx_game_gl.so", paths.game_dir + "/32/libbuffrx_game_gl.so", copied_gl32)) {
      bool link_changed = false;
      const std::string gl64 = paths.game_dir + "/libbuffrx_game_gl.so";
      const std::string gl32 = paths.game_dir + "/32/libbuffrx_game_gl.so";
      const bool ok_links =
          ensure_symlink(paths.game_dir + "/lib64/libbuffrx_game_gl.so", gl64, link_changed) &&
          ensure_symlink(paths.game_dir + "/lib32/libbuffrx_game_gl.so", gl32, link_changed) &&
          ensure_symlink(paths.game_dir + "/lib/x86_64-linux-gnu/libbuffrx_game_gl.so", gl64, link_changed) &&
          ensure_symlink(paths.game_dir + "/lib/i386-linux-gnu/libbuffrx_game_gl.so", gl32, link_changed) &&
          ensure_symlink(paths.game_dir + "/lib/libbuffrx_game_gl.so", host_lib_is_64bit() ? gl64 : gl32, link_changed);
      has_32 = ok_links && write_text_if_changed(paths.manifest32_path, game_layer_manifest_text(paths.game_dir, 32), manifest32_changed);
      if (!ok_links) BX_LOG_WARN("game layer could not set up the 32-bit OpenGL library paths");
      any_changed = any_changed || copied_vk32 || copied_gl32 || manifest32_changed || link_changed;
    }
  }
  if (!has_32) {
    const std::string stale32[] = {
        paths.manifest32_path,
        paths.game_dir + "/32/libbuffrx_game_vk.so",
        paths.game_dir + "/32/libbuffrx_game_gl.so",
        paths.game_dir + "/lib32/libbuffrx_game_gl.so",
        paths.game_dir + "/lib/i386-linux-gnu/libbuffrx_game_gl.so",
    };
    for (const std::string& path : stale32) {
      if (::unlink(path.c_str()) != 0 && errno != ENOENT)
        BX_LOG_WARN("game layer could not remove a stale 32-bit file: %s", path.c_str());
    }
    if (!host_lib_is_64bit()) {
      const std::string lib_link = paths.game_dir + "/lib/libbuffrx_game_gl.so";
      if (::unlink(lib_link.c_str()) != 0 && errno != ENOENT)
        BX_LOG_WARN("game layer could not remove a stale 32-bit link: %s", lib_link.c_str());
    }
  }

  bool manifest_changed = false, script_changed = false;
  if (!write_text_if_changed(paths.manifest_path, game_layer_manifest_text(paths.game_dir, 64), manifest_changed)) return false;
  if (!write_text_if_changed(paths.script_path, game_layer_script_text(paths.game_dir, has_32), script_changed)) return false;
  if (script_changed || ::access(paths.script_path.c_str(), X_OK) != 0) ::chmod(paths.script_path.c_str(), 0755);
  if (any_changed || manifest_changed || script_changed) BX_LOG_NOTE("game layer files are installed and up to date");
  return true;
}

void game_layer_remove() {
  LayerPaths paths;
  if (!layer_paths(paths)) return;
  bool existed = false;
  // Only text files carrying BuffrX's own markers: a file with our name that somebody else made stays.
  const std::pair<std::string, const char*> owned_text[] = {
      {paths.manifest_path, "VK_LAYER_BUFFRX_game_capture"},
      {paths.manifest32_path, "VK_LAYER_BUFFRX_game_capture_32"},
      {paths.script_path, "export BUFFRX_GAME=1"},
  };
  for (const auto& [file, marker] : owned_text) {
    std::string text;
    struct stat st{};
    if (::lstat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || !read_file(file, text) || text.find(marker) == std::string::npos) continue;
    existed = true;
    if (::unlink(file.c_str()) != 0 && errno != ENOENT) BX_LOG_WARN("game layer file could not be removed: %s", file.c_str());
  }
  const std::string files[] = {
      paths.game_dir + "/libbuffrx_game_vk.so",
      paths.game_dir + "/libbuffrx_game_gl.so",
      paths.game_dir + "/32/libbuffrx_game_vk.so",
      paths.game_dir + "/32/libbuffrx_game_gl.so",
  };
  const std::string links[] = {
      paths.game_dir + "/lib64/libbuffrx_game_gl.so",
      paths.game_dir + "/lib32/libbuffrx_game_gl.so",
      paths.game_dir + "/lib/x86_64-linux-gnu/libbuffrx_game_gl.so",
      paths.game_dir + "/lib/i386-linux-gnu/libbuffrx_game_gl.so",
      paths.game_dir + "/lib/libbuffrx_game_gl.so",
  };
  for (const std::string& file : files) {
    struct stat st{};
    if (::lstat(file.c_str(), &st) != 0) continue;
    existed = true;
    if (::unlink(file.c_str()) != 0 && errno != ENOENT) BX_LOG_WARN("game layer file could not be removed: %s", file.c_str());
  }
  for (const std::string& link : links) {
    struct stat st{};
    if (::lstat(link.c_str(), &st) != 0 || !S_ISLNK(st.st_mode)) continue;
    existed = true;
    if (::unlink(link.c_str()) != 0 && errno != ENOENT) BX_LOG_WARN("game layer link could not be removed: %s", link.c_str());
  }
  const std::string dirs[] = {
      paths.game_dir + "/32",
      paths.game_dir + "/lib64",
      paths.game_dir + "/lib32",
      paths.game_dir + "/lib/x86_64-linux-gnu",
      paths.game_dir + "/lib/i386-linux-gnu",
      paths.game_dir + "/lib",
      paths.game_dir,
      paths.manifest_dir,
      paths.data_home + "/vulkan",
  };
  for (const std::string& d : dirs) fs::remove_dir(d);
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
