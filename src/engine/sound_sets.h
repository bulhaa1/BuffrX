// Notification sounds: the built-in synthesized sets and the custom sound preparation rules.
// Pure C++ with no Windows headers, so the engine, the interface and the tests share one table.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../shared/l10n.h"

namespace bx {

enum class SoundEvent { saved, quick, shot, started, stopped, alert };
constexpr int kSoundEventCount = 6;

inline const char* sound_event_key(SoundEvent e) {
  switch (e) {
    case SoundEvent::saved: return "saved";
    case SoundEvent::quick: return "quick";
    case SoundEvent::shot: return "shot";
    case SoundEvent::started: return "started";
    case SoundEvent::stopped: return "stopped";
    case SoundEvent::alert: return "alert";
  }
  return "saved";
}

inline bool sound_event_from_key(const std::string& key, SoundEvent& out) {
  if (key == "saved") out = SoundEvent::saved;
  else if (key == "quick") out = SoundEvent::quick;
  else if (key == "shot") out = SoundEvent::shot;
  else if (key == "started") out = SoundEvent::started;
  else if (key == "stopped") out = SoundEvent::stopped;
  else if (key == "alert") out = SoundEvent::alert;
  else return false;
  return true;
}

inline const char* sound_event_label(SoundEvent e) {
  switch (e) {
    case SoundEvent::saved: return tr("Clip saved");
    case SoundEvent::quick: return tr("Quick clip");
    case SoundEvent::shot: return tr("Screenshot");
    case SoundEvent::started: return tr("Recording started");
    case SoundEvent::stopped: return tr("Recording saved");
    case SoundEvent::alert: return tr("Problem");
  }
  return tr("Clip saved");
}

struct SoundSetInfo {
  const char* id;
  const char* name;  // the description the card shows as its title
};

inline const std::vector<SoundSetInfo>& sound_sets() {
  static const std::vector<SoundSetInfo> sets = {
      {"wood", N_("Warm marimba")},      {"air", N_("Soft bell")},         {"air_classic", N_("Gentle chimes")},
      {"glass", N_("Bright, crystal")},  {"pulse", N_("Warm arcade")},     {"tick", N_("Barely there")},
  };
  return sets;
}

inline bool sound_set_is_default(const SoundSetInfo& info) { return std::strcmp(info.id, "wood") == 0; }

// The label a card or picker shows: the description, plus (default) beside the Wood set.
inline std::string sound_set_label(const SoundSetInfo& info) {
  return sound_set_is_default(info) ? trf("{name} (default)", {{"name", tr(info.name)}}) : std::string(tr(info.name));
}

inline bool sound_set_known(const std::string& id) {
  for (const SoundSetInfo& info : sound_sets()) {
    if (id == info.id) return true;
  }
  return false;
}

// The person's own mix, as a set of its own: a pick or a file for each sound. It is kept while a built-in set is in use, so
// trying one never costs the mix.
constexpr const char* kSoundMix = "custom";

inline std::string sound_set_or_default(const std::string& id) {
  return sound_set_known(id) || id == kSoundMix ? id : "wood";
}

// The built-in set one event uses: the set itself, or in the person's own mix that event's pick (wood without one).
inline std::string sound_set_for(SoundEvent e, const std::string& base,
                                 const std::map<std::string, std::string>& picks) {
  if (base != kSoundMix) return sound_set_known(base) ? base : "wood";
  const auto found = picks.find(sound_event_key(e));
  return found != picks.end() && sound_set_known(found->second) ? found->second : "wood";
}

// The person's own file for one event: only their mix plays it.
inline std::string sound_file_for(SoundEvent e, const std::string& base, const std::map<std::string, std::string>& files) {
  const auto found = files.find(sound_event_key(e));
  return base == kSoundMix && found != files.end() ? found->second : std::string();
}

// Changing one sound works on the mix. The first time there is none, and it starts as the set in use.
inline void sound_mix_begin(std::string& base, std::map<std::string, std::string>& picks,
                            const std::map<std::string, std::string>& files) {
  if (base == kSoundMix) return;
  if (picks.empty() && files.empty()) {
    for (int i = 0; i < kSoundEventCount; ++i) picks[sound_event_key(static_cast<SoundEvent>(i))] = sound_set_or_default(base);
  }
  base = kSoundMix;
}

// Louder or quieter by a whole percentage, 100 as made. Held inside full scale.
inline std::vector<uint8_t> wav_at_volume(std::vector<uint8_t> wav, int percent) {
  if (percent == 100 || wav.size() < 44) return wav;
  size_t at = 12;
  while (at + 8 <= wav.size() && std::memcmp(wav.data() + at, "data", 4) != 0) {
    const uint32_t bytes = wav[at + 4] | (wav[at + 5] << 8) | (wav[at + 6] << 16) | (static_cast<uint32_t>(wav[at + 7]) << 24);
    if (bytes > wav.size() - at - 8) return wav;
    at += 8 + bytes + (bytes & 1u);
  }
  if (at + 8 > wav.size() || std::memcmp(wav.data() + at, "data", 4) != 0) return wav;
  const uint32_t data_bytes = wav[at + 4] | (wav[at + 5] << 8) | (wav[at + 6] << 16) | (static_cast<uint32_t>(wav[at + 7]) << 24);
  const size_t data_end = std::min(wav.size(), at + 8 + static_cast<size_t>(data_bytes));
  for (size_t i = at + 8; i + 1 < data_end; i += 2) {
    const int sample = static_cast<int16_t>(wav[i] | (wav[i + 1] << 8));
    const int scaled = std::clamp(sample * percent / 100, -32000, 32000);
    wav[i] = static_cast<uint8_t>(scaled & 0xff);
    wav[i + 1] = static_cast<uint8_t>((scaled >> 8) & 0xff);
  }
  return wav;
}

inline void put16(std::vector<uint8_t>& out, uint16_t value) {
  out.push_back(static_cast<uint8_t>(value & 0xff));
  out.push_back(static_cast<uint8_t>(value >> 8));
}

inline void put32(std::vector<uint8_t>& out, uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<uint8_t>((value >> shift) & 0xff));
}

