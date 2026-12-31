#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "../shared/l10n.h"
#include "capture_enum.h"
#include "game_watch.h"

namespace bx {
inline int notice_seconds(int64_t seconds) { return static_cast<int>(std::clamp<int64_t>(seconds, 1, 30)); }
// A controller chord is stored as "Pad:RB+VIEW" and shown without the prefix.
inline std::string display_shortcut(const std::string& raw) {
  if (raw.size() > 4 && (raw[0] == 'P' || raw[0] == 'p') && (raw[1] == 'a' || raw[1] == 'A') &&
      (raw[2] == 'd' || raw[2] == 'D') && raw[3] == ':') {
    // The button to hold comes first, as everywhere else a chord is shown.
    std::string text = raw.substr(4);
    if (const size_t at = text.find("+VIEW"); at != std::string::npos) text = "VIEW+" + text.erase(at, 5);
    return text;
  }
  return raw;
}
inline uint32_t marker_elapsed_ms(uint32_t tick, uint32_t session_start) { return tick - session_start; }

// Alt-tabbing cannot change the owner of a fixed capture. Match the executable because a title can
// change on every map. Display and automatic capture can follow a different game into the foreground.
inline bool notice_matches_capture(const std::string& mode, bool automatic, const std::string& window,
                                   const std::string& game, const std::string& exe) {
  if (automatic || (mode != "game" && mode != "window")) return true;
  const auto& id = mode == "game" ? game : window;
  const size_t colon = id.rfind(':');
  if (colon == std::string::npos) return true;
  return normalized_exe_name(decode_window_part(id.substr(colon + 1))) == normalized_exe_name(exe);
}

enum class SaveKind { clip, shot, recording };
struct NoticeFile {
  std::string path;
  SaveKind kind;
};

// Only completed saves belong in a recap. Keep the identity, never guess from the newest library row.
struct NoticeData {
  std::string game, session, marker;
  std::vector<NoticeFile> files;
  void add(const std::string& path, SaveKind kind) {
    if (path.empty()) return;
    for (const auto& item : files) if (item.path == path) return;
    files.push_back({path, kind});
  }
  int count(SaveKind kind) const {
    return static_cast<int>(std::count_if(files.begin(), files.end(), [kind](const auto& f) { return f.kind == kind; }));
  }
  bool recap() const { return !game.empty() && !files.empty(); }
  bool expandable() const { return !recap() && (!files.empty() || (!session.empty() && !marker.empty())); }
};
// "under 1 min", "42 min", "2 h 5 min"
inline std::string recap_time(uint64_t ms) {
  const uint64_t minutes = ms / 60000;
  if (!minutes) return tr("under 1 min");
  const std::string rest = trf("{n} min", {{"n", std::to_string(minutes % 60)}});
  if (minutes < 60) return rest;
  const std::string hours = trf("{n} h", {{"n", std::to_string(minutes / 60)}});
  return minutes % 60 ? hours + " " + rest : hours;
}
// "2 clips, 1 screenshot"
inline std::string recap_counts(const NoticeData& data) {
  std::string counts;
  const auto count = [&](const std::string& words) { counts += (counts.empty() ? "" : ", ") + words; };
  if (const int n = data.count(SaveKind::clip)) count(trn("{n} clip", "{n} clips", n));
  if (const int n = data.count(SaveKind::recording)) count(trn("{n} recording", "{n} recordings", n));
  if (const int n = data.count(SaveKind::shot)) count(trn("{n} screenshot", "{n} screenshots", n));
  return counts;
}
}  // namespace bx
