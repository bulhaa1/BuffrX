// What ImGui leaves out for some scripts, on plain UTF-8 text: Arabic letters joined, right-to-left runs put in the order they are
// drawn, lines broken where Chinese and Japanese break them, and the Turkish capital of i. No ImGui here, so the tests hold it.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bx::ui {

inline std::vector<uint32_t> codepoints(const std::string& text) {
  std::vector<uint32_t> out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    const int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    uint32_t value = extra == 3 ? c & 7u : extra == 2 ? c & 15u : extra == 1 ? c & 31u : c;
    if (i + static_cast<size_t>(extra) >= text.size() && extra) break;
    for (int k = 1; k <= extra; ++k) value = value << 6 | (static_cast<unsigned char>(text[i + static_cast<size_t>(k)]) & 63u);
    out.push_back(value);
    i += static_cast<size_t>(extra) + 1;
  }
  return out;
}
inline void append_utf8(std::string& out, uint32_t c) {
  if (c < 0x80) out += static_cast<char>(c);
  else if (c < 0x800) (out += static_cast<char>(0xC0 | c >> 6)) += static_cast<char>(0x80 | (c & 63));
  else if (c < 0x10000) ((out += static_cast<char>(0xE0 | c >> 12)) += static_cast<char>(0x80 | (c >> 6 & 63))) += static_cast<char>(0x80 | (c & 63));
  else (((out += static_cast<char>(0xF0 | c >> 18)) += static_cast<char>(0x80 | (c >> 12 & 63))) += static_cast<char>(0x80 | (c >> 6 & 63))) += static_cast<char>(0x80 | (c & 63));
}

// ---------------------------------------------------------------- capitals

// The capital a letter is drawn as: the interface is set in capitals, so the atlas points each lower-case glyph at its capital.
// Every letter of the languages in locales/ (check_locales in the tests); anything else maps to itself.
constexpr uint32_t kLastCased = 0x1EFF;
inline unsigned upper_codepoint(unsigned c) {
  if (c < 0x80) return c >= 'a' && c <= 'z' ? c - 32 : c;
  if (c == 0xDF) return 0x1E9E;                                      // German sharp s
  if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;            // not the division sign
  if (c == 0xFF) return 0x178;
  if (c == 0x131) return 'I';
  if ((c >= 0x100 && c <= 0x137 && c != 0x130) || (c >= 0x14A && c <= 0x177)) return c & ~1u;  // Latin Extended-A: pairs, the capital even
  if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return c & 1u ? c : c - 1;     // and here odd
  if (c == 0x1A1 || c == 0x1B0) return c - 1;                         // Vietnamese o and u with a horn
  if (c >= 0x218 && c <= 0x21B) return c & ~1u;                       // Romanian s and t with a comma
  if ((c >= 0x1E00 && c <= 0x1E95) || (c >= 0x1EA0 && c <= 0x1EFF)) return c & ~1u;
  // Greek capitals carry no accent, only the two dots.
  switch (c) {
    case 0x386: case 0x3AC: return 0x391;
    case 0x388: case 0x3AD: return 0x395;
    case 0x389: case 0x3AE: return 0x397;
    case 0x38A: case 0x3AF: return 0x399;
    case 0x38C: case 0x3CC: return 0x39F;
    case 0x38E: case 0x3CD: return 0x3A5;
    case 0x38F: case 0x3CE: return 0x3A9;
    case 0x390: case 0x3CA: return 0x3AA;
    case 0x3B0: case 0x3CB: return 0x3AB;
    case 0x3C2: return 0x3A3;
    default: break;
  }
  if (c >= 0x3B1 && c <= 0x3C9) return c - 32;
  if (c >= 0x430 && c <= 0x44F) return c - 32;                        // Cyrillic
  if (c >= 0x450 && c <= 0x45F) return c - 80;
  if (c >= 0x490 && c <= 0x4BF) return c & ~1u;                       // the Ukrainian g with an upturn and its neighbours
  return c;
}

