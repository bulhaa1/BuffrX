// What each press on the share sheet needs before it can run: the clip as it is, one made to fit a size, or the copy a site takes.
// Any row can be pressed after any other, so a file prepared for one place is never sent to another by mistake.
#pragma once

#include <cstdint>
#include <string>

namespace bx::ui {

struct ShareNeed {
  bool fit = false;   // made to fit `limit_mib`
  bool site = false;  // the H.264 copy most sites take
  int limit_mib = 0;
};

// `size_mib` is the size picked on the sheet, 0 for the clip as it is; `discord_mib` the upload limit from Settings.
inline ShareNeed share_need(const std::string& action, bool clip, int64_t source_bytes, int size_mib, int discord_mib, bool site_takes_original) {
  ShareNeed need;
  need.limit_mib = size_mib > 0 ? size_mib : discord_mib;
  if (!clip) return need;  // a picture is never changed
  if (action == "copy") {
    need.fit = size_mib > 0;
  } else if (action == "post") {
    need.fit = size_mib > 0 || source_bytes > static_cast<int64_t>(need.limit_mib) * 1024 * 1024;
  } else {
    need.site = !site_takes_original;
  }
  return need;
}

// Whether a file prepared with these choices is the one `need` asks for. The limit only matters to a file made to fit it.
inline bool share_serves(const ShareNeed& need, bool fit, bool site, int limit_mib) {
  return need.fit == fit && need.site == site && (!need.fit || need.limit_mib == limit_mib);
}

}  // namespace bx::ui
