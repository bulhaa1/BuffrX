// The Linux game layer: a Vulkan layer, an OpenGL preload and their libobs source. A game started with `buffrx-game` loads the
// two in-game libraries; they hand its pictures to the source over a local socket. The layer stays inert unless BUFFRX_GAME=1.
// The pure parts (files the installer writes, the PATH rule and picking a connected game) are inline so the tests cover them.
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace bx {

struct GameClient {
  uint32_t pid = 0;
  uint32_t window = 0;  // X11 window id when the game has one; not an X11 id on Wayland
  int32_t width = 0;
  int32_t height = 0;
  uint32_t frames = 0;     // textures delivered so far
  uint32_t connected = 0;  // the module's connection order; higher is newer
  uint64_t frame_ms = 0;   // monotonic ms of the last texture, 0 before the first
  std::string exe;         // program name from /proc/<pid>
};

// Connected games as the source module sees them. Empty when the module is not loaded.
std::vector<GameClient> game_layer_clients();

// Installs or refreshes the manifest, launcher script and library copies; removes them all again. Neither throws or fails the
// engine: false is logged and the capture simply has no game layer until the next start.
bool game_layer_install();
void game_layer_remove();
void game_layer_sync(bool enabled);

inline bool game_layer_client_delivering(const GameClient& client) { return client.frames > 0; }

// The client that is in front: the newest one delivering frames, or the newest connected before the first frame arrives.
inline const GameClient* game_layer_pick_foreground(const std::vector<GameClient>& clients) {
  const GameClient* delivering = nullptr;
  const GameClient* newest = nullptr;
  for (const GameClient& client : clients) {
    if (!newest || client.connected >= newest->connected) newest = &client;
    if (game_layer_client_delivering(client) && (!delivering || client.connected >= delivering->connected)) delivering = &client;
  }
  return delivering ? delivering : newest;
}

inline char game_layer_lower(char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); }
inline bool game_layer_same_exe(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (game_layer_lower(a[i]) != game_layer_lower(b[i])) return false;
  }
  return true;
}
inline bool game_layer_exe_connected(const std::vector<GameClient>& clients, const std::string& exe) {
  if (exe.empty()) return false;
  for (const GameClient& client : clients) {
    if (game_layer_same_exe(client.exe, exe)) return true;
  }
  return false;
}

// Synthetic window handle for a connected game, so the engine's window checks work without an X11 window. The high bits mark
// it as a game client and the low 32 bits are the module's connection number; X11 window ids are 32-bit and never collide.
inline constexpr uintptr_t kGameLayerWindowTag = static_cast<uintptr_t>(0x47414d4500000000ULL);
inline uintptr_t game_layer_window_handle(uint32_t connected) { return kGameLayerWindowTag | connected; }
inline bool game_layer_is_window_handle(uintptr_t window) { return (window & ~static_cast<uintptr_t>(0xffffffffULL)) == kGameLayerWindowTag; }
inline uint32_t game_layer_window_connected(uintptr_t window) { return static_cast<uint32_t>(window & 0xffffffffULL); }
inline const GameClient* game_layer_client_by_connected(const std::vector<GameClient>& clients, uint32_t connected) {
  for (const GameClient& client : clients) {
    if (client.connected == connected) return &client;
  }
  return nullptr;
}

// JSON and shell text helpers for the files the installer writes. Paths are the only values in either file.
inline std::string game_layer_json_escape(const std::string& text) {
  std::string out;
  for (const unsigned char c : text) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (c == '\t') {
      out += "\\t";
    } else if (c < 0x20) {
      char code[8];
      std::snprintf(code, sizeof(code), "\\u%04x", static_cast<unsigned>(c));
      out += code;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

inline std::string game_layer_manifest_text(const std::string& game_dir, int bits = 64) {
  const bool is32 = bits == 32;
  const std::string library = game_layer_json_escape(game_dir + (is32 ? "/32/libbuffrx_game_vk.so" : "/libbuffrx_game_vk.so"));
  const std::string name = is32 ? "VK_LAYER_BUFFRX_game_capture_32" : "VK_LAYER_BUFFRX_game_capture";
  const std::string arch = is32 ? "32" : "64";
  return "{\n"
         "    \"file_format_version\": \"1.2.1\",\n"
         "    \"layer\": {\n"
         "        \"name\": \"" + name + "\",\n"
         "        \"type\": \"GLOBAL\",\n"
         "        \"library_path\": \"" + library + "\",\n"
         "        \"library_arch\": \"" + arch + "\",\n"
         "        \"api_version\": \"1.3.221\",\n"
         "        \"implementation_version\": \"1\",\n"
         "        \"description\": \"BuffrX game capture\",\n"
         "        \"functions\": {\n"
         "            \"vkNegotiateLoaderLayerInterfaceVersion\": \"OBS_Negotiate\"\n"
         "        },\n"
         "        \"enable_environment\": {\n"
         "            \"BUFFRX_GAME\": \"1\"\n"
         "        },\n"
         "        \"disable_environment\": {\n"
         "            \"BUFFRX_GAME_OFF\": \"1\"\n"
         "        }\n"
         "    }\n"
         "}\n";
}

inline std::string game_layer_shell_quote(const std::string& text) {
  std::string out = "'";
  for (const char c : text) {
    if (c == '\'') out += "'\\''";
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

inline std::string game_layer_script_text(const std::string& game_dir, bool with_32bit = false) {
  // With 32-bit libraries installed, literal $LIB lets glibc's dynamic linker pick the matching 64-bit or 32-bit
  // symlink per process (including 32-bit games under a 64-bit Steam/Proton launcher) without wrong-ELF-class warnings.
  const std::string target = with_32bit ? game_dir + "/$LIB/libbuffrx_game_gl.so" : game_dir + "/libbuffrx_game_gl.so";
  return "#!/bin/sh\n"
         "gl_lib=" + game_layer_shell_quote(target) + "\n"
         "if [ -n \"${LD_PRELOAD:-}\" ]; then\n"
         "    LD_PRELOAD=\"$gl_lib:$LD_PRELOAD\"\n"
         "else\n"
         "    LD_PRELOAD=\"$gl_lib\"\n"
         "fi\n"
         "export LD_PRELOAD\n"
         "export BUFFRX_GAME=1\n"
         "exec \"$@\"\n";
}

inline std::string game_layer_strip_slashes(std::string path) {
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
}

inline bool game_layer_path_has_local_bin(const std::string& home, const std::string& path_env) {
  if (home.empty()) return false;
  const std::string wanted = game_layer_strip_slashes(home) + "/.local/bin";
  size_t start = 0;
  while (true) {
    const size_t end = path_env.find(':', start);
    const std::string entry = game_layer_strip_slashes(path_env.substr(start, end == std::string::npos ? std::string::npos : end - start));
    if (entry == wanted) return true;
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return false;
}

inline std::string game_layer_copy_command(const std::string& home, const std::string& path_env) {
  const std::string command = "buffrx-game %command%";
  if (home.empty() || game_layer_path_has_local_bin(home, path_env)) return command;
  return game_layer_strip_slashes(home) + "/.local/bin/" + command;
}

}  // namespace bx
