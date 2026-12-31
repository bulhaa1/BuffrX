#include "i18n.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <string_view>
#include <unordered_map>

#include "i18n_zh.h"

namespace bx::i18n
{
  namespace
  {

    Mode parsed_mode(const std::string &setting)
    {
      if (setting == "en" || setting == "en-US" || setting == "english")
        return Mode::english;
      if (setting == "zh-CN" || setting == "zh" || setting == "chinese")
        return Mode::chinese;
      return Mode::automatic;
    }

    bool system_is_chinese()
    {
      // The display language, not the regional format: an English Windows with a Chinese keyboard still
      // wants an English interface, and a Chinese Windows with an English locale still wants Chinese.
      return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
    }

    bool effective(Mode mode)
    {
      return mode == Mode::chinese || (mode == Mode::automatic && system_is_chinese());
    }

    std::atomic<int> g_mode{static_cast<int>(Mode::automatic)};
    std::atomic<bool> g_chinese{false};
    std::atomic<unsigned> g_revision{1};

    using Table = std::unordered_map<std::string_view, const char *>;

    const Table &table()
    {
      static const Table built = []
      {
        Table out;
        out.reserve(sizeof(kTranslations) / sizeof(kTranslations[0]));
        for (const Entry &entry : kTranslations)
          out.emplace(entry.en, entry.zh);
        return out;
      }();
      return built;
    }

    // The codepoints in the Chinese column: what the font atlas has to carry beyond its base ranges.
    unsigned codepoint_at(const std::string &text, size_t &at)
    {
      const unsigned char lead = static_cast<unsigned char>(text[at]);
      size_t length = 1;
      unsigned value = lead;
      if (lead >= 0xF0 && at + 3 < text.size())
      {
        value = ((lead & 0x07u) << 18) | ((static_cast<unsigned char>(text[at + 1]) & 0x3Fu) << 12) |
                ((static_cast<unsigned char>(text[at + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(text[at + 3]) & 0x3Fu);
        length = 4;
      }
      else if (lead >= 0xE0 && at + 2 < text.size())
      {
        value = ((lead & 0x0Fu) << 12) | ((static_cast<unsigned char>(text[at + 1]) & 0x3Fu) << 6) |
                (static_cast<unsigned char>(text[at + 2]) & 0x3Fu);
        length = 3;
      }
      else if (lead >= 0xC0 && at + 1 < text.size())
      {
        value = ((lead & 0x1Fu) << 6) | (static_cast<unsigned char>(text[at + 1]) & 0x3Fu);
        length = 2;
      }
      at += length;
      return value;
    }

    const std::set<unsigned> &all_glyphs()
    {
      static const std::set<unsigned> built = []
      {
        std::set<unsigned> out;
        for (const Entry &entry : kTranslations)
        {
          const std::string text(entry.zh);
          for (size_t at = 0; at < text.size();)
          {
            const unsigned codepoint = codepoint_at(text, at);
            if (codepoint >= 0x80 && codepoint <= 0xFFFF)
              out.insert(codepoint);
          }
        }
        return out;
      }();
      return built;
    }

  } // namespace

  void initialise(const std::string &setting) { set(setting); }

  bool set(const std::string &setting)
  {
    const Mode mode = parsed_mode(setting);
    g_mode.store(static_cast<int>(mode), std::memory_order_relaxed);
    const bool now = effective(mode);
    const bool before = g_chinese.exchange(now, std::memory_order_relaxed);
    if (before != now)
    {
      g_revision.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    return false;
  }

  Mode mode() { return static_cast<Mode>(g_mode.load(std::memory_order_relaxed)); }

  bool chinese() { return g_chinese.load(std::memory_order_relaxed); }

  const char *code() { return chinese() ? "zh-CN" : "en"; }

  const char *setting()
  {
    switch (mode())
    {
    case Mode::english:
      return "en";
    case Mode::chinese:
      return "zh-CN";
    default:
      return "auto";
    }
  }

  unsigned revision() { return g_revision.load(std::memory_order_relaxed); }

  const char *tr(const char *english)
  {
    if (!english || !*english || !chinese())
      return english;
    const Table &entries = table();
    const auto found = entries.find(std::string_view(english));
    return found == entries.end() ? english : found->second;
  }

  std::string tr(const std::string &english) { return std::string(tr(english.c_str())); }

  std::string trf(const char *english, std::initializer_list<std::string> arguments)
  {
    std::string out = tr(english);
    // From the last argument backwards, so {1} can never eat the start of {10}: the interface never has
    // more than ten placeholders in a sentence, and a translation may put them in any order.
    int index = static_cast<int>(arguments.size());
    for (auto it = arguments.end(); it != arguments.begin();)
    {
      --it;
      --index;
      const std::string token = "{" + std::to_string(index) + "}";
      if (const size_t at = out.find(token); at != std::string::npos)
        out.replace(at, token.size(), *it);
    }
    return out;
  }

  std::string trf(const char *english, const std::vector<std::string> &arguments)
  {
    std::string out = tr(english);
    for (int index = static_cast<int>(arguments.size()) - 1; index >= 0; --index)
    {
      const std::string token = "{" + std::to_string(index) + "}";
      if (const size_t at = out.find(token); at != std::string::npos)
        out.replace(at, token.size(), arguments[static_cast<size_t>(index)]);
    }
    return out;
  }

  const char *trn(const char *singular, const char *plural, long long count)
  {
    if (chinese())
      return tr(singular);
    return count == 1 ? singular : plural;
  }

  const std::set<unsigned> &glyphs() { return all_glyphs(); }

} // namespace bx::i18n
