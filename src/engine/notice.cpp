#include "notice.h"

#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "../shared/fs.h"
#include "../shared/log.h"
#include "themes.h"

namespace bx {
namespace {

constexpr uint64_t kMaxCustomSoundBytes = 4ull * 1024ull * 1024ull;

std::string sounds_path(const std::string& data_root, const std::string& leaf) {
  std::string base = data_root;
  if (!base.empty() && (base.back() == '\\' || base.back() == '/')) base.pop_back();
  return (base.empty() ? base : base + fs::kSep) + "sounds" + fs::kSep + leaf;
}

struct CustomSoundEntry {
  uint64_t size = 0;
  int64_t mtime = 0;
  bool ok = false;
  SoundBytes bytes;
};

std::mutex g_custom_sound_mutex;
std::map<std::string, CustomSoundEntry> g_custom_sound_cache;
std::set<std::string> g_custom_sound_warned;

}  // namespace

ToastColors toast_colors(const std::string& theme) {
  const ThemeColors& t = theme_colors(theme);
  ToastColors colors;
  colors.accent = t.acc;
  colors.on_accent = t.on;
  colors.surface = t.tile;
  colors.line = t.line;
  colors.ink = t.fg;
  colors.muted = t.muted;
  colors.warn = t.warn;
  return colors;
}

bool sound_event_of(ToastChime chime, SoundEvent& out) {
  switch (chime) {
    case ToastChime::saved: out = SoundEvent::saved; return true;
    case ToastChime::quick: out = SoundEvent::quick; return true;
    case ToastChime::shot: out = SoundEvent::shot; return true;
    case ToastChime::started: out = SoundEvent::started; return true;
    case ToastChime::stopped: out = SoundEvent::stopped; return true;
    case ToastChime::alert: out = SoundEvent::alert; return true;
    case ToastChime::none: break;
  }
  return false;
}

const std::vector<uint8_t>& toast_chime_wav(ToastChime chime) {
  static const std::vector<uint8_t> silent;
  switch (chime) {
    case ToastChime::saved: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::saved); return wav; }
    case ToastChime::quick: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::quick); return wav; }
    case ToastChime::shot: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::shot); return wav; }
    case ToastChime::started: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::started); return wav; }
    case ToastChime::stopped: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::stopped); return wav; }
    case ToastChime::alert: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::alert); return wav; }
    case ToastChime::none: break;
  }
  return silent;
}

SoundBytes set_sound(const std::string& set, SoundEvent event) {
  static std::mutex mutex;
  static std::map<std::pair<std::string, int>, SoundBytes> cache;
  const std::string id = sound_set_or_default(set);
  const auto key = std::make_pair(id, static_cast<int>(event));
  std::lock_guard<std::mutex> lock(mutex);
  const auto found = cache.find(key);
  if (found != cache.end()) return found->second;
  SoundBytes bytes = std::make_shared<std::vector<uint8_t>>(sound_render_wav(id, event));
  cache.emplace(key, bytes);
  return bytes;
}

SoundBytes notice_sound(SoundEvent event, const std::string& set, const std::string& custom_leaf,
                        const std::string& data_root) {
  if (custom_leaf.empty() || !sound_leaf_valid(custom_leaf)) return set_sound(set, event);
  const std::string path = sounds_path(data_root, custom_leaf);
  fs::Info info;
  const bool exists = fs::info(path, info) && !info.dir;
  const uint64_t size = exists ? static_cast<uint64_t>(info.size) : 0;
  const int64_t mtime = exists ? info.modified_ms : 0;
  bool warn = false;
  {
    std::lock_guard<std::mutex> lock(g_custom_sound_mutex);
    const auto found = g_custom_sound_cache.find(path);
    if (exists && found != g_custom_sound_cache.end() && found->second.size == size && found->second.mtime == mtime) {
      if (found->second.ok) return found->second.bytes;
      warn = g_custom_sound_warned.insert(custom_leaf).second;
    } else {
      bool ok = false;
      SoundBytes bytes;
      if (exists && size > 0 && size <= kMaxCustomSoundBytes) {
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file) {
          std::vector<uint8_t> data(static_cast<size_t>(size));
          const size_t read = std::fread(data.data(), 1, data.size(), file);
          const bool closed = std::fclose(file) == 0;
          if (read == data.size() && closed && wav_playable(data.data(), data.size())) {
            bytes = std::make_shared<std::vector<uint8_t>>(std::move(data));
            ok = true;
          }
        }
      }
      g_custom_sound_cache[path] = CustomSoundEntry{size, mtime, ok, bytes};
      if (ok) return bytes;
      warn = g_custom_sound_warned.insert(custom_leaf).second;
    }
  }
  if (warn) BX_LOG_WARN("notice sound: custom file %s is not playable, using the set's sound", custom_leaf.c_str());
  return set_sound(set, event);
}

}  // namespace bx