inline std::vector<uint8_t> wav_from_samples(const std::vector<float>& mono, uint32_t rate) {
  const uint32_t data_bytes = static_cast<uint32_t>(mono.size() * 2);
  std::vector<uint8_t> out;
  out.reserve(44 + data_bytes);
  out.insert(out.end(), {'R', 'I', 'F', 'F'});
  put32(out, 36 + data_bytes);
  out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  put32(out, 16);
  put16(out, 1);         // PCM
  put16(out, 1);         // mono
  put32(out, rate);
  put32(out, rate * 2);  // byte rate
  put16(out, 2);         // block align
  put16(out, 16);        // bits
  out.insert(out.end(), {'d', 'a', 't', 'a'});
  put32(out, data_bytes);
  for (float value : mono) {
    const double clamped = std::isfinite(value) ? std::clamp(static_cast<double>(value), -1.0, 1.0) : 0.0;
    put16(out, static_cast<uint16_t>(static_cast<int16_t>(clamped * 32000.0)));
  }
  return out;
}

struct Partial {
  double ratio;
  double gain;
  double decay_mul;
};

struct Voice {
  std::vector<Partial> partials;
  double attack_s = 0.060;
  double detune_cents = 0.0;
  double detune_gain = 0.0;
  double echo1_ms = 0.0;
  double echo1_gain = 0.0;
  double echo2_ms = 0.0;
  double echo2_gain = 0.0;
};

struct Note {
  double freq;
  double start_s;
  double gain;
};

