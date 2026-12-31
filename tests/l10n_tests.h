// The languages: which one a system gets, plural forms, engine sentences, right-to-left text, and every catalogue in locales/.
#pragma once

#include "../src/engine/ui/ui_script.h"
#include "../src/shared/l10n.h"

inline std::vector<std::string> l10n_marks(const std::string& text) {
  std::vector<std::string> marks;
  for (size_t open = text.find('{'); open != std::string::npos; open = text.find('{', open + 1)) {
    const size_t close = text.find('}', open);
    if (close != std::string::npos) marks.push_back(text.substr(open, close - open + 1));
  }
  std::sort(marks.begin(), marks.end());
  marks.erase(std::unique(marks.begin(), marks.end()), marks.end());
  return marks;
}

// Whether a TrueType font has a letter of its own: its cmap table, in the one format (4) every font tool writes for these letters.
static bool font_has(const std::string& font, uint32_t letter) {
  const auto u16 = [&](size_t at) { return at + 2 <= font.size() ? static_cast<uint32_t>(static_cast<unsigned char>(font[at]) << 8 | static_cast<unsigned char>(font[at + 1])) : 0u; };
  const auto u32 = [&](size_t at) { return u16(at) << 16 | u16(at + 2); };
  if (letter > 0xFFFF) return false;
  for (size_t table = 12; table < 12 + 16 * u16(4); table += 16) {
    if (font.compare(table, 4, "cmap") != 0) continue;
    const size_t cmap = u32(table + 8);
    for (uint32_t i = 0; i < u16(cmap + 2); ++i) {
      const size_t map = cmap + u32(cmap + 4 + 8 * i + 4);
      if (u16(map) != 4) continue;
      const uint32_t doubled = u16(map + 6);
      for (uint32_t s = 0; s < doubled; s += 2) {
        if (letter > u16(map + 14 + s)) continue;
        const uint32_t start = u16(map + 16 + doubled + s);
        if (letter < start) return false;
        const uint32_t delta = u16(map + 16 + 2 * doubled + s);
        const size_t range = map + 16 + 3 * doubled + s;
        const uint32_t offset = u16(range);
        const uint32_t glyph = offset ? u16(range + offset + 2 * (letter - start)) : letter;
        return offset ? glyph != 0 : ((glyph + delta) & 0xFFFF) != 0;
      }
    }
  }
  return false;
}

