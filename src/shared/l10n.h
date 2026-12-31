// The interface's words in the person's language.
//
// The English text is the key: tr("Save clip") gives the active language's words, or the English itself when that language has
// none, so a missing translation is never an empty label. locales/<id>.json holds one language, locales/languages.json lists them,
// and tools/l10n.py collects the keys from the sources (docs: locales/README.md).
//
//   tr("Save clip")                                   a fixed text; the pointer stays good for the life of the process
//   tr("Cancel##windows")                             a control's label: the id after ## never changes with the language
//   trf("Keeping {length}", {{"length", text}})       a sentence with values in it: never build one out of pieces
//   trn("{n} clip", "{n} clips", count)               a sentence with a count, in the language's own plural forms
//   tr_message(error)                                 English the engine made (an error, a notice), translated where it is shown
//   tr_as("Recording", N_("Recording now"))           an English word with two meanings: the second one's own key
//   N_("Save clip")                                   marks a text for the collector in a table; tr() it where it is drawn
//
// What goes over the pipe, into a log or onto the disk stays English.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "fs.h"
#include "json.h"
#include "system_words.h"

namespace bx::l10n {

struct Language {
  std::string id;       // the name of its file, a BCP 47 tag: "pt-BR"
  std::string name;     // in its own language and script
  std::string english;  // for a search and for the log
  std::string flag;     // locales/flags/<flag>.png
  std::string decimal = ".";
  bool rtl = false;
};

using Values = std::initializer_list<std::pair<const char*, std::string>>;

// The CLDR plural category of a whole number.
inline const char* plural_category(const std::string& language, int64_t n) {
  if (n < 0) n = -n;
  const std::string base = language.substr(0, language.find('-'));
  const int64_t ten = n % 10, hundred = n % 100;
  if (base == "ru" || base == "uk") {
    if (ten == 1 && hundred != 11) return "one";
    return ten >= 2 && ten <= 4 && (hundred < 12 || hundred > 14) ? "few" : "many";
  }
  if (base == "pl") {
    if (n == 1) return "one";
    return ten >= 2 && ten <= 4 && (hundred < 12 || hundred > 14) ? "few" : "many";
  }
  if (base == "cs") return n == 1 ? "one" : n >= 2 && n <= 4 ? "few" : "other";
  if (base == "ro") return n == 1 ? "one" : n == 0 || (hundred >= 1 && hundred <= 19) ? "few" : "other";
  if (base == "ar") {
    if (n <= 2) return n == 0 ? "zero" : n == 1 ? "one" : "two";
    return hundred >= 3 && hundred <= 10 ? "few" : hundred >= 11 ? "many" : "other";
  }
  if (base == "he") return n == 1 ? "one" : n == 2 ? "two" : "other";
  if (base == "ja" || base == "ko" || base == "zh" || base == "id" || base == "vi") return "other";
  if (base == "fr" || base == "fa" || language == "pt-BR") return n <= 1 ? "one" : "other";
  return n == 1 ? "one" : "other";
}

inline std::string fill(std::string text, Values values) {
  for (const auto& [name, value] : values) {
    const std::string mark = "{" + std::string(name) + "}";
    for (size_t at = text.find(mark); at != std::string::npos; at = text.find(mark, at + value.size())) text.replace(at, mark.size(), value);
  }
  return text;
}

// A text with {values} cut into its fixed parts: "Could not open {file}." is {"Could not open ", "."} and {"file"}.
struct Template {
  std::string key;
  std::vector<std::string> fixed, names;
  size_t weight = 0;
};
inline Template template_of(const std::string& key) {
  Template out;
  out.key = key;
  size_t from = 0;
  for (size_t open = key.find('{'); open != std::string::npos; open = key.find('{', from)) {
    const size_t close = key.find('}', open);
    if (close == std::string::npos) break;
    out.fixed.push_back(key.substr(from, open - from));
    out.names.push_back(key.substr(open + 1, close - open - 1));
    from = close + 1;
  }
  out.fixed.push_back(key.substr(from));
  for (const std::string& part : out.fixed) out.weight += part.size();
  return out;
}
inline bool template_match(const Template& form, const std::string& text, std::vector<std::string>& found) {
  found.clear();
  const std::string& head = form.fixed.front();
  const std::string& tail = form.fixed.back();
  if (text.size() < form.weight || text.compare(0, head.size(), head) != 0) return false;
  size_t at = head.size();
  for (size_t i = 1; i < form.fixed.size(); ++i) {
    const bool last = i + 1 == form.fixed.size();
    if (last && text.size() < tail.size() + at) return false;
    const size_t next = last ? text.size() - tail.size() : text.find(form.fixed[i], at);
    if (next == std::string::npos || (last && text.compare(next, tail.size(), tail) != 0)) return false;
    if (next == at) return false;  // a value is never empty
    found.push_back(text.substr(at, next - at));
    at = next + form.fixed[i].size();
  }
  return true;
}

struct Catalog {
  Language language;
  std::unordered_map<std::string, std::string> words;
  std::unordered_map<std::string, std::map<std::string, std::string>> plurals;
  std::vector<Template> templates;  // the longest fixed text first
  mutable std::mutex mutex;
  mutable std::unordered_map<std::string, std::string> labels, messages;

