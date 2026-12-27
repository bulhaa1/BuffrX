// The package's .desktop files as a copy in the person's own folder has them. Pure.
#pragma once

#include <string>

namespace bx {

// A program's path the way "Exec=" takes it: quoted, with what the quotes and the file itself read apart escaped.
inline std::string desktop_quoted(const std::string& path) {
  std::string out = "\"";
  for (const char c : path) {
    if (c == '"' || c == '`' || c == '$' || c == '\\') out += "\\\\";  // a backslash is itself escaped once in this file
    out += c;
    if (c == '\\') out += '\\';
    if (c == '%') out += '%';
  }
  return out + "\"";
}

// The package's file with "buffrx" pointed at `program`. TryExec makes the desktop leave the entry out once that file is gone.
inline std::string desktop_entry_for(const std::string& packaged, const std::string& program) {
  std::string plain;
  for (const char c : program) plain += c == '\\' ? "\\\\" : std::string(1, c);
  std::string out;
  bool first = true;  // the entries of its right-click menu have an Exec each, and no TryExec
  for (size_t at = 0; at < packaged.size();) {
    const size_t end = packaged.find('\n', at);
    std::string line = packaged.substr(at, end == std::string::npos ? std::string::npos : end - at);
    at = end == std::string::npos ? packaged.size() : end + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("Exec=buffrx", 0) == 0) {
      line = (first ? "TryExec=" + plain + "\n" : std::string()) + "Exec=" + desktop_quoted(program) + line.substr(11);
      first = false;
    }
    out += line + "\n";
  }
  return out;
}

// The program a file written by desktop_entry_for stands for (its TryExec), empty for one that is not of that kind.
inline std::string desktop_entry_program(const std::string& text) {
  const std::string key = "\nTryExec=";
  const size_t at = text.find(key);
  if (at == std::string::npos) return std::string();
  std::string out;
  for (size_t i = at + key.size(); i < text.size() && text[i] != '\n' && text[i] != '\r'; ++i) {
    if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\\') ++i;
    out += text[i];
  }
  return out;
}

// Whether the copy in the person's own folder hides a package's entry for nothing: BuffrX wrote it for an AppImage, or for a
// program that is gone. One written by hand has no TryExec and stays.
inline bool stale_desktop_entry(const std::string& program, bool program_exists) {
  constexpr const char* kImage = ".AppImage";
  return !program.empty() && (!program_exists || (program.size() > 9 && program.compare(program.size() - 9, 9, kImage) == 0));
}

}  // namespace bx
