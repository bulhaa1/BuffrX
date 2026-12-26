// The saved-clips folder layout ("Layout A", decided with the owner 2026-11-16) and the one-time tidy that brings an older
// folder to it.
//
//   <clips>\<Game>\       replays, recordings and edits of one game (an edit is "<name> (edit).ext" beside its source)
//   <clips>\Desktop\      what a display capture saved (it was "Display Capture")
//   <clips>\Received\     clips and screenshots a friend sent (it was "Shared with me")
//   <clips>\Timeline\     the Timeline's own temporary footage (it was "sessions")
//   <screenshots>\        screenshots, one level of game folders, and Received\
//
// The planning is pure, so tests can hold it to what it must never do: it moves and renames, it never deletes, it never
// overwrites, and it leaves a file where it is when it cannot tell where the file belongs. library_layout.cpp does the
// disk work, and only ever by rename on the same volume.
#pragma once

#include <cctype>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../shared/fs.h"

namespace bx {

inline constexpr const char* kTimelineFolder = "Timeline";
inline constexpr const char* kLegacySessionsFolder = "sessions";
inline constexpr const char* kDesktopFolder = "Desktop";
inline constexpr const char* kLegacyDisplayFolder = "Display Capture";
inline constexpr const char* kReceivedFolder = "Received";
inline constexpr const char* kLegacyReceivedFolder = "Shared with me";
inline constexpr const char* kLegacyEditsFolder = "Edits";
inline constexpr const char* kLegacyRecordingsFolder = "Recordings";

// How many times the layout has been brought up to date; written to <data root>\layout.json when a pass ends clean.
inline constexpr int kLayoutVersion = 2;

inline std::string layout_lower(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

inline bool layout_same(const std::string& a, const std::string& b) { return layout_lower(a) == layout_lower(b); }

// A folder that is not a game's: the library lists it by its own rule, and an edit is never filed in it.
inline bool layout_reserved_folder(const std::string& name) {
  if (name.empty() || name[0] == '.') return true;
  for (const char* reserved : {kLegacyEditsFolder, kLegacyRecordingsFolder, "Screenshots", kTimelineFolder, kLegacySessionsFolder,
                               kLegacyDisplayFolder, kLegacyReceivedFolder, kReceivedFolder}) {
    if (layout_same(name, reserved)) return true;
  }
  return false;
}

// What names the folder of a clip saved from a display capture: the game on screen, never the display's own name ("Display 1
// (Primary)", which is what put every clip of every game into one folder). The game seen last keeps naming saves for `span_ms`
// after it left the foreground (the buffer holds that long, and a save from the panel has the panel in front); a different
// game replaces it, and with none seen the folder is Desktop.
struct FolderSubject {
  std::string title;
  unsigned seen_ms = 0;
};

inline std::string folder_subject_update(FolderSubject& subject, const std::string& game_now, unsigned now_ms, unsigned span_ms) {
  if (!game_now.empty()) {
    subject.title = game_now;
    subject.seen_ms = now_ms;
  } else if (!subject.title.empty() && now_ms - subject.seen_ms >= span_ms) {
    subject.title.clear();
  }
  return subject.title;
}

// An edit sits beside the clip it came from: the clip's stem, then " (edit)".
inline std::string edit_stem(const std::string& source_stem) { return source_stem + " (edit)"; }

// The stem an edit came from, or "" when the stem is not an edit's. Reads both spellings: "<stem> (edit)" with the
// " (1)" a name clash adds, and the older "<stem>-edit" with its "-2".
inline std::string edit_source_stem(const std::string& stem) {
  const std::string lower = layout_lower(stem);
  const size_t at = lower.rfind(" (edit)");
  if (at != std::string::npos && at > 0) {
    const std::string tail = lower.substr(at + 7);
    bool clash = tail.empty();
    if (!clash && tail.size() >= 4 && tail.rfind(" (", 0) == 0 && tail.back() == ')') {
      clash = true;
      for (size_t i = 2; i + 1 < tail.size(); ++i) clash = clash && std::isdigit(static_cast<unsigned char>(tail[i])) != 0;
    }
    if (clash) return stem.substr(0, at);
  }
  size_t end = lower.size();
  size_t digits = end;
  while (digits > 0 && std::isdigit(static_cast<unsigned char>(lower[digits - 1]))) --digits;
  if (digits < end && digits > 0 && lower[digits - 1] == '-') end = digits - 1;  // "-edit-2": drop the "-2"
  if (end >= 5 && lower.compare(end - 5, 5, "-edit") == 0 && end > 5) return stem.substr(0, end - 5);
  return std::string();
}

inline bool is_edit_stem(const std::string& stem) { return !edit_source_stem(stem).empty(); }

// `path` with the folder `old_root` swapped for `new_root`, when it is inside it (either slash, any case). A session
// index keeps absolute chunk paths, so a renamed Timeline folder has to be written into every one of them.
inline bool rebase_path(const std::string& path, const std::string& old_root, const std::string& new_root, std::string& out) {
  std::string root = old_root;
  while (root.size() > 3 && (root.back() == '\\' || root.back() == '/')) root.pop_back();
  if (root.empty() || path.size() <= root.size() + 1) return false;
  for (size_t i = 0; i < root.size(); ++i) {
    char a = static_cast<char>(std::tolower(static_cast<unsigned char>(path[i])));
    char b = static_cast<char>(std::tolower(static_cast<unsigned char>(root[i])));
    if (a == '/') a = '\\';
    if (b == '/') b = '\\';
    if (a != b) return false;
  }
  if (path[root.size()] != '\\' && path[root.size()] != '/') return false;
  std::string base = new_root;
  while (base.size() > 3 && (base.back() == '\\' || base.back() == '/')) base.pop_back();
  out = base + path.substr(root.size());
  return true;
}

// ---------------------------------------------------------------- the one-time tidy

enum class LayoutRoot { clips, shots };

struct LayoutFile {
  std::string folder;  // relative to its root: "" at the root, else the one folder level it sits in
  std::string name;    // with its extension
};

// What a scan of the two roots found: the folders directly under each, and the files at each root and one level down.
struct LayoutSnapshot {
  std::vector<std::string> clip_folders;
  std::vector<LayoutFile> clip_files;
  std::vector<std::string> shot_folders;
  std::vector<LayoutFile> shot_files;
};

struct LayoutMove {
  LayoutRoot from_root = LayoutRoot::clips;
  std::string from_folder;
  std::string name;
  LayoutRoot to_root = LayoutRoot::clips;
  std::string to_folder;
};

struct LayoutRename {
  LayoutRoot root = LayoutRoot::clips;
  std::string from;
  std::string to;
};

struct LayoutPlan {
  std::vector<LayoutRename> renames;  // a whole folder takes its new name (nothing of that name was there)
  std::vector<LayoutMove> moves;      // one file to another folder; the old folder goes only if it ends up empty
  std::vector<LayoutRename> empties;  // a folder emptied by `moves`, removed only if nothing is left in it
  std::vector<std::string> left;      // what was recognised and left alone, and why: for the log
};

inline std::string layout_extension(const std::string& name) {
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? std::string() : layout_lower(name.substr(dot));
}
inline std::string layout_stem(const std::string& name) {
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}
inline bool layout_is_image(const std::string& name) {
  const std::string ext = layout_extension(name);
  return ext == ".png" || ext == ".jpg" || ext == ".jpeg";
}
inline bool layout_is_video(const std::string& name) {
  const std::string ext = layout_extension(name);
  return ext == ".mp4" || ext == ".mkv" || ext == ".mov" || ext == ".avi" || ext == ".webm";
}

namespace layout_detail {

inline bool has_folder(const std::vector<std::string>& folders, const char* name) {
  for (const std::string& folder : folders) {
    if (layout_same(folder, name)) return true;
  }
  return false;
}

// The folder a legacy folder's files end up in.
inline std::string renamed_folder(LayoutRoot root, const std::string& folder) {
  if (root == LayoutRoot::clips && layout_same(folder, kLegacyDisplayFolder)) return kDesktopFolder;
  if (layout_same(folder, kLegacyReceivedFolder)) return kReceivedFolder;
  return folder;
}

}  // namespace layout_detail

// What a pass over the two roots would do. Never a delete, never an overwrite (the executor picks a free name for a
// clash), and a file whose home is not certain is listed in `left` and stays.
inline LayoutPlan plan_layout(const LayoutSnapshot& snapshot) {
  using namespace layout_detail;
  LayoutPlan plan;
  struct Legacy {
    LayoutRoot root;
    const char* from;
    const char* to;
  };
  const Legacy legacy[] = {{LayoutRoot::clips, kLegacyDisplayFolder, kDesktopFolder},
                           {LayoutRoot::clips, kLegacyReceivedFolder, kReceivedFolder},
                           {LayoutRoot::shots, kLegacyReceivedFolder, kReceivedFolder}};
  for (const Legacy& item : legacy) {
    const std::vector<std::string>& folders = item.root == LayoutRoot::clips ? snapshot.clip_folders : snapshot.shot_folders;
    const std::vector<LayoutFile>& files = item.root == LayoutRoot::clips ? snapshot.clip_files : snapshot.shot_files;
    std::string existing;
    for (const std::string& folder : folders) {
      if (layout_same(folder, item.from)) existing = folder;
    }
    if (existing.empty()) continue;
    if (!has_folder(folders, item.to)) {
      plan.renames.push_back({item.root, existing, item.to});
      continue;
    }
    // Both folders exist (the new name was made first, or a person made it): file by file, and the old one goes only if
    // it is empty afterwards.
    for (const LayoutFile& file : files) {
      if (layout_same(file.folder, existing)) plan.moves.push_back({item.root, existing, file.name, item.root, item.to});
    }
    plan.empties.push_back({item.root, existing, std::string()});
  }

  // An edit goes beside the clip it came from, when exactly one place holds a clip of that name.
  for (const LayoutFile& edit : snapshot.clip_files) {
    if (!layout_same(edit.folder, kLegacyEditsFolder)) continue;
    const std::string source = edit_source_stem(layout_stem(edit.name));
    if (source.empty()) {
      plan.left.push_back(std::string(kLegacyEditsFolder) + fs::kSep + edit.name + ": not named like an edit, no source to follow");
      continue;
    }
    const bool image = layout_is_image(edit.name);
    const bool video = layout_is_video(edit.name);
    if (!image && !video) continue;
    const LayoutRoot root = image ? LayoutRoot::shots : LayoutRoot::clips;
    const std::vector<LayoutFile>& candidates = image ? snapshot.shot_files : snapshot.clip_files;
    std::string where;
    int found = 0;
    for (const LayoutFile& candidate : candidates) {
      // A game's folder, the root a loose clip sits in, or Display Capture (which becomes Desktop): never Edits, Recordings,
      // Received or Timeline, whose files are not the source of anything.
      const bool display = root == LayoutRoot::clips && layout_same(candidate.folder, kLegacyDisplayFolder);
      if (!candidate.folder.empty() && layout_reserved_folder(candidate.folder) && !display) continue;
      if (image ? !layout_is_image(candidate.name) : !layout_is_video(candidate.name)) continue;
      if (!layout_same(layout_stem(candidate.name), source)) continue;
      if (is_edit_stem(layout_stem(candidate.name))) continue;  // an edit of an edit follows the original, not this one
      if (found == 0 || !layout_same(where, candidate.folder)) ++found;
      where = candidate.folder;
    }
    if (found != 1) {
      plan.left.push_back(std::string(kLegacyEditsFolder) + fs::kSep + edit.name +
                          (found == 0 ? ": no clip of that name to follow" : ": more than one clip of that name"));
      continue;
    }
    plan.moves.push_back({LayoutRoot::clips, edit.folder, edit.name, root, renamed_folder(root, where)});
  }
  // Recordings stay in the Recordings folder: that is where new manual recordings are saved, so the tidy must
  // never move them into Desktop. The emptied Edits folder goes only if nothing is left in it.
  for (const std::string& folder : snapshot.clip_folders) {
    if (layout_same(folder, kLegacyEditsFolder)) plan.empties.push_back({LayoutRoot::clips, folder, std::string()});
  }
  return plan;
}

// ---------------------------------------------------------------- the disk work (library_layout.cpp)

struct LayoutRoots {
  std::string clips_dir;
  std::string shots_dir;
};

struct LayoutReport {
  int renamed = 0;  // whole folders renamed
  int moved = 0;    // files moved
  int left = 0;     // recognised and left where they are
  int failed = 0;   // refused by the disk (held, another volume): the pass is repeated at the next start
  std::vector<std::pair<std::string, std::string>> done;  // every rename and move as (from, to), written to layout-moves.json
};

// The folders directly under each root and the files at the root and one level down, never reading into the folders that
// belong to something else (Screenshots, Timeline, Recordings, Received) or a hidden one.
LayoutSnapshot layout_scan(const LayoutRoots& roots);

// Does a plan by rename. `keep` holds lower-case paths that must not move (a clip a live share link names).
LayoutReport layout_apply(const LayoutRoots& roots, const LayoutPlan& plan, const std::set<std::string>& keep);

// `<base>\sessions` becomes `<base>\Timeline`, and every session index names the new folder in its chunk paths. When the
// rename cannot be done false comes back and the Timeline keeps using the old folder (sessions_dir).
bool layout_timeline_root(const std::string& base_dir, LayoutReport& report);

// Whether the one-time pass has already run clean for this clips folder (<data root>\layout.json lists the folders tidied). A clips
// folder the person points BuffrX at later is a folder never tidied, and is tidied once too.
bool layout_current(const std::string& data_root, const std::string& clips_dir);

// The whole one-time pass, at start-up before the library and the session store open: the Timeline folder, the folders that
// change their name, and the edits that follow their clips. A pass that finishes with no failure writes layout.json and is
// not run again.
LayoutReport layout_tidy(const LayoutRoots& roots, const std::string& base_dir, const std::string& data_root);

}  // namespace bx
