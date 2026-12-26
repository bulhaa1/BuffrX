// Where a package keeps libobs and what it brings: OBS's own layout on Windows (tools/prepare-runtime.ps1), an installed prefix on
// Linux (tools/linux/build-runtime.sh). Paths go to libobs, so they have forward slashes.
#pragma once

#include <string>
#include <vector>

#include "../shared/fs.h"

namespace bx {

struct RuntimeModule {
  const char* name;
  bool required;
};

#ifdef _WIN32
inline constexpr const char* kMuxerName = "obs-ffmpeg-mux.exe";
inline constexpr const char* kShareHelperName = "buffrx-share.exe";
inline std::string runtime_core_data(const std::string& root) { return root + "/data/libobs/"; }
inline std::string runtime_graphics_module(const std::string& root) { return root + "/bin/64bit/libobs-d3d11.dll"; }
inline std::string runtime_module_file(const std::string& root, const std::string& name) { return root + "/obs-plugins/64bit/" + name + ".dll"; }
inline std::string runtime_module_data(const std::string& root, const std::string& name) { return root + "/data/obs-plugins/" + name + "/"; }
inline std::vector<RuntimeModule> runtime_modules() {
  return {{"win-capture", true}, {"win-wasapi", true}, {"obs-ffmpeg", true},   {"obs-nvenc", false},
          {"obs-qsv11", false},  {"obs-x264", false},  {"obs-filters", false}, {"image-source", false}};
}
inline constexpr int kLevelsToRuntimeRoot = 2;  // bin/64bit
#else
inline constexpr const char* kMuxerName = "obs-ffmpeg-mux";
inline constexpr const char* kShareHelperName = "buffrx-share";
inline std::string runtime_core_data(const std::string& root) { return root + "/share/obs/libobs/"; }
inline std::string runtime_graphics_module(const std::string& root) { return root + "/lib/libobs-opengl.so"; }
inline std::string runtime_module_file(const std::string& root, const std::string& name) { return root + "/lib/obs-modules/core/" + name + ".so"; }
inline std::string runtime_module_data(const std::string& root, const std::string& name) { return root + "/share/obs/obs-modules/core/" + name + "/"; }
// Both captures are optional: a Wayland desktop needs the PipeWire one, an X11 desktop the other.
inline std::vector<RuntimeModule> runtime_modules() {
  return {{"linux-pipewire", false}, {"linux-capture", false}, {"linux-pulseaudio", true}, {"obs-ffmpeg", true}, {"obs-nvenc", false},
          {"obs-qsv11", false},      {"obs-x264", false},      {"obs-filters", false},     {"image-source", false},
          {"linux-game-capture", false}};
}
inline constexpr int kLevelsToRuntimeRoot = 1;  // bin
#endif

// The runtime root of a package, from the folder its engine is in. Empty when that folder is not in a package.
inline std::string packaged_runtime_root(std::string folder) {
  while (folder.size() > 1 && (folder.back() == '/' || folder.back() == fs::kSep)) folder.pop_back();
  for (int level = 0; level < kLevelsToRuntimeRoot; ++level) {
    const size_t slash = folder.find_last_of(fs::kSep);
    if (slash == std::string::npos || slash == 0) return std::string();
    folder.resize(slash);
  }
  return fs::exists(runtime_core_data(folder)) ? folder : std::string();
}

}  // namespace bx
