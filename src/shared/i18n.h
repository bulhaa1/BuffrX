// The interface's language: English, Simplified Chinese, or the language Windows is set to.
//
// English is the key everywhere: a source string is written as it is, and tr() looks it up. A string
// with no entry comes back as English, so a new upstream string is never blank and a translation can
// be added without touching the code that draws it. Internal names (protocol commands, config keys,
// file names, log lines) are never looked up.
//
// One process-wide setting serves the engine, the native panel and the launcher. The editor page has
// its own copy of the same idea (ui/src/lib/i18n.ts) because it runs in the WebView.
#pragma once

#include <initializer_list>
#include <set>
#include <string>
#include <vector>

namespace bx::i18n
{

  enum class Mode
  {
    automatic, // follow Windows' display language
    english,
    chinese,
  };

  // Reads "auto" / "en" / "zh-CN" (the stored config value) and makes it current. Call once at startup,
  // and whenever the stored setting is applied.
  void initialise(const std::string &setting);

  // The same, for a setting already parsed. True when the effective language changed.
  bool set(const std::string &setting);

  Mode mode();
  bool chinese();          // the effective language: automatic has been resolved
  const char *code();       // "en" or "zh-CN"
  const char *setting();    // "auto", "en" or "zh-CN": what the config file keeps
  unsigned revision();      // bumps when the effective language changes: the font atlas follows it

  // A display string. English goes in; the current language comes out.
  const char *tr(const char *english);
  std::string tr(const std::string &english);

  // A sentence with {0}, {1}… placeholders, replaced in the order given. The translation may reorder
  // them, so word order is never assumed.
  std::string trf(const char *english, std::initializer_list<std::string> arguments);
  std::string trf(const char *english, const std::vector<std::string> &arguments);

  // One of two English forms chosen by count; both keys map to the same Chinese form.
  const char *trn(const char *singular, const char *plural, long long count);

  // Codepoints the current language's strings need beyond ImGui's base ranges (Chinese ideographs and
  // punctuation), so the atlas can merge a CJK face only when it is actually needed.
  const std::set<unsigned> &glyphs();

} // namespace bx::i18n
