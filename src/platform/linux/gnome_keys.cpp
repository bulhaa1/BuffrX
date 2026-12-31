#define G_SETTINGS_ENABLE_BACKEND  // to see that this is dconf, not GLib's stand-in that forgets everything
#include "gnome_keys.h"

#include <gio/gsettingsbackend.h>

#include <cstring>
#include <map>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "gnome_keys_math.h"

namespace bx {
namespace {

constexpr char kKeys[] = "org.gnome.settings-daemon.plugins.media-keys";
constexpr char kOne[] = "org.gnome.settings-daemon.plugins.media-keys.custom-keybinding";
constexpr char kList[] = "custom-keybindings";
constexpr char kFolder[] = "/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings/";
constexpr char kMine[] = "buffrx-";

bool is_mine(const std::string& path) { return path.rfind(std::string(kFolder) + kMine, 0) == 0; }

GSettingsSchema* schema(const char* id) {
  GSettingsSchemaSource* source = g_settings_schema_source_get_default();
  return source ? g_settings_schema_source_lookup(source, id, TRUE) : nullptr;  // g_settings_new ends the program over a missing one
}

std::string text_of(GSettings* settings, const char* key) {
  gchar* value = g_settings_get_string(settings, key);
  std::string out = value ? value : "";
  g_free(value);
  return out;
}

std::vector<std::string> paths_in(GSettings* keys) {
  std::vector<std::string> out;
  gchar** list = g_settings_get_strv(keys, kList);
  for (gchar** one = list; one && *one; ++one) out.emplace_back(*one);
  g_strfreev(list);
  return out;
}

// The keys GNOME itself answers to, each with "" for what it does.
void add_desktop_keys(std::map<std::string, std::string>& taken) {
  for (const char* id : {"org.gnome.desktop.wm.keybindings", "org.gnome.shell.keybindings", "org.gnome.mutter.keybindings",
                         "org.gnome.mutter.wayland.keybindings", kKeys}) {
    GSettingsSchema* found = schema(id);
    if (!found) continue;
    GSettings* settings = g_settings_new_full(found, nullptr, nullptr);
    gchar** names = g_settings_schema_list_keys(found);
    for (gchar** name = names; name && *name; ++name) {
      GVariant* value = g_settings_get_value(settings, *name);
      if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) taken.emplace(gnome_accelerator_key(g_variant_get_string(value, nullptr)), "");
      if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING_ARRAY)) {
        const gchar** list = g_variant_get_strv(value, nullptr);
        for (const gchar** one = list; *one; ++one) taken.emplace(gnome_accelerator_key(*one), "");
        g_free(list);
      }
      g_variant_unref(value);
    }
    g_strfreev(names);
    g_object_unref(settings);
    g_settings_schema_unref(found);
  }
}

const char* title_of(const std::string& action) {
  if (action == "save_replay") return "BuffrX: Save a clip";
  if (action == "quick_clip") return "BuffrX: Save a quick clip";
  if (action == "screenshot") return "BuffrX: Take a screenshot";
  if (action == "toggle_record") return "BuffrX: Start or stop recording";
  if (action == "toggle_ui") return "BuffrX: Open or close";
  if (action == "view_clip") return "BuffrX: Open the Timeline";
  if (action == "expand_notification") return "BuffrX: Open the notification";
  return "BuffrX: Add a marker";
}

}  // namespace

bool GnomeKeys::here() {
  char desktop[128] = {0};
  if (read_env("XDG_CURRENT_DESKTOP", desktop, sizeof(desktop)) == 0 || !std::strstr(desktop, "GNOME")) return false;
  GSettingsSchema* keys = schema(kKeys);
  GSettingsSchema* one = schema(kOne);
  bool able = keys && one && g_settings_schema_has_key(keys, kList);
  if (keys) g_settings_schema_unref(keys);
  if (one) g_settings_schema_unref(one);
  if (!able) return false;
  GSettingsBackend* backend = g_settings_backend_get_default();
  able = std::strcmp(G_OBJECT_TYPE_NAME(backend), "DConfSettingsBackend") == 0;
  g_object_unref(backend);
  return able;
}