inline bool rtl_codepoint(uint32_t c) {
  return (c >= 0x590 && c <= 0x8FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFC);
}
// Whether any of it is written from right to left. Cheap: every such character starts with a byte from 0xD6 up.
inline bool has_rtl(const std::string& text) {
  if (std::none_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) >= 0xD6; })) return false;
  const std::vector<uint32_t> all = codepoints(text);
  return std::any_of(all.begin(), all.end(), rtl_codepoint);
}

// ---------------------------------------------------------------- Arabic letters, joined

struct ArabicForms {
  uint32_t letter, isolated;
  int count;  // 1: hamza, 2: isolated and final (joins only to the letter before it), 4: and initial and medial, in this order
};
inline const ArabicForms* arabic_forms(uint32_t c) {
  static const ArabicForms all[] = {
      {0x621, 0xFE80, 1}, {0x622, 0xFE81, 2}, {0x623, 0xFE83, 2}, {0x624, 0xFE85, 2}, {0x625, 0xFE87, 2}, {0x626, 0xFE89, 4}, {0x627, 0xFE8D, 2},
      {0x628, 0xFE8F, 4}, {0x629, 0xFE93, 2}, {0x62A, 0xFE95, 4}, {0x62B, 0xFE99, 4}, {0x62C, 0xFE9D, 4}, {0x62D, 0xFEA1, 4}, {0x62E, 0xFEA5, 4},
      {0x62F, 0xFEA9, 2}, {0x630, 0xFEAB, 2}, {0x631, 0xFEAD, 2}, {0x632, 0xFEAF, 2}, {0x633, 0xFEB1, 4}, {0x634, 0xFEB5, 4}, {0x635, 0xFEB9, 4},
      {0x636, 0xFEBD, 4}, {0x637, 0xFEC1, 4}, {0x638, 0xFEC5, 4}, {0x639, 0xFEC9, 4}, {0x63A, 0xFECD, 4}, {0x641, 0xFED1, 4}, {0x642, 0xFED5, 4},
      {0x643, 0xFED9, 4}, {0x644, 0xFEDD, 4}, {0x645, 0xFEE1, 4}, {0x646, 0xFEE5, 4}, {0x647, 0xFEE9, 4}, {0x648, 0xFEED, 2}, {0x649, 0xFEEF, 2},
      {0x64A, 0xFEF1, 4}, {0x67E, 0xFB56, 4}, {0x686, 0xFB7A, 4}, {0x698, 0xFB8A, 2}, {0x6A9, 0xFB8E, 4}, {0x6AF, 0xFB92, 4}, {0x6CC, 0xFBFC, 4}};
  for (const ArabicForms& one : all) if (one.letter == c) return &one;
  return nullptr;
}
inline std::vector<uint32_t> shape_arabic(const std::vector<uint32_t>& in) {
  // The vowel signs need a font's own positioning; the words read the same without them.
  std::vector<uint32_t> text;
  for (uint32_t c : in) if (!((c >= 0x64B && c <= 0x65F) || c == 0x670)) text.push_back(c);
  std::vector<uint32_t> out;
  constexpr uint32_t kTatweel = 0x640;
  const auto joins_on = [&](size_t i) {  // to the letter after it
    if (text[i] == kTatweel) return true;
    const ArabicForms* forms = arabic_forms(text[i]);
    return forms && forms->count == 4;
  };
  const auto joins_back = [&](size_t i) {
    if (text[i] == kTatweel) return true;
    const ArabicForms* forms = arabic_forms(text[i]);
    return forms && forms->count >= 2;
  };
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] >= 0x200B && text[i] <= 0x200F) continue;  // Persian's non-joiner has kept two letters apart: it has no picture of its own
    const ArabicForms* forms = arabic_forms(text[i]);
    if (!forms) { out.push_back(text[i]); continue; }
    const bool before = i > 0 && joins_on(i - 1) && forms->count >= 2;
    if (text[i] == 0x644 && i + 1 < text.size()) {
      const uint32_t next = text[i + 1];
      const uint32_t pair = next == 0x622 ? 0xFEF5 : next == 0x623 ? 0xFEF7 : next == 0x625 ? 0xFEF9 : next == 0x627 ? 0xFEFB : 0;
      if (pair) { out.push_back(pair + (before ? 1 : 0)); ++i; continue; }  // lam and alef are one letter shape
    }
    const bool after = forms->count == 4 && i + 1 < text.size() && joins_back(i + 1);
    out.push_back(forms->isolated + (before && after ? 3u : after ? 2u : before ? 1u : 0u));
  }
  return out;
}

