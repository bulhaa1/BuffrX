// A program's icon as its package installed it: the desktop file that starts the program names it, the icon folders hold it.
#include "../../engine/program_icon.h"

#include <gio/gdesktopappinfo.h>

#include "../../engine/media.h"
#include "../../shared/fs.h"

namespace bx {
namespace {

std::string base_name(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }

std::string icon_name_of(const std::string& program) {
  std::string name;
  GList* apps = g_app_info_get_all();
  for (GList* item = apps; item && name.empty(); item = item->next) {
    GAppInfo* app = G_APP_INFO(item->data);
    const char* starts = g_app_info_get_executable(app);
    GIcon* icon = g_app_info_get_icon(app);
    if (!starts || !icon || base_name(starts) != program) continue;
    if (gchar* text = g_icon_to_string(icon)) {
      name = text;
      g_free(text);
    }
  }
  g_list_free_full(apps, g_object_unref);
  return name;
}

}  // namespace

bool program_icon(const std::string& program_path, int box, std::vector<uint8_t>& bgra, int& width, int& height) {
  const std::string name = icon_name_of(base_name(program_path));
  if (name.empty()) return false;
  std::string error;
  if (name.front() == '/') return media_decode_image(name, box, bgra, width, height, error);
  // shortcut: PNG icons only, in the folder every theme falls back to; a program that ships an SVG alone keeps BuffrX's own glyph.
  std::vector<std::string> roots = {std::string(g_get_user_data_dir())};
  for (const gchar* const* folder = g_get_system_data_dirs(); *folder; ++folder) roots.push_back(*folder);
  for (const std::string& root : roots) {
    for (const char* size : {"64x64", "128x128", "48x48", "256x256", "32x32"}) {
      const std::string file = root + "/icons/hicolor/" + size + "/apps/" + name + ".png";
      if (fs::exists(file)) return media_decode_image(file, box, bgra, width, height, error);
    }
    if (fs::exists(root + "/pixmaps/" + name + ".png")) return media_decode_image(root + "/pixmaps/" + name + ".png", box, bgra, width, height, error);
  }
  return false;
}

}  // namespace bx
