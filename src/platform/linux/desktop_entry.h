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

}  // namespace bx