  const std::string* find(const std::string& key) const {
    const auto at = words.find(key);
    return at == words.end() || at->second.empty() ? nullptr : &at->second;
  }
};

inline std::unique_ptr<Catalog> parse_catalog(const Language& language, const std::string& text, const std::vector<std::string>& messages) {
  std::string error;
  Json json;
  if (!Json::parse(text, json, error) || !json.is_object()) return nullptr;
  auto out = std::make_unique<Catalog>();
  out->language = language;
  for (const auto& [key, value] : json.fields()) {
    if (value.is_string()) {
      out->words[key] = value.as_string();
    } else if (value.is_object()) {
      for (const auto& [category, words] : value.fields()) out->plurals[key][category] = words.as_string();
    }
  }
  for (const std::string& key : messages) {
    if (out->words.count(key)) out->templates.push_back(template_of(key));
  }
  std::stable_sort(out->templates.begin(), out->templates.end(), [](const Template& a, const Template& b) { return a.weight > b.weight; });
  return out;
}

struct State {
  std::atomic<const Catalog*> active{nullptr};  // null: English
  std::atomic<uint32_t> version{0};             // counts the switches, for a window that has to build its fonts again
  std::mutex mutex;
  std::string folder;
  std::vector<Language> languages;
  std::vector<std::string> messages;  // the engine's own sentences with values in them (messages.json)
  std::map<std::string, std::unique_ptr<Catalog>> loaded;  // kept for good: a text handed out stays good after a switch
};
inline State& state() {
  static State all;
  return all;
}
inline const Catalog* active() { return state().active.load(std::memory_order_acquire); }
inline uint32_t version() { return state().version.load(std::memory_order_acquire); }
inline std::string language() { return active() ? active()->language.id : "en"; }
inline std::string folder() { return state().folder; }
inline const std::vector<Language>& languages() { return state().languages; }

inline std::string read_file(const std::string& path) {
  std::string text;
  if (std::FILE* file = std::fopen(path.c_str(), "rb")) {
    char part[16384];
    for (size_t got; (got = std::fread(part, 1, sizeof(part), file)) > 0;) text.append(part, got);
    std::fclose(file);
  }
  return text;
}

// Once, before the first text: where the languages are. False when the folder has none, and everything stays English.
inline bool open(const std::string& folder) {
  State& all = state();
  std::lock_guard<std::mutex> lock(all.mutex);
  Json list;
  std::string error;
  if (!Json::parse(read_file(folder + fs::kSep + "languages.json"), list, error) || !list.is_array()) return false;
  all.folder = folder;
  all.languages.clear();
  for (const Json& item : list.items()) {
    Language one;
    one.id = item["id"].as_string();
    one.name = item["name"].as_string();
    one.english = item["english"].as_string();
    one.flag = item["flag"].as_string();
    one.decimal = item["decimal"].as_string(".");
    one.rtl = item["rtl"].as_bool();
    if (!one.id.empty() && (one.id == "en" || fs::exists(folder + fs::kSep + one.id + ".json"))) all.languages.push_back(std::move(one));
  }
  all.messages.clear();
  Json messages;
  if (Json::parse(read_file(folder + fs::kSep + "messages.json"), messages, error) && messages.is_array())
    for (const Json& item : messages.items()) all.messages.push_back(item.as_string());
  return !all.languages.empty();
}

inline std::string lower_tag(std::string tag) {
  tag = tag.substr(0, tag.find_first_of(".@"));
  for (char& c : tag) c = c == '_' ? '-' : c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
  return tag;
}

// The language of the list that fits a system's tag ("zh_HK.UTF-8", "pt-AO", "no"), or "".
inline std::string match_language(const std::vector<Language>& all, const std::string& wanted) {
  std::string tag = lower_tag(wanted);
  if (tag.empty()) return std::string();
  for (const Language& one : all) if (lower_tag(one.id) == tag) return one.id;
  const std::string base = tag.substr(0, tag.find('-'));
  if (base == "zh") tag = tag.find("hant") != std::string::npos || tag.find("-tw") != std::string::npos || tag.find("-hk") != std::string::npos || tag.find("-mo") != std::string::npos ? "zh-tw" : "zh-cn";
  else if (base == "pt") tag = tag == "pt" ? "pt-br" : "pt-pt";
  else if (base == "no" || base == "nn") tag = "nb";
  else if (base == "iw") tag = "he";
  else if (base == "in") tag = "id";
  else tag = base;
  for (const Language& one : all) if (lower_tag(one.id) == tag) return one.id;
  return std::string();
}

// The languages the person's system is set to, the preferred one first (platform/<system>/fs.cpp).
std::vector<std::string> system_languages();

// The language a setting means: its own id, or for "auto" (and an id this build does not have) the system's, or English.
inline std::string resolve(const std::vector<Language>& all, const std::string& setting, const std::vector<std::string>& system) {
  if (setting != "auto" && !setting.empty()) {
    const std::string chosen = match_language(all, setting);
    if (!chosen.empty()) return chosen;
  }
  for (const std::string& tag : system) {
    const std::string found = match_language(all, tag);
    if (!found.empty()) return found;
  }
  return "en";
}

// Makes a language the active one ("auto" follows the system). Any thread. Returns the id in use now.
inline std::string use(const std::string& setting) {
  State& all = state();
  std::lock_guard<std::mutex> lock(all.mutex);
  const std::string id = resolve(all.languages, setting, system_languages());
  const Catalog* next = nullptr;
  if (id != "en") {
    std::unique_ptr<Catalog>& slot = all.loaded[id];
    if (!slot) {
      for (const Language& one : all.languages)
        if (one.id == id) slot = parse_catalog(one, read_file(all.folder + fs::kSep + id + ".json"), all.messages);
    }
    next = slot.get();
  }
  if (all.active.exchange(next, std::memory_order_acq_rel) != next) all.version.fetch_add(1, std::memory_order_acq_rel);
  return next ? id : "en";
}

// The file with the active language's words, or "" for English: what a page's process is told (--language).
inline std::string file() { return active() ? folder() + fs::kSep + language() + ".json" : std::string(); }

// What a page runs before anything else of its own (ui/src/lib/l10n.ts reads it; src-tauri/src/words.rs writes the same).
inline std::string page_script() {
  const Catalog* words = active();
  if (!words) return std::string();
  Json about = Json::object();
  about.set("id", Json(words->language.id));
  about.set("rtl", Json(words->language.rtl));
  about.set("decimal", Json(words->language.decimal));
  return "window.__BUFFRX_LANGUAGE={about:" + about.dump() + ",words:" + read_file(file()) + ",messages:" + read_file(folder() + fs::kSep + "messages.json") + "};";
}

}  // namespace bx::l10n