// ---------------------------------------------------------------- the order a line is drawn in

// shortcut: the Unicode bidirectional algorithm without explicit marks and nested brackets, which no text here has.
inline std::vector<uint8_t> bidi_levels(const std::vector<uint32_t>& text, bool rtl) {
  enum Kind : uint8_t { L, R, N, O };  // left to right, right to left, a number, other
  std::vector<uint8_t> kind(text.size(), O);
  const auto digit = [](uint32_t c) { return (c >= '0' && c <= '9') || (c >= 0x660 && c <= 0x669) || (c >= 0x6F0 && c <= 0x6F9); };
  for (size_t i = 0; i < text.size(); ++i) {
    const uint32_t c = text[i];
    if (digit(c)) kind[i] = N;
    else if (c == 0x60C || c == 0x61B || c == 0x61F || c == 0x66A) continue;  // Arabic comma, semicolon, question mark, percent
    else if (rtl_codepoint(c)) kind[i] = R;
    else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c < 0x2000 && c != 0xD7 && c != 0xF7) || c >= 0x3040) kind[i] = L;
  }
  for (size_t i = 1; i + 1 < text.size(); ++i) {
    const uint32_t c = text[i];
    if ((c == '.' || c == ',' || c == ':' || c == '/' || c == '-' || c == '+') && kind[i - 1] == N && kind[i + 1] == N) kind[i] = N;
  }
  for (size_t i = 0; i < text.size(); ++i) {
    const uint32_t c = text[i];
    if ((c == '%' || c == '$' || c == '#' || c == 0xB0) && ((i > 0 && kind[i - 1] == N) || (i + 1 < text.size() && kind[i + 1] == N))) kind[i] = N;
  }
  // A number and its Latin unit are one word: "2.89 GB", not "GB 2.89".
  for (size_t i = 0; i < text.size(); ++i) {
    if (kind[i] != N || (i > 0 && kind[i - 1] == N)) continue;
    size_t end = i;
    while (end < text.size() && kind[end] == N) ++end;
    const size_t unit = end + (end < text.size() && text[end] == ' ' ? 1 : 0);
    if (unit < text.size() && kind[unit] == L) std::fill(kind.begin() + static_cast<std::ptrdiff_t>(i), kind.begin() + static_cast<std::ptrdiff_t>(unit), static_cast<uint8_t>(L));
  }
  uint8_t strong = rtl ? R : L;
  for (uint8_t& k : kind) {
    if (k == L || k == R) strong = k;
    else if (k == N && strong == L) k = L;
  }
  const uint8_t base = rtl ? R : L;
  // A pair of brackets goes the way of what is in it, so the two stay a pair: "ALT+5 (VIEW+LS)" is one run.
  for (size_t i = 0, close; i < text.size(); ++i) {
    if (text[i] != '(' || kind[i] != O || (close = static_cast<size_t>(std::find(text.begin() + static_cast<std::ptrdiff_t>(i), text.end(), static_cast<uint32_t>(')')) - text.begin())) == text.size()) continue;
    bool with = false, against = false;
    for (size_t k = i + 1; k < close; ++k) {
      if (kind[k] == O) continue;
      ((kind[k] == N ? static_cast<uint8_t>(R) : kind[k]) == base ? with : against) = true;
    }
    if (!with && !against) continue;
    uint8_t before = base;
    for (size_t k = i; k-- > 0;) if (kind[k] != O) { before = kind[k] == N ? static_cast<uint8_t>(R) : kind[k]; break; }
    kind[i] = kind[close] = with ? base : before;
  }
  for (size_t i = 0; i < kind.size();) {
    if (kind[i] != O) { ++i; continue; }
    size_t end = i;
    while (end < kind.size() && kind[end] == O) ++end;
    const auto side = [&](uint8_t k) { return k == N ? static_cast<uint8_t>(R) : k; };
    const uint8_t left = i == 0 ? base : side(kind[i - 1]), right = end == kind.size() ? base : side(kind[end]);
    std::fill(kind.begin() + static_cast<std::ptrdiff_t>(i), kind.begin() + static_cast<std::ptrdiff_t>(end), left == right ? left : base);
    i = end;
  }
  std::vector<uint8_t> levels(kind.size());
  for (size_t i = 0; i < kind.size(); ++i) levels[i] = kind[i] == R ? 1 : kind[i] == N ? 2 : rtl ? 2 : 0;
  return levels;
}