GnomeKeys::GnomeKeys(std::string command, Settled settled)
    : command_(std::move(command)), settled_(std::move(settled)), keys_(g_settings_new(kKeys)) {}

GnomeKeys::~GnomeKeys() {
  let_go();
  g_settings_sync();  // the last write must not end with the program
  g_object_unref(keys_);
}

void GnomeKeys::write_list(const std::vector<std::string>& mine) {
  const std::vector<std::string> before = paths_in(keys_);
  std::vector<std::string> after;
  for (const std::string& path : before) {
    if (!is_mine(path)) after.push_back(path);
  }
  after.insert(after.end(), mine.begin(), mine.end());
  if (after == before) return;
  std::vector<const gchar*> list;
  for (const std::string& path : after) list.push_back(path.c_str());
  list.push_back(nullptr);
  if (!g_settings_set_strv(keys_, kList, list.data())) BX_LOG_WARN("GNOME's list of custom shortcuts cannot be changed");
}

void GnomeKeys::take(const std::vector<HotkeyBinding>& bindings) {
  std::vector<HotkeyBinding> settled = bindings;
  std::map<std::string, std::string> taken;  // a key, and the command it runs
  for (const std::string& path : paths_in(keys_)) {
    if (is_mine(path)) continue;
    GSettings* one = g_settings_new_with_path(kOne, path.c_str());
    taken.emplace(gnome_accelerator_key(text_of(one, "binding")), text_of(one, "command"));
    g_object_unref(one);
  }
  add_desktop_keys(taken);
  std::vector<std::string> mine;
  const bool writable = g_settings_is_writable(keys_, kList);
  for (HotkeyBinding& binding : settled) {
    binding.registered = false;
    if (!binding.valid) continue;
    const std::string accelerator = gnome_accelerator(binding.modifiers, binding.virtual_key), option = action_switch(binding.action);
    if (accelerator.empty() || option.empty()) {
      binding.problem = "this keyboard has no such key";
      continue;
    }
    if (const auto used = taken.find(gnome_accelerator_key(accelerator)); used != taken.end()) {
      // One the person made for BuffrX by hand does the job already.
      binding.registered = gnome_command_ours(used->second, option);
      binding.problem = binding.registered ? "" : "in use by a GNOME shortcut";
      continue;
    }
    if (!writable) {
      binding.problem = "this computer does not let shortcuts be changed";
      continue;
    }
    const std::string path = std::string(kFolder) + kMine + binding.action + "/";
    GSettings* one = g_settings_new_with_path(kOne, path.c_str());
    const bool written = g_settings_set_string(one, "name", title_of(binding.action)) &&
                         g_settings_set_string(one, "command", (command_ + " " + option).c_str()) &&
                         g_settings_set_string(one, "binding", accelerator.c_str());
    g_object_unref(one);
    if (!written) {
      binding.problem = "GNOME did not keep this shortcut";
      continue;
    }
    taken.emplace(gnome_accelerator_key(accelerator), command_ + " " + option);
    mine.push_back(path);
    binding.registered = true;
    binding.problem.clear();
  }
  write_list(mine);
  settled_(std::move(settled));
}

void GnomeKeys::let_go() {
  std::vector<std::string> gone;
  for (const std::string& path : paths_in(keys_)) {
    if (is_mine(path)) gone.push_back(path);
  }
  write_list({});
  for (const std::string& path : gone) {
    GSettings* one = g_settings_new_with_path(kOne, path.c_str());
    for (const char* key : {"name", "command", "binding"}) g_settings_reset(one, key);
    g_object_unref(one);
  }
}

// GNOME runs the command of a shortcut again for every repeat of a held key. The margin is for how unevenly programs start.
uint32_t key_repeat_wait_ms() {
  constexpr uint32_t kMargin = 300, kUsual = 600;
  GSettingsSchema* found = schema("org.gnome.desktop.peripherals.keyboard");
  if (!found) return kUsual + kMargin;
  GSettings* keyboard = g_settings_new_full(found, nullptr, nullptr);
  const uint32_t delay = g_settings_get_boolean(keyboard, "repeat") ? g_settings_get_uint(keyboard, "delay") + kMargin : 0;
  g_object_unref(keyboard);
  g_settings_schema_unref(found);
  return delay;
}

}  // namespace bx
