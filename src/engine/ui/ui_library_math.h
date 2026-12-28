// The clip library's search and sort, kept free of ImGui, Windows and the engine so the rules are unit-tested
// (tests/ui_present_tests.cpp). The panel filters its already-loaded list on the window thread: no file probe, no protocol
// command. Tied values break by name, and an exact tie keeps the incoming order (the sort is stable).
#pragma once

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace bx::ui {

enum class LibrarySort { newest, oldest, largest, longest, name };

inline char library_lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

inline bool library_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

// Case-insensitive substring search over the original strings: compare one byte at a time, never allocate a
// lower-cased copy of the hay or the needle. [first, last) is the trimmed query inside `needle`.
inline bool library_contains_ignore_case(const std::string& hay, const std::string& needle, size_t first, size_t last) {
  const size_t needle_len = last - first;
  if (needle_len > hay.size()) return false;
  const size_t last_start = hay.size() - needle_len;
  for (size_t start = 0; start <= last_start; ++start) {
    size_t i = 0;
    while (i < needle_len && library_lower(hay[start + i]) == library_lower(needle[first + i])) ++i;
    if (i == needle_len) return true;
  }
  return false;
}

// A query matches when its trimmed, lower-cased form is a substring of the file name or of the game folder.
// An empty (or all-space) query matches everything. Case in the data is never changed.
inline bool library_matches(const std::string& query, const std::string& name, const std::string& folder) {
  size_t first = 0, last = query.size();
  while (first < last && library_space(query[first])) ++first;
  while (last > first && library_space(query[last - 1])) --last;
  if (first == last) return true;
  return library_contains_ignore_case(name, query, first, last) || library_contains_ignore_case(folder, query, first, last);
}

// Case-insensitive, allocation-free three-way compare of two names. Shorter sorts first when one is a prefix.
inline int library_compare_names(const std::string& a, const std::string& b) {
  const size_t shared = a.size() < b.size() ? a.size() : b.size();
  for (size_t i = 0; i < shared; ++i) {
    const char ca = library_lower(a[i]), cb = library_lower(b[i]);
    if (ca != cb) return ca < cb ? -1 : 1;
  }
  return a.size() < b.size() ? -1 : (a.size() > b.size() ? 1 : 0);
}

// Name order, ignoring case first and then the raw spelling so the compare is strict and deterministic.
template <class T>
inline bool library_name_less(const T& a, const T& b) {
  const int cmp = library_compare_names(a.name, b.name);
  return cmp != 0 ? cmp < 0 : a.name < b.name;
}

// Sorts a vector of items exposing name, mtime, size and duration. Stable: an exact tie keeps the original order.
template <class T>
void sort_library(std::vector<T>& items, LibrarySort sort) {
  std::stable_sort(items.begin(), items.end(), [sort](const T& a, const T& b) {
    switch (sort) {
      case LibrarySort::oldest:
        if (a.mtime != b.mtime) return a.mtime < b.mtime;
        break;
      case LibrarySort::largest:
        if (a.size != b.size) return a.size > b.size;
        break;
      case LibrarySort::longest:
        if (a.duration != b.duration) return a.duration > b.duration;
        break;
      case LibrarySort::name:
        return library_name_less(a, b);
      case LibrarySort::newest:
      default:
        if (a.mtime != b.mtime) return a.mtime > b.mtime;
        break;
    }
    return library_name_less(a, b);
  });
}

// The short id stored in ui.json, and the line shown in the sort combo (the ImGui font capitalises it on screen).
inline const char* library_sort_id(LibrarySort sort) {
  switch (sort) {
    case LibrarySort::oldest: return "oldest";
    case LibrarySort::largest: return "largest";
    case LibrarySort::longest: return "longest";
    case LibrarySort::name: return "name";
    case LibrarySort::newest:
    default: return "newest";
  }
}

inline const char* library_sort_label(LibrarySort sort) {
  switch (sort) {
    case LibrarySort::oldest: return "oldest first";
    case LibrarySort::largest: return "largest first";
    case LibrarySort::longest: return "longest first";
    case LibrarySort::name: return "name (a to z)";
    case LibrarySort::newest:
    default: return "newest first";
  }
}

// A short name for the sort combo when the filter rail has no room for the full phrase.
inline const char* library_sort_compact_label(LibrarySort sort) {
  switch (sort) {
    case LibrarySort::oldest: return "oldest";
    case LibrarySort::largest: return "largest";
    case LibrarySort::longest: return "longest";
    case LibrarySort::name: return "a to z";
    case LibrarySort::newest:
    default: return "newest";
  }
}

// A stored id this build does not know falls back to the default instead of leaving the combo with nothing chosen.
inline LibrarySort parse_library_sort(const std::string& id) {
  if (id == "oldest") return LibrarySort::oldest;
  if (id == "largest") return LibrarySort::largest;
  if (id == "longest") return LibrarySort::longest;
  if (id == "name") return LibrarySort::name;
  return LibrarySort::newest;
}

// ---------------------------------------------------------------- favorites
// Favorites are stored in ui.json as path keys: Windows ignores case and separator direction; Linux keeps both.
// The file's own spelling is never changed, so a rename updates the key and an external move simply lets the old key go.

inline std::string library_path_key(const std::string& path) {
#ifdef _WIN32
  std::string key;
  key.reserve(path.size());
  for (char raw : path) {
    char c = raw == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(raw)));
    key.push_back(c);
  }
  while (key.size() > 3 && key.back() == '\\') key.pop_back();
  return key;