inline std::string bidi_line(const std::vector<uint32_t>& text, const std::vector<uint8_t>& levels, size_t from, size_t to) {
  while (to > from && text[to - 1] == ' ') --to;  // a line's last space would be drawn at its start
  std::vector<uint32_t> line(text.begin() + static_cast<std::ptrdiff_t>(from), text.begin() + static_cast<std::ptrdiff_t>(to));
  std::vector<uint8_t> level(levels.begin() + static_cast<std::ptrdiff_t>(from), levels.begin() + static_cast<std::ptrdiff_t>(to));
  for (size_t i = 0; i < line.size(); ++i) {
    if (level[i] != 1) continue;
    static const char* const pairs = "()[]{}<>";
    for (const char* p = pairs; *p; ++p) if (line[i] == static_cast<uint32_t>(*p)) { line[i] = static_cast<uint32_t>(pairs[(p - pairs) ^ 1]); break; }
    if (line[i] == 0xAB) line[i] = 0xBB;
    else if (line[i] == 0xBB) line[i] = 0xAB;
  }
  for (int at = 2; at >= 1; --at) {
    for (size_t i = 0; i < line.size();) {
      if (level[i] < at) { ++i; continue; }
      size_t end = i;
      while (end < line.size() && level[end] >= at) ++end;
      std::reverse(line.begin() + static_cast<std::ptrdiff_t>(i), line.begin() + static_cast<std::ptrdiff_t>(end));
      std::reverse(level.begin() + static_cast<std::ptrdiff_t>(i), level.begin() + static_cast<std::ptrdiff_t>(end));
      i = end;
    }
  }
  std::string out;
  for (uint32_t c : line) append_utf8(out, c);
  return out;
}

// A text's direction: the interface's for its own words; a name in another script goes by its first letter.
inline bool rtl_paragraph(const std::vector<uint32_t>& text, bool rtl_language) {
  if (rtl_language) return true;
  for (uint32_t c : text) {
    if (rtl_codepoint(c)) return true;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0xC0) return false;
  }
  return false;
}

// Chinese and Japanese have no spaces to break at: a line may end after most characters.
inline bool ideographic(uint32_t c) { return (c >= 0x3000 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x9FFF) || (c >= 0xFF00 && c <= 0xFFEF); }
inline bool breaks_between(uint32_t before, uint32_t after) {
  if (before == ' ') return after != ' ';
  if (!ideographic(before) && !ideographic(after)) return false;
  if (after == ' ') return false;
  static const std::u32string no_start = U"、。，．・：；？！）］｝〉》」』】〕…ー々ぁぃぅぇぉっゃゅょゎァィゥェォッャュョヮヵヶ,.:;?!)]}%”’";
  static const std::u32string no_end = U"（［｛〈《「『【〔([{“‘";
  return no_start.find(static_cast<char32_t>(after)) == std::u32string::npos && no_end.find(static_cast<char32_t>(before)) == std::u32string::npos;
}

