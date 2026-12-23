// The startup encoder speed check: measures the controller's levels with the real OBS encoder
// before the engine starts buffering, in a child process of its own.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "capacity_memory.h"
#include "config.h"

namespace bx {

constexpr uint32_t kSpeedCheckSeconds = 10;
constexpr double kSpeedCheckHealthyRatio = 0.95;
constexpr uint32_t kSpeedCheckParentTimeoutMs = 65000;

struct SpeedCheckSample {
  int level = 0;
  double ratio = 0.0;
};

inline bool speed_check_held(double ratio) { return ratio >= kSpeedCheckHealthyRatio; }

inline int speed_check_choose_level(const std::vector<SpeedCheckSample>& samples) {
  if (samples.empty()) return 0;
  for (const SpeedCheckSample& sample : samples) {
    if (speed_check_held(sample.ratio)) return sample.level;
  }
  return samples.back().level;
}

inline std::string speed_check_key(const Config& c, const std::string& gpu_identity) {
  return "probe|" + gpu_identity + "|" + c.codec + "|" + c.encoder + "|" +
         std::to_string(c.output_width) + "x" + std::to_string(c.output_height) + "|" +
         std::to_string(c.capture_fps) + "|" + c.quality + "|" + c.peak_mode + "|" +
         std::to_string(c.custom_kbps) + "|" + c.video_preset + "|" + c.encoder_mode + "|" +
         c.encoder_options.dump() + "|" + std::to_string(c.keyframe_seconds) + "|" +
         c.dynamic_range + "|" + std::to_string(static_cast<int>(c.performance_when));
}

inline bool speed_check_done(const std::string& path, const std::string& key) {
  Json json;
  if (!capacity_parse_file(path, json) || !json.has(key)) return false;
  return json[key].as_int(0) != 0;
}

inline void speed_check_mark_done(const std::string& path, const std::string& key) {
  if (path.empty()) return;
  Json json = Json::object();
  capacity_parse_file(path, json);
  json.set(key, Json(1));
  write_file_atomic(path, json.dump(2));
}

struct SpeedCheckOutcome {
  int chosen_level = 0;
  int levels_tested = 0;
};

std::string speed_check_gpu_identity();
int run_speed_check_child(const std::string& runtime_root, const std::string& data_root);
void run_startup_speed_check(const std::string& data_root, const Config& config);

}  // namespace bx