inline std::vector<uint8_t> render_voice_wav(const Voice& voice, const std::vector<Note>& notes, double length_s,
                                             double decay, double target_peak) {
  constexpr uint32_t kRate = 48000;
  const size_t count = static_cast<size_t>(kRate * length_s);
  std::vector<double> dry(count, 0.0);
  const double pi = 3.14159265358979323846;
  for (size_t i = 0; i < count; ++i) {
    const double t = static_cast<double>(i) / kRate;
    double value = 0.0;
    for (const Note& note : notes) {
      const double local = t - note.start_s;
      if (local < 0.0) continue;
      const double attack = std::min(1.0, local / voice.attack_s);
      for (const Partial& partial : voice.partials) {
        value += note.gain * partial.gain * std::sin(2.0 * pi * note.freq * partial.ratio * local) * attack *
                 std::exp(-local * decay * partial.decay_mul);
      }
      if (voice.detune_gain != 0.0 && !voice.partials.empty()) {
        const Partial& first = voice.partials.front();
        const double detuned = note.freq * first.ratio * std::pow(2.0, voice.detune_cents / 1200.0);
        value += note.gain * voice.detune_gain * std::sin(2.0 * pi * detuned * local) * attack *
                 std::exp(-local * decay * first.decay_mul);
      }
    }
    dry[i] = value;
  }
  std::vector<double> mixed(count, 0.0);
  const long echo1 = voice.echo1_gain != 0.0 ? std::lround(voice.echo1_ms * kRate / 1000.0) : 0;
  const long echo2 = voice.echo2_gain != 0.0 ? std::lround(voice.echo2_ms * kRate / 1000.0) : 0;
  for (size_t i = 0; i < count; ++i) {
    double value = dry[i];
    if (voice.echo1_gain != 0.0 && static_cast<long>(i) >= echo1) value += voice.echo1_gain * dry[i - echo1];
    if (voice.echo2_gain != 0.0 && static_cast<long>(i) >= echo2) value += voice.echo2_gain * dry[i - echo2];
    mixed[i] = value;
  }
  const size_t fade_count = std::min<size_t>(count, static_cast<size_t>(0.020 * kRate));
  for (size_t k = 0; k < fade_count; ++k) {
    const double factor =
        fade_count > 1 ? static_cast<double>(fade_count - 1 - k) / static_cast<double>(fade_count - 1) : 0.0;
    mixed[count - fade_count + k] *= factor;
  }
  double peak = 0.0;
  for (double value : mixed) peak = std::max(peak, std::fabs(value));
  if (peak > 0.0) {
    const double gain = target_peak / peak;
    for (double& value : mixed) value *= gain;
  }
  std::vector<float> samples(mixed.size());
  for (size_t i = 0; i < mixed.size(); ++i) samples[i] = static_cast<float>(mixed[i]);
  return wav_from_samples(samples, kRate);
}

