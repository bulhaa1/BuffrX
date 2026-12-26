#include "obs_host.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include <obs.h>

#include "../shared/log.h"
#include "config.h"
#include "gpu.h"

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
  const std::string marker_path = data_root_ + fs::kSep + "speed_check.json";
  const std::string marker_key = bx::speed_check_key(config_, gpu_identity_);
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
    const DWORD active_started = GetTickCount();
    while (GetTickCount() - active_started < 2000) {
      if (obs_output_active(probe) && obs_encoder_get_encoded_frames(video_encoder_) > 0) break;
      Sleep(10);
    }
    const uint64_t rendered0 =
        obs_get_total_frames() / static_cast<uint64_t>(std::max(1, frame_divisor_));
    const uint64_t encoded0 = obs_encoder_get_encoded_frames(video_encoder_);
    for (uint32_t elapsed = 0; elapsed < bx::kSpeedCheckSeconds * 1000; elapsed += 50) Sleep(50);
    const uint64_t rendered1 =
        obs_get_total_frames() / static_cast<uint64_t>(std::max(1, frame_divisor_));
    const uint64_t encoded1 = obs_encoder_get_encoded_frames(video_encoder_);
    obs_output_stop(probe);
    const DWORD stop_started = GetTickCount();
    while (obs_output_active(probe) && GetTickCount() - stop_started < 2000) Sleep(10);
    if (obs_output_active(probe)) obs_output_force_stop(probe);
    obs_output_release(probe);
    const uint64_t rendered = rendered1 > rendered0 ? rendered1 - rendered0 : 0;
    uint64_t encoded = encoded1 > encoded0 ? encoded1 - encoded0 : 0;
    char ratio_spec[512] = {0};
    if (GetEnvironmentVariableA("BUFFRX_TEST_ENCODER_RATIO", ratio_spec, sizeof(ratio_spec)) > 0 &&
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
  bx::speed_check_mark_done(marker_path, marker_key);
  outcome.chosen_level = chosen;
  BX_LOG_NOTE("startup speed check: level %d of %d chosen for %s", chosen, outcome.levels_tested,
              marker_key.c_str());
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
  std::printf("BUFFRX_SPEED_CHECK_OK level=%d levels=%d\n", outcome.chosen_level, outcome.levels_tested);
  return 0;
}

void run_startup_speed_check(const std::string& data_root, const Config& config) {
  if (GetEnvironmentVariableA("BUFFRX_NO_GOVERNOR", nullptr, 0) > 0 ||
      GetEnvironmentVariableA("BUFFRX_NO_SPEED_CHECK", nullptr, 0) > 0) {
    return;
  }
  const std::string gpu_identity = speed_check_gpu_identity();
  const std::string marker_path = data_root + fs::kSep + "speed_check.json";
  const std::string marker_key = speed_check_key(config, gpu_identity);
  if (speed_check_done(marker_path, marker_key)) return;
  wchar_t exe[MAX_PATH * 4] = {0};
  const DWORD exe_length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(sizeof(exe) / sizeof(exe[0])));
  if (exe_length == 0 || exe_length >= sizeof(exe) / sizeof(exe[0])) {
    BX_LOG_WARN("startup speed check could not find the engine path; starting normally");
    return;
  }
  std::wstring command = L"\"" + std::wstring(exe, exe_length) + L"\" --speed-check";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                      &process)) {
    BX_LOG_WARN("startup speed check could not be started (Windows error %lu); starting normally",
                static_cast<unsigned long>(GetLastError()));
    return;
  }
  const DWORD waited = WaitForSingleObject(process.hProcess, bx::kSpeedCheckParentTimeoutMs);
  if (waited == WAIT_TIMEOUT) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 5000);
    bx::speed_check_mark_done(marker_path, marker_key);
    BX_LOG_WARN("startup speed check timed out; starting normally; not repeated for these settings");
  } else {
    DWORD code = 1;
    if (GetExitCodeProcess(process.hProcess, &code) && code == 0) {
      BX_LOG_NOTE("startup speed check finished");
    } else {
      bx::speed_check_mark_done(marker_path, marker_key);
      BX_LOG_WARN("startup speed check failed (exit %lu); starting normally; not repeated for these settings", static_cast<unsigned long>(code));
    }
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
}

}  // namespace bx
