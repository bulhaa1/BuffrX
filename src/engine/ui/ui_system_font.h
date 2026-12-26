// Where the system keeps a face for the characters JetBrains Mono does not have.
#pragma once

#include <cstdlib>
#include <string>
#include <vector>

#include "../../shared/fs.h"

namespace bx::ui {

enum class SystemFace { text, japanese, korean, chinese, symbols, reading };

// A file of that face, or "" when the system has none.
inline std::string system_font(SystemFace face) {
  std::vector<std::string> files;
#ifdef _WIN32
  const char* windows = std::getenv("SystemRoot");
  const std::string folder = std::string(windows ? windows : "C:\\Windows") + "\\Fonts\\";
  switch (face) {
    case SystemFace::text: files = {folder + "segoeui.ttf"}; break;
    case SystemFace::japanese: files = {folder + "YuGothM.ttc"}; break;
    case SystemFace::korean: files = {folder + "malgun.ttf"}; break;
    case SystemFace::chinese: files = {folder + "msyh.ttc"}; break;
    case SystemFace::symbols: files = {folder + "seguisym.ttf"}; break;
    case SystemFace::reading: files = {folder + "verdana.ttf"}; break;
  }
#else
  // shortcut: the places Debian, Fedora, Arch, openSUSE and a Flatpak keep the common faces; ask fontconfig when a distribution is missed.
  const std::vector<std::string> cjk = {"opentype/noto/NotoSansCJK-Regular.ttc", "google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc",
                                        "google-noto-sans-cjk-vf-fonts/NotoSansCJK-VF.ttc", "noto-cjk/NotoSansCJK-Regular.ttc",
                                        "truetype/NotoSansCJK-Regular.ttc"};
  const std::vector<std::string> sans = {"truetype/dejavu/DejaVuSans.ttf", "dejavu-sans-fonts/DejaVuSans.ttf", "TTF/DejaVuSans.ttf",
                                         "truetype/DejaVuSans.ttf", "truetype/noto/NotoSans-Regular.ttf", "google-noto/NotoSans-Regular.ttf",
                                         "google-noto-vf/NotoSans[wght].ttf", "noto/NotoSans-Regular.ttf", "liberation-sans/LiberationSans-Regular.ttf",
                                         "liberation/LiberationSans-Regular.ttf"};
  const bool east_asian = face == SystemFace::japanese || face == SystemFace::korean || face == SystemFace::chinese;
  for (const char* folder : {"/usr/share/fonts/", "/run/host/fonts/"})
    for (const std::string& file : east_asian ? cjk : sans) files.push_back(folder + file);
#endif
  for (const std::string& file : files)
    if (fs::exists(file)) return file;
  return std::string();
}

}  // namespace bx::ui