inline std::vector<uint8_t> sound_render_wav(const std::string& set, SoundEvent e) {
  const std::string id = sound_set_or_default(set);
  double target_peak = e == SoundEvent::alert ? 0.36 : 0.32;
  if (id == "air" || id == "air_classic") target_peak = e == SoundEvent::alert ? 0.32 : 0.28;
  else if (id == "glass" || id == "pulse") target_peak = e == SoundEvent::alert ? 0.30 : 0.26;
  else if (id == "tick") target_peak = e == SoundEvent::alert ? 0.22 : 0.18;
  Voice voice;
  std::vector<Note> notes;
  double length_s = 0.0;
  double decay = 0.0;
  // Every set except the owner's favourite Warm marimba is a short, round sine voice: gentle attack,
  // almost no upper partials, no long echo, tails of 0.10 to 0.30 seconds.
  if (id == "air") {
    voice.partials = {{1.0, 1.0, 1.0}, {0.5, 0.05, 0.9}, {2.0, 0.04, 1.8}};
    voice.detune_cents = 2.5;
    voice.detune_gain = 0.12;
    voice.echo1_ms = 35.0;
    voice.echo1_gain = 0.07;
    voice.attack_s = 0.014;
    decay = 15.0;
    switch (e) {
      case SoundEvent::saved: notes = {{659.3, 0.0, 1.0}, {784.0, 0.06, 0.70}}; length_s = 0.30; break;
      case SoundEvent::quick: notes = {{784.0, 0.0, 1.0}, {659.3, 0.06, 0.70}}; length_s = 0.30; break;
      case SoundEvent::shot: notes = {{440.0, 0.0, 1.0}, {587.3, 0.055, 0.75}}; length_s = 0.22; break;
      case SoundEvent::started: notes = {{587.3, 0.0, 1.0}}; length_s = 0.20; break;
      case SoundEvent::stopped: notes = {{440.0, 0.0, 1.0}}; length_s = 0.21; break;
      case SoundEvent::alert: notes = {{293.7, 0.0, 1.0}, {440.0, 0.10, 0.85}}; length_s = 0.24; break;
    }
  } else if (id == "air_classic") {
    voice.partials = {{1.0, 1.0, 1.0}, {2.0, 0.05, 1.8}, {0.5, 0.04, 0.9}};
    voice.attack_s = 0.011;
    voice.echo1_ms = 32.0;
    voice.echo1_gain = 0.06;
    decay = 16.0;
    switch (e) {
      case SoundEvent::saved: notes = {{440.0, 0.0, 1.0}, {659.3, 0.065, 0.72}}; length_s = 0.29; break;
      case SoundEvent::quick: notes = {{659.3, 0.0, 1.0}, {440.0, 0.065, 0.72}}; length_s = 0.29; break;
      case SoundEvent::shot: notes = {{349.2, 0.0, 1.0}, {523.3, 0.05, 0.75}}; length_s = 0.21; break;
      case SoundEvent::started: notes = {{523.3, 0.0, 1.0}}; length_s = 0.19; break;
      case SoundEvent::stopped: notes = {{392.0, 0.0, 1.0}}; length_s = 0.20; break;
      case SoundEvent::alert: notes = {{293.7, 0.0, 1.0}, {440.0, 0.09, 0.85}}; length_s = 0.23; break;
    }
  } else if (id == "glass") {
    voice.partials = {{1.0, 1.0, 1.0}, {2.0, 0.06, 1.8}, {3.0, 0.015, 2.6}};
    voice.attack_s = 0.014;
    voice.echo1_ms = 36.0;
    voice.echo1_gain = 0.08;
    decay = 15.0;
    switch (e) {
      case SoundEvent::saved: notes = {{659.3, 0.0, 1.0}, {880.0, 0.06, 0.68}}; length_s = 0.30; break;
      case SoundEvent::quick: notes = {{880.0, 0.0, 1.0}, {659.3, 0.06, 0.68}}; length_s = 0.30; break;
      case SoundEvent::shot: notes = {{587.3, 0.0, 1.0}, {784.0, 0.05, 0.72}}; length_s = 0.22; break;
      case SoundEvent::started: notes = {{784.0, 0.0, 1.0}}; length_s = 0.20; break;
      case SoundEvent::stopped: notes = {{587.3, 0.0, 1.0}}; length_s = 0.21; break;
      case SoundEvent::alert: notes = {{440.0, 0.0, 1.0}, {659.3, 0.09, 0.82}}; length_s = 0.24; break;
    }
  } else if (id == "pulse") {
    voice.partials = {{1.0, 1.0, 1.0}, {2.0, 0.06, 1.8}};
    voice.attack_s = 0.012;
    decay = 17.0;
    switch (e) {
      case SoundEvent::saved:
        notes = {{523.3, 0.0, 1.0}, {659.3, 0.045, 0.90}};
        length_s = 0.27;
        break;
      case SoundEvent::quick:
        notes = {{659.3, 0.0, 1.0}, {523.3, 0.045, 0.90}};
        length_s = 0.27;
        break;
      case SoundEvent::shot: notes = {{392.0, 0.0, 1.0}, {523.3, 0.04, 0.90}}; length_s = 0.20; break;
      case SoundEvent::started: notes = {{523.3, 0.0, 1.0}}; length_s = 0.18; break;
      case SoundEvent::stopped: notes = {{392.0, 0.0, 1.0}}; length_s = 0.19; break;
      case SoundEvent::alert: notes = {{392.0, 0.0, 1.0}, {392.0, 0.085, 0.90}}; length_s = 0.22; break;
    }
  } else if (id == "wood") {
    voice.partials = {{1.0, 1.0, 1.0}, {3.0, 0.16, 2.6}, {4.0, 0.07, 3.4}};
    voice.attack_s = 0.006;
    voice.echo1_ms = 46.0;
    voice.echo1_gain = 0.12;
    decay = 11.0;
    switch (e) {
      case SoundEvent::saved: notes = {{523.3, 0.0, 1.0}, {784.0, 0.075, 0.75}}; length_s = 0.42; break;
      case SoundEvent::quick: notes = {{784.0, 0.0, 1.0}, {523.3, 0.075, 0.75}}; length_s = 0.42; break;
      case SoundEvent::shot: notes = {{659.3, 0.0, 1.0}, {880.0, 0.07, 0.75}}; length_s = 0.34; break;
      case SoundEvent::started: notes = {{587.3, 0.0, 1.0}}; length_s = 0.30; break;
      case SoundEvent::stopped: notes = {{440.0, 0.0, 1.0}}; length_s = 0.32; break;
      case SoundEvent::alert: notes = {{293.7, 0.0, 1.0}, {293.7, 0.15, 0.95}}; length_s = 0.38; break;
    }
  } else if (id == "tick") {
    voice.partials = {{1.0, 1.0, 1.0}};
    voice.attack_s = 0.010;
    decay = 24.0;
    switch (e) {
      case SoundEvent::saved: notes = {{587.3, 0.0, 1.0}, {659.3, 0.03, 0.70}}; length_s = 0.13; break;
      case SoundEvent::quick: notes = {{659.3, 0.0, 1.0}, {587.3, 0.03, 0.70}}; length_s = 0.13; break;
      case SoundEvent::shot: notes = {{659.3, 0.0, 1.0}}; length_s = 0.10; break;
      case SoundEvent::started: notes = {{587.3, 0.0, 1.0}}; length_s = 0.10; break;
      case SoundEvent::stopped: notes = {{523.3, 0.0, 1.0}}; length_s = 0.11; break;
      case SoundEvent::alert: notes = {{523.3, 0.0, 1.0}, {523.3, 0.085, 0.90}}; length_s = 0.18; break;
    }
  } else {
    return sound_render_wav("wood", e);
  }
  return render_voice_wav(voice, notes, length_s, decay, target_peak);
}

