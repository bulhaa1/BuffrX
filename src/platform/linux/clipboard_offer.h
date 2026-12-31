// What BuffrX puts on the clipboard, in every form the programs that paste it ask for. Pure.
#pragma once

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace bx {

struct ClipboardOffer {
  std::vector<std::pair<std::string, std::string>> forms;  // a type, and the bytes in it
  const std::string* find(const std::string& type) const {
    for (const auto& form : forms)
      if (form.first == type) return &form.second;
    return nullptr;
  }
};

// Whether what is on the clipboard is BuffrX's own copy. Window thread only.
bool clipboard_is_ours();

// A path as the address file managers and browsers read: every byte but the plain ones escaped.
inline std::string file_address(const std::string& path) {
  std::string out = "file://";
  for (const char c : path) {
    const auto byte = static_cast<unsigned char>(c);
    if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || (c && std::string("/-_.~").find(c) != std::string::npos)) {
      out += c;
    } else {
      char escaped[4];
      std::snprintf(escaped, sizeof(escaped), "%%%02X", byte);
      out += escaped;
    }
  }
  return out;
}

inline ClipboardOffer text_offer(const std::string& text) {
  ClipboardOffer offer;
  for (const char* type : {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING"}) offer.forms.emplace_back(type, text);
  return offer;
}

inline ClipboardOffer files_offer(const std::vector<std::string>& files) {
  std::string list, gnome = "copy";
  for (const std::string& file : files) {
    list += file_address(file) + "\r\n";
    gnome += "\n" + file_address(file);
  }
  return ClipboardOffer{{{"text/uri-list", list}, {"x-special/gnome-copied-files", gnome}}};
}

// A saved screenshot: the picture itself for a chat or a paint program, and the file for a folder.
inline ClipboardOffer picture_offer(const std::string& path, std::string bytes) {
  ClipboardOffer offer = files_offer({path});
  const bool png = bytes.compare(0, 4, "\x89PNG") == 0;
  offer.forms.insert(offer.forms.begin(), {png ? "image/png" : "image/jpeg", std::move(bytes)});
  return offer;
}

}  // namespace bx
