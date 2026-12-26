// Whether any connected display supports Windows HDR (advanced colour).
#pragma once

#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace bx {

// A failed query reads as supported so the settings row is never hidden by mistake.
inline bool hdr_display_supported_from(const std::vector<bool>& per_display, bool known) {
  if (!known) return true;
  for (const bool supported : per_display) {
    if (supported) return true;
  }
  return false;
}

#ifdef _WIN32
inline bool any_display_supports_hdr(bool& known) {
  known = false;
  UINT32 path_count = 0;
  UINT32 mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) return true;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  // The topology argument is only for QDC_DATABASE_CURRENT; any other flag fails with it.
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) !=
      ERROR_SUCCESS) {
    return true;
  }
  known = true;
  std::vector<bool> per_display;
  per_display.reserve(path_count);
  for (UINT32 index = 0; index < path_count; ++index) {
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info{};
    info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    info.header.size = sizeof(info);
    info.header.adapterId = paths[index].targetInfo.adapterId;
    info.header.id = paths[index].targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&info.header) != ERROR_SUCCESS) {
      known = false;
      return true;
    }
    per_display.push_back(info.advancedColorSupported != 0);
  }
  return hdr_display_supported_from(per_display, known);
}
#else
// No screen here can be recorded in HDR yet (query_selected_display_hdr), so no setting offers it.
inline bool any_display_supports_hdr(bool& known) {
  known = true;
  return false;
}
#endif

}  // namespace bx
