// Notification sound sets, WAV safety guards, custom sound preparation, config fields and event
// mapping (sound_sets.h, toast.h, config.h). Included by engine_tests.cpp after check().
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../src/engine/config.h"
#include "../src/engine/sound_sets.h"
#include "../src/engine/notice.h"

namespace sound_test_detail {

inline uint16_t read16(const std::vector<uint8_t>& data, size_t at) {
  return static_cast<uint16_t>(data[at]) | static_cast<uint16_t>(static_cast<uint16_t>(data[at + 1]) << 8);
}

inline uint32_t read32(const std::vector<uint8_t>& data, size_t at) {
  return static_cast<uint32_t>(data[at]) | (static_cast<uint32_t>(data[at + 1]) << 8) |
         (static_cast<uint32_t>(data[at + 2]) << 16) | (static_cast<uint32_t>(data[at + 3]) << 24);
}

inline void write16(std::vector<uint8_t>& data, size_t at, uint16_t value) {
  data[at] = static_cast<uint8_t>(value & 0xff);
  data[at + 1] = static_cast<uint8_t>(value >> 8);
}

inline void write32(std::vector<uint8_t>& data, size_t at, uint32_t value) {
  data[at] = static_cast<uint8_t>(value & 0xff);
  data[at + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
  data[at + 2] = static_cast<uint8_t>((value >> 16) & 0xff);
  data[at + 3] = static_cast<uint8_t>((value >> 24) & 0xff);
}

inline int16_t sample16(const std::vector<uint8_t>& wav, size_t index) {
  return static_cast<int16_t>(read16(wav, 44 + index * 2));
}

inline std::vector<float> sine(size_t count, double rate, double frequency, double amplitude) {
  std::vector<float> samples(count);
  const double pi = 3.14159265358979323846;
  for (size_t i = 0; i < count; ++i) {
    samples[i] = static_cast<float>(amplitude * std::sin(2.0 * pi * frequency * static_cast<double>(i) / rate));
  }
  return samples;
}

inline double wav_seconds(const std::vector<uint8_t>& wav) {
  if (wav.size() < 44) return 0.0;
  const double rate = static_cast<double>(read32(wav, 24));
  const double bytes = static_cast<double>(read32(wav, 40));
  return rate > 0.0 ? bytes / 2.0 / rate : 0.0;
}

// Two cascaded one-pole high-pass stages at 3 kHz: the share of the signal's energy in the bright,
// piercing range. Lower means a rounder sound.
inline double high_frequency_ratio(const std::vector<uint8_t>& wav) {
  const size_t samples = wav.size() > 44 ? (wav.size() - 44) / 2 : 0;
  const double rate = wav.size() >= 44 ? static_cast<double>(read32(wav, 24)) : 0.0;
  if (samples == 0 || rate <= 0.0) return 0.0;
  const double pi = 3.14159265358979323846;
  const double a = 1.0 / (1.0 + 2.0 * pi * 3000.0 / rate);
  double previous = 0.0, high1 = 0.0, high2 = 0.0, previous_high1 = 0.0;
  double total = 0.0, high = 0.0;
  for (size_t i = 0; i < samples; ++i) {
    const double x = sample16(wav, i);
    total += x * x;
    high1 = a * (high1 + x - previous);
    previous = x;
    high2 = a * (high2 + high1 - previous_high1);
    previous_high1 = high1;
    high += high2 * high2;
  }
  return total > 0.0 ? std::sqrt(high / total) : 0.0;
}

// Peak in the first 2 ms against the whole sound's peak: a large value is a click, not a soft onset.
inline double onset_ratio(const std::vector<uint8_t>& wav) {
  const size_t samples = wav.size() > 44 ? (wav.size() - 44) / 2 : 0;
  const double rate = wav.size() >= 44 ? static_cast<double>(read32(wav, 24)) : 0.0;
  if (samples == 0 || rate <= 0.0) return 0.0;
  const size_t window = std::min(samples, static_cast<size_t>(0.002 * rate));
  int early = 0, overall = 0;
  for (size_t i = 0; i < samples; ++i) {
    const int value = std::abs(sample16(wav, i));
    overall = std::max(overall, value);
    if (i < window) early = std::max(early, value);
  }
  return overall > 0 ? static_cast<double>(early) / static_cast<double>(overall) : 0.0;
}

}  // namespace sound_test_detail

void test_sound_sets() {
  using namespace bx;
  using namespace sound_test_detail;
  std::printf("sound sets\n");

  // Every set renders every event as a complete playable WAV. The card title is the description alone:
  // no separate proper name ("Air", "Wood") above it, and Wood comes first with "(default)" beside it.
  const std::vector<SoundSetInfo>& sets = sound_sets();
  check(sets.size() == 6, "six sound sets are offered");
  struct SetTitle {
    const char* id;
    const char* title;
  };
  const SetTitle titles[] = {
      {"wood", "Warm marimba"},      {"air", "Soft bell"},       {"air_classic", "Gentle chimes"},
      {"glass", "Bright, crystal"},  {"pulse", "Warm arcade"},   {"tick", "Barely there"},
  };
  std::set<std::string> ids;
  for (size_t i = 0; i < sets.size(); ++i) {
    const SoundSetInfo& info = sets[i];
    check(info.id && info.id[0] && info.name && info.name[0], "every set has an id and a description title");
    if (i < sizeof(titles) / sizeof(titles[0])) {
      check(std::string(info.id) == titles[i].id && std::string(info.name) == titles[i].title,
            "the set title is its description, with Wood first as the default");
    }
    ids.insert(info.id);
  }
  check(sound_set_label(sets[0]) == "Warm marimba (default)", "the default card says (default) beside its title");
  check(sound_set_label(sets[1]) == "Soft bell", "other cards show only their description");
  check(ids.size() == sets.size(), "every sound set has its own id");
  check(ids.count("air") && ids.count("air_classic") && ids.count("glass") && ids.count("pulse") && ids.count("wood") &&
            ids.count("tick"),
        "the six sets are air, air_classic, glass, pulse, wood and tick");

  for (const SoundSetInfo& info : sets) {
    const std::string id = info.id;
    const bool wood = id == "wood";
    for (int index = 0; index < kSoundEventCount; ++index) {
      const SoundEvent event = static_cast<SoundEvent>(index);
      const std::vector<uint8_t> wav = sound_render_wav(info.id, event);
      const std::string label = std::string("sound set ") + info.id + " renders " + sound_event_key(event) + " as WAV";
      check(!wav.empty() && wav_playable(wav.data(), wav.size()), label.c_str());
      const size_t samples = wav.size() > 44 ? (wav.size() - 44) / 2 : 0;
      int peak = 0;
      bool extreme = false;
      for (size_t i = 0; i < samples; ++i) {
        const int value = sample16(wav, i);
        peak = std::max(peak, std::abs(value));
        if (std::abs(value) >= 32767) extreme = true;
      }
      const bool alert = event == SoundEvent::alert;
      double target = alert ? 0.36 : 0.32;
      if (id == "air" || id == "air_classic") target = alert ? 0.32 : 0.28;
      else if (id == "glass" || id == "pulse") target = alert ? 0.30 : 0.26;
      else if (id == "tick") target = alert ? 0.22 : 0.18;
      const double peak_value = static_cast<double>(peak) / 32000.0;
      const double db = 20.0 * std::log10(std::max(1e-9, peak_value / target));
      check(samples > 0 && std::fabs(db) <= 0.5, (id + " " + sound_event_key(event) + " peak is normalised").c_str());
      check(!extreme, (id + " " + sound_event_key(event) + " never saturates the 16-bit range").c_str());
      check(samples > 0 && sample16(wav, samples - 1) == 0, (id + " " + sound_event_key(event) + " ends at zero").c_str());
      if (wood) continue;  // the owner likes Warm marimba as it is
      // Really smooth and fast: short tail, round onset, and little energy in the bright high band.
      const double limit = event == SoundEvent::saved || event == SoundEvent::quick ? 0.34 : 0.28;
      check(wav_seconds(wav) > 0.0 && wav_seconds(wav) <= limit,
            (id + " " + sound_event_key(event) + " finishes quickly").c_str());
      check(high_frequency_ratio(wav) <= 0.08,
            (id + " " + sound_event_key(event) + " keeps its high end soft").c_str());
      check(onset_ratio(wav) <= 0.25,
            (id + " " + sound_event_key(event) + " arrives without a click").c_str());
    }
  }
  check(std::fabs(wav_seconds(sound_render_wav("wood", SoundEvent::saved)) - 0.42) <= 0.002,
        "Warm marimba keeps its familiar shape");

  const std::vector<uint8_t> classic_saved = sound_render_wav("air_classic", SoundEvent::saved);
  check(classic_saved.size() >= 44 && read32(classic_saved, 24) == 48000, "retuned gentle chimes render at 48 kHz");
  const std::vector<uint8_t> air_saved = sound_render_wav("air", SoundEvent::saved);
  check(air_saved != classic_saved, "soft bell differs from gentle chimes");
  check(sound_render_wav("glass", SoundEvent::saved) != air_saved, "glass differs from air");

  check(sound_set_or_default("bogus") == "wood", "an unknown set reads as wood");
  check(sound_set_or_default("") == "wood", "an empty set reads as wood");
  check(sound_set_or_default("wood") == "wood", "the default set is kept");
  check(sound_set_or_default("air") == "air", "an older stored air set is still kept");

  {
    std::map<std::string, std::string> picks;
    check(sound_set_for(SoundEvent::saved, "wood", picks) == "wood", "with no pick an event uses the base set");
    picks["saved"] = "glass";
    check(sound_set_for(SoundEvent::saved, "wood", picks) == "wood", "a built-in set plays its own sounds, whatever the mix holds");
    check(sound_set_for(SoundEvent::saved, kSoundMix, picks) == "glass", "the person's mix plays its pick");
    check(sound_set_for(SoundEvent::quick, kSoundMix, picks) == "wood", "and wood for a sound without one");
    const std::map<std::string, std::string> files = {{"shot", "shot-a-123abc.wav"}};
    check(sound_file_for(SoundEvent::shot, kSoundMix, files) == "shot-a-123abc.wav" && sound_file_for(SoundEvent::shot, "air", files).empty() &&
              sound_file_for(SoundEvent::saved, kSoundMix, files).empty(),
          "a file belongs to the mix and to its own sound");
    std::string base = "glass";
    std::map<std::string, std::string> mix;
    sound_mix_begin(base, mix, {});
    check(base == kSoundMix && mix.size() == kSoundEventCount && mix["alert"] == "glass", "a first mix starts as the set in use");
    mix["saved"] = "tick";
    base = "air";
    sound_mix_begin(base, mix, {});
    check(base == kSoundMix && mix["saved"] == "tick" && mix["alert"] == "glass", "a kept mix comes back as it was after another set was tried");
    picks["saved"] = "bogus";
    check(sound_set_for(SoundEvent::saved, kSoundMix, picks) == "wood", "an unknown pick reads as wood");
    picks.clear();
    check(sound_set_for(SoundEvent::saved, "bogus", picks) == "wood", "an unknown base with no pick reads as wood");
  }

  // Waveform envelopes: the shape of a WAV's peaks, normalized to 1.
  {
    const std::vector<uint8_t> air_saved = sound_render_wav("air", SoundEvent::saved);
    const std::vector<float> env = wav_envelope(air_saved.data(), air_saved.size(), 32);
    check(env.size() == 32, "the envelope has the requested number of buckets");
    float top = 0.0f;
    bool in_range = true;
    for (float value : env) {
      top = std::max(top, value);
      if (!(value >= 0.0f && value <= 1.0f)) in_range = false;
    }
    check(std::fabs(top - 1.0f) <= 1e-6f, "the envelope's peak bucket is 1");
    check(in_range, "the envelope's values are in 0..1");
    check(env.front() > env.back(), "the air saved envelope decays from its first bucket to its last");
  }
  {
    std::vector<uint8_t> truncated = sound_render_wav("air", SoundEvent::saved);
    truncated.resize(truncated.size() - 10);
    const std::vector<float> env = wav_envelope(truncated.data(), truncated.size(), 32);
    check(env.size() == 32 && std::all_of(env.begin(), env.end(), [](float value) { return value == 0.0f; }),
          "a truncated WAV has an all-zero envelope");
  }
  {
    // 100 stereo frames, two buckets: the right channel is louder in the first half and the left in the second.
    // A peak over both channels reads [0.5, 1.0]; a single-channel read would read [0.05, 1.0] or [0.5, 0.05].
    const uint16_t frames = 100;
    const uint32_t data_bytes = static_cast<uint32_t>(frames) * 4;
    std::vector<uint8_t> wav(44 + data_bytes);
    std::memcpy(wav.data(), "RIFF", 4);
    write32(wav, 4, 36 + data_bytes);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    write32(wav, 16, 16);
    write16(wav, 20, 1);
    write16(wav, 22, 2);
    write32(wav, 24, 48000);
    write32(wav, 28, 48000 * 4);
    write16(wav, 32, 4);
    write16(wav, 34, 16);
    std::memcpy(wav.data() + 36, "data", 4);
    write32(wav, 40, data_bytes);
    for (uint16_t i = 0; i < frames; ++i) {
      const uint16_t left = i < 50 ? 1000 : 20000;
      const uint16_t right = i < 50 ? 10000 : 1000;
      write16(wav, 44 + static_cast<size_t>(i) * 4, left);
      write16(wav, 46 + static_cast<size_t>(i) * 4, right);
    }
    check(wav_playable(wav.data(), wav.size()), "the hand-built stereo WAV is playable");
    const std::vector<float> env = wav_envelope(wav.data(), wav.size(), 2);
    check(env.size() == 2 && std::fabs(env[0] - 0.5f) <= 1e-4f && std::fabs(env[1] - 1.0f) <= 1e-4f,
          "the envelope follows the louder channel of a stereo WAV");
  }

  // Event keys and labels.
  const char* expected_keys[kSoundEventCount] = {"saved", "quick", "shot", "started", "stopped", "alert"};
  for (int index = 0; index < kSoundEventCount; ++index) {
    const SoundEvent event = static_cast<SoundEvent>(index);
    check(std::string(sound_event_key(event)) == expected_keys[index], "an event has its documented key");
    SoundEvent parsed = SoundEvent::saved;
    check(sound_event_from_key(expected_keys[index], parsed) && parsed == event, "an event key round trips");
    check(sound_event_label(event) && sound_event_label(event)[0], "an event has a label");
  }
  SoundEvent unmatched = SoundEvent::saved;
  check(!sound_event_from_key("nope", unmatched), "an unknown event key is refused");

  // Leaf names under <data root>\sounds.
  check(sound_leaf_valid("saved-my clip-1a2b3c.wav"), "a generated leaf is valid");
  check(sound_leaf_valid("saved-caf\xc3\xa9-1a2b3c.wav"), "UTF-8 bytes in a leaf are allowed");
  check(sound_leaf_valid("saved-x.WAV"), "the extension is case-insensitive");
  check(!sound_leaf_valid(""), "an empty leaf is invalid");
  check(!sound_leaf_valid("../x.wav"), "a leaf with .. is invalid");
  check(!sound_leaf_valid("a/b.wav"), "a leaf with a slash is invalid");
  check(!sound_leaf_valid("a\\b.wav"), "a leaf with a backslash is invalid");
  check(!sound_leaf_valid("C:x.wav"), "a leaf with a colon is invalid");
  check(!sound_leaf_valid("x.mp3"), "a non-wav leaf is invalid");
  check(!sound_leaf_valid(".."), "a bare .. is invalid");
  const std::string long_leaf(117, 'a');
  check(!sound_leaf_valid(long_leaf + ".wav"), "a leaf over 120 bytes is invalid");
  check(!sound_leaf_valid("a\x01.wav"), "a control character in a leaf is invalid");

  // WAV header validation for PlaySoundW, which trusts the header.
  const std::vector<uint8_t> good = sound_render_wav("air", SoundEvent::saved);
  check(wav_playable(good.data(), good.size()), "a rendered WAV is playable");
  std::vector<uint8_t> truncated = good;
  truncated.resize(truncated.size() - 10);
  check(!wav_playable(truncated.data(), truncated.size()), "a WAV truncated ten bytes short is refused");
  std::vector<uint8_t> raised = good;
  write32(raised, 40, read32(raised, 40) + 100);
  check(!wav_playable(raised.data(), raised.size()), "a data size past the buffer is refused");
  std::vector<uint8_t> float_format = good;
  write16(float_format, 20, 3);
  check(!wav_playable(float_format.data(), float_format.size()), "a float format WAV is refused");
  std::vector<uint8_t> eight_bit = good;
  write16(eight_bit, 34, 8);
  check(!wav_playable(eight_bit.data(), eight_bit.size()), "an 8-bit WAV is refused");
  std::vector<uint8_t> short_wav(good.begin(), good.begin() + 43);
  check(!wav_playable(short_wav.data(), short_wav.size()), "a WAV under 44 bytes is refused");
  std::vector<uint8_t> garbage(64, 0x5a);
  check(!wav_playable(garbage.data(), garbage.size()), "garbage bytes are refused");

  // Custom sound preparation: trim, cut, fade and cap the boost at +18 dB.
  {
    std::vector<float> silent(48000, 0.0f);
    std::string error;
    check(!sound_prepare(silent, error), "silence has no sound");
    check(error == "The file has no sound.", "silence reports that the file has no sound");
  }
  {
    std::vector<float> tone = sine(5 * 48000, 48000, 440.0, 0.5);
    std::string error;
    check(sound_prepare(tone, error), "a five second tone prepares");
    check(tone.size() == 3 * 48000, "a long sound is cut to three seconds");
    check(std::fabs(tone.back()) < 1e-6f, "the cut ends on a zero fade-out");
    check(std::fabs(sound_peak(tone) - 0.32f) <= 1e-3f, "the sound is normalised to 0.32");
  }
  {
    std::vector<float> lead(24000, 0.0f);
    const std::vector<float> tone = sine(24000, 48000, 440.0, 0.5);
    lead.insert(lead.end(), tone.begin(), tone.end());
    std::string error;
    check(sound_prepare(lead, error), "a tone after half a second of silence prepares");
    check(!lead.empty() && lead.size() <= 24000 + 1, "leading silence is trimmed");
  }
  {
    std::vector<float> quiet = sine(24000, 48000, 440.0, 0.001);
    std::string error;
    check(!sound_prepare(quiet, error), "a tone below the silence floor is refused");
    check(error == "The file has no sound.", "the quiet tone reports no sound");
  }
  {
    std::vector<float> quiet = sine(24000, 48000, 440.0, 0.01);
    std::string error;
    check(sound_prepare(quiet, error), "a quiet tone prepares");
    check(std::fabs(sound_peak(quiet) - 0.01f * 7.943f) <= 1e-3f, "the boost is capped at +18 dB");
  }

  // The piece of a long file, and the volume.
  {
    std::vector<float> song(10 * 48000);
    for (size_t i = 0; i < song.size(); ++i) song[i] = i < 5 * 48000 ? 0.1f : 0.2f;
    std::vector<float> piece = sound_piece(song, 5.0, 1.5);
    check(piece.size() == 72000 && piece[0] == 0.2f && std::fabs(piece.back()) < 1e-6f, "the chosen piece, faded where it is cut off");
    check(sound_piece(song, 9.0, 3.0).size() == 48000 && sound_piece(song, 9.0, 3.0).back() == 0.2f, "a piece at the end is not faded");
    check(sound_piece(song, 0.0, 60.0).size() == 3 * 48000 && sound_piece(song, 0.0, 0.0).size() == 9600, "a piece is 0.2 to 3 s");
    check(sound_piece(song, 99.0, 1.0).empty(), "a start past the end is an empty piece, not a crash");
    const std::vector<uint8_t> wav = wav_from_samples({0.5f, -0.5f, 0.9f}, 48000);
    const auto at = [](const std::vector<uint8_t>& w, int n) { return static_cast<int16_t>(w[44 + n * 2] | (w[45 + n * 2] << 8)); };
    const std::vector<uint8_t> half = wav_at_volume(wav, 50), loud = wav_at_volume(wav, 200);
    check(at(half, 0) == 8000 && at(half, 1) == -8000 && wav_playable(half.data(), half.size()), "half volume");
    check(at(loud, 0) == 32000 && at(loud, 1) == -32000 && at(loud, 2) == 32000, "double volume stops at full scale");
    check(wav_at_volume(wav, 100) == wav, "100% is the sound as made");
    // Trailing chunks after "data" (e.g. LIST/INFO) must not be modified as audio samples.
    std::vector<uint8_t> with_meta = wav;
    with_meta.insert(with_meta.end(), {'L', 'I', 'S', 'T', 4, 0, 0, 0, 'A', 'B', 'C', 'D'});
    const std::vector<uint8_t> meta_half = wav_at_volume(with_meta, 50);
    check(meta_half.size() == with_meta.size() &&
              std::memcmp(meta_half.data() + wav.size(), with_meta.data() + wav.size(), 12) == 0,
          "volume scaling leaves chunks after data untouched");
    // Direct sample envelope matches expected normalized peak per bucket without a WAV copy.
    const std::vector<float> env = samples_envelope({0.25f, -0.5f, 1.0f, 0.0f}, 2);
    check(env.size() == 2 && std::fabs(env[0] - 0.5f) < 1e-5f && std::fabs(env[1] - 1.0f) < 1e-5f,
          "samples_envelope computes normalized bucket peaks directly");
  }
  {
    // 0.7.0's picks and files lay over the chosen set: the first start keeps every sound as it was.
    Config old;
    old.config_version = 15;
    old.sound_set = "air";
    old.sound_event_set["shot"] = "tick";
    old.sound_custom["saved"] = "saved-a-123abc.wav";
    migrate_config(old);
    check(old.sound_set == kSoundMix && old.sound_event_set["shot"] == "tick" && old.sound_event_set["alert"] == "air" &&
              old.sound_custom.size() == 1,
          "an older mix becomes the person's own mix");
    Config plain;
    plain.config_version = 15;
    plain.sound_set = "glass";
    migrate_config(plain);
    check(plain.sound_set == "glass" && plain.sound_event_set.empty(), "a plain set stays a plain set");
  }

  // Config fields: defaults, round trip and validation.
  check(Config{}.sound_set == "wood" && Config{}.sound_custom.empty() && Config{}.sound_event_set.empty(),
        "a new config uses the wood set with no custom sounds or per-event picks");
  {
    Config chosen;
    chosen.sound_set = "glass";
    chosen.sound_custom["saved"] = "saved-a-123abc.wav";
    chosen.sound_event_set["shot"] = "wood";
    Config back;
    config_from_json(config_to_json(chosen), back);
    check(back.sound_set == "glass", "the chosen sound set survives a round trip");
    check(back.sound_custom.size() == 1 && back.sound_custom["saved"] == "saved-a-123abc.wav",
          "a custom sound leaf survives a round trip");
    check(back.sound_event_set.size() == 1 && back.sound_event_set["shot"] == "wood",
          "a per-event sound pick survives a round trip");
    const Config defaults;
    Json patch = profile_patch(config_to_json(chosen));
    check(!patch.has("sound_set") && !patch.has("sound_custom") && !patch.has("sound_event_set"),
          "sound settings are machine-wide, not profile keys");
    Config reset_target = chosen;
    config_from_json(config_to_json(defaults), reset_target);
    check(reset_target.sound_event_set.empty(), "config reset clears the per-event sound picks");
    (void)defaults;
  }
  {
    Json raw = config_to_json(Config{});
    Json custom = Json::object();
    custom.set("bogus", Json("x.wav"));
    custom.set("shot", Json("../x.wav"));
    custom.set("quick", Json("quick-ok-abcdef.wav"));
    raw.set("sound_custom", custom);
    Json picks = Json::object();
    picks.set("bogus", Json("glass"));
    picks.set("saved", Json("bogus"));
    picks.set("quick", Json("wood"));
    raw.set("sound_event_set", picks);
    raw.set("sound_set", Json("nope"));
    Config read;
    config_from_json(raw, read);
    check(read.sound_set == "wood", "an unknown stored set reads as wood");
    check(read.sound_custom.find("bogus") == read.sound_custom.end(), "an unknown event key is dropped from custom sounds");
    check(read.sound_custom.find("shot") == read.sound_custom.end(), "an invalid custom leaf is dropped");
    check(read.sound_custom.find("quick") != read.sound_custom.end() &&
              read.sound_custom["quick"] == "quick-ok-abcdef.wav",
          "a valid custom leaf survives validation");
    check(read.sound_event_set.find("bogus") == read.sound_event_set.end(),
          "an unknown event key is dropped from per-event picks");
    check(read.sound_event_set.find("saved") == read.sound_event_set.end(),
          "an unknown set id is dropped from per-event picks");
    check(read.sound_event_set.find("quick") != read.sound_event_set.end() && read.sound_event_set["quick"] == "wood",
          "a valid per-event pick survives validation");
  }

  // The toast chime maps onto the sound events.
  SoundEvent mapped = SoundEvent::saved;
  check(!sound_event_of(ToastChime::none, mapped), "no chime maps to no event");
  check(sound_event_of(ToastChime::saved, mapped) && mapped == SoundEvent::saved, "saved maps to saved");
  check(sound_event_of(ToastChime::quick, mapped) && mapped == SoundEvent::quick, "quick maps to quick");
  check(sound_event_of(ToastChime::shot, mapped) && mapped == SoundEvent::shot, "shot maps to shot");
  check(sound_event_of(ToastChime::started, mapped) && mapped == SoundEvent::started, "started maps to started");
  check(sound_event_of(ToastChime::stopped, mapped) && mapped == SoundEvent::stopped, "stopped maps to stopped");
  check(sound_event_of(ToastChime::alert, mapped) && mapped == SoundEvent::alert, "alert maps to alert");
}