inline bool wav_playable(const uint8_t* data, size_t size) {
  if (!data || size < 44) return false;
  auto u16 = [](const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
  };
  auto u32 = [](const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
  };
  if (std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0) return false;
  if (static_cast<uint64_t>(u32(data + 4)) + 8 > size) return false;
  bool fmt_ok = false;
  bool data_ok = false;
  size_t offset = 12;
  while (offset + 8 <= size) {
    const uint8_t* header = data + offset;
    const uint32_t chunk_size = u32(header + 4);
    const size_t payload = offset + 8;
    if (chunk_size > size - payload) return false;
    if (std::memcmp(header, "fmt ", 4) == 0) {
      if (chunk_size < 16) return false;
      const uint16_t format = u16(data + payload);
      const uint16_t channels = u16(data + payload + 2);
      const uint32_t rate = u32(data + payload + 4);
      const uint16_t bits = u16(data + payload + 14);
      if (format == 1 && (channels == 1 || channels == 2) && bits == 16 && rate >= 8000 && rate <= 192000) {
        fmt_ok = true;
      }
    } else if (std::memcmp(header, "data", 4) == 0) {
      if (chunk_size == 0) return false;
      data_ok = true;
    }
    const uint64_t next = static_cast<uint64_t>(payload) + chunk_size + (chunk_size & 1u);
    if (next > size) return false;
    offset = static_cast<size_t>(next);
  }
  return fmt_ok && data_ok;
}