// A text cut at every place a line may end; a piece keeps its last space.
inline std::vector<std::string> breakable_pieces(const std::string& text) {
  std::vector<std::string> out;
  uint32_t before = 0;
  for (uint32_t c : codepoints(text)) {
    if (out.empty() || breaks_between(before, c)) out.emplace_back();
    append_utf8(out.back(), c);
    before = c;
  }
  return out;
}

struct TextLine {
  size_t from, to;
};
// Where one paragraph breaks at `width`. `advance` is a character's width.
inline std::vector<TextLine> break_lines(const std::vector<uint32_t>& text, float width, const std::function<float(uint32_t)>& advance) {
  std::vector<TextLine> lines;
  size_t from = 0, last = 0;
  float used = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    if (i > from && breaks_between(text[i - 1], text[i])) last = i;
    const float w = advance(text[i]);
    if (used + w > width && i > from && text[i] != ' ') {
      const size_t cut = last > from ? last : i;  // a word longer than the line is cut
      lines.push_back({from, cut});
      from = cut;
      used = 0;
      for (size_t k = from; k < i; ++k) used += advance(text[k]);
    }
    used += w;
  }
  lines.push_back({from, text.size()});
  return lines;
}

// Whether ImGui alone would set the text wrong.
inline bool needs_script(const std::string& text) {
  for (unsigned char c : text) if (c >= 0xD6 && c != 0xE1 && c != 0xE2) return true;  // 0xE1: Vietnamese; 0xE2: dashes, quotes and arrows
  return false;
}

// ---------------------------------------------------------------- Turkish

// Every letter is drawn as its capital, and Turkish has two: i becomes the dotted one here, before the fonts turn i into I.
// Names from outside the language keep theirs.
inline std::string turkish_capitals(const std::string& text) {
  static const std::vector<std::string> names = {"discord", "windows", "nvidia", "intel", "github", "microsoft", "linux", "pipewire", "clip", "epic",
                                                 "riot", "steam", "medal", "vulkan", "direct3d", "directx", "telegram", "whatsapp", "firefox",
                                                 "dualshock", "dualsense", "playstation", "nintendo", "switch", "mib", "gib", "kib", "webhook"};
  std::string out;
  const auto word_char = [](char c) {
    return static_cast<unsigned char>(c) >= 0x80 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '\\' ||
           c == '/' || c == '-' || c == '.' || c == ':';
  };
  for (size_t i = 0; i < text.size();) {
    if (!word_char(text[i])) { out += text[i++]; continue; }
    size_t end = i;
    while (end < text.size() && word_char(text[end])) ++end;
    std::string word = text.substr(i, end - i);
    std::string plain = word;
    while (!plain.empty() && (plain.back() == '.' || plain.back() == ':' || plain.back() == '-')) plain.pop_back();
    std::string lowered = plain;
    for (char& c : lowered) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    // A path, a file, a version or a name with a digit in it is not a Turkish word.
    bool foreign = std::find(names.begin(), names.end(), lowered) != names.end() || plain.find_first_of("0123456789_\\/.:") != std::string::npos;
    if (foreign) out += word;
    else for (char c : word) c == 'i' ? out += "\xC4\xB0" : out += c;
    i = end;
  }
  return out;
}

// A whole text in capitals, for what the system draws: the notification card and the tray menu.
inline std::string capitals(const std::string& text, const std::string& language) {
  std::string out;
  for (uint32_t c : codepoints(language == "tr" ? turkish_capitals(text) : text)) append_utf8(out, upper_codepoint(c));
  return out;
}

}  // namespace bx::ui
