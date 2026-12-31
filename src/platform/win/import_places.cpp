// Where other clip apps keep their settings on Windows. Reads only.
#include "../../engine/import_clips.h"

#include <initguid.h>
#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include "../../shared/files.h"

namespace bx {

namespace {

// A folder in HKCU, as text or, the way NVIDIA stores it, as UTF-16 bytes.
std::string registry_folder(const wchar_t* key, const wchar_t* name) {
  std::wstring value(4096, L'\0');
  DWORD bytes = static_cast<DWORD>((value.size() - 1) * sizeof(wchar_t)), type = 0;
  if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ | RRF_RT_REG_BINARY, &type, value.data(), &bytes) != ERROR_SUCCESS) {
    return {};
  }
  return wide_to_utf8(value.c_str());  // up to the first zero, whether or not the bytes ended with one
}

std::string known_folder(REFKNOWNFOLDERID id) {
  PWSTR wide = nullptr;
  std::string path;
  if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &wide)) && wide) path = wide_to_utf8(wide);
  CoTaskMemFree(wide);
  return path;
}

std::string environment(const char* name) {
  char value[2048];
  const size_t length = read_env(name, value, sizeof(value));
  return length > 0 && length < sizeof(value) ? std::string(value, length) : std::string();
}

}  // namespace

ImportPlaces import_places() {
  ImportPlaces places;
  std::string roaming;
  if (!environment("BUFFRX_DATA_ROOT").empty()) {
    // A test engine never reads the person's own folders: it gets a made-up set, or nothing.
    const std::string root = environment("BUFFRX_TEST_IMPORT_ROOT");
    if (root.empty()) return places;
    places.videos = root + "\\Videos";
    places.nvidia = root + "\\NVIDIA";
    places.system_drive = root;
    places.drives = {root + "\\Drive"};
    roaming = root + "\\Roaming";
  } else {
    places.videos = known_folder(FOLDERID_Videos);
    places.captures = known_folder(FOLDERID_AppCaptures);
    places.nvidia = registry_folder(L"Software\\NVIDIA Corporation\\Global\\ShadowPlay\\NVSPCAPS", L"DefaultPathW");
    places.amd = registry_folder(L"Software\\AMD\\DVR", L"CaptureFileOutput");
    places.system_drive = environment("SystemDrive");
    roaming = known_folder(FOLDERID_RoamingAppData);
    // Disks inside this PC only: a network drive that is off would hold the search up for half a minute.
    const DWORD letters = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
      const std::string drive = std::string(1, static_cast<char>('A' + i)) + ":";
      if ((letters & (1u << i)) && GetDriveTypeA((drive + "\\").c_str()) == DRIVE_FIXED) places.drives.push_back(drive);
    }
  }
  places.medal_config = roaming + "\\Medal";
  places.obs_configs = {roaming + "\\obs-studio"};
  places.streamlabs_config = roaming + "\\slobs-client";
  return places;
}

}  // namespace bx