namespace bx {

inline const char* tr(const char* english) {
  const l10n::Catalog* words = l10n::active();
  if (!words || !english) return english;
  const char* id = std::strstr(english, "##");
  if (!id) {
    const std::string* found = words->find(english);
    return found ? found->c_str() : english;
  }
  const std::string* found = words->find(std::string(english, id));
  if (!found) return english;
  std::lock_guard<std::mutex> lock(words->mutex);
  std::string& label = words->labels[english];
  if (label.empty()) label = *found + "###" + english;
  return label.c_str();
}
inline std::string tr(const std::string& english) { return tr(english.c_str()); }

// An English word with two meanings: the text of `key` where there is one, so each meaning has its own translation.
inline const char* tr_as(const char* english, const char* key) { return l10n::active() ? tr(key) : english; }

// The label of a control with no id of its own: two labels that come out alike in some language still are two controls.
inline std::string tr_id(const std::string& english) {
  return l10n::active() && english.find("##") == std::string::npos ? std::string(tr(english.c_str())) + "###" + english : tr(english);
}

inline std::string trf(const char* english, l10n::Values values) { return l10n::fill(tr(english), values); }

// `other` is the key. English needs only the two forms given here.
inline std::string trn(const char* one, const char* other, int64_t n, l10n::Values values = {}) {
  std::string text = n == 1 ? one : other;
  if (const l10n::Catalog* words = l10n::active()) {
    const auto forms = words->plurals.find(other);
    if (forms != words->plurals.end()) {
      auto form = forms->second.find(l10n::plural_category(words->language.id, n));
      if (form == forms->second.end()) form = forms->second.find("other");
      if (form != forms->second.end() && !form->second.empty()) text = form->second;
    }
  }
  return l10n::fill(l10n::fill(text, {{"n", std::to_string(n)}}), values);
}

namespace l10n {
// The words for a finished English text, or false when no part of it is known.
inline bool message(const Catalog& words, const std::string& english, std::string& out, int depth = 0) {
  if (const std::string* found = words.find(english)) {
    out = *found;
    return true;
  }
  if (depth > 4) return false;
  const auto inner = [&](const std::string& part) {
    std::string text;
    return message(words, part, text, depth + 1) ? text : part;
  };
  std::vector<std::string> values;
  for (const Template& form : words.templates) {
    if (!template_match(form, english, values)) continue;
    out = *words.find(form.key);
    for (size_t i = 0; i < values.size(); ++i) out = fill(out, {{form.names[i].c_str(), inner(values[i])}});
    return true;
  }
  // Two texts put together: one sentence after another, or what failed and why. Each half stands on its own.
  for (const char* joint : {"\n\n", ". ", ": ", "; ", ", "}) {
    const size_t size = std::strlen(joint), keep = joint[0] == '.' ? 1 : 0;
    for (size_t at = english.find(joint); at != std::string::npos; at = english.find(joint, at + size)) {
      const std::string left = english.substr(0, at + keep), right = english.substr(at + size);
      std::string first, second;
      const bool one = message(words, left, first, depth + 1), two = !right.empty() && message(words, right, second, depth + 1);
      if (!one && !two) continue;
      out = (one ? first : left) + (joint + keep) + (two ? second : right);
      return true;
    }
  }
  return false;
}
}  // namespace l10n

// A finished English text from the engine: known word for word, a known sentence with values in it, or two of those together.
inline std::string tr_message(const std::string& english) {
  const l10n::Catalog* words = l10n::active();
  if (!words || english.empty()) return english;
  std::lock_guard<std::mutex> lock(words->mutex);
  const auto known = words->messages.find(english);
  if (known != words->messages.end()) return known->second;
  std::string text;
  if (!l10n::message(*words, english, text)) text = english;
  if (words->messages.size() > 256) words->messages.clear();
  return words->messages[english] = text;
}

// "1,5" where a comma parts the decimals.
inline std::string local_number(std::string number) {
  const l10n::Catalog* words = l10n::active();
  if (words && words->language.decimal != ".") {
    const size_t dot = number.find('.');
    if (dot != std::string::npos) number.replace(dot, 1, words->language.decimal);
  }
  return number;
}

}  // namespace bx