inline void test_l10n() {
  namespace l10n = bx::l10n;
  std::vector<l10n::Language> all;
  for (const char* id : {"en", "de", "nb", "pt-BR", "pt-PT", "zh-CN", "zh-TW", "he", "id"}) all.push_back({id, id, id, "", ".", false});
  const auto fits = [&](const char* tag, const char* id) { return l10n::match_language(all, tag) == id; };
  check(fits("de-AT", "de") && fits("de_DE.UTF-8", "de") && fits("en-GB", "en"), "a system's region falls back to the language");
  check(fits("zh-Hant-HK", "zh-TW") && fits("zh_MO.UTF-8", "zh-TW") && fits("zh-Hans-SG", "zh-CN") && fits("zh", "zh-CN"), "Chinese goes by its script");
  check(fits("pt", "pt-BR") && fits("pt-AO", "pt-PT") && fits("no", "nb") && fits("nn-NO", "nb") && fits("iw", "he") && fits("in-ID", "id"),
        "old and regional tags find their language");
  check(fits("sw-KE", "") && fits("C", "") && fits("", ""), "a language that is not there is not guessed");
  check(l10n::resolve(all, "auto", {"sw-KE", "de-CH"}) == "de" && l10n::resolve(all, "auto", {"sw-KE"}) == "en" &&
            l10n::resolve(all, "nb", {"de"}) == "nb" && l10n::resolve(all, "gone", {"de"}) == "de",
        "the setting wins, then the system's languages in order, then English");

  const auto form = [](const char* language, int64_t n) { return std::string(l10n::plural_category(language, n)); };
  check(form("ru", 1) == "one" && form("ru", 3) == "few" && form("ru", 11) == "many" && form("ru", 21) == "one" && form("ru", 112) == "many", "Russian plurals");
  check(form("pl", 1) == "one" && form("pl", 22) == "few" && form("pl", 21) == "many" && form("pl", 12) == "many", "Polish plurals");
  check(form("ar", 0) == "zero" && form("ar", 2) == "two" && form("ar", 103) == "few" && form("ar", 11) == "many" && form("ar", 100) == "other", "Arabic plurals");
  check(form("fr", 0) == "one" && form("en", 0) == "other" && form("ja", 1) == "other" && form("cs", 4) == "few" && form("ro", 19) == "few" && form("ro", 20) == "other",
        "the other plural rules");

  l10n::Language german{"de", "Deutsch", "German", "de", ",", false};
  const auto words = l10n::parse_catalog(german, R"({"Not saved":"Nicht gespeichert","The disk is full.":"Der Datenträger ist voll.","Could not open {file}.":"{file} ließ sich nicht öffnen."})",
                                         {"Could not open {file}."});
  const auto said = [&](const char* english) {
    std::string out;
    return l10n::message(*words, english, out) ? out : std::string(english);
  };
  check(said("Could not open a.mp4.") == "a.mp4 ließ sich nicht öffnen.", "an engine sentence with a value in it");
  check(said("Not saved: The disk is full.") == "Nicht gespeichert: Der Datenträger ist voll." &&
            said("Not saved: 0x80070005") == "Nicht gespeichert: 0x80070005" && said("Nothing known") == "Nothing known",
        "two texts together, a half that is not known, and one that is not known at all");

  using bx::ui::capitals;
  check(capitals("straße café łódź", "de") == "STRAẞE CAFÉ ŁÓDŹ" && capitals("việt được", "vi") == "VIỆT ĐƯỢC", "capitals of Latin letters with marks");
  check(capitals("ilk ısı", "tr") == "İLK ISI" && capitals("έξοδος", "el") == "ΕΞΟΔΟΣ" && capitals("звук", "ru") == "ЗВУК", "Turkish, Greek and Russian capitals");
  const auto drawn = [](const char* text) {
    const std::vector<uint32_t> shaped = bx::ui::shape_arabic(bx::ui::codepoints(text));
    return bx::ui::bidi_line(shaped, bx::ui::bidi_levels(shaped, true), 0, shaped.size());
  };
  check(drawn("שלום 60") == "60 םולש" && drawn("שלום 2.89 GB") == "2.89 GB םולש" && drawn("שלום ALT+5 (VIEW+LS) שלום") == "םולש ALT+5 (VIEW+LS) םולש" &&
            drawn("Linux، שלום") == "םולש ،Linux" &&
            drawn("שלום (שלום) 5") == "5 (םולש) םולש", "Hebrew runs from the right, each number and Latin word inside it from the left");
  check(drawn("لا") == "ﻻ" && drawn("بب") == "ﺐﺑ", "Arabic letters join, lam and alef as one");
  check(drawn("ب\xE2\x80\x8C" "ب") == "ﺏﺏ", "a Persian non-joiner keeps two letters apart and is not drawn");

  // Every catalogue: nothing missing, nothing extra, the same values in the braces, each plural form, whole characters.
  const std::string folder = std::string(BUFFRX_SOURCE_DIR) + "/locales";
  std::string error;
  bx::Json list, source;
  check(bx::Json::parse(l10n::read_file(folder + "/languages.json"), list, error) && bx::Json::parse(l10n::read_file(folder + "/source.json"), source, error), "the list of languages reads");
  for (const bx::Json& language : list.items()) {
    const std::string id = language["id"].as_string();
    check(bx::fs::exists(folder + "/flags/" + language["flag"].as_string() + ".png"), (id + " has its flag").c_str());
    if (id == "en") continue;
    bx::Json catalog;
    const std::string text = l10n::read_file(folder + "/" + id + ".json");
    check(bx::Json::parse(text, catalog, error) && catalog.is_object(), (id + " reads: " + error).c_str());
    check(text.find("\xEF\xBF\xBD") == std::string::npos, (id + " has no broken character").c_str());
    std::string wrong;
    std::vector<std::string> forms;
    for (int64_t n = 0; n <= 120; ++n) {
      const std::string one = l10n::plural_category(id, n);
      if (std::find(forms.begin(), forms.end(), one) == forms.end()) forms.push_back(one);
    }
    for (const auto& [key, about] : source.fields()) {
      const bx::Json& value = catalog[key];
      if (about.has("one")) {
        for (const std::string& name : forms) {
          const std::string one = value[name].as_string();
          if (one.empty()) wrong = key + " [" + name + "]";
          // A form for one exact number may leave the number out ("one clip"); no form may name a value English does not give.
          for (const std::string& mark : l10n_marks(one)) if (key.find(mark) == std::string::npos) wrong = key + " " + mark;
        }
      } else if (value.as_string().empty() || l10n_marks(value.as_string()) != l10n_marks(key)) {
        wrong = key;
      }
    }
    for (const auto& [key, value] : catalog.fields()) if (!source.has(key)) wrong = "not in the sources: " + key;
    check(wrong.empty(), (id + " has every text: " + wrong).c_str());

    // The letters JetBrains Mono does not have come from a font cut for the texts as they are now (tools/l10n.py fonts).
    const std::string font = l10n::read_file(folder + "/fonts/" + id + ".ttf");
    std::string without;
    const auto draws = [&](const std::string& words) {
      std::vector<uint32_t> letters = bx::ui::codepoints(words);
      if (bx::ui::has_rtl(words)) letters = bx::ui::shape_arabic(letters);
      for (const uint32_t c : letters)
        if (c >= 0x590 && !(c >= 0x1E00 && c <= 0x2BFF) && !font_has(font, c)) { bx::ui::append_utf8(without, c); without += ' '; }
    };
    for (const auto& [key, value] : catalog.fields()) {
      if (value.is_string()) draws(value.as_string());
      else for (const auto& [form, words] : value.fields()) draws(words.as_string());
    }
    check(without.empty(), (id + " has a font for each letter, not for: " + without.substr(0, 60)).c_str());
    // Its name stands in the list whatever language is on.
    const std::string names = l10n::read_file(folder + "/fonts/names.ttf");
    std::vector<uint32_t> name = bx::ui::codepoints(language["name"].as_string());
    if (bx::ui::has_rtl(language["name"].as_string())) name = bx::ui::shape_arabic(name);
    check(std::all_of(name.begin(), name.end(), [&](uint32_t c) { return c < 0x590 || (c >= 0x1E00 && c <= 0x2BFF) || font_has(names, c); }), (id + " can write its own name").c_str());
  }
}