// A WAV's peak shape in `buckets` equal spans, each 0..1 against the loudest peak: what the settings page draws.
inline std::vector<float> wav_envelope(const uint8_t* data, size_t size, int buckets) {
  if (buckets <= 0) return {};
  std::vector<float> out(static_cast<size_t>(buckets), 0.0f);
  if (!wav_playable(data, size)) return out;
  auto u16 = [](const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
  };
  auto u32 = [](const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
  };
  int channels = 1;
  size_t data_offset = 0;
  size_t data_size = 0;
  size_t offset = 12;
  while (offset + 8 <= size) {
    const uint8_t* header = data + offset;
    const uint32_t chunk_size = u32(header + 4);
    const size_t payload = offset + 8;
    if (chunk_size > size - payload) return out;
    if (std::memcmp(header, "fmt ", 4) == 0 && chunk_size >= 16) {
      channels = u16(data + payload + 2) == 2 ? 2 : 1;
    } else if (std::memcmp(header, "data", 4) == 0) {
      data_offset = payload;
      data_size = chunk_size;
    }
    const uint64_t next = static_cast<uint64_t>(payload) + chunk_size + (chunk_size & 1u);
    if (next > size) return out;
    offset = static_cast<size_t>(next);
  }
  const size_t frame_bytes = static_cast<size_t>(channels) * 2;
  const size_t frames = data_size / frame_bytes;
  if (frames == 0) return out;
  auto peak_of = [&](const uint8_t* p) {
    int peak = 0;
    for (int c = 0; c < channels; ++c) {
      const int value = static_cast<int16_t>(u16(p + static_cast<size_t>(c) * 2));
      peak = std::max(peak, value < 0 ? -value : value);
    }
    return peak;
  };
  int top = 0;
  for (size_t f = 0; f < frames; ++f) top = std::max(top, peak_of(data + data_offset + f * frame_bytes));
  if (top == 0) return out;
  for (int b = 0; b < buckets; ++b) {
    const size_t begin = frames * static_cast<size_t>(b) / static_cast<size_t>(buckets);
    const size_t end = frames * static_cast<size_t>(b + 1) / static_cast<size_t>(buckets);
    int peak = 0;
    for (size_t f = begin; f < end; ++f) peak = std::max(peak, peak_of(data + data_offset + f * frame_bytes));
    out[static_cast<size_t>(b)] = static_cast<float>(static_cast<double>(peak) / static_cast<double>(top));
  }
  return out;
}

inline bool sound_leaf_valid(const std::string& leaf) {
  if (leaf.empty() || leaf.size() > 120) return false;
  if (leaf == "." || leaf == ".." || leaf.find("..") != std::string::npos) return false;
  for (unsigned char c : leaf) {
    if (c < 0x20) return false;
    switch (c) {
      case '/': case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|': return false;
      default: break;
    }
  }
  if (leaf.size() < 4 || leaf[leaf.size() - 4] != '.') return false;
  auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c; };
  return lower(static_cast<unsigned char>(leaf[leaf.size() - 3])) == 'w' &&
         lower(static_cast<unsigned char>(leaf[leaf.size() - 2])) == 'a' &&
         lower(static_cast<unsigned char>(leaf[leaf.size() - 1])) == 'v';
}

inline float sound_peak(const std::vector<float>& mono) {
  float peak = 0.0f;
  for (float value : mono) peak = std::max(peak, std::fabs(value));
  return peak;
}

