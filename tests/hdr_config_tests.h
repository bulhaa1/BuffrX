// H2 config contract for dynamic_range: legacy SDR default, exact values, safe persisted
// parsing, partial patch preservation, profile round trip and video replan classification.
// Included by engine_tests.cpp after check(), like notification_card_tests.h.
#pragma once

#include "../src/engine/config.h"
#include "../src/engine/encoder_settings.h"

#include <string>

void test_hdr_config() {
  // A missing field in an older file is SDR, and a save records that explicitly.
  bx::Config fresh;
  check(fresh.dynamic_range == "sdr", "dynamic range defaults to SDR");
  const bx::Json fresh_json = bx::config_to_json(fresh);
  check(fresh_json.has("dynamic_range") && fresh_json["dynamic_range"].as_string() == "sdr",
        "a fresh config writes dynamic_range as sdr");

  std::string error;
  bx::Json legacy;
  check(bx::Json::parse(R"json({"config_version":12,"codec":"hevc","capture_fps":60})json", legacy, error),
        "a legacy config without dynamic_range parses");
  bx::Config loaded;
  bx::config_from_json(legacy, loaded);
  bx::migrate_config(loaded);
  check(loaded.dynamic_range == "sdr", "a persisted config without dynamic_range loads as SDR");
  check(bx::config_to_json(loaded)["dynamic_range"].as_string() == "sdr",
        "saving a legacy config records the SDR default");
  check(loaded.codec == "hevc" && loaded.capture_fps == 60, "other legacy values still load");

  // Exact accepted values and serialization round trip.
  for (const char* mode : {"sdr", "auto", "hdr"}) {
    check(bx::valid_dynamic_range(mode), "sdr, auto and hdr are the valid dynamic range values");
    bx::Config chosen;
    chosen.codec = "hevc";
    chosen.dynamic_range = mode;
    const bx::Json wire = bx::config_to_json(chosen);
    check(wire["dynamic_range"].as_string() == mode, "dynamic_range serializes its exact value");
    bx::Config back;
    back.dynamic_range = "hdr";
    bx::config_from_json(wire, back);
    check(back.dynamic_range == mode && back.codec == "hevc",
          "every valid dynamic range value survives a round trip");
  }
  for (const char* invalid : {"", "SDR", "Auto", " hdr", "hdr ", "hlg", "warm", "10bit"}) {
    check(!bx::valid_dynamic_range(invalid), "only exact sdr, auto and hdr are valid");
  }

  // Invalid persisted input is safe: any unknown or wrong-typed value becomes SDR.
  for (const char* text : {
           R"json({"dynamic_range":"warm"})json",
           R"json({"dynamic_range":""})json",
           R"json({"dynamic_range":"HDR"})json",
           R"json({"dynamic_range":1})json",
           R"json({"dynamic_range":null})json",
           R"json({"dynamic_range":{}})json",
       }) {
    bx::Json bad;
    check(bx::Json::parse(text, bad, error), "an invalid persisted dynamic_range parses");
    bx::Config safe;
    safe.dynamic_range = "hdr";
    bx::config_from_json(bad, safe);
    check(safe.dynamic_range == "sdr", "an invalid persisted dynamic_range falls back to SDR");
  }

  // Missing fields keep the current choice (partial patches and old profiles).
  bx::Config kept;
  kept.dynamic_range = "auto";
  bx::Json unrelated = bx::Json::object();
  unrelated.set("codec", bx::Json("av1"));
  bx::config_from_json(unrelated, kept);
  check(kept.dynamic_range == "auto" && kept.codec == "av1",
        "a partial patch without dynamic_range preserves the current choice");
  const bx::Json empty = bx::Json::object();
  bx::config_from_json(empty, kept);
  check(kept.dynamic_range == "auto", "an empty patch preserves the current dynamic range");
  bx::Config preset_cfg;
  preset_cfg.dynamic_range = "auto";
  bx::config_from_json(bx::video_preset_patch("low"), preset_cfg);
  check(preset_cfg.dynamic_range == "auto" && preset_cfg.quality == "low",
        "an unrelated video preset preserves the current dynamic range");

  // Profiles carry dynamic_range for a user's own round trip; an old profile without it keeps current.
  bx::Config profile;
  profile.dynamic_range = "hdr";
  profile.buffer_seconds = 45;
  const bx::Json saved_profile = bx::profile_patch(bx::config_to_json(profile));
  check(saved_profile.has("dynamic_range") && saved_profile["dynamic_range"].as_string() == "hdr",
        "a profile carries the user's dynamic_range");
  bx::Config target;
  target.dynamic_range = "sdr";
  bx::config_from_json(saved_profile, target);
  check(target.dynamic_range == "hdr" && target.buffer_seconds == 45,
        "applying a saved profile restores dynamic_range");
  bx::Json old_profile = bx::Json::object();
  old_profile.set("capture_fps", bx::Json(90));
  bx::Config target_auto;
  target_auto.dynamic_range = "auto";
  bx::config_from_json(bx::profile_patch(old_profile), target_auto);
  check(target_auto.dynamic_range == "auto" && target_auto.capture_fps == 90,
        "an old profile without dynamic_range preserves the current choice");

  // Compatibility: an explicit value written by a newer build survives an older version tag and migration.
  bx::Json downgrade;
  check(bx::Json::parse(R"json({"config_version":12,"dynamic_range":"auto"})json", downgrade, error),
        "a newer config with an older version tag parses");
  bx::Config kept_auto;
  bx::config_from_json(downgrade, kept_auto);
  bx::migrate_config(kept_auto);
  check(kept_auto.dynamic_range == "auto", "migration never resets an explicit dynamic_range");
  check(bx::config_to_json(kept_auto).has("dynamic_range"), "a current save keeps dynamic_range");

  // Diff classification: dynamic_range is a full video replan, never a mere encoder hot swap.
  bx::Config before;
  bx::Config after = before;
  after.dynamic_range = "auto";
  const unsigned changed = bx::config_change_bits(before, after);
  check((changed & bx::kConfigVideoReplan) != 0, "a dynamic range change asks for a full video replan");
  check((changed & bx::kConfigRebuilds) != 0, "a dynamic range change rebuilds the outputs");
  check((changed & bx::kConfigSpeedInput) != 0, "a dynamic range change forgets what the governor settled on");
  check(changed != bx::kConfigRebuilds, "a dynamic range change is not classified as a mere encoder hot swap");
  check(bx::config_change_bits(before, before) == 0, "an unchanged dynamic range changes nothing");
  bx::Config codec_changed = before;
  codec_changed.codec = before.codec == "h264" ? "hevc" : "h264";
  check((bx::config_change_bits(before, codec_changed) & bx::kConfigVideoReplan) == 0,
        "a codec hot swap is still classified without a video replan");
}
