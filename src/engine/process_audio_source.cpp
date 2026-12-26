// The buffrx_process_audio source: its settings, its state and its place in libobs. See process_audio_source.h; the capture is
// process_audio_worker.h.
#include "process_audio_source.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include <obs.h>

#include "../shared/fs.h"
#include "audio_router.h"
#include "process_audio_worker.h"

namespace bx {
namespace {

struct SourceData {
  obs_source* source = nullptr;
  std::shared_ptr<ProcessAudioStatus> status;
  std::unique_ptr<ProcessAudioWorker> worker;
  ProcessAudioTarget target;
  std::mutex retarget;  // one update at a time; a retarget waits for the old thread to finish
};

std::mutex g_registry_mutex;
std::unordered_map<obs_source*, std::shared_ptr<ProcessAudioStatus>> g_registry;

uint32_t read_pid(obs_data_t* settings) {
  const int64_t pid = settings ? obs_data_get_int(settings, kProcessAudioPidSetting) : 0;
  if (pid <= 0 || pid > 0xFFFFFFFFll) return 0;
  return static_cast<uint32_t>(pid);
}

std::string read_expected_exe(obs_data_t* settings) {
  const char* value = settings ? obs_data_get_string(settings, kProcessAudioExeSetting) : nullptr;
  return value ? std::string(value) : std::string();
}

uint64_t read_expected_created_ms(obs_data_t* settings) {
  const int64_t value = settings ? obs_data_get_int(settings, kProcessAudioCreatedMsSetting) : 0;
  return value > 0 ? static_cast<uint64_t>(value) : 0;
}

bool read_exclude(obs_data_t* settings) {
  return settings && obs_data_get_bool(settings, kProcessAudioExcludeSetting);
}

const char* process_audio_name(void*) { return "Application audio"; }

void process_audio_defaults(obs_data_t* settings) {
  obs_data_set_default_int(settings, kProcessAudioPidSetting, 0);
  obs_data_set_default_string(settings, kProcessAudioExeSetting, "");
  obs_data_set_default_int(settings, kProcessAudioCreatedMsSetting, 0);
  obs_data_set_default_bool(settings, kProcessAudioExcludeSetting, false);
}

ProcessAudioTarget read_target(obs_data_t* settings) {
  ProcessAudioTarget target;
  target.exclude = read_exclude(settings);
  target.pid = target.exclude ? process_id() : read_pid(settings);
  target.exe = read_expected_exe(settings);
  target.created_ms = read_expected_created_ms(settings);
  return target;
}

void start_worker(SourceData* data) {
  data->status->pid.store(data->target.pid);
  if (data->target.pid != 0) data->worker = start_process_audio(data->source, data->target, data->status);
}

void* process_audio_create(obs_data_t* settings, obs_source_t* source) {
  SourceData* data = new SourceData;
  data->source = source;
  data->status = std::make_shared<ProcessAudioStatus>();
  data->target = read_target(settings);
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    g_registry[source] = data->status;
  }
  start_worker(data);
  return data;
}

void process_audio_destroy(void* object) {
  SourceData* data = static_cast<SourceData*>(object);
  if (!data) return;
  data->worker.reset();
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    g_registry.erase(data->source);
  }
  delete data;
}

// A new pid replaces the capture only after the old worker is completely gone: no source is recreated,
// and volume, mute and other libobs controls stay untouched.
void process_audio_update(void* object, obs_data_t* settings) {
  SourceData* data = static_cast<SourceData*>(object);
  if (!data) return;
  std::lock_guard<std::mutex> lock(data->retarget);
  ProcessAudioTarget target = read_target(settings);
  // An identity the caller did not send belongs to the process it was sent for.
  if (target.pid == data->target.pid) {
    if (!settings || !obs_data_has_user_value(settings, kProcessAudioExeSetting)) target.exe = data->target.exe;
    if (!settings || !obs_data_has_user_value(settings, kProcessAudioCreatedMsSetting)) target.created_ms = data->target.created_ms;
  } else if (settings) {
    if (!obs_data_has_user_value(settings, kProcessAudioExeSetting)) target.exe.clear();
    if (!obs_data_has_user_value(settings, kProcessAudioCreatedMsSetting)) target.created_ms = 0;
  }
  if (target == data->target) return;
  data->worker.reset();
  data->target = target;
  data->status->failed.store(false);
  data->status->permanent.store(false);
  data->status->set_error("");
  start_worker(data);
}

obs_source_info process_audio_info() {
  obs_source_info info = {};
  info.id = kProcessAudioSourceId;
  info.type = OBS_SOURCE_TYPE_INPUT;
  info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_DO_NOT_SELF_MONITOR;
  info.get_name = process_audio_name;
  info.create = process_audio_create;
  info.destroy = process_audio_destroy;
  info.update = process_audio_update;
  info.get_defaults = process_audio_defaults;
  info.icon_type = OBS_ICON_TYPE_PROCESS_AUDIO_OUTPUT;
  return info;
}

}  // namespace

bool process_audio_target_allowed(const ProcessAudioTarget& target, const ProcessIdentity& actual, std::string& error) {
  if (actual.exe.empty()) {
    error = "the process identity could not be read before capture started";
    return false;
  }
  switch (audio_target_kind(actual.exe)) {
    case AudioTargetKind::own:
      error = "BuffrX's own playback is not a capturable process";
      return false;
    case AudioTargetKind::windows_audio_host:
      error = "the Windows audio host (audiodg.exe) is not a capturable process";
      return false;
    case AudioTargetKind::virtual_mixer:
      error = "the virtual mixer " + audio_target_name(actual.exe) + " is not a capturable process";
      return false;
    case AudioTargetKind::allowed:
      break;
  }
  if (!target.exe.empty() && audio_exe_key(actual.exe) != audio_exe_key(target.exe)) {
    error = "the process changed before capture started";
    return false;
  }
  if (target.created_ms != 0 && actual.created_ms != target.created_ms) {
    error = "the process changed before capture started";
    return false;
  }
  return true;
}

void register_process_audio_source() {
  // Registration lives in the obs startup's own tables, which obs_shutdown frees: a second obs_startup
  // in this process (a probe that starts and stops libobs twice) needs the source registered again. Ask
  // the tables first, so calling this twice in one lifetime is harmless.
  for (size_t index = 0;; ++index) {
    const char* id = nullptr;
    if (!obs_enum_source_types(index, &id) || !id) break;
    if (std::strcmp(id, kProcessAudioSourceId) == 0) return;
  }
  const obs_source_info info = process_audio_info();
  obs_register_source(&info);
}

ProcessAudioState process_audio_state(obs_source* source) {
  ProcessAudioState out;
  std::shared_ptr<ProcessAudioStatus> status;
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    const auto found = g_registry.find(source);
    if (found == g_registry.end()) return out;
    status = found->second;
  }
  out.pid = status->pid.load();
  out.ready = status->ready.load();
  out.failed = status->failed.load();
  out.permanent = status->permanent.load();
  out.last_sound_ms = status->last_sound_ms.load();
  out.error = status->get_error();
  return out;
}

}  // namespace bx