// Peak shape of decoded mono samples in `buckets` equal spans, 0..1 against the loudest peak.
// Avoids allocating a full 16-bit WAV copy just to compute the waveform for a long sound file.
inline std::vector<float> samples_envelope(const std::vector<float>& mono, int buckets) {
  if (buckets <= 0) return {};
  std::vector<float> out(static_cast<size_t>(buckets), 0.0f);
  if (mono.empty()) return out;
  const float top = sound_peak(mono);
  if (top <= 0.0f) return out;
  const size_t frames = mono.size();
  for (int b = 0; b < buckets; ++b) {
    const size_t begin = frames * static_cast<size_t>(b) / static_cast<size_t>(buckets);
    const size_t end = frames * static_cast<size_t>(b + 1) / static_cast<size_t>(buckets);
    float peak = 0.0f;
    for (size_t f = begin; f < end; ++f) peak = std::max(peak, std::fabs(mono[f]));
    out[static_cast<size_t>(b)] = std::clamp(peak / top, 0.0f, 1.0f);
  }
  return out;
}

constexpr double kSoundMaxSeconds = 3.0;    // the longest notice
constexpr double kSoundMinSeconds = 0.2;    // the shortest piece of a longer file
constexpr double kSoundOpenSeconds = 600.0;  // how much of a file the piece can be chosen from

// The chosen piece of a longer file, with a short fade where it is cut off.
inline std::vector<float> sound_piece(const std::vector<float>& mono48k, double start_s, double length_s) {
  const auto samples = [](double seconds) { return static_cast<size_t>(std::llround(std::max(0.0, seconds) * 48000.0)); };
  const size_t length = samples(std::clamp(length_s, kSoundMinSeconds, kSoundMaxSeconds));
  const size_t start = std::min(samples(start_s), mono48k.size());
  const size_t end = std::min(mono48k.size(), start + length);
  std::vector<float> piece(mono48k.begin() + static_cast<std::ptrdiff_t>(start), mono48k.begin() + static_cast<std::ptrdiff_t>(end));
  if (end < mono48k.size()) {
    const size_t fade = std::min(piece.size(), samples(0.08));
    for (size_t k = 0; k < fade; ++k) piece[piece.size() - 1 - k] *= static_cast<float>(k) / static_cast<float>(fade);
  }
  return piece;
}

inline bool sound_prepare(std::vector<float>& mono48k, std::string& error) {
  constexpr size_t kRate = 48000;
  constexpr float kFloor = 0.003f;
  size_t trimmed = 0;
  while (trimmed < mono48k.size() && trimmed < kRate && std::fabs(mono48k[trimmed]) < kFloor) ++trimmed;
  if (trimmed > 0) mono48k.erase(mono48k.begin(), mono48k.begin() + static_cast<std::ptrdiff_t>(trimmed));
  if (mono48k.empty() || sound_peak(mono48k) < kFloor) {
    error = "The file has no sound.";
    return false;
  }
  const size_t max_samples = 3 * kRate;
  if (mono48k.size() > max_samples) {
    mono48k.resize(max_samples);
    const size_t fade = std::min<size_t>(mono48k.size(), 120 * kRate / 1000);
    const size_t start = mono48k.size() - fade;
    for (size_t k = 0; k < fade; ++k) {
      const float factor = fade > 1 ? static_cast<float>(fade - 1 - k) / static_cast<float>(fade - 1) : 0.0f;
      mono48k[start + k] *= factor;
    }
  }
  const size_t fade_in = std::min<size_t>(mono48k.size(), 5 * kRate / 1000);
  for (size_t k = 0; k < fade_in; ++k) {
    const float factor = fade_in > 1 ? static_cast<float>(k) / static_cast<float>(fade_in - 1) : 1.0f;
    mono48k[k] *= factor;
  }
  const float peak = sound_peak(mono48k);
  if (peak > 0.0f) {
    const float gain = std::min(0.32f / peak, 7.943f);
    for (float& sample : mono48k) sample *= gain;
  }
  error.clear();
  return true;
}

}  // namespace bx