#else
  std::string key = path;
  while (key.size() > 1 && key.back() == '/') key.pop_back();
  return key;
#endif
}

#ifndef _WIN32
// The old key format, kept only to find and remove favorites saved by an earlier Linux build.
inline std::string legacy_backslash_key(const std::string& path) {
  std::string key;
  key.reserve(path.size());
  for (char raw : path) {
    char c = raw == '/' ? '\\' : library_lower(raw);
    key.push_back(c);
  }
  while (key.size() > 3 && key.back() == '\\') key.pop_back();
  return key;
}
#endif

inline bool favorite_has(const std::set<std::string>& favorites, const std::string& file) {
  if (file.empty()) return false;
#ifdef _WIN32
  return favorites.count(library_path_key(file)) != 0;
#else
  return favorites.count(library_path_key(file)) != 0 || favorites.count(legacy_backslash_key(file)) != 0;
#endif
}

// The state is asked for by name (the Timeline's star), so a repeated request changes nothing.
inline void favorite_set(std::set<std::string>& favorites, const std::string& file, bool on) {
  if (file.empty()) return;
#ifdef _WIN32
  if (on) favorites.insert(library_path_key(file));
  else favorites.erase(library_path_key(file));
#else
  favorites.erase(legacy_backslash_key(file));
  if (on) favorites.insert(library_path_key(file));
  else favorites.erase(library_path_key(file));
#endif
}

// Returns true when the file is now a favorite, false when it was removed. An empty path changes nothing.
inline bool favorite_toggle(std::set<std::string>& favorites, const std::string& file) {
  if (file.empty()) return false;
  if (favorite_has(favorites, file)) {
    favorite_set(favorites, file, false);
    return false;
  }
  favorite_set(favorites, file, true);
  return true;
}

inline void favorite_rename(std::set<std::string>& favorites, const std::string& from, const std::string& to) {
  if (from.empty() || to.empty()) return;
  const std::string old_key = library_path_key(from);
  bool matched = favorites.erase(old_key) != 0;
#ifndef _WIN32
  if (favorites.erase(legacy_backslash_key(from)) != 0) matched = true;
#endif
  if (!matched) return;
  favorites.insert(library_path_key(to));
}

inline void favorite_remove(std::set<std::string>& favorites, const std::string& file) {
  if (file.empty()) return;
  favorites.erase(library_path_key(file));
#ifndef _WIN32
  favorites.erase(legacy_backslash_key(file));
#endif
}

}  // namespace bx::ui
