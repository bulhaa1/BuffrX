#include "obs_host.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include <obs.h>

#include "../shared/fs.h"
#include "../shared/log.h"
#include "child_process.h"
#include "config.h"
#include "gpu.h"
#include "platform.h"

namespace bx {

std::string speed_check_gpu_identity() {
  uint32_t vendor = 0;
  std::string name;
  gpu_adapter(vendor, name);
  return name + " " + gpu_driver_version();
}

bool ObsHost::run_speed_check(bx::SpeedCheckOutcome& outcome, std::string& error) {
  outcome = bx::SpeedCheckOutcome{};
  if (!speed_check_mode_) {
    error = "speed check mode is not enabled";
    return false;
  }
  if (!video_encoder_ || controller_levels_.empty()) {
    error = "no video encoder or controller levels for the speed check";
    return false;
  }
  std::vector<bx::SpeedCheckSample> samples;
  for (size_t i = 0; i < controller_levels_.size(); ++i) {
    const int index = static_cast<int>(i);
    const buffrx::EncoderLevel& level = controller_levels_[i];
    governor_step_ = level.effort;
    frame_divisor_ = level.divisor;
    if (video_encoder_) {
      obs_encoder_release(video_encoder_);
      video_encoder_ = nullptr;
    }
    std::string build_error;
    if (!build_video_encoder(encoder_id_, effective_config(), build_error)) {
      BX_LOG_WARN("speed check: encoder could not be built at level %d: %s", index, build_error.c_str());
      if (i == 0) {
        error = build_error;
        return false;
      }
      samples.push_back({index, 0.0});
      continue;
    }
    obs_output_t* probe = obs_output_create("buffrx_speed_probe", "BuffrX speed probe", nullptr, nullptr);
    if (!probe) {
      error = "speed check output could not be created";
      return false;
    }
    obs_output_set_video_encoder(probe, video_encoder_);
    if (!obs_output_start(probe)) {
      const char* last_error = obs_output_get_last_error(probe);
      error = last_error ? last_error : "speed check output failed to start";
      obs_output_release(probe);
      return false;
    }
    const uint32_t active_started = tick_ms();
    while (tick_ms() - active_started < 2000) {
      if (obs_output_active(probe) && obs_encoder_get_encoded_frames(video_encoder_) > 0) break;
      sleep_ms(10);
    }
    const uint64_t rendered0 =
        obs_get_total_frames() / static_cast<uint64_t>(std::max(1, frame_divisor_));
    const uint64_t encoded0 = obs_encoder_get_encoded_frames(video_encoder_);
    for (uint32_t elapsed = 0; elapsed < bx::kSpeedCheckSeconds * 1000; elapsed += 50) sleep_ms(50);
    const uint64_t rendered1 =
        obs_get_total_frames() / static_cast<uint64_t>(std::max(1, frame_divisor_));
    const uint64_t encoded1 = obs_encoder_get_encoded_frames(video_encoder_);
    obs_output_stop(probe);
    const uint32_t stop_started = tick_ms();
    while (obs_output_active(probe) && tick_ms() - stop_started < 2000) sleep_ms(10);
    if (obs_output_active(probe)) obs_output_force_stop(probe);
    obs_output_release(probe);
    const uint64_t rendered = rendered1 > rendered0 ? rendered1 - rendered0 : 0;
    uint64_t encoded = encoded1 > encoded0 ? encoded1 - encoded0 : 0;
    char ratio_spec[512] = {0};
    if (read_env("BUFFRX_TEST_ENCODER_RATIO", ratio_spec, sizeof(ratio_spec)) > 0 &&
        ratio_spec[0] == '@') {
      double ratio = 1.0;
      if (std::FILE* file = std::fopen(ratio_spec + 1, "rb")) {
        char number[32] = {0};
        if (std::fread(number, 1, sizeof(number) - 1, file) > 0) ratio = std::clamp(std::atof(number), 0.0, 1.0);
        std::fclose(file);
      }
      encoded = static_cast<uint64_t>(std::llround(static_cast<double>(rendered) * ratio));
    }
    double ratio = rendered > 0 ? static_cast<double>(encoded) / static_cast<double>(rendered) : 0.0;
    if (ratio > 1.0) ratio = 1.0;
    samples.push_back({index, ratio});
    outcome.levels_tested++;
    BX_LOG_NOTE("speed check: level %d ratio %.3f", index, ratio);
    if (bx::speed_check_held(ratio)) break;
  }
  const int chosen = bx::speed_check_choose_level(samples);
  if (chosen > 0) capacity_write_step(capacity_path_, controller_key_, chosen);
  else capacity_forget_key(capacity_path_, controller_key_);
  outcome.chosen_level = chosen;
  BX_LOG_NOTE("startup speed check: level %d of %d chosen for %s", chosen, outcome.levels_tested,
              bx::speed_check_key(config_, gpu_identity_).c_str());
  return true;
}

int run_speed_check_child(const std::string& runtime_root, const std::string& data_root) {
  Config config;
  std::string error;
  if (!load_config(data_root + fs::kSep + "config.json", config, error)) {
    std::printf("BUFFRX_SPEED_CHECK_FAIL config\n");
    return 3;
  }
  apply_path_defaults(config, data_root);
  const std::string gpu_identity = speed_check_gpu_identity();
  const std::string marker_path = data_root + fs::kSep + "speed_check.json";
  const std::string marker_key = speed_check_key(config, gpu_identity);
  if (speed_check_done(marker_path, marker_key)) {
    std::printf("BUFFRX_SPEED_CHECK_DONE\n");
    return 0;
  }
  ObsHost host;
  host.enable_speed_check_mode();
  if (!host.initialize(runtime_root, data_root, config, error)) {
    std::printf("BUFFRX_SPEED_CHECK_FAIL %s\n", error.c_str());
    return 3;
  }
  SpeedCheckOutcome outcome;
  const bool ok = host.run_speed_check(outcome, error);
  host.shutdown();
  if (!ok) {
    std::printf("BUFFRX_SPEED_CHECK_FAIL %s\n", error.c_str());
    return 4;
  }
  // Under the name the next start looks for: once libobs draws, Linux knows the driver by another one.
  speed_check_mark_done(marker_path, marker_key);
  std::printf("BUFFRX_SPEED_CHECK_OK level=%d levels=%d\n", outcome.chosen_level, outcome.levels_tested);
  return 0;
}

void run_startup_speed_check(const std::string& data_root, const Config& config) {
  if (read_env("BUFFRX_NO_GOVERNOR", nullptr, 0) > 0 ||
      read_env("BUFFRX_NO_SPEED_CHECK", nullptr, 0) > 0) {
    return;
  }
  const std::string gpu_identity = speed_check_gpu_identity();
  const std::string marker_path = data_root + fs::kSep + "speed_check.json";
  const std::string marker_key = speed_check_key(config, gpu_identity);
  if (speed_check_done(marker_path, marker_key)) return;
#ifndef _WIN32
  passing_notice("Checking what this PC can record. BuffrX opens in a few seconds.");
#endif
  // At the usual priority: it measures what this PC can encode.
  const ChildResult child = run_child({fs::executable_path(), "--speed-check"}, kSpeedCheckParentTimeoutMs, false);
  if (!child.started) {
    BX_LOG_WARN("startup speed check could not be started (system error %lu); starting normally", fs::last_error());
  } else if (child.exit_code == 0 && !child.timed_out) {
    BX_LOG_NOTE("startup speed check finished");
  } else {
    speed_check_mark_done(marker_path, marker_key);
    if (child.timed_out) {
      BX_LOG_WARN("startup speed check timed out; starting normally; not repeated for these settings");
    } else {
      BX_LOG_WARN("startup speed check failed (exit %d); starting normally; not repeated for these settings", child.exit_code);
    }
  }
}

}  // namespace bx
