// The disk half of library_layout.h: scanning the two roots, doing a plan by rename, and the Timeline folder's rename.
//
// Everything here is a rename on the same volume. A file that cannot be renamed (another volume, a program holding it) is
// left where it is and said so in the log; nothing is copied and nothing is deleted, and a name already taken is never
// written over: the file takes a free one ("name (2).mp4").
#include "library_layout.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <set>

#include "audio_layout.h"
#include "capacity_memory.h"
#include "session_store.h"
#include "../shared/files.h"
#include "../shared/json.h"
#include "../shared/log.h"

namespace bx {

namespace {

bool exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool is_directory(const std::string& path) {
  const DWORD attributes = GetFileAttributesA(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string join(const std::string& directory, const std::string& name) {
  return name.empty() ? directory : directory + "\\" + name;
}

const std::string& root_of(const LayoutRoots& roots, LayoutRoot root) {
  return root == LayoutRoot::clips ? roots.clips_dir : roots.shots_dir;
}

void list_directory(const std::string& directory, std::vector<std::string>& folders, std::vector<std::string>& files) {
  WIN32_FIND_DATAA entry{};
  HANDLE find = FindFirstFileA((directory + "\\*").c_str(), &entry);
  if (find == INVALID_HANDLE_VALUE) return;
  do {
    const std::string name = entry.cFileName;
    if (name == "." || name == "..") continue;
    if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;  // a link out of the tree is never followed
    (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? folders : files).push_back(name);
  } while (FindNextFileA(find, &entry));
  FindClose(find);
}

// A name the library never lists and a sidecar is not a clip: neither is the source of anything.
bool partial_name(const std::string& name) {
  const std::string lower = layout_lower(name);
  const std::string sidecar = kAudioLayoutSuffix;
  const bool labels = lower.size() >= sidecar.size() && lower.compare(lower.size() - sidecar.size(), sidecar.size(), sidecar) == 0;
  return labels || lower.find(".part") != std::string::npos || lower.find(".trim.") != std::string::npos;
}

bool make_directory(const std::string& path) {
  if (is_directory(path)) return true;
  const size_t cut = path.find_last_of('\\');
  if (cut != std::string::npos && cut > 2 && !is_directory(path.substr(0, cut))) CreateDirectoryA(path.substr(0, cut).c_str(), nullptr);
  return CreateDirectoryA(path.c_str(), nullptr) != FALSE || is_directory(path);
}

// A rename, never a copy: MOVEFILE_COPY_ALLOWED is left off, so another volume refuses instead of duplicating and then
// deleting. A program holding the file for a moment is waited out.
bool rename_path(const std::string& from, const std::string& to) {
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
    const DWORD error = GetLastError();
    if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) return false;
    Sleep(100);
  }
  return false;
}

// A name nothing is called yet in `directory`: the file's own, else "stem (2).ext".
std::string free_name(const std::string& directory, const std::string& name) {
  if (!exists(join(directory, name))) return name;
  const std::string stem = layout_stem(name);
  const std::string extension = name.substr(stem.size());
  for (int counter = 2; counter < 1000; ++counter) {
    const std::string candidate = stem + " (" + std::to_string(counter) + ")" + extension;
    if (!exists(join(directory, candidate))) return candidate;
  }
  return std::string();
}

bool inside(const std::string& path_lower, const std::string& folder) {
  const std::string prefix = layout_lower(folder) + "\\";
  return path_lower.compare(0, prefix.size(), prefix) == 0;
}

// One file to its new place, with the track labels that belong to it. False when the file stayed.
bool move_file(const std::string& from, const std::string& directory, const std::string& name, std::string& landed) {
  if (!make_directory(directory)) return false;
  const std::string target_name = free_name(directory, name);
  if (target_name.empty()) return false;
  const std::string to = join(directory, target_name);
  if (!rename_path(from, to)) return false;
  const std::string sidecar = from + kAudioLayoutSuffix;
  if (exists(sidecar) && !exists(to + kAudioLayoutSuffix) && !rename_path(sidecar, to + kAudioLayoutSuffix)) {
    BX_LOG_WARN("the audio track labels did not follow %s", to.c_str());
  }
  landed = to;
  return true;
}

std::string read_text(const std::string& path) {
  std::string text;
  if (FILE* file = std::fopen(path.c_str(), "rb")) {
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
    std::fclose(file);
  }
  return text;
}

// Every session index under `root` names its chunks by absolute path: the ones under `old_root` are written again under
// `root`. Reads and writes the index's own JSON, never loads a session (loading recovers chunks, and a path that has not
// been rebased yet would make every chunk look unknown). Returns how many indexes changed.
int rebase_session_indexes(const std::string& root, const std::string& old_root) {
  std::vector<std::string> folders, files;
  list_directory(root, folders, files);
  int changed_count = 0;
  for (const std::string& id : folders) {
    const std::string path = join(join(root, id), "index.json");
    const std::string text = read_text(path);
    if (text.empty()) continue;
    Json json;
    std::string error;
    SessionEntry entry;
    if (!Json::parse(text, json, error) || !session_entry_from_json(json, entry)) {
      BX_LOG_WARN("the session index of %s could not be read; its chunk paths were not updated", id.c_str());
      continue;
    }
    bool changed = false;
    for (SessionChunk& chunk : entry.chunks) {
      std::string rebased;
      if (rebase_path(chunk.file, old_root, root, rebased)) {
        chunk.file = rebased;
        changed = true;
      }
    }
    if (!changed) continue;
    if (write_file_atomic(path, session_entry_json(entry).dump())) {
      ++changed_count;
    } else {
      BX_LOG_WARN("the session index of %s could not be written; its chunk paths still name the old folder", id.c_str());
    }
  }
  return changed_count;
}

}  // namespace

LayoutSnapshot layout_scan(const LayoutRoots& roots) {
  LayoutSnapshot snapshot;
  const auto scan = [](const std::string& root, bool clips, std::vector<std::string>& folders, std::vector<LayoutFile>& found) {
    if (root.empty() || !is_directory(root)) return;
    std::vector<std::string> directories, names;
    list_directory(root, directories, names);
    for (const std::string& name : names) {
      if (!partial_name(name)) found.push_back({std::string(), name});
    }
    for (const std::string& directory : directories) {
      if (directory[0] == '.') continue;
      folders.push_back(directory);
      // What belongs to something else is not read: the screenshots, the Timeline's footage, the recordings and what a
      // friend sent are never the source of an edit. (Recordings is read only so the tidy knows it is there; its files stay.)
      if (clips && (layout_same(directory, "Screenshots") || layout_same(directory, kTimelineFolder) ||
                    layout_same(directory, kLegacySessionsFolder))) {
        continue;
      }
      if (layout_same(directory, kReceivedFolder)) continue;
      std::vector<std::string> inner_folders, inner_files;
      list_directory(join(root, directory), inner_folders, inner_files);
      for (const std::string& name : inner_files) {
        if (!partial_name(name)) found.push_back({directory, name});
      }
    }
  };
  scan(roots.clips_dir, true, snapshot.clip_folders, snapshot.clip_files);
  // Screenshots kept inside the clips folder are scanned as their own root, not as a game's folder.
  scan(roots.shots_dir, false, snapshot.shot_folders, snapshot.shot_files);
  return snapshot;
}

LayoutReport layout_apply(const LayoutRoots& roots, const LayoutPlan& plan, const std::set<std::string>& keep) {
  LayoutReport report;
  const auto protected_in = [&](const std::string& folder_path) {
    for (const std::string& path : keep) {
      if (inside(path, folder_path)) return true;
    }
    return false;
  };

  for (const LayoutRename& rename : plan.renames) {
    const std::string from = join(root_of(roots, rename.root), rename.from);
    const std::string to = join(root_of(roots, rename.root), rename.to);
    if (exists(to)) {
      BX_LOG_WARN("layout: %s was not renamed to %s, which exists now", from.c_str(), rename.to.c_str());
      ++report.failed;
      continue;
    }
    if (protected_in(from)) {
      BX_LOG_NOTE("layout: %s stays: a share link points at a file in it", from.c_str());
      ++report.left;
      continue;
    }
    if (rename_path(from, to)) {
      BX_LOG_NOTE("layout: renamed %s to %s", from.c_str(), to.c_str());
      ++report.renamed;
      report.done.emplace_back(from, to);
      continue;
    }
    // The folder itself is held (a window open on it): its files go one by one, and the empty folder is removed.
    std::vector<std::string> folders, files;
    list_directory(from, folders, files);
    bool all = folders.empty();
    for (const std::string& name : files) {
      std::string landed;
      if (keep.count(layout_lower(join(from, name))) != 0) {
        all = false;
        continue;
      }
      if (move_file(join(from, name), to, name, landed)) {
        ++report.moved;
        report.done.emplace_back(join(from, name), landed);
      } else {
        all = false;
        ++report.failed;
        BX_LOG_WARN("layout: %s was not moved to %s", join(from, name).c_str(), to.c_str());
      }
    }
    if (all) RemoveDirectoryA(from.c_str());  // empty only; the call refuses a folder with anything left in it
    BX_LOG_NOTE("layout: %s was held, its files were moved one by one to %s", from.c_str(), to.c_str());
  }

  for (const LayoutMove& move : plan.moves) {
    const std::string from = join(join(root_of(roots, move.from_root), move.from_folder), move.name);
    if (!exists(from)) continue;
    if (keep.count(layout_lower(from)) != 0) {
      BX_LOG_NOTE("layout: %s stays: a share link points at it", from.c_str());
      ++report.left;
      continue;
    }
    const std::string directory = join(root_of(roots, move.to_root), move.to_folder);
    std::string landed;
    if (move_file(from, directory, move.name, landed)) {
      BX_LOG_NOTE("layout: moved %s to %s", from.c_str(), landed.c_str());
      ++report.moved;
      report.done.emplace_back(from, landed);
    } else {
      BX_LOG_WARN("layout: %s was not moved to %s (another volume, or in use)", from.c_str(), directory.c_str());
      ++report.failed;
    }
  }

  for (const LayoutRename& empty : plan.empties) {
    RemoveDirectoryA(join(root_of(roots, empty.root), empty.from).c_str());
  }
  report.left += static_cast<int>(plan.left.size());
  for (const std::string& line : plan.left) BX_LOG_NOTE("layout: left in place: %s", line.c_str());
  return report;
}

bool layout_timeline_root(const std::string& base_dir, LayoutReport& report) {
  if (base_dir.empty()) return true;
  const std::string old_root = join(base_dir, kLegacySessionsFolder);
  const std::string new_root = join(base_dir, kTimelineFolder);
  bool ok = true;
  if (is_directory(old_root) && !exists(new_root)) {
    if (rename_path(old_root, new_root)) {
      BX_LOG_NOTE("layout: renamed %s to %s", old_root.c_str(), new_root.c_str());
      ++report.renamed;
      report.done.emplace_back(old_root, new_root);
    } else {
      // The engine keeps using the old folder until this works (sessions_dir), so no footage is ever out of sight.
      BX_LOG_WARN("layout: %s could not be renamed to %s (in use?); the Timeline keeps its old folder for now", old_root.c_str(),
                  new_root.c_str());
      ++report.failed;
      return false;
    }
  } else if (is_directory(old_root) && is_directory(new_root)) {
    // Both exist: each session folder that is not in the new one yet moves over, and the old folder goes when empty.
    std::vector<std::string> folders, files;
    list_directory(old_root, folders, files);
    for (const std::string& id : folders) {
      if (exists(join(new_root, id))) {
        BX_LOG_NOTE("layout: session %s is in both Timeline folders; the old copy stays", id.c_str());
        ++report.left;
      } else if (rename_path(join(old_root, id), join(new_root, id))) {
        ++report.moved;
        report.done.emplace_back(join(old_root, id), join(new_root, id));
      } else {
        ++report.failed;
        ok = false;
      }
    }
    RemoveDirectoryA(old_root.c_str());
  }
  if (is_directory(new_root)) {
    const int rebased = rebase_session_indexes(new_root, old_root);
    if (rebased > 0) BX_LOG_NOTE("layout: %d session indexes now name the Timeline folder", rebased);
  }
  return ok;
}

namespace {
std::string folder_key(std::string path) {
  for (char& c : path) c = c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  while (path.size() > 3 && path.back() == '\\') path.pop_back();
  return path;
}
}  // namespace

bool layout_current(const std::string& data_root, const std::string& clips_dir) {
  if (data_root.empty()) return true;
  Json json;
  if (!capacity_parse_file(join(data_root, "layout.json"), json) || json["layout"].as_int(0) < kLayoutVersion) return false;
  const std::string wanted = folder_key(clips_dir);
  for (const Json& root : json["roots"].items()) {
    if (folder_key(root.as_string()) == wanted) return true;
  }
  return false;
}

LayoutReport layout_tidy(const LayoutRoots& roots, const std::string& base_dir, const std::string& data_root) {
  LayoutReport report;
  if (layout_current(data_root, roots.clips_dir)) return report;
  // A share link names its clip by path: a clip a live link points at is not moved.
  std::set<std::string> keep;
  Json links;
  if (!data_root.empty() && capacity_parse_file(join(data_root, "links.json"), links)) {
    for (const Json& link : links["links"].items()) {
      const std::string file = link["file"].as_string();
      if (!file.empty()) keep.insert(layout_lower(file));
    }
  }
  const bool timeline_ok = layout_timeline_root(base_dir, report);
  LayoutSnapshot snapshot = layout_scan(roots);
  const LayoutPlan plan = plan_layout(snapshot);
  const LayoutReport files = layout_apply(roots, plan, keep);
  report.renamed += files.renamed;
  report.moved += files.moved;
  report.left += files.left;
  report.failed += files.failed;
  report.done.insert(report.done.end(), files.done.begin(), files.done.end());
  BX_LOG_NOTE("layout: %d folders renamed, %d files moved, %d left in place, %d failed", report.renamed, report.moved, report.left,
              report.failed);
  // A pass with a failure (a file held at that moment) is repeated at the next start; a clean one is the one time.
  if (!data_root.empty() && !report.done.empty()) {
    // Where everything came from, so a tidy can be undone by hand.
    Json moves = Json::array();
    Json earlier;
    if (capacity_parse_file(join(data_root, "layout-moves.json"), earlier) && earlier.is_array()) {
      for (const Json& item : earlier.items()) moves.push(item);
    }
    for (const auto& pair : report.done) {
      Json item = Json::object();
      item.set("from", Json(pair.first));
      item.set("to", Json(pair.second));
      moves.push(item);
    }
    write_file_atomic(join(data_root, "layout-moves.json"), moves.dump(2));
  }
  if (report.failed == 0 && timeline_ok && !data_root.empty()) {
    // The folders tidied are kept, so a clips folder chosen later is tidied once too and a folder already done is not touched again.
    Json folders = Json::array();
    Json marker_before;
    if (capacity_parse_file(join(data_root, "layout.json"), marker_before)) {
      for (const Json& root : marker_before["roots"].items()) folders.push(root);
    }
    folders.push(Json(roots.clips_dir));
    Json marker = Json::object();
    marker.set("layout", Json(kLayoutVersion));
    marker.set("roots", folders);
    write_file_atomic(join(data_root, "layout.json"), marker.dump(2));
  }
  return report;
}

}  // namespace bx
