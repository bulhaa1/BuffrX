#include "../../engine/update_math.h"

#include "../../shared/fs.h"

#include <cstdio>
#include <string>

namespace bx {

// <package root>/package, where package root is the parent of the engine's own folder:
// /usr/lib/buffrx for system packages, the unpacked folder for the archive, the AppImage mount root.
UpdatePackage update_package_kind() {
  static const UpdatePackage kind = [] {
    const std::string exe = fs::executable_path();
    const size_t exe_slash = exe.find_last_of('/');
    if (exe_slash == std::string::npos) return UpdatePackage::archive;
    const std::string folder = exe.substr(0, exe_slash);
    const size_t folder_slash = folder.find_last_of('/');
    if (folder_slash == std::string::npos) return UpdatePackage::archive;
    const std::string package_file = folder.substr(0, folder_slash) + "/package";
    std::string word;
    if (FILE* file = std::fopen(package_file.c_str(), "rb")) {
      char text[64];
      const size_t got = std::fread(text, 1, sizeof(text), file);
      word.assign(text, got);
      std::fclose(file);
    }
    return parse_update_package(word);
  }();
  return kind;
}

}  // namespace bx
