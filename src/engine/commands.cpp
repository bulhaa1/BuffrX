#include "commands.h"
#include "protocol_commands.h"
#include "update_feed.h"
#include "update_math.h"
#include "update_apply.h"
#include "update_download.h"
#include "update_pending.h"
#include "update_policy.h"
#include "public_links.h"


#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <vector>

#include "../shared/files.h"
#include "../shared/log.h"
#include "audio_layout.h"
#include "audio_mixer.h"
#include "audio_routing.h"
#include "audio_sessions.h"
#include "mixer_status.h"
#include "capture_patch_policy.h"
#include "gpu.h"
#include "capture_follow.h"
#include "capacity_memory.h"
#include "clip_check.h"
#include "command_policy.h"
#include "elevation_policy.h"
#include "encoder_settings.h"
#include "hook_memory.h"
#include "lock_watch.h"
#include "log_policy.h"
#include "anticheat.h"
#include "import_clips.h"
#include "library.h"
#include "../shared/system_words.h"
#include "media.h"
#include "media_export.h"
#include "compat_selftest.h"
#include "save_publish.h"
#include "session_store.h"
#include "timeline_overlay.h"
#include "timeline_pins.h"
#include "timeline_retention.h"
#include "windowed_game.h"
#include <fstream>
#include <iterator>

#include "dir_listing.h"
#include "displays.h"
#include "timeline_loudness.h"
#include "timeline_thumbs.h"
#include "link.h"
#include "short_link.h"
#include "share.h"
#include "obs_host.h"
#include "hdr_status_json.h"
#include "recovery_policy.h"
#include "sound_sets.h"
#include "platform_window.h"
#include "play_sound.h"

namespace bx {
namespace {

// The protocol version is a number on the wire: a client compares it, it does not parse it.
constexpr int64_t kProtocolVersion = 1;

// The download thread's only way into the interface: one atomic percent. No lock, no window, no engine.
void update_download_progress(void* context, int64_t received, int64_t total) {
  auto* percent = static_cast<std::atomic<int>*>(context);
  if (total <= 0) return;
  const int value = static_cast<int>(std::clamp<int64_t>(received * 100 / total, 0, 100));
  percent->store(value, std::memory_order_relaxed);
}

bool update_space_available(const std::string& directory) {
  const int64_t free = fs::free_bytes(directory);
  // 0 is a full disk, or a folder that cannot be asked: only the second lets the download try.
  return free >= static_cast<int64_t>(kUpdateMinFreeBytes) || (free == 0 && !fs::is_dir(directory));
}

// The cards the panel can show at once, which is how many thumbnails a listing decodes up front. The
// rail lays them out in columns, so this is generous rather than exact: it is a decode budget, not a
// layout measurement.
constexpr int kDefaultVisibleCards = 24;

// A thumbnail is wanted, not large: the Timeline preview's strip draws it in a cell, and 24 are asked for at
// once. Small enough that a missing one costs a decode of one frame and nothing else.
constexpr int kTimelineThumbWidth = 240;

bool read_file(const std::string& path, std::string& out) {
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return false;
  char buffer[4096];
  size_t read = 0;
  while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) out.append(buffer, read);
  std::fclose(file);
  return true;
}

std::string file_name_of(const std::string& path) {
  size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string sounds_directory(const std::string& data_root) {
  std::string base = data_root;
  if (!base.empty() && (base.back() == '\\' || base.back() == '/')) base.pop_back();
  return base.empty() ? "sounds" : base + fs::kSep + "sounds";
}

double wav_seconds(const std::vector<uint8_t>& wav) {
  if (wav.size() < 44) return 0.0;
  auto u16 = [&wav](size_t at) {
    return static_cast<uint16_t>(wav[at]) | static_cast<uint16_t>(static_cast<uint16_t>(wav[at + 1]) << 8);
  };
  auto u32 = [&wav](size_t at) {
    return static_cast<uint32_t>(wav[at]) | (static_cast<uint32_t>(wav[at + 1]) << 8) |
           (static_cast<uint32_t>(wav[at + 2]) << 16) | (static_cast<uint32_t>(wav[at + 3]) << 24);
  };
  const uint32_t channels = u16(22);
  const uint32_t rate = u32(24);
  const uint32_t bits = u16(34);
  const uint32_t declared = u32(40);
  const uint32_t frame = channels * (bits / 8);
  if (rate == 0 || frame == 0) return 0.0;
  const uint64_t bytes = std::min<uint64_t>(declared, wav.size() - 44);
  return static_cast<double>(bytes) / (static_cast<double>(rate) * frame);
}

std::string sound_leaf_stem(const std::string& path) {
  std::string name = file_name_of(path);
  const size_t dot = name.find_last_of('.');
  if (dot != std::string::npos && dot > 0) name.resize(dot);
  size_t cut = 0;
  size_t at = 0;
  while (at < name.size() && cut < 40) {
    const unsigned char c = static_cast<unsigned char>(name[at]);
    size_t length = 1;
    if ((c & 0xE0) == 0xC0) length = 2;
    else if ((c & 0xF0) == 0xE0) length = 3;
    else if ((c & 0xF8) == 0xF0) length = 4;
    if (at + length > name.size()) length = 1;
    if (cut + length > 40) break;
    cut += length;
    at += length;
  }
  name.resize(cut);
  for (char& ch : name) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c < 0x20 || ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' ||
        ch == '>' || ch == '|' || ch == '.') {
      ch = '_';
    }
  }
  return name;
}

std::string random_hex6() {
  unsigned char bytes[3] = {};
  if (!random_bytes(bytes, sizeof(bytes))) return std::string();
  static const char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(6);
  for (unsigned char byte : bytes) {
    out.push_back(digits[(byte >> 4) & 0x0f]);
    out.push_back(digits[byte & 0x0f]);
  }
  return out;
}

bool write_bytes_file(const std::string& path, const std::vector<uint8_t>& bytes) {
  FILE* file = std::fopen(path.c_str(), "wb");
  if (!file) return false;
  const bool written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
  const bool flushed = std::fflush(file) == 0;
  const bool closed = std::fclose(file) == 0;
  return written && flushed && closed;
}

void delete_sound_leaf(const std::string& data_root, const std::string& leaf) {
  if (!sound_leaf_valid(leaf)) return;
  const std::string path = sounds_directory(data_root) + fs::kSep + leaf;
  fs::remove_file(path);
}

// One rule for a command that names footage: the index is read, and only a Timeline entry - not a clip
// session - is handed on. `what` completes "only timeline footage ", so each command still says what
// it wanted the entry for.
bool load_timeline_entry(const std::string& id, SessionEntry& entry, std::string& error, const char* what) {
  if (!session_store_load_one(id, entry, error)) return false;
  if (entry.kind == "timeline") return true;
  error = std::string("only timeline footage ") + what;
  return false;
}

// The strip's spans: one per playable chunk, moved onto the session's own clock (timeline_thumbs.h
// decides which moments become pictures from here).
std::vector<TimelineThumbSpan> timeline_thumb_spans(const SessionEntry& entry, const std::vector<size_t>& playable) {
  std::vector<TimelineThumbSpan> spans;
  spans.reserve(playable.size());
  for (size_t index : playable) {
    const SessionChunk& chunk = entry.chunks[index];
    TimelineThumbSpan span;
    span.chunk_index = index;
    span.key = timeline_thumb_key(chunk.file);
    span.start_ms = timeline_session_ms(chunk.start_ms, entry.started_ms);
    span.end_ms = timeline_session_ms(chunk.end_ms, entry.started_ms);
    spans.push_back(std::move(span));
  }
  return spans;
}

Json media_json(const std::vector<MediaItem>& items, bool with_thumbnails) {
  Json array = Json::array();
  for (const auto& item : items) {
    Json entry = Json::object();
    entry.set("file", Json(item.file));
    entry.set("name", Json(item.name));
    entry.set("size", Json(item.size));
    entry.set("mtime", Json(item.modified));
    entry.set("duration", Json(item.duration));
    // The library folder: the game name for a clip ("Counter-Strike 2"), "Desktop", "Received",
    // "Recordings", "Edits"; empty for a file at the root.
    entry.set("folder", Json(item.folder));
    // True for a recording (recordings.list); clips and screenshots leave it false.
    entry.set("recording", Json(item.recording));
    entry.set("hdr", Json(item.hdr));
    if (with_thumbnails && !item.thumbnail.empty()) {
      // Thumbnails are served by the shell's virtual host, never as absolute paths.
      entry.set("thumbnail", Json("https://buffrx.local/thumbnails/" + file_name_of(item.thumbnail)));
    }
    array.push(entry);
  }
  return array;
}

Json audio_json(const Config& c) {
  Json audio = Json::object();
  audio.set("desktop_enabled", Json(c.desktop_enabled));
  audio.set("desktop_volume", Json(c.desktop_volume));
  audio.set("desktop_muted", Json(c.desktop_muted));
  audio.set("desktop_device", Json(c.desktop_device));
  audio.set("mic_enabled", Json(c.mic_enabled));
  audio.set("mic_volume", Json(c.mic_volume));
  audio.set("mic_gain_db", Json(c.mic_gain_db));
  audio.set("mic_muted", Json(c.mic_muted));
  audio.set("mic_device", Json(c.mic_device));
  audio.set("separate_tracks", Json(c.separate_tracks));
  audio.set("audio_tracks", Json(c.audio_tracks));
  audio.set("mic_noise_suppress", Json(c.mic_noise_suppress));
  audio.set("mic_noise_gate", Json(c.mic_noise_gate));
  audio.set("audio_bitrate_kbps", Json(c.audio_bitrate_kbps));
  audio.set("audio_capture_mode", Json(c.audio_capture_mode));
  audio.set("audio_capture_legacy_mode", Json(c.audio_capture_legacy_mode));
  audio.set("mixer_enabled", Json(c.mixer_enabled));
  audio.set("audio_sources", mixer_sources_json(c.audio_sources));
  audio.set("apps", audio_apps_json(c.audio_apps));
  audio.set("audio_app_prefs", auto_audio_prefs_json(c.audio_app_prefs));
  audio.set("audio_other_volume", Json(auto_volume(c.audio_other_volume)));
  audio.set("audio_other_muted", Json(c.audio_other_muted));
  return audio;
}

// The wire shape of one automatic lane (audio_auto.h). The group's own gain and mute are in `volume` and
// `muted`; each Other audio member carries its effective values in `apps`.
Json auto_lane_json(const AutoAudioLane& lane) {
  Json entry = Json::object();
  entry.set("track", Json(lane.track));
  entry.set("exe", Json(lane.exe));
  entry.set("name", Json(lane.name));
  entry.set("state", Json(lane.state));
  entry.set("volume", Json(auto_volume(lane.volume)));
  entry.set("muted", Json(lane.muted));
  entry.set("other", Json(lane.other));
  Json apps = Json::array();
  for (const AutoAudioApp& app : lane.apps) {
    Json item = Json::object();
    item.set("exe", Json(app.exe));
    item.set("name", Json(app.name));
    item.set("state", Json(app.state));
    item.set("volume", Json(auto_volume(app.volume)));
    item.set("muted", Json(app.muted));
    item.set("key", Json(app.key));
    item.set("capturable", Json(app.capturable));
    item.set("note", Json(app.note));
    item.set("game", Json(app.game));
    apps.push(item);
  }
  entry.set("apps", apps);
  return entry;
}

// The settings change that makes the person's own mix the sounds in use (sound_mix_begin). It always carries the picks.
Json sound_mix_patch(const Config& config) {
  std::string base = config.sound_set;
  std::map<std::string, std::string> picks = config.sound_event_set;
  sound_mix_begin(base, picks, config.sound_custom);
  Json stored = Json::object();
  for (const auto& [key, id] : picks) stored.set(key, Json(id));
  Json patch = Json::object();
  patch.set("sound_set", Json(base));
  patch.set("sound_event_set", stored);
  return patch;
}

// A watcher that was never started (a quiet engine) says "not running"; that is not an error to show. A
// watcher that tried and failed has a real reason, and it rides on the status even while watching is false.
std::string auto_watch_error(const AudioSessionWatcher& watcher) {
  const std::string error = watcher.error();
  return error == "the audio session watcher is not running" ? std::string() : error;
}

Json auto_audio_json(const ObsHost::AutoAudioView& view, bool watching, const std::string& watch_error,
                     bool performance_override) {  Json json = Json::object();
  json.set("on", Json(view.on));
  json.set("watching", Json(watching));
  json.set("unsupported", Json(view.unsupported));
  json.set("error", Json(!view.error.empty() ? view.error : watch_error));
  json.set("sources", Json(view.sources));
  json.set("performance_override", Json(performance_override));
  json.set("group", Json(view.group));
  Json lanes = Json::array();
  for (const AutoAudioLane& lane : view.lanes) lanes.push(auto_lane_json(lane));
  json.set("lanes", lanes);
  Json uncaptured = Json::array();
  for (const AutoAudioUncaptured& one : view.uncaptured) {
    Json item = Json::object();
    item.set("exe", Json(one.exe));
    item.set("name", Json(one.name));
    item.set("state", Json(one.state));
    item.set("error", Json(one.error));
    uncaptured.push(item);
  }
  json.set("uncaptured", uncaptured);
  Json removed = Json::array();
  for (const AutoAudioApp& app : view.removed) {
    Json item = Json::object();
    item.set("key", Json(app.key));
    item.set("exe", Json(app.exe));
    item.set("name", Json(app.name));
    item.set("state", Json(app.state));
    removed.push(item);
  }
  json.set("removed", removed);
  Json spare = Json::object();
  spare.set("state", Json(view.spare_state));
  spare.set("error", Json(view.spare_error));
  json.set("spare", spare);
  return json;
}

bool automatic_audio_configured(const Config& c) {
  if (mixer_group_audio(c)) return process_loopback_supported();
  return c.mixer_enabled ? mixer_auto_source_enabled(c) : c.audio_capture_mode == "auto";
}

// The facts the missed-audio card judges in automatic mode: the lanes that are on, never a game named
// because the manual selection is empty. A quiet desktop has no lanes and therefore nothing to say.
void append_auto_health_facts(AudioHealthFacts& facts, const ObsHost::AutoAudioView& view) {
  append_auto_lane_health_facts(facts, view.lanes);
}

AudioHealthFacts auto_health_facts(const ObsHost::AutoAudioView& view, bool capture_active) {
  AudioHealthFacts facts;
  facts.apps_mode = true;
  facts.capture_active = capture_active;
  append_auto_health_facts(facts, view);
  return facts;
}

bool validate_audio_sources_patch(const Config& current, const Json& patch, std::string& error) {
  const auto validate = [&current, &error](const Json& sources) {
    if (!valid_mixer_sources(sources, error, mixer_has_desktop_group(current))) {
      if (error.empty()) error = "invalid audio_sources";
      return false;
    }
    return mixer_sources_keep_legacy_blocked(current, sources, error);
  };
  if (patch.has("audio_sources") && !validate(patch["audio_sources"])) return false;
  if (patch.has("audio") && patch["audio"].has("audio_sources") && !validate(patch["audio"]["audio_sources"])) {
    return false;
  }
  return true;
}

// The graphics vendor and adapter name, read once: hello is answered many times, DXGI is not asked
// every time.
Json gpu_json() {
  static const Json cached = [] {
    Json gpu = Json::object();
    uint32_t vendor_id = 0;
    std::string name;
    if (gpu_adapter(vendor_id, name)) {
      gpu.set("vendor", Json(gpu_vendor_from_id(vendor_id)));
      gpu.set("name", Json(name));
    } else {
      gpu.set("vendor", Json(std::string("other")));
      gpu.set("name", Json(std::string("")));
    }
    return gpu;
  }();
  return cached;
}

const HotkeyField* hotkey_field_for(const std::string& action) {
  for (const HotkeyField& field : kHotkeyFields) {
    if (action == field.action) return &field;
  }
  return nullptr;
}

std::string hotkey_action_name(const std::string& action) {
  const HotkeyField* field = hotkey_field_for(action);
  return field ? field->name : action;
}

// The actions the engine binds, in the order `apply_hotkeys` registers them and `hotkeys.set`
// reports a conflict in.
const std::vector<std::string>& all_hotkey_actions() {
  static const std::vector<std::string> actions = [] {
    std::vector<std::string> list;
    for (const HotkeyField& field : kHotkeyFields) list.emplace_back(field.action);
    return list;
  }();
  return actions;
}

bool known_hotkey_action(const std::string& action) { return hotkey_field_for(action) != nullptr; }

std::string pad_chord_for(const Config& c, const std::string& action) {
  const HotkeyField* field = hotkey_field_for(action);
  return field ? c.*(field->pad) : std::string();
}

bool set_hotkey_chord(Config& c, const std::string& action, bool controller, const std::string& chord) {
  const HotkeyField* field = hotkey_field_for(action);
  if (!field) return false;
  c.*(controller ? field->pad : field->keyboard) = chord;
  return true;
}

Json hotkeys_json(const Config& c, const PlatformWindow& window,
                  const std::map<std::string, std::string>& pad_problems, int controllers,
                  bool pad_available) {
  Json json = Json::object();
  for (const HotkeyField& field : kHotkeyFields) {
    json.set(field.action, Json(c.*(field.keyboard)));
    json.set(std::string(field.action) + "_pad", Json(c.*(field.pad)));
  }
  Json problems = Json::object();
  bool inactive = false;
  for (const auto& binding : window.hotkeys(&inactive)) {
    // A cleared binding is unbound on purpose, not broken.
    if (binding.chord.empty()) continue;
    if (!binding.valid || (!binding.registered && !inactive)) {
      problems.set(binding.action, Json(binding.problem.empty() ? std::string("not registered") : binding.problem));
    }
  }
  json.set("problems", problems);
  Json pad_problem_json = Json::object();
  for (const auto& entry : pad_problems) pad_problem_json.set(entry.first, Json(entry.second));
  json.set("pad_problems", pad_problem_json);
  json.set("controllers", Json(controllers));
  json.set("pad_available", Json(pad_available));
  return json;
}

}  // namespace

Protocol::Protocol(ObsHost& host, PlatformWindow& window, std::string data_root, bool portable, std::string config_path)
    : host_(host),
      window_(window),
      data_root_(std::move(data_root)),
      config_path_(std::move(config_path)),
      portable_(portable) {
  profiles_path_ = data_root_ + fs::kSep + "profiles.json";
  // An update that installed itself before this run leaves its installer and state behind; one that failed
  // keeps them, so the next start can try again and the card can say why.
  update_cleanup_applied(data_root_, kEngineVersion);
#ifndef _WIN32
  if (!update_checks_enabled(update_package_kind())) {
    update_state_ = "manual";
    update_state_error_ = update_package_notice(update_package_kind());
  }
#endif
  PendingUpdate pending;
  std::string pending_error;
  if (update_pending_read(data_root_, pending, pending_error)) {
    update_version_ = pending.version;
    if (update_install_exhausted(pending.install_attempts)) {
      update_state_ = "manual";
      update_state_error_ = pending.error.empty() ? "the update did not install after three tries" : pending.error;
    } else if (fs::exists(update_failure_path(data_root_))) {
      update_state_ = "failed";
      update_state_error_ = "The update could not be installed. Try again.";
    } else if (fs::exists(pending.setup) && pending.error.empty()) {
      update_state_ = "ready";
      update_state_error_ = pending.error;
      if (kAutoUpdate) update_make_apply_marker(data_root_);
    } else if (!fs::exists(pending.setup)) {
      // An interrupted or quarantined download is fetched again on this run's next update check.
      update_pending_clear(data_root_);
      update_state_ = "idle";
    } else {
      update_state_ = "failed";
      update_state_error_ = pending.error;
      update_drop_apply_marker(data_root_);
    }
  }
}

Protocol::~Protocol() {
  std::string unsaved_error;
  if (unsaved_) persist(unsaved_error);
  auto_watcher_.stop();
  stop_update_download();
}

void Protocol::stop_update_download() {
  {
    std::lock_guard<std::mutex> lock(update_mutex_);
    update_stop_.store(true, std::memory_order_relaxed);
    update_retry_cv_.notify_all();
  }
  std::lock_guard<std::mutex> lock(update_thread_mutex_);
  if (update_thread_.joinable()) update_thread_.join();
}

void Protocol::set_update_state(const std::string& state, const std::string& error) {
  std::lock_guard<std::mutex> lock(update_mutex_);
  update_state_ = state;
  update_state_error_ = error;
}

Json Protocol::update_json() {
  Json json = Json::object();
  {
    std::lock_guard<std::mutex> lock(update_mutex_);
    json.set("state", Json(update_state_));
    json.set("version", Json(update_version_));
    json.set("error", Json(update_state_error_));
  }
  json.set("percent", Json(update_percent_.load(std::memory_order_relaxed)));
  return json;
}

void Protocol::maybe_start_update_download(const Json& feed, bool force) {
  if (!kAutoUpdate) return;
  std::lock_guard<std::mutex> worker_lock(update_thread_mutex_);
  if (update_stop_.load(std::memory_order_relaxed)) return;
  const std::string latest = feed["latest"].as_string();
  const std::string url = feed["url"].as_string();
  const std::string digest = feed["digest"].as_string();
  const std::string notes = feed["notes"].as_string();
  if (latest.empty() || !update_is_newer(latest, kEngineVersion)) return;
#ifndef _WIN32
  const UpdatePackage package = update_package_kind();
  if (!update_self_installs(package)) {
    if (!update_checks_enabled(package)) return;
    std::lock_guard<std::mutex> lock(update_mutex_);
    update_version_ = latest;
    update_state_ = "manual";
    const std::string feed_error = feed["error"].as_string();
    update_state_error_ = feed_error.empty() ? update_package_notice(package) : feed_error;
    return;
  }
  std::string target_error;
  if (!update_appimage_replaceable(target_error)) {
    std::lock_guard<std::mutex> lock(update_mutex_);
    update_version_ = latest;
    update_state_ = "manual";
    update_state_error_ = target_error;
    return;
  }
#endif

  bool start = false;
  {
    std::lock_guard<std::mutex> lock(update_mutex_);
    if (update_running_) {
      if (update_check_wakes_retry(force, update_retry_waiting_)) {
        update_retry_wake_ = true;
        update_retry_cv_.notify_one();
      }
      return;
    }
    // Keep a ready installer stable until it is installed; a newer download must not replace it during restart.
    if (update_state_ == "ready") {
      PendingUpdate ready;
      std::string ready_error;
      if (update_pending_read(data_root_, ready, ready_error) &&
          fs::exists(ready.setup)) return;
    }
    // A pending file from an earlier run decides two things: a finished download is not fetched again, and an
    // update that failed to install three times is not downloaded again (the card says why).
    PendingUpdate existing;
    std::string existing_error;
    if (update_pending_read(data_root_, existing, existing_error) && existing.version == latest) {
      update_version_ = latest;
      if (update_install_exhausted(existing.install_attempts)) {
        // "manual": nothing here will run it again, so the interface offers the release page, not "Try again".
        update_state_ = "manual";
        update_state_error_ = existing.error.empty() ? "the update did not install after three tries" : existing.error;
        return;
      }
      if (fs::exists(existing.setup)) {
        // Retrying Setup keeps the verified download and its install attempts. The file is verified again before use.
        if (!existing.error.empty()) {
          existing.error.clear();
          if (!update_pending_write(data_root_, existing)) {
            update_state_ = "failed";
            update_state_error_ = "the update state could not be saved";
            return;
          }
        }
        fs::remove_file(update_failure_path(data_root_));
        update_state_ = "ready";
        update_state_error_.clear();
        update_make_apply_marker(data_root_);
        return;
      }
    }
    if (!update_is_installable(latest, kEngineVersion, digest)) {
      // A release whose asset carries no digest is still announced; it opens in the browser, because nothing
      // is run that cannot be checked.
      update_state_ = "manual";
      update_state_error_ = feed["error"].as_string();
      update_version_ = latest;
      return;
    }
    if (!update_space_available(update_dir(data_root_))) {
      update_state_ = "failed";
      update_state_error_ = "not enough free space for the update";
      update_version_ = latest;
      return;
    }
    update_version_ = latest;
    update_state_ = "downloading";
    update_state_error_.clear();
    update_percent_.store(0, std::memory_order_relaxed);
    update_running_ = true;
    start = true;
  }
  if (!start) return;
  // A previous worker has finished (update_running_ was false): joining it here costs nothing.
  if (update_thread_.joinable()) update_thread_.join();
  update_thread_ = std::thread([this, latest, url, digest, notes] {
    run_update_download(latest, url, digest, notes);
  });
}

void Protocol::run_update_download(std::string version, std::string url, std::string digest, std::string notes) {
  fs::make_dir(update_dir(data_root_));
  const std::string dest = update_installer_path(data_root_);
  std::string last_error;
  for (int attempt = 1; attempt <= kUpdateDownloadAttempts && !update_stop_.load(std::memory_order_relaxed); ++attempt) {
    update_percent_.store(0, std::memory_order_relaxed);
    set_update_state("downloading");
    const DownloadOutcome out =
        download_verified(url, digest, dest, 300000, &update_download_progress, &update_percent_, &update_stop_);
    if (out.ok) {
      PendingUpdate pending;
      pending.version = version;
      pending.setup = dest;
      pending.sha256 = digest;
      pending.notes = notes;
      pending.download_attempts = attempt;
      pending.downloaded_ms = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
      if (!update_pending_write(data_root_, pending) || !update_make_apply_marker(data_root_)) {
        last_error = "the downloaded update could not be kept";
        break;
      }
      fs::remove_file(update_failure_path(data_root_));
      update_percent_.store(100, std::memory_order_relaxed);
      set_update_state("ready");
      // A card for a window that is closed: the panel has its own toast and sheet when it is open.
      if (notifier) notifier("UPDATE READY", update_version_text(version) + " downloaded. Click to open BuffrX.");
      {
        std::lock_guard<std::mutex> lock(update_mutex_);
        update_running_ = false;
      }
      return;
    }
    last_error = out.error;
    BX_LOG_WARN("the update download failed, try %d of %d: %s", attempt, kUpdateDownloadAttempts, out.error.c_str());
    if (out.error == "the update was cancelled" || update_stop_.load(std::memory_order_relaxed)) break;
    // Two minutes before another try. A quit or a forced check wakes the wait at once.
    if (attempt < kUpdateDownloadAttempts) {
      std::unique_lock<std::mutex> lock(update_mutex_);
      update_retry_waiting_ = true;
      update_retry_cv_.wait_for(lock, std::chrono::milliseconds(kUpdateRetryMs), [this] {
        return update_stop_.load(std::memory_order_relaxed) || update_retry_wake_;
      });
      update_retry_waiting_ = false;
      update_retry_wake_ = false;
      if (update_stop_.load(std::memory_order_relaxed)) break;
    }
  }
  set_update_state("failed", last_error.empty() ? "the update did not download" : last_error);
  {
    std::lock_guard<std::mutex> lock(update_mutex_);
    update_running_ = false;
  }
}

bool Protocol::spawn_pending_installer(std::string& error) {
  PendingUpdate pending;
  if (!update_pending_read(data_root_, pending, error)) return false;
  if (update_install_exhausted(pending.install_attempts)) {
    error = "the update did not install after three tries";
    return false;
  }
  if (!update_pending_verify(pending, error)) {
    fs::remove_file(pending.setup);
    error = error.empty() ? "the downloaded update did not check out" : error;
    pending.error = error;
    update_pending_write(data_root_, pending);
    update_drop_apply_marker(data_root_);
    set_update_state("failed", error);
    return false;
  }
  pending.install_attempts += 1;
  if (!update_pending_write(data_root_, pending)) {
    error = "the update state could not be saved";
    return false;
  }
  const InstallOutcome started = spawn_update_installer(data_root_, runtime_root_, false);
  if (!started.ok) {
    pending.error = started.error;
    update_pending_write(data_root_, pending);
    update_drop_apply_marker(data_root_);
    set_update_state(update_install_exhausted(pending.install_attempts) ? "manual" : "failed", started.error);
    error = started.error;
    return false;
  }
  set_update_state("installing");
  return true;
}


bool Protocol::load_settings(std::string& error) {
  if (!load_config(config_path_, config_, error)) {
    // A config file that cannot be parsed must not leave the engine pathless: without resolved paths a
    // recording has nowhere to go, and the session store would be handed an empty root.
    apply_path_defaults(config_, data_root_);
    return false;
  }
  apply_path_defaults(config_, data_root_);
  return true;
}

bool Protocol::persist(std::string& error) {
  const bool saved = save_config(config_path_, config_, error);
  // A change already in force stays in force: it is written again until it holds (retry_unsaved), and said once.
  if (!saved && !unsaved_ && host_.on_notice) {
    host_.on_notice("Settings not saved", "BuffrX keeps trying. They are lost if it closes first.");
  }
  if (saved && unsaved_) BX_LOG_NOTE("the settings that could not be written are written now");
  unsaved_ = !saved;
  unsaved_try_ms_ = tick_ms();
  return saved;
}

void Protocol::retry_unsaved() {
  if (!unsaved_ || tick_ms() - unsaved_try_ms_ < 10000) return;
  std::string error;
  persist(error);
}

std::vector<std::string> Protocol::capabilities() { return protocol_capabilities(); }

std::string Protocol::make_event(const std::string& name, const Json& data) {
  Json event = Json::object();
  event.set("event", Json(name));
  event.set("data", data);
  return event.dump();
}

Json Protocol::config_json() { return config_to_json(config_); }

void Protocol::set_import(ImportService* import) {
  import_ = import;
  if (!import_) return;
  import_->settings = [this] {
    ImportService::Settings now;
    std::lock_guard<std::mutex> lock(engine_mutex_);
    now.clips_dir = config_.clips_dir;
    now.own_folders = {config_.clips_dir, config_.screenshots_dir, recordings_base_dir(config_), session_store_root(), data_root_};
    now.min_free_gb = config_.min_free_gb;
    return now;
  };
}

void Protocol::set_links(LinkService* links) {
  links_ = links;
  if (links_) links_->configure(config_.share_link_page, config_.share_sender_name, config_.share_upload_kbps);
}

// Whether a visible window belongs to this executable: the game still runs.
static bool game_window_alive(const std::string& exe) {
  for (const std::string& path : window_process_paths()) {
    if (process_path_is(path, exe)) return true;
  }
  return false;
}

// The path of a running program with this executable name, from the least access Windows gives (a path, never memory).
// It is needed only for the anti-cheat hint: anticheat_near lists file names beside the game.
static std::string game_image_path(const std::string& exe) {
  for (const std::string& path : window_process_paths()) {
    if (process_path_is(path, exe)) return path;
  }
  return std::string();
}

// Whether the program still has a fullscreen window of its own: a game closed and reopened, as against a launcher or
// tray window of the same program, which says nothing about the game.
static bool game_fullscreen_alive(const std::string& exe) {
  const std::string wanted = normalized_exe_name(exe);
  for (const WindowInfo& window : enumerate_game_windows()) {
    if (normalized_exe_name(window.exe) == wanted) return true;
  }
  return false;
}

void Protocol::poll_anticheat(uint32_t now_ms) {
  // Only while a manual recording runs: the recording dot is the one thing of ours drawn over a game.
  if (!host_.recording_busy()) {
    anticheat_in_front_.clear();
    return;
  }
  if (anticheat_checked_ms_ != 0 && now_ms - anticheat_checked_ms_ < 500) return;
  anticheat_checked_ms_ = now_ms;
  std::string found;
  ForegroundWindow front;
  if (foreground_window(front) && front.fullscreen && !game_process_excluded(front.exe, config_.game_exclusions)) {
    const std::string key = normalized_exe_name(front.exe);
    auto cached = anticheat_by_exe_.find(key);
    if (cached == anticheat_by_exe_.end() || now_ms - cached->second.second >= 600000) {
      const uint32_t pid = window_pid(front.hwnd);
      cached = anticheat_by_exe_.insert_or_assign(key, std::make_pair(anticheat_near(process_image_path(pid)), now_ms)).first;
    }
    found = cached->second.first;
  }
  if (found != anticheat_in_front_) {
    anticheat_in_front_ = found;
    if (!found.empty()) BX_LOG_NOTE("recording dot hidden over %s, which ships with %s", front.exe.c_str(), found.c_str());
  }
}

std::string Protocol::poll_windowed_game(uint32_t now_ms, bool other_game_running) {
  if (!config_.timeline_windowed_games || other_game_running) {
    // A fullscreen game decides on its own, and a switch turned off forgets what it adopted.
    timeline_windowed_hwnd_ = 0;
    timeline_windowed_exe_.clear();
    return std::string();
  }
  if (timeline_windowed_hwnd_ != 0 &&
      (!window_still_exists(timeline_windowed_hwnd_) || game_process_excluded(timeline_windowed_exe_, config_.game_exclusions))) {
    timeline_windowed_hwnd_ = 0;
    timeline_windowed_exe_.clear();
  }
  if (timeline_windowed_hwnd_ == 0 && (timeline_windowed_scan_ms_ == 0 || now_ms - timeline_windowed_scan_ms_ >= 5000)) {
    timeline_windowed_scan_ms_ = now_ms;
    ForegroundWindow front;
    if (foreground_window(front) && !front.exe.empty() && !game_process_excluded(front.exe, config_.game_exclusions)) {
      const uint32_t pid = window_pid(front.hwnd);
      if (pid != 0 && pid != process_id()) {
        auto verdict = timeline_windowed_verdicts_.find(front.exe);
        if (verdict == timeline_windowed_verdicts_.end() || now_ms - verdict->second.second >= 60000) {
          const bool game = path_looks_like_game(process_image_path(pid));
          verdict = timeline_windowed_verdicts_.insert_or_assign(front.exe, std::make_pair(game, now_ms)).first;
        }
        if (verdict->second.first) {
          timeline_windowed_hwnd_ = front.hwnd;
          timeline_windowed_exe_ = front.exe;
          BX_LOG_INFO("timeline: windowed game %s", front.exe.c_str());
        }
      }
    }
  }
  return timeline_windowed_exe_;
}

bool Protocol::game_in_focus() const {
  return game_capture_.capturing ||
         (!observed_exe_.empty() && !game_process_excluded(observed_exe_, config_.game_exclusions));
}

bool Protocol::take_screenshot(const std::string& format, std::string& path, std::string& error) {
  // One producer at a time, as when the whole command held the engine lock: names, files,
  // clipboard and callbacks stay in press order. The lock is this mutex, not the engine's, so a
  // second press waits here while the tick keeps running.
  std::lock_guard<std::mutex> serialize(screenshot_mutex_);
  CapturedScreenshot shot;
  bool clipboard = false;
  {
    // Source selection and the readback it renders from read live host and config state.
    std::lock_guard<std::mutex> lock(engine_mutex_);
    const LockWatch::Scope held(engine_lock_watch(), "screenshot.take (capture)");
    ForegroundWindow foreground;
    std::string game;
    if (foreground_window(foreground)) {
      game = screenshot_game_title(foreground.exe, foreground.title, foreground.fullscreen, config_.game_exclusions);
      const std::string exe = normalized_exe_name(foreground.exe);
      // A click in BuffrX moves focus away from the game; the capture detector still knows the live game.
      if (game.empty() && (exe == "buffrx-engine" || exe == "buffrx-ui") && game_capture_.capturing &&
          active_game_alive(tick_ms())) {
        game = game_capture_.active_title.empty() ? game_capture_.active_exe : game_capture_.active_title;
      }
    }
    if (!host_.capture_screenshot(format, game, shot, error)) return false;
    clipboard = config_.screenshot_clipboard;
  }
  // The pixels are owned memory now: the WIC encode (200 ms and more at 4K) and the file it
  // writes run with no engine lock held, so the tick, hotkeys and other commands keep moving.
  // A failed encode deletes its own partial file, as it always has.
  if (!write_captured_screenshot(shot, error)) return false;
  {
    // The saved event and card fire under the lock, as they did when the encode held it too.
    std::lock_guard<std::mutex> lock(engine_mutex_);
    const LockWatch::Scope held(engine_lock_watch(), "screenshot.take (saved)");
    host_.screenshot_saved(shot.path);
  }
  // Both the pipe command and the hotkey reach this on a worker: putting a 4K image on the clipboard is
  // never window-thread work. The file is already complete, so WIC can decode it for CF_DIB and the same
  // helper adds CF_HDROP, letting one paste land as a picture or as a file.
  if (clipboard) {
    std::string clipboard_error;
    if (!copy_screenshot_to_clipboard(shot.path, clipboard_error) && !clipboard_error.empty()) {
      BX_LOG_WARN("screenshot copied to %s but not to the clipboard: %s", shot.path.c_str(), clipboard_error.c_str());
    }
  }
  path = shot.path;
  return true;
}

Json Protocol::timeline_status_json() const {
  Json timeline = Json::object();
  timeline.set("enabled", Json(config_.timeline_minutes > 0));
  timeline.set("state", Json(std::string(timeline_state_id(host_.timeline_state()))));
  timeline.set("minutes", Json(config_.timeline_minutes));
  timeline.set("everywhere", Json(config_.timeline_everywhere));
  // The program Timeline is recording as a game, so the person can see what it took for one.
  const std::string recorded = !timeline_windowed_exe_.empty() ? timeline_windowed_exe_
                               : timeline_game_.capturing    ? timeline_game_.active_exe
                                                              : game_capture_.capturing ? game_capture_.active_exe : std::string();
  timeline.set("game", Json(host_.timeline_state() == TimelineState::Writing ? recorded : std::string()));
  // Retained for older clients; Timeline selections now live in the preview, not in the Record key.
  timeline.set("clip_open", Json(false));
  timeline.set("clip_seconds", Json(0));
  // A session still owns its output while paused for a rebuild or the disk.
  timeline.set("writer", Json(host_.timeline_writer_active()));
  return timeline;
}

Json Protocol::status_json() {
  const EngineStats stats = host_.stats();
  Json json = Json::object();
  json.set("buffering", Json(stats.buffer_active));
  json.set("buffer_state", Json(stats.buffer_state));
  json.set("game_wait", Json(game_wait_ || launch_quiet_.active()));
  json.set("asleep", Json(stats.asleep));
  json.set("recording", Json(stats.recording));
  json.set("recording_pending", Json(stats.recording_pending));
  json.set("recording_seconds", Json(stats.recording_seconds));
  // The Timeline's setting, writer state and legacy clip fields; `timeline.changed` carries
  // the same object.
  json.set("timeline", timeline_status_json());
  // The automatic update's state: `{state, percent, version, error}`. The panel reads it from here, so a
  // download that finishes with no window open is ready the moment one opens.
  json.set("update", update_json());
  json.set("capture_ready", Json(stats.capture_ready));
  Json capture = Json::object();
  capture.set("mode", Json(stats.capture_mode));
  capture.set("target", Json(stats.capture_target));
  // The display actually captured, the one saved, and whether the primary stood in: the saved index is never
  // reported as the target after a rearrange, and a reconnect follows the saved device.
  capture.set("display", Json(stats.capture_display));
  capture.set("display_requested", Json(stats.capture_display_requested));
  capture.set("display_fallback", Json(stats.capture_display_fallback));
  capture.set("width", Json(stats.width));
  capture.set("height", Json(stats.height));
  capture.set("fps", Json(stats.fps));
  capture.set("refresh_hz", Json(stats.display_hz));
  const auto recovery_status = host_.capture_recovery_status();
  Json recovery = Json::object();
  recovery.set("generation", Json(static_cast<int64_t>(recovery_status.generation)));
  recovery.set("target_revision", Json(static_cast<int64_t>(recovery_status.target_revision)));
  recovery.set("requested_method", Json(recovery_status.requested_method));
  recovery.set("attempted_method", Json(recovery_status.attempted_method));
  recovery.set("current_ready", Json(recovery_status.current_ready));
  recovery.set("cursor_enabled", Json(recovery_status.cursor_enabled));
  recovery.set("retries", Json(recovery_status.retries));
  recovery.set("pending", Json(recovery_status.pending));
  recovery.set("exhausted", Json(recovery_status.exhausted));
  recovery.set("message", Json(recovery_status.message));
  capture.set("recovery", recovery);
  json.set("capture", capture);
  Json samples = Json::object();
  // What actually delivers the picture and why the hook is not in use (docs/protocol.md, hook-plan item 8).
  samples.set("capture_method", Json(stats.capture_method));
  samples.set("fallback_reason", Json(stats.fallback_reason));
  // H2: the explicit hook state, from the same live source and block the method and reason come from.
  samples.set("hook_state", Json(buffrx::hook_state_name(host_.hook_state())));
  // F2: the standing window under the game source, and the hook standby that pauses and retries the game (game_hook.h).
  samples.set("backdrop", Json(host_.backdrop_status()));
  samples.set("hook_standby", Json(host_.hook_standby_status()));
  samples.set("capture_fps", Json(stats.capture_fps));
  samples.set("encoder_fps", Json(stats.encoder_fps));
  samples.set("total_frames", Json(stats.total_frames));
  samples.set("total_bytes", Json(static_cast<int64_t>(stats.total_bytes)));
  samples.set("dropped", Json(stats.dropped_frames));
  // libobs's own video-thread and encoder counters: the output's own totals can read clean while the
  // video thread is late, so both views are on the wire.
  samples.set("video_frames", Json(static_cast<int64_t>(stats.video_frames)));
  samples.set("video_lagged", Json(static_cast<int64_t>(stats.video_lagged)));
  samples.set("encoder_frames", Json(static_cast<int64_t>(stats.encoder_frames)));
  samples.set("render_time_ms", Json(stats.render_time_ms));
  samples.set("active_fps", Json(stats.active_fps));
  samples.set("encoder_behind", Json(stats.encoder_behind));
  samples.set("encoder_ratio", Json(stats.encoder_ratio));
  samples.set("process_mb", Json(std::round(stats.process_mb * 10.0) / 10.0));
  samples.set("restarts", Json(stats.restarts));
  samples.set("saved_clips", Json(stats.saved_clips));
  Json ring = Json::object();
  ring.set("seconds", Json(stats.ring_seconds));
  ring.set("measured", Json(stats.ring_measured));
  ring.set("used_bytes", Json(static_cast<int64_t>(stats.ring_used_bytes)));
  ring.set("held_seconds", Json(stats.ring_held_seconds));
  ring.set("avg_kbps", Json(stats.ring_avg_kbps));
  // The two tiers: footage in RAM, footage in the reserved file (`disk` is off / on / unavailable), bytes written to it since the buffer started,
  // and whether the disk could not take what was due (the footage then waits in RAM).
  ring.set("ram_bytes", Json(static_cast<int64_t>(stats.ring_ram_bytes)));
  ring.set("disk_bytes", Json(static_cast<int64_t>(stats.ring_disk_bytes)));
  ring.set("spilled_bytes", Json(static_cast<int64_t>(stats.ring_spilled_bytes)));
  ring.set("received_bytes", Json(static_cast<int64_t>(stats.ring_received_bytes)));
  // The Timeline dedupe: footage held by chunk files instead of RAM or the ring file, bytes that left RAM that way, and the chunks matched / waiting.
  ring.set("chunk_bytes", Json(static_cast<int64_t>(stats.ring_chunk_bytes)));
  ring.set("deduped_bytes", Json(static_cast<int64_t>(stats.ring_deduped_bytes)));
  ring.set("chunks_linked", Json(stats.ring_chunks_linked));
  ring.set("chunks_waiting", Json(stats.ring_chunks_waiting));
  ring.set("epoch", Json(stats.ring_epoch));  // the encoder the newest footage came from: 0 until the first swap (plan 008)
  ring.set("swaps", Json(stats.ring_swaps));
  ring.set("disk", Json(stats.ring_disk_state == 1 ? "on" : (stats.ring_disk_state == 2 ? "unavailable" : "off")));
  ring.set("stalled", Json(stats.ring_stalled));
  ring.set("filled", Json(stats.ring_filled));
  ring.set("bitrate_kbps", Json(stats.bitrate_kbps));
  samples.set("ring", ring);
  Json levels = Json::object();
  levels.set("desktop", Json(stats.level_desktop));
  levels.set("mic", Json(stats.level_mic));
  levels.set("active", Json(stats.audio_meters_active));
  samples.set("levels", levels);
  json.set("stats", samples);
  json.set("encoder", Json(stats.encoder_id));
  json.set("hdr", hdr_status_json(host_.hdr_output_state()));
  {
    // The dynamic controller (plan 008): what level the encoder runs at, and what that means for the clips (the rate the encoder keeps).
    const ObsHost::ControllerStatus control = host_.controller_status();
    Json encoder_control = Json::object();
    encoder_control.set("enabled", Json(control.enabled));
    encoder_control.set("level", Json(control.level));
    encoder_control.set("levels", Json(control.levels));
    encoder_control.set("effort", Json(control.effort));
    encoder_control.set("divisor", Json(control.divisor));
    encoder_control.set("canvas_fps", Json(control.canvas_fps));
    encoder_control.set("fps", Json(control.fps));
    encoder_control.set("label", Json(control.label));
    encoder_control.set("fallback", Json(control.fallback));
    json.set("encoder_control", encoder_control);
  }
  Json performance = Json::object();
  performance.set("active", Json(host_.performance_active()));
  performance.set("reason", Json(std::string(host_.performance_reason())));
  {
    const PerformancePlan plan = host_.performance_plan_now();
    performance.set("height", Json(plan.height));
    performance.set("width", Json(plan.width));
    performance.set("fps", Json(plan.fps));
    performance.set("peak_kbps", Json(plan.peak_kbps));
  }
  json.set("performance", performance);
  json.set("last_error", Json(stats.last_error));
  Json game = Json::object();
  // What the focus detector sees right now: the panel shows a "detected" line from this. Nothing is
  // reported unless it is a game candidate: a browser or terminal in the foreground is not a detection.
  const bool detected = game_capture_.capturing ||
                        (!observed_exe_.empty() && !game_process_excluded(observed_exe_, config_.game_exclusions));
  game.set("detected_exe", Json(detected ? (game_capture_.capturing ? game_capture_.active_exe : observed_exe_) : ""));
  game.set("detected_title", Json(detected ? (game_capture_.capturing ? game_capture_.active_title : observed_title_) : ""));
  game.set("capturing_game", Json(game_capture_.capturing));
  game.set("auto_capture", Json(config_.auto_game_capture));
  if (game_wait_ && !last_game_id_.empty() && tick_ms() - last_game_seen_ms_ < 2000 &&
      !game_process_excluded(last_game_exe_, config_.game_exclusions) &&
      (!last_game_included_windowed_ || game_only_includes(last_game_exe_))) {
    game.set("suggested_window", Json(last_game_id_));
    game.set("suggested_title", Json(last_game_title_));
  }
  game.set("can_try_window", Json(config_.game_only && config_.auto_game_capture &&
                                  host_.can_try_game_window_capture()));
  // A hook miss with an anti-cheat hint is the card's data: the UI names it and offers "Never inject this game".
  // Nothing here says the anti-cheat did anything; it is the names of files beside the game (anticheat.h).
  Json miss = Json::object();
  miss.set("exe", Json(hook_miss_exe_));
  miss.set("anticheat", Json(hook_miss_anticheat_));
  miss.set("exclusive", Json(hook_miss_exclusive_));
  miss.set("reason", Json(host_.hook_block_reason()));
  miss.set("active", Json(host_.game_hook_fallback() && !hook_miss_exe_.empty()));
  game.set("hook_miss", std::move(miss));
  Json hook_off = Json::array();
  for (const std::string& exe : config_.hook_off_games) hook_off.push(Json(exe));
  game.set("hook_off_games", std::move(hook_off));
  // The crash breaker's own memory, not a setting: the exe names it decided never to hook again (R2).
  Json hook_crashed = Json::array();
  for (const std::string& exe : host_.hook_crashed_games()) hook_crashed.push(Json(exe));
  game.set("hook_crashed", std::move(hook_crashed));
  Json hook_skipped = Json::array();
  for (const std::string& exe : host_.hook_skipped_games()) hook_skipped.push(Json(exe));
  game.set("hook_skipped", std::move(hook_skipped));
  json.set("game", game);
  // The selected audio slots as they really are, per slot: the page says "Recording now", "Waiting for
  // Discord to start" or "Could not capture", never that a route records because it is saved. `recorded`
  // is false in legacy desktop mode and while Performance mode's own mix runs; the universal mixer keeps
  // its enabled manual routes recording with Auto present and under Performance mode.
  {
    Json audio = Json::object();
    audio.set("mode", Json(config_.audio_capture_mode));
    const bool universal = config_.mixer_enabled;
    const bool auto_mode = !universal && config_.audio_capture_mode == "auto";
    const bool capturing = host_.buffer_wanted() || host_.recording_busy() || host_.timeline_writer_active();
    const ObsHost::AutoAudioView auto_view = host_.auto_audio_view();
    // Automatic mode is on even while the desktop is quiet: `on` is the setting, `watching` is the event
    // watcher that runs only while something is capturing, and `lanes` is what is audible right now.
    audio.set("auto", auto_audio_json(auto_view, auto_watcher_.ready(), auto_watch_error(auto_watcher_), false));
    const Json source_states = host_.mixer_source_states();
    audio.set("source_states", source_states);
    const bool recorded = audio_slots_recorded(config_, host_.performance_active());
    const std::vector<ObsHost::AudioSlotHealth> health = host_.audio_slot_health();
    const std::vector<AudioApp> selected = effective_audio_apps(config_);
    // The same facts the card's policy uses (audio_health.h), built from what is already on hand: the game the
    // capture covers comes from the last poll, the tracks' own hook state from the host. Nothing here samples
    // a meter, lists a window or starts a thread.
    AudioHealthFacts facts;
    if (universal) {
      facts = mixer_health_facts(config_, source_states, auto_view.lanes, capturing);
      facts.captured_game_exe = audio_warning_game_;
    } else {
      facts.apps_mode = recorded;
      facts.capture_active = capturing;
      facts.captured_game_exe = audio_warning_game_;
    }
    Json slots = Json::array();
    int connected = 0;
    if (universal) {
      // Universal slots follow the stable audio_sources id into the host's source states, so the actual
      // track (0 included) and each route's real state survive Auto and Performance mode.
      const std::vector<MixerProtocolSlot> universal_slots = universal_mixer_slots(config_, source_states);
      for (const MixerProtocolSlot& slot_view : universal_slots) {
        Json slot = Json::object();
        slot.set("game", Json(slot_view.game));
        slot.set("covered", Json(slot_view.covered));
        slot.set("track", Json(slot_view.track));
        slot.set("exe", Json(slot_view.exe));
        slot.set("title", Json(slot_view.title));
        slot.set("volume", Json(slot_view.volume));
        slot.set("muted", Json(slot_view.muted));
        slot.set("inactive", Json(slot_view.inactive));
        slot.set("inactive_reason", Json(slot_view.inactive_reason));
        slot.set("state", Json(slot_view.state));
        slot.set("allocated", Json(slot_view.allocated));
        slots.push(slot);
      }
      connected = mixer_connected_sources(config_, source_states, auto_view.lanes);
    } else {
      for (size_t i = 0; i < selected.size(); ++i) {
        const AudioApp& app = selected[i];
        ObsHost::AudioSlotHealth slot_health;
        if (i < health.size()) slot_health = health[i];
        const bool is_game = audio_app_is_game(app);
        const std::string inactive_reason = manual_audio_app_inactive_reason(app, slot_health.exe);
        const bool inactive = !inactive_reason.empty();
        if (!inactive) {
          AudioHealthSlot fact;
          fact.game = is_game;
          fact.exe = !slot_health.exe.empty() ? slot_health.exe : app.exe;
          fact.connected = slot_health.connected;
          facts.slots.push_back(std::move(fact));
        }
        Json slot = Json::object();
        slot.set("game", Json(is_game));
        slot.set("covered", Json(slot_health.covered));
        slot.set("track", Json(kAudioAppFirstTrack + static_cast<int>(i)));
        slot.set("exe", Json(is_game ? slot_health.exe : app.exe));
        slot.set("title", Json(is_game ? std::string("Current game") : app.title));
        slot.set("volume", Json(audio_app_volume(app.volume)));
        slot.set("muted", Json(app.muted));
        slot.set("inactive", Json(inactive));
        slot.set("inactive_reason", Json(inactive_reason));
        std::string state;
        if (inactive) state = "inactive";
        else if (!recorded) state = "off";
        else if (slot_health.covered) state = "covered";
        else if (slot_health.failed) state = "failed";
        else if (slot_health.connected) state = "connected";
        else state = "waiting";
        if (state == "connected") ++connected;
        slot.set("state", Json(state));
        slot.set("allocated", Json(!inactive && slot_health.allocated));
        slots.push(slot);
      }
      if (auto_mode) {
        facts = auto_health_facts(auto_view, capturing);
        connected = 0;
        for (const AutoAudioLane& lane : auto_view.lanes) {
          if (lane.state == "connected") ++connected;
        }
      }
    }
    const AudioProblem problem = audio_health_problem(facts);
    const std::string problem_key = audio_health_key(facts, problem);
    uint32_t problem_ms = 0;
    if (problem != AudioProblem::none && problem_key == audio_notice_.key && audio_poll_ms_ != 0)
      problem_ms = audio_poll_ms_ - audio_notice_.first_seen_ms;
    // What the card would say, kept on the wire after it is gone: a game that is playing and not recorded is
    // a standing fact, not a toast. `problem_steady` hides the moment a game is still starting or a route is
    // still connecting, so the line under the slots never flashes.
    audio.set("problem", Json(std::string(audio_problem_name(problem))));
    audio.set("problem_ms", Json(static_cast<int>(problem_ms)));
    audio.set("problem_steady", Json(audio_problem_steady(problem, problem_ms)));
    audio.set("game_exe", Json(facts.captured_game_exe));
    audio.set("slots", slots);
    audio.set("slots_used", Json(static_cast<int>(selected.size())));
    audio.set("slot_limit", Json(kAudioAppMax));
    audio.set("legacy_over", Json(static_cast<int>(over_limit_audio_apps(config_).size())));
    audio.set("connected", Json(connected));
    audio.set("recorded", Json(recorded));
    json.set("audio", audio);
  }
  // The exclusion list (about 110 fixed names) is not here: it is read once by `game.exclusions` when the page that shows it
  // opens, instead of riding on a status that is built twice a second.
  // True while the pipeline is being torn down and rebuilt (a resolution, codec or encoder change).
  // The buffer is empty for that moment by construction, and the interface says so rather than
  // showing a ring that is about to be discarded.
  json.set("rebuilding", Json(host_.rebuilding()));
  // Whether this process is elevated, not whether the user asked to be: the setting says what will
  // happen at the next launch, and this says what is true now. An anti-cheat title or a game the
  // installer started elevated will only capture if this is true.
  json.set("is_elevated", Json(process_is_elevated()));
  json.set("log_detail_seconds", Json(Log::instance().detail_seconds_left()));
  return json;
}

Json Protocol::apply_patch(const Json& patch, std::string& error) {
  if (!validate_audio_sources_patch(config_, patch, error)) return Json::object();
  const Config before = config_;
  const std::string range_error = dynamic_range_patch_error(patch);
  if (!range_error.empty()) {
    error = range_error;
    return Json::object();
  }
  config_from_json(patch, config_);
  // Partial patches that do not touch the quality choice must not turn a Custom preset back into its quality level.
  if (!patch.has("video_preset") && !patch.has("quality") && !patch.has("quality_tier") && !patch.has("peak_mode"))
    config_.video_preset = before.video_preset;
  if (patch.has("audio")) config_apply_audio(patch["audio"], config_);
  if (patch.has("audio_app_prefs") || (patch.has("audio") && patch["audio"].has("audio_app_prefs"))) {
    const std::string place_error = group_place_error(config_.audio_app_prefs);
    if (!place_error.empty()) {
      config_ = before;
      error = place_error;
      return Json::object();
    }
  }
  // Four selected slots, enforced here and not only by the page: a client cannot hand the engine a fifth
  // route. A file that already holds more than four (written when eight were allowed) may still be edited
  // or shrunk: only a selection larger than what is stored is refused.
  if (patch.has("audio_apps") || patch.has("apps") ||
      (patch.has("audio") && patch["audio"].has("apps"))) {
    const std::vector<AudioApp> patched = normalize_audio_apps(config_.audio_apps);
    const std::vector<AudioApp> stored = normalize_audio_apps(before.audio_apps);
    if (patched.size() > static_cast<size_t>(kAudioAppMax) && patched.size() > stored.size()) {
      config_ = before;
      error = BX_ROUTE_LIMIT " apps at most can be recorded. Remove one first.";
      return Json::object();
    }
    const std::string blocked_error = newly_added_blocked_audio_app_error(before.audio_apps, config_.audio_apps);
    if (!blocked_error.empty()) {
      config_ = before;
      error = blocked_error;
      return Json::object();
    }
  }
  if (const std::string long_path = long_folder_refusal(before, config_); !long_path.empty()) {
    config_ = before;
    error = long_path;
    return Json::object();
  }
  apply_path_defaults(config_, data_root_);
  // The monitor is saved by its Windows device name, because the index in EnumDisplayMonitors order
  // moves when a display is unplugged, replugged or rearranged: a stale index can point at another
  // screen without anyone noticing. The name is what the capture source matches on; the index is kept
  // for older clients and for configs that never saved a name.
  const std::vector<DisplayInfo> displays = host_.displays();
  // A picker sends the card's index and device together. Between drawing the cards and the click the
  // desktop can change, and that pair then names a display nobody chose: refuse it, so the client
  // redraws, instead of capturing another monitor.
  if (patch.has("display_id") && patch.has("display_name") && !config_.display_name.empty() &&
      !display_selection_current(displays, config_.display_id, config_.display_name)) {
    config_ = before;
    error = "The display list changed. Choose the display again.";
    return Json::object();
  }
  // An index-only client means "the display at this position now", even when the number is the one
  // already stored: an explicit index must not be overruled by an older saved name.
  if (patch.has("display_id") && !patch.has("display_name")) config_.display_name.clear();
  if (config_.capture_mode == "display") {
    config_.display_name = resolved_display_name(displays, config_.display_id, config_.display_name);
  }
  // A custom rate was chosen for the picture it gave in the codec in use. Moving from H.264 to AV1 at
  // the same 60 Mbps would spend twice what AV1 needs for that picture, so the rate is carried across
  // by the codecs' bits per pixel. A preset needs nothing: its rate follows the codec by itself.
  if (before.codec != config_.codec && config_.peak_mode == "fixed" && config_.custom_kbps > 0 &&
      !patch.has("custom_kbps")) {
    const int carried = rescale_for_codec(config_.custom_kbps, before.codec, config_.codec);
    BX_LOG_INFO("codec changed %s -> %s: the custom rate goes from %d to %d kbps", before.codec.c_str(),
                config_.codec.c_str(), config_.custom_kbps, carried);
    config_.custom_kbps = carried;
  }
  // A codec the person picks is theirs: the start-up move off an auto-picked AV1 must never apply to it.
  if (before.codec != config_.codec) config_.codec_h264_default_migrated = true;
  // Capture target changes are deliberately absent: the host swaps the source under a running ring
  // (ObsHost::apply), and asking for an output restart here is what used to empty the buffer on every
  // capture switch, game detection included.
  // What the encoder controller settled on belongs to the settings that made the encoder slow: the rebuild a change of them causes starts it
  // again from what was chosen (ObsHost::controller_prepare, memory keyed by the GPU and the settings). One table also decides whether the
  // pipeline is rebuilt; the field lists used to be written twice and drifted.
  const unsigned changed = config_change_bits(before, config_);
  const bool restart = (changed & kConfigRebuilds) != 0;
  const std::string guard_error =
      capture_patch_guard_error(restart, before.performance_when != config_.performance_when,
                                host_.recording_busy());
  if (!guard_error.empty()) {
    config_ = before;
    error = guard_error;
    return Json::object();
  }
  if (!host_.apply(config_, restart, error)) {
    // A refused patch changed nothing: the values it wrote are not in force, and leaving them in the
    // config would show a setting the engine never took (and write it out with the next successful patch).
    config_ = before;
    return Json::object();
  }
  if (patch.has("display_method") && before.display_method != config_.display_method) host_.retry_display_device();
  // A config patch or reset can change several bindings at once. Apply only the accepted final set.
  if (before.language != config_.language) BX_LOG_INFO("interface language: %s (setting %s)", l10n::use(config_.language).c_str(), config_.language.c_str());
  if (hotkeys_changed(before, config_)) apply_hotkeys();
  // "Start from full speed again" (the Video page's button sends encoder_speed_step: 0, a trigger that is never stored): the level the controller
  // settled at is forgotten, for this GPU and these settings, and the encoder goes back to the person's own. Done after apply, so a patch the
  // running recording refused leaves the memory alone.
  if (patch.has("encoder_speed_step")) {
    host_.clear_encoder_ladder();
    host_.controller_reset();
    config_.encoder_speed_step = 0;
  }
  follow_library_paths(before);
  if (links_ && (before.share_link_page != config_.share_link_page || before.share_sender_name != config_.share_sender_name ||
                 before.share_upload_kbps != config_.share_upload_kbps)) {
    links_->configure(config_.share_link_page, config_.share_sender_name, config_.share_upload_kbps);
  }
  if (before.launch_on_startup != config_.launch_on_startup &&
      !set_launch_on_startup(config_.launch_on_startup, fs::launch_path())) {
    BX_LOG_WARN("the start-with-Windows entry could not be changed");
  }
  // The change is in force whether or not the file took it: the reply says what is in force, the card and the retry
  // say the rest (persist).
  if (!persist(error)) {
    BX_LOG_WARN("settings could not be written: %s", error.c_str());
    error.clear();
  }
  // Every configuration change comes through here, whoever asked for it: the panel, a hotkey, a
  // profile switch, another client on the pipe. The interface is told, because a settings page that
  // shows the old values after a profile switch is how "changing the preset does nothing" happens.
  if (broadcaster) broadcaster(make_event("config.changed", Json::object()));
  return config_json();
}

void Protocol::check_capture_target() {
  // A pinned window stays selected through a close and reopen. WGC reacquires it on the same source.
  // An unnamed "any fullscreen game" has no window to check here.
  if (config_.capture_mode != "game" || config_.game_title.empty()) return;
  // Games only never puts the desktop under the ring: a game that closed leaves its capture as it is (a black frame at
  // worst) and the policy pauses the buffer a few seconds later, which is when the target goes back to the display.
  if (config_.game_only && config_.auto_game_capture && config_.capture_mode == "game") return;
  if (capture_target_alive(config_.game_title, true)) return;
  // The same fallback the launch path uses (validate_capture_target): the dead id is kept, so the
  // user can see what it was, and the capture goes back to the display so the buffer keeps working.
  Json patch = Json::object();
  patch.set("capture_mode", Json("display"));
  std::string error;
  apply_patch(patch, error);
  if (!error.empty()) {
    BX_LOG_WARN("the capture target closed and the fallback failed: %s", error.c_str());
    return;
  }
  BX_LOG_INFO("the capture target closed: capturing the display instead");
  if (notifier) {
    notifier("The game closed", "Capturing the display until you pick another");
  }
}

void Protocol::poll_folder_subject(uint32_t now_ms) {
  // Only a display capture is named after what is on screen: a game or a window capture has its own name.
  if (host_.capture_mode_now() != "display") {
    if (!host_.folder_subject().empty()) host_.set_folder_subject(std::string());
    folder_subject_ = FolderSubject{};
    return;
  }
  if (!host_.capture_wanted()) return;  // nothing is saved while nothing captures
  std::string game_now;
  ForegroundWindow front;
  // The rule a screenshot is filed by: a fullscreen program that is not on the "not a game" list. Naming a folder never turns
  // game capture on, so "Display" keeps meaning the whole display.
  if (foreground_window(front)) game_now = screenshot_game_title(front.exe, front.title, front.fullscreen, config_.game_exclusions);
  if (game_now.empty() && game_capture_.capturing && active_game_alive(now_ms)) {
    game_now = game_capture_.active_title.empty() ? game_capture_.active_exe : game_capture_.active_title;
  }
  // The buffer holds `buffer_seconds`, so a game left that long ago is no longer in the clip.
  const unsigned span_ms = static_cast<unsigned>(std::clamp(config_.buffer_seconds, 30, 300)) * 1000u;
  const std::string subject = folder_subject_update(folder_subject_, game_now, now_ms, span_ms);
  if (subject != host_.folder_subject()) {
    host_.set_folder_subject(subject);
    BX_LOG_NOTE("saves from the display are filed under %s", subject.empty() ? kDisplayFolder : media_folder_name(subject).c_str());
  }
}

void Protocol::poll_game(uint32_t now_ms) {
  // The target we were told to capture: the game closed, the app quit. The engine has to know, or it
  // keeps claiming to record a window that is not there any more.
  if (now_ms - last_target_check_ >= 2000) {
    last_target_check_ = now_ms;
    check_capture_target();
  }
  poll_folder_subject(now_ms);
  poll_anticheat(now_ms);
  // Detection switched off while a game was being captured: hand capture back to what it was.
  if (!config_.auto_game_capture && game_capture_.capturing) {
    // Timeline still needs the same running game after automatic capture is switched off, including
    // when the game is behind another window and would not be rediscovered as the foreground.
    if (config_.timeline_minutes > 0 && host_.buffer_wanted()) {
      timeline_game_ = game_capture_;
      timeline_game_hwnd_ = active_game_hwnd_;
      timeline_alive_cached_ = true;
      timeline_alive_checked_ms_ = now_ms;
    }
    game_capture_ = GameCaptureState{};
    if (config_.capture_mode == "game") {
      Json patch = Json::object();
      const std::string mode = before_capture_mode_.empty() || before_capture_mode_ == "game" ? "display" : before_capture_mode_;
      patch.set("capture_mode", Json(mode));
      std::string error;
      apply_patch(patch, error);
      if (!error.empty()) BX_LOG_WARN("capture not restored after detection was turned off: %s", error.c_str());
    }
    // Detection went away while a listed game was captured: release the game layer before the early return.
    update_performance_for_game();
  }
  if (!config_.auto_game_capture) return;
  // Game capture looks at the foreground every tick: a game is on the buffer half a second after it fills
  // the screen, not after two polls five seconds apart.
  poll_game_capture(now_ms);
  // The hook missed: say so once, with the anti-cheat hint beside the game. The card in Settings > Capture carries the
  // "never inject" action; a notification is only the pointer to it, never a claim about what the anti-cheat did.
  if (host_.game_hook_fallback() && !hook_miss_exe_.empty() && !hook_miss_notified_) {
    hook_miss_notified_ = true;
    if (notifier && !hook_miss_anticheat_.empty()) {
      notifier("Game hook missed: " + hook_miss_anticheat_,
               hook_miss_exe_ + " is capturing through its window. Open Settings > Capture to never inject it.");
    }
  }
  update_performance_for_game();
}

// The Timeline state's tick: game presence is independent of the selected capture source.
void Protocol::poll_timeline(uint32_t now_ms) {
  TimelineFacts facts;
  facts.enabled = config_.timeline_minutes > 0;
  if (facts.enabled) {
    facts.buffer_on = host_.buffer_wanted();
    if (facts.buffer_on && config_.auto_game_capture) {
      facts.game_running = game_capture_.capturing && active_game_alive(now_ms);
      if (facts.game_running) {
        facts.game_exe = game_capture_.active_exe;
        timeline_game_ = game_capture_;
        timeline_game_hwnd_ = active_game_hwnd_;
        timeline_alive_cached_ = true;
        timeline_alive_checked_ms_ = now_ms;
      } else if (timeline_game_.capturing) {
        if (!window_still_exists(timeline_game_hwnd_) &&
            (timeline_alive_checked_ms_ == 0 || now_ms - timeline_alive_checked_ms_ >= 1000)) {
          timeline_alive_checked_ms_ = now_ms;
          timeline_alive_cached_ = game_window_alive(timeline_game_.active_exe);
        }
        facts.game_running = window_still_exists(timeline_game_hwnd_) || timeline_alive_cached_;
        if (facts.game_running) facts.game_exe = timeline_game_.active_exe;
        else timeline_game_ = GameCaptureState{};
      }
    } else if (facts.buffer_on) {
      // The capture detector normally runs only with auto capture enabled. Observe with its same
      // settle and exclusion rules here, but do not apply its enter/leave capture decisions.
      ForegroundWindow sample;
      const bool have = foreground_window(sample);
      if (have) foreground_ = sample;
      if (timeline_game_.capturing && !window_still_exists(timeline_game_hwnd_) &&
          (timeline_alive_checked_ms_ == 0 || now_ms - timeline_alive_checked_ms_ >= 1000)) {
        timeline_alive_checked_ms_ = now_ms;
        timeline_alive_cached_ = game_fullscreen_alive(timeline_game_.active_exe);
      }
      const bool alive = !timeline_game_.capturing || window_still_exists(timeline_game_hwnd_) || timeline_alive_cached_;
      const bool excluded = !have || game_process_excluded(sample.exe, config_.game_exclusions);
      const GameCaptureDecision decision = game_capture_observe(timeline_game_, now_ms,
          have ? sample.exe : std::string(), have ? sample.title : std::string(),
          have && sample.fullscreen, excluded, alive);
      if (decision == GameCaptureDecision::enter) {
        timeline_game_hwnd_ = sample.hwnd;
        timeline_alive_cached_ = true;
        timeline_alive_checked_ms_ = now_ms;
      } else if (decision == GameCaptureDecision::leave) {
        timeline_game_hwnd_ = 0;
        timeline_alive_cached_ = false;
      }
      // The buffer can start while an already-running game is behind another window. Use the same
      // fullscreen list as automatic capture, at a bounded rate, without changing the capture target.
      if (!timeline_game_.capturing && timeline_game_.candidate_exe.empty() &&
          (timeline_scan_ms_ == 0 || now_ms - timeline_scan_ms_ >= 5000)) {
        timeline_scan_ms_ = now_ms;
        for (const WindowInfo& window : enumerate_game_windows()) {
          if (game_process_excluded(window.exe, config_.game_exclusions)) continue;
          timeline_game_.capturing = true;
          timeline_game_.active_exe = window.exe;
          timeline_game_.active_title = window.label;
          // Followed by its window: the program having some other window (a launcher, a tray icon) is not the game running.
          timeline_game_hwnd_ = window.hwnd;
          timeline_alive_cached_ = true;
          timeline_alive_checked_ms_ = now_ms;
          break;
        }
      }
      // "Not a game" in Settings: what was adopted is let go at once.
      if (timeline_game_.capturing && game_process_excluded(timeline_game_.active_exe, config_.game_exclusions)) {
        timeline_game_ = GameCaptureState{};
        timeline_game_hwnd_ = 0;
        timeline_alive_cached_ = false;
      }
      facts.game_running = timeline_game_.capturing;
      if (facts.game_running) facts.game_exe = timeline_game_.active_exe;
      // A manually chosen game need not be fullscreen. Its window must still exist; a stale configured
      // target alone is not evidence that a game is running.
      std::string pinned;
      if (config_.capture_mode == "game") {
        const size_t colon = config_.game_title.find_last_of(':');
        if (colon != std::string::npos) pinned = decode_window_part(config_.game_title.substr(colon + 1));
      }
      if (pinned != timeline_pinned_exe_ || timeline_pinned_checked_ms_ == 0 || now_ms - timeline_pinned_checked_ms_ >= 1000) {
        timeline_pinned_exe_ = pinned;
        timeline_pinned_checked_ms_ = now_ms;
        timeline_pinned_alive_ = !pinned.empty() && !game_process_excluded(pinned, config_.game_exclusions) && game_window_alive(pinned);
      }
      if (!facts.game_running && timeline_pinned_alive_) {
        facts.game_running = true;
        facts.game_exe = pinned;
      }
      if (config_.capture_mode == "game" && facts.game_running) {
        const bool in_front = (have && normalized_exe_name(sample.exe) == normalized_exe_name(facts.game_exe)) ||
                              timeline_preview_is_foreground();
        if (follow_display_ == in_front) {
          std::string follow_error;
          if (host_.set_capture_follow(!in_front, true, follow_error)) follow_display_ = !in_front;
          else BX_LOG_WARN("capture could not follow focus: %s", follow_error.c_str());
        }
      } else if (follow_display_) {
        restore_follow_capture("no game is running", true);
      }
    }
    if (facts.buffer_on) {
      const std::string windowed = poll_windowed_game(now_ms, facts.game_running);
      if (!windowed.empty()) {
        facts.game_running = true;
        facts.game_exe = windowed;
      }
    }
    // Existing writer probes use a synthetic desktop or test window rather than a game.
    static const int test_timeline_game = [] {
      const char* value = std::getenv("BUFFRX_TEST_TIMELINE_GAME");
      if (value && std::string(value) == "1") return 1;
      if (value && std::string(value) == "0") return 0;
      return value && *value ? 2 : -1;  // the name of the game's program
    }();
    if (facts.buffer_on && test_timeline_game >= 0) facts.game_running = test_timeline_game != 0;
    if (facts.buffer_on && test_timeline_game == 0) facts.game_exe.clear();
    if (facts.game_running && test_timeline_game == 2) facts.game_exe = std::getenv("BUFFRX_TEST_TIMELINE_GAME");
    // A bounded simulated game lets a probe exercise the game-exit save without closing a real game.
    static const uint32_t test_game_ms = [] {
      const char* value = std::getenv("BUFFRX_TEST_TIMELINE_GAME_MS");
      return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
    }();
    static const uint32_t test_game_start = now_ms;
    if (facts.buffer_on && test_game_ms) facts.game_running = now_ms - test_game_start < test_game_ms;
    // Everywhere: the desktop is footage when no game runs. Only desktop footage can be idle: a controller is not input to
    // Windows, so a game being played with a pad must never be paused for it.
    facts.everywhere = config_.timeline_everywhere;
    if (facts.everywhere && !facts.game_running && config_.timeline_idle_minutes > 0) {
      uint32_t last_input = 0;
      if (last_input_tick(last_input)) facts.idle = timeline_idle_due(last_input, now_ms, config_.timeline_idle_minutes);
    }
    // The shared-encoder manual output runs beside Timeline. Only the separate-encoder fallback owns this slot.
    facts.manual_owns_output = host_.recording_blocks_timeline();
    facts.rebuilding = host_.rebuilding();
    // The disk guard is sampled once a minute: below the floor the writer stops, and it starts again
    // only a gigabyte above it, so a disk sitting on the line does not flap.
    if (low_disk_checked_ms_ == 0 || now_ms - low_disk_checked_ms_ >= 60000) {
      low_disk_checked_ms_ = now_ms;
      const std::string directory = recordings_base_dir(config_);
      const int64_t free_bytes = volume_free_bytes(directory);
      std::string reason;
      if (!recording_space_ok(directory, free_bytes, config_.min_free_gb, reason)) {
        if (!low_disk_) BX_LOG_WARN("timeline paused: %s", reason.c_str());
        low_disk_ = true;
      } else if (free_bytes > 0) {
        const int64_t resume_at =
            static_cast<int64_t>(std::max(0, config_.min_free_gb)) * 1024 * 1024 * 1024 + (1024LL * 1024 * 1024);
        if (free_bytes >= resume_at) {
          if (low_disk_) BX_LOG_INFO("timeline resumed: %.1f GB free", free_bytes / 1073741824.0);
          low_disk_ = false;
        }
      }
    }
    facts.low_disk = low_disk_;
    // Test knob (N1): BUFFRX_TEST_TIMELINE_PAUSE_MS drops the writer and brings it back on a timer, so a probe can
    // count what one pause/resume costs in handles. Read once; a test only, never a setting.
    static const int64_t test_pause_ms = [] {
      const char* text = std::getenv("BUFFRX_TEST_TIMELINE_PAUSE_MS");
      return text ? std::atoll(text) : int64_t{0};
    }();
    if (timeline_test_pause_due(now_ms, test_pause_ms)) facts.rebuilding = true;
    // Retention sweeps once a minute, whatever the session state: a Timeline left writing for hours still
    // lets its old footage go. The pins a save or a preview holds are handed to the host with the sweep.
    const int64_t now_wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
    if (timeline_prune_due(timeline_prune_last_ms_, now_wall_ms)) {
      timeline_prune_last_ms_ = now_wall_ms;
      host_.prune_timeline_now(now_wall_ms);
    }
  } else {
    // Timeline off: footage it left behind expires on the keep-hours clock, at start and then hourly, not only
    // at the next recording boundary (which may never come).
    const int64_t now_wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
    if (timeline_prune_last_ms_ == 0 || now_wall_ms - timeline_prune_last_ms_ >= 3600000 || now_wall_ms < timeline_prune_last_ms_) {
      timeline_prune_last_ms_ = now_wall_ms;
      host_.prune_idle_now();
    }
  }
  if (!facts.enabled || !facts.buffer_on) {
    timeline_game_ = GameCaptureState{};
    timeline_game_hwnd_ = 0;
    timeline_alive_cached_ = false;
    timeline_alive_checked_ms_ = 0;
    timeline_scan_ms_ = 0;
    timeline_pinned_exe_.clear();
    timeline_pinned_checked_ms_ = 0;
    timeline_pinned_alive_ = false;
    timeline_windowed_hwnd_ = 0;
    timeline_windowed_exe_.clear();
  }
  // The game the detectors call running, kept for the audio warning: the same fact Timeline's own gate uses, so a
  // game that is detected without being captured still counts, and nothing is sampled a second time for it.
  detected_game_exe_ = facts.enabled && facts.buffer_on && facts.game_running ? facts.game_exe : std::string();
  host_.poll_timeline(now_ms, facts);
  // `timeline.changed` marks a state change - waiting, writing, paused, off - never one event per chunk:
  // the preview polls `timeline.get` for new footage, which costs a bounded disk read and wakes nobody.
  const TimelineState state = host_.timeline_state();
  const bool enabled = config_.timeline_minutes > 0;
  if (state != last_timeline_state_ || enabled != last_timeline_enabled_) {
    last_timeline_state_ = state;
    last_timeline_enabled_ = enabled;
    if (broadcaster) broadcaster(make_event("timeline.changed", timeline_status_json()));
  }
}

TimelineState Protocol::timeline_state() const { return host_.timeline_state(); }

void Protocol::poll_auto_audio(uint32_t now_ms) {
  const bool auto_configured = automatic_audio_configured(config_);
  const bool wanted =
      auto_configured && (host_.buffer_wanted() || host_.recording_busy() || host_.timeline_writer_active());
  if (!wanted || !auto_configured) {
    if (auto_watcher_.running()) auto_watcher_.stop();
    host_.stop_auto_audio();
    auto_generation_ = ~0ull;
    auto_apply_ms_ = 0;
    return;
  }
  if (!auto_watcher_.running()) {
    if (auto_apply_ms_ != 0 && now_ms - auto_apply_ms_ < 5000) return;
    auto_apply_ms_ = now_ms;
    if (!auto_watcher_.begin({})) {
      if (!auto_failed_reported_) {
        BX_LOG_WARN("the automatic audio watcher could not start: %s", auto_watcher_.error().c_str());
        auto_failed_reported_ = true;
      }
      return;
    }
  }
  if (!auto_watcher_.ready()) return;
  host_.note_audible_spans(auto_watcher_.take_audible_spans(uptime_ms()));
  auto_watcher_.set_metered(host_.metered_session_keys());
  const uint64_t generation = auto_watcher_.generation();
  if (generation == auto_generation_ && now_ms - auto_apply_ms_ < 2000) return;
  auto_generation_ = generation;
  auto_apply_ms_ = now_ms;
  // The watcher and the journal run on GetTickCount64: a 32-bit tick here would place every session and
  // span on a clock that wrapped after 49 days and no longer matched the entries it is compared with.
  const uint64_t now64 = uptime_ms();
  // Group mode keeps every session that has not expired, so a program's first sound after a pause is not lost.
  const uint32_t grace = mixer_group_audio(config_) ? 0xFFFFFFFFu : 1500u;
  const std::vector<WatchedSession> watched = auto_watcher_.sessions(now64, grace);
  std::vector<AutoAudioSession> sessions;
  sessions.reserve(watched.size());
  for (const WatchedSession& one : watched) {
    AutoAudioSession session;
    session.key = one.key;
    session.pid = one.pid;
    session.exe = one.exe;
    session.active = one.active;
    session.system_sounds = one.system_sounds;
    session.changed_ms = one.changed_ms;
    session.endpoint_id = one.endpoint_id;
    sessions.push_back(std::move(session));
  }
  const std::string captured_game =
      game_capture_.capturing ? game_capture_.active_exe : detected_game_exe_;
  host_.set_auto_audio_sessions(sessions, now64, captured_game);
}

void Protocol::poll_audio(uint32_t now_ms) {
  // The automatic lanes follow Windows' session events, not a meter. This runs first so the game target
  // this function resolves is the same one the lanes give priority to.
  poll_auto_audio(now_ms);
  // What the Current game slot follows: the game BuffrX is actually capturing, never a fullscreen
  // candidate or the detector's list. A display capture with no game behind it, a window capture or a
  // pinned target that is no longer running leaves the slot waiting - it is never handed the desktop or
  // an unrelated program.
  GameAudioTarget target;
  if (config_.capture_mode == "game") {
    std::string exe, title;
    if (game_capture_.capturing) {
      if (active_game_alive(now_ms)) {
        exe = game_capture_.active_exe;
        title = game_capture_.active_title;
      }
    } else {
      // A game chosen by hand (or one whose detection is off): its executable is the last part of the
      // saved "title:class:exe" id, and its window must still exist. A stale saved target is not evidence.
      const size_t colon = config_.game_title.find_last_of(':');
      if (colon != std::string::npos) exe = decode_window_part(config_.game_title.substr(colon + 1));
      if (!exe.empty()) {
        if (game_audio_checked_ms_ == 0 || now_ms - game_audio_checked_ms_ >= 1000) {
          game_audio_checked_ms_ = now_ms;
          game_audio_alive_ = window_still_exists(active_game_hwnd_) || game_window_alive(exe);
        }
        if (!game_audio_alive_) exe.clear();
      }
    }
    // win-wasapi resolves a process capture from a window id: without the class in it, no window is ever
    // found. An id that is not addressable leaves the slot waiting instead of binding another window.
    if (!exe.empty() && config_.game_title.find(':') != std::string::npos) {
      target.active = true;
      target.exe = exe;
      target.window = config_.game_title;
      target.title = title;
    }
  }
  host_.set_game_audio_target(target);

  // The game whose picture the recording covers, which is the only game a card may name. The routing target above
  // is not it: it exists only while game capture is the mode, and the gap this closes is the display capture that
  // is missing the sound of the game it shows. The detectors' own state is the evidence (detected_game_exe_ is the
  // tick's Timeline gate; game_capture_ is the automatic detector, which keeps its game while the user pins the
  // display or a window), and a window capture covers a game only when that window is the game's program.
  AudioCoverage coverage;
  coverage.capture_mode = host_.capture_mode_now();
  coverage.captured_game_exe = target.active ? target.exe : std::string();
  std::string detected = detected_game_exe_;
  if (detected.empty() && game_capture_.capturing) detected = game_capture_.active_exe;
  coverage.detected_game_exe = detected;
  if (config_.capture_mode == "window") {
    // A saved window target is win-capture's "title:class:exe" id; its program is the part after the last colon.
    const size_t colon = config_.window_id.find_last_of(':');
    if (colon != std::string::npos) coverage.window_exe = decode_window_part(config_.window_id.substr(colon + 1));
  }
  const std::string game_exe = audio_warning_game(coverage);

  // One card per unresolved problem, and the page keeps saying it after the card is gone. A slot waiting
  // for a program that is simply closed is quiet: it is not a failure.
  AudioHealthFacts facts;
  const bool universal = config_.mixer_enabled;
  const bool capturing = host_.buffer_wanted() || host_.recording_busy() || host_.timeline_writer_active();
  if (universal) {
    facts = mixer_health_facts(config_, host_.mixer_source_states(), host_.auto_audio_view().lanes, capturing);
    facts.captured_game_exe = game_exe;
  } else {
    facts.apps_mode = config_.audio_capture_mode == "apps" && !host_.performance_active();
    facts.capture_active = capturing;
    facts.captured_game_exe = game_exe;
    const std::vector<ObsHost::AudioSlotHealth> health = host_.audio_slot_health();
    const std::vector<AudioApp> selected = effective_audio_apps(config_);
    for (size_t i = 0; i < selected.size(); ++i) {
      const std::string resolved_exe = i < health.size() && !health[i].exe.empty() ? health[i].exe : selected[i].exe;
      if (manual_audio_app_inactive(selected[i], i < health.size() ? health[i].exe : std::string())) continue;
      AudioHealthSlot slot;
      slot.game = audio_app_is_game(selected[i]);
      slot.exe = resolved_exe;
      slot.connected = i < health.size() && health[i].connected;
      facts.slots.push_back(std::move(slot));
    }
    if (config_.audio_capture_mode == "auto") {
      // Automatic capture is judged by the lanes that are actually on. An empty desktop is quiet, not a
      // missing game: no card says the game is unrecorded because no manual selection exists.
      facts = auto_health_facts(host_.auto_audio_view(), facts.capture_active);
    }
  }
  const bool auto_mode = automatic_audio_configured(config_);
  const AudioProblem problem = audio_health_problem(facts);
  const std::string key = audio_health_key(facts, problem);
  // The policy's own result and the game it judged ride on status.audio, so the page can keep saying what the
  // one card said after the card is gone (and while notices are off). No second window or meter read: the
  // identity is the coverage resolved just above.
  audio_warning_game_ = game_exe;
  audio_poll_ms_ = now_ms;
  const bool due = audio_notice_due(audio_notice_, problem, key, now_ms);
  if (!due || !notifier) return;
  const std::string game = game_exe.empty() ? std::string() : media_folder_name(game_exe);
  switch (problem) {
    case AudioProblem::game_missing:
      notifier("GAME AUDIO IS NOT RECORDED",
               game + " is playing, but Selected apps records only the apps you chose. Add it in Settings > Audio.");
      break;
    case AudioProblem::game_waiting:
      notifier("GAME AUDIO IS NOT CONNECTED",
               game + " is selected for audio, but its capture has not connected. Its track stays empty until it does.");
      break;
    case AudioProblem::all_unavailable:
      notifier("APP AUDIO IS NOT CONNECTED",
               auto_mode ? "None of the apps making sound has connected for automatic capture. Their tracks stay "
                           "empty; the picture still records."
                         : "None of the selected apps has connected for audio capture. Their tracks stay empty; the picture still records.");
      break;
    case AudioProblem::none:
      break;
  }
}

// The preview's process id is 0 until Task 10 launches it, so nothing is exempt yet. Compared by process,
// not by window title: a title is the game's or the preview's to change.
bool Protocol::timeline_preview_is_foreground() const {
  if (timeline_preview_pid_ == 0 || foreground_.hwnd == 0) return false;
  return window_pid(foreground_.hwnd) == timeline_preview_pid_;
}

namespace {

// Names of clips being saved right now. reserve_output_path only sees files on disk, and a save's clip appears
// there at its very end, so two saves running together would pick one final name and the second would find it
// taken: the claim keeps this process's own saves off each other's names.
std::mutex g_save_names_mutex;
std::set<std::string> g_save_names;

struct SaveNameClaim {
  std::vector<std::string> paths;
  ~SaveNameClaim() {
    if (paths.empty()) return;
    std::lock_guard<std::mutex> lock(g_save_names_mutex);
    for (const std::string& path : paths) g_save_names.erase(path);
  }
};

// The first name free on disk that no save in flight holds. The claim ends with the save. A save that has to
// retry after a name was taken in the meantime claims again, and every name it ever held is released together.
// Empty when no name could be held: a save that ran out of names has no name to publish under, and it must not
// hand one back that another save in this process owns.
std::string claim_save_path(const std::string& directory, const std::string& stem, const std::string& extension,
                            SaveNameClaim& claim) {
  std::lock_guard<std::mutex> lock(g_save_names_mutex);
  return bx::claim_save_name(
      stem, [&](const std::string& name) { return reserve_output_path(directory, name, extension); },
      [&](const std::string& path) {
        // Only a name this save really inserted is its own to release: the old loop returned the last refused name
        // once it ran out of attempts, and this claim's destructor then erased another save's hold on it.
        if (!g_save_names.insert(path).second) return false;
        claim.paths.push_back(path);
        return true;
      });
}

// The number in a staging name: this process, plus a counter so two saves of this process staging one after
// another never ask for one name. The name itself is still reserved on disk (reserve_output_path below).
std::atomic<unsigned long long> g_staging_seq{0};

// A file created by this save or by nobody: "x" fails when anything holds the name, so the
// creation itself is the claim. Asking reserve_output_path whether a name exists is not one - another writer could
// create it before the join truncated it - and a cleanup that only knew a path could then delete that writer's file.
bool create_new_file(const std::string& path) {
  FILE* file = std::fopen(path.c_str(), "wbx");
  if (!file) return false;
  std::fclose(file);
  return true;
}

// The folder a Timeline save is filed in: the game that named the session (its first game marker), else Desktop, as a replay of a
// display capture is. It used to land in the root of the clips folder, loose among the folders.
std::string timeline_save_folder(const SessionEntry& entry) {
  for (const SessionMarker& marker : entry.markers) {
    if (marker.kind != "game" || marker.label.empty()) continue;
    const std::string name = program_folder_name(marker.label);
    if (!name.empty()) return name;
  }
  return kDisplayFolder;
}

// The files one staged copy owns: the copy itself, then - for a copy a join child writes - its two sidecars, named by
// media.h so the child and this save cannot disagree about them. The library drops every name holding ".part", so a
// staged copy and its sidecars are never listed.
std::vector<std::string> staging_file_set(const std::string& copy, bool join_sidecars) {
  std::vector<std::string> files{copy};
  if (join_sidecars) {
    files.push_back(media_join_result_path(copy));
    files.push_back(media_join_spec_path(copy));
  }
  return files;
}

// A staging name this save owns before a child writes it and its cleanup deletes it. Empty when no candidate could be
// claimed: the caller then writes nothing, instead of writing over or deleting a file another writer made.
std::string reserve_staging_path(const std::string& directory, const std::string& stem, const std::string& extension,
                                 bool join_sidecars) {
  return bx::claim_staging_path(
      [&] {
        const std::string copy =
            reserve_output_path(directory, save_staging_stem(stem, process_id(), ++g_staging_seq), extension);
        return staging_file_set(copy, join_sidecars);
      },
      create_new_file, [](const std::string& path) { fs::remove_file(path); });
}

// The labels a join wrote beside this save's staged copy follow it to the name the library lists. The
// sidecar is bound to the copy's bytes, which the rename keeps; it is bound again at its new name so the
// file it describes and the file beside it cannot disagree. A file this product did not write already at
// the published name stays - the video name was free, so it is not this save's to replace - and the staged
// sidecar goes with the staging name.
void move_staged_audio_layout(const std::string& staged, const std::string& published) {
  const std::string from = staged + kAudioLayoutSuffix;
  if (!fs::exists(from) || !audio_sidecar_is_ours(staged)) return;
  const std::string to = published + kAudioLayoutSuffix;
  if (fs::move_file(from, to, fs::Move::keep)) {
    bind_audio_layout(published);
    return;
  }
  BX_LOG_WARN("the audio track labels for %s did not follow it; a file is already at %s", published.c_str(), to.c_str());
  remove_audio_layout(staged);
}

}  // namespace

// A range of the Timeline becomes a clip in the library. The newest footage is not readable while its
// segment is open, so a live range that reaches past the published edge asks the host to close the segment
// now and waits for the index to publish it - with a deadline, and then an honest refusal. The range is
// never quietly shortened, and every source chunk is held for as long as the copy reads it (a read guard,
// not just a lease), so a retention sweep or an erase cannot take a file out from under the decoder.
bool Protocol::timeline_save(const Json& args, Json& out, std::string& error) {
  const std::string asked = args.has("session") ? args["session"].as_string() : "";
  const int64_t start_ms = args["start_ms"].as_int(-1);
  const int64_t end_ms = args["end_ms"].as_int(-1);
  if (start_ms < 0 || end_ms <= start_ms) {
    error = "the range is empty";
    return false;
  }
  std::string session_id = asked;
  if (session_id.empty()) {
    std::string list_error;
    for (const SessionEntry& candidate : session_store_load(list_error)) {
      if (candidate.kind != "timeline") continue;
      session_id = candidate.id;
      break;
    }
  }
  if (session_id.empty()) {
    error = "there is no timeline footage to save";
    return false;
  }
  SessionEntry entry;
  // The number this save's lease is checked against, captured before the index is read: a removal that begins or ends
  // between the read and the lease refuses the lease, instead of leaving this save holding footage that is already gone
  // (timeline_retention.h). The wait for a live segment below reads the index again and takes a fresh number with it.
  uint64_t removal_seen = timeline_removal_seen(session_id);
  if (!load_timeline_entry(session_id, entry, error, "is saved this way")) return false;
  // The range arrives on the session's own clock, the numbers `timeline.get` reports; the index keeps
  // absolute tick times, which wrap every 49.7 days. The chunks are put on the session's clock instead
  // (timeline_on_session_clock), so no sum with a tick can pass 32 bits and every comparison is on one clock.
  // Where the playable footage ends: the newest published chunk whose writer has let go of its file and
  // whose file is still there. A chunk that was pruned, deleted or moved after it was indexed is not
  // footage - planning from it named a file the copy could not open halfway through the range - so it is
  // dropped here, once, and the edge and the plan both read what is left. `timeline_save_view` is the rule.
  SessionEntry usable;
  int64_t available_end = 0;
  const auto on_disk = [](const std::string& file) {
    return fs::exists(file);
  };
  const auto refresh = [&](const SessionEntry& session) {
    available_end = timeline_save_view(timeline_on_session_clock(session), usable, DirListing());
    if (usable.chunks.size() != session.chunks.size()) {
      BX_LOG_WARN("%d indexed chunk(s) of %s are no longer on disk and are not saved from",
                  static_cast<int>(session.chunks.size() - usable.chunks.size()), session.id.c_str());
    }
  };
  refresh(entry);
  const bool live = host_.timeline_writer_active() && host_.current_session_id() == entry.id;
  if (live && end_ms > available_end) {
    // A refused rotation (the output could not split) still gets the splitter's own cut, at most one segment away.
    const bool rotation_asked = host_.request_timeline_rotation();
    const uint32_t deadline = tick_ms() + (rotation_asked ? 10000u : 9000u);
    while (static_cast<int32_t>(tick_ms() - deadline) < 0) {
      sleep_ms(100);
      SessionEntry reloaded;
      std::string reload_error;
      const uint64_t read_at = timeline_removal_seen(session_id);
      if (!session_store_load_one(session_id, reloaded, reload_error)) break;
      removal_seen = read_at;
      entry = reloaded;
      refresh(entry);
      if (end_ms <= available_end) break;
      // The writer stopped (the game left, Timeline was turned off, the disk guard tripped): no segment
      // will close on its own, and the wait would only burn the deadline.
      if (!host_.timeline_writer_active()) break;
    }
  }
  const TimelineSavePlan plan = timeline_save_plan(usable, start_ms, end_ms, available_end, error);
  if (plan.files.empty()) {
    BX_LOG_INFO("timeline save of %s [%lld, %lld) refused: %s", session_id.c_str(),
                static_cast<long long>(start_ms), static_cast<long long>(end_ms), error.c_str());
    return false;
  }
  // The files this copy reads are held until it is done. The lease below proves the index this save planned from is
  // current, and the read guard (timeline_retention.h) is what protects the copy itself: the lease expires after
  // fifteen minutes, but the join may run for thirty (media.h), so a sweep or an erase could otherwise take a source
  // chunk out from under the decoder. The guard has no clock - it stands exactly as long as this save does, and every
  // way out of the function drops it (its destructor), so an erase is delayed, never blocked for good.
  const int64_t now_wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
  TimelinePin pin;
  pin.owner = kTimelineSaveOwner;
  pin.session_id = session_id;
  bool have_span = false;
  for (const SessionChunk& chunk : entry.chunks) {
    if (std::find(plan.files.begin(), plan.files.end(), chunk.file) == plan.files.end()) continue;
    if (!have_span) {
      pin.start_ms = chunk.wall_start_ms;
      pin.end_ms = chunk.wall_end_ms;
      have_span = true;
    } else {
      pin.start_ms = std::min(pin.start_ms, chunk.wall_start_ms);
      pin.end_ms = std::max(pin.end_ms, chunk.wall_end_ms);
    }
  }
  if (!have_span) {
    // An index too old to carry wall times: the session's own start is the wall clock the chunk offsets
    // are measured from.
    const int64_t base = entry.started_at * 1000;
    pin.start_ms = base + start_ms;
    pin.end_ms = base + end_ms;
  }
  pin.expires_ms = now_wall_ms + 15 * 60000;
  std::string lease_id;
  // Covers the whole session for the copy's real lifetime. Taken before the lease, under the one gate: a removal that
  // already owns any part of this session is refused here, and once it is in force no new removal can start, so the
  // lease below is decided against a session that cannot change under it.
  TimelineReadGuard read_guard;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    // The lease is granted in one step under the retention gate, checked against the number this save read its index
    // under: a sweep that reserved any of these files refuses it, so a save never reads footage that is going
    // (timeline_retention.h). Each save owns its lease, so two saves of one session cannot release each other's.
    read_guard = TimelineReadGuard::take(session_id);
    pin.owner = std::string(kTimelineSaveOwner) + " " + std::to_string(++timeline_lease_seq_);
    pin.id = "save " + session_id + " " + std::to_string(now_wall_ms) + " " + std::to_string(timeline_lease_seq_);
    lease_id = read_guard.active() ? host_.take_timeline_lease(pin, now_wall_ms, removal_seen) : std::string();
    if (lease_id.empty()) {
      error = "the timeline is removing that footage; try again in a moment";
      BX_LOG_WARN("timeline save of %s refused: %s", session_id.c_str(), error.c_str());
      return false;
    }
  }
  struct PinRelease {
    Protocol& protocol;
    std::string id;
    ~PinRelease() {
      std::lock_guard<std::mutex> lock(protocol.engine_mutex_);
      protocol.host_.release_timeline_lease(id, static_cast<int64_t>(std::time(nullptr)) * 1000);
    }
  } release{*this, lease_id};

  // The pin is in force: every file the plan copies is read once more here. A chunk that was pruned or
  // moved between the listing and this moment fails the save with its own name, before an output file
  // exists, so a bad save leaves nothing half-written in the library - and the pin keeps the sweep from
  // taking one during the copy.
  for (const std::string& file : plan.files) {
    if (on_disk(file)) continue;
    error = "a timeline chunk is no longer on disk: " + file;
    BX_LOG_WARN("timeline save of %s refused: %s", session_id.c_str(), error.c_str());
    return false;
  }

  std::string clips_dir, container;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    clips_dir = config_.clips_dir;
    container = config_.container;
  }
  const std::string stem = args.has("name") && !args["name"].as_string().empty()
                               ? args["name"].as_string()
                               : "BuffrX " + session_id.substr(session_id.find(' ') + 1);
  // The join writes beside the clip under a name the library never lists (`list_directory` drops any
  // name holding `.part`), and the clip takes its own name only once the whole file has verified: a
  // half-made copy is never visible, and a failed save never reaches the name the library would show.
  // The staging name keeps the container's extension, because the muxer is chosen from the path, and it is
  // this save's own, claimed by creating it: a part an earlier crash or another program left is neither
  // opened over nor deleted, and neither is the join's spec or result beside it.
  const std::string staged = reserve_staging_path(clips_dir, stem, "." + container, true);
  if (staged.empty()) {
    error = "the saved clip could not be staged beside the clips";
    BX_LOG_WARN("timeline save of %s failed: %s", session_id.c_str(), error.c_str());
    return false;
  }
  // A change of stream layout inside the range (the plan splits on a rebuild of the encoders, the copy checks the streams
  // themselves) keeps the part that holds the end of the range: stream-copied, nothing re-encoded. The copy runs in a
  // child process, so the engine's media lock is never taken here: listings and thumbnails answer while a save joins.
  MediaJoinRequest join;
  join.files = plan.files;
  join.output = staged;
  join.start_in_first_seconds = static_cast<double>(plan.start_in_first_ms) / 1000.0;
  join.end_in_last_seconds = static_cast<double>(plan.end_in_last_ms) / 1000.0;
  // The child decides the copy's labels from the chunks it really copies - after a settings change it keeps
  // the run that holds the range's end and drops the rest, so a dropped chunk's labels are never read - and
  // refuses a join whose sound cannot be described before it writes a byte (audio_layout.h). It writes them
  // beside the staged copy, bound to its final bytes; they follow the copy when it is published.
  join.carry_audio_labels = true;
  // The chunks are one continuous capture rotated into files, so each seam is a frame boundary:
  // advance by the video end, never by a chunk's audio tail (join_cursor_advance).
  join.video_aligned_seams = true;
  MediaJoinResult joined;
  if (!media_join_process(join, joined, error)) {
    remove_audio_layout(staged);
    BX_LOG_WARN("timeline save of %s failed: %s", session_id.c_str(), error.c_str());
    return false;
  }
  const size_t dropped_head = joined.dropped_head;
  int64_t cut_head_ms = plan.cut_head_ms;
  if (dropped_head > 0 && dropped_head < plan.files.size()) {
    for (const SessionChunk& chunk : usable.chunks) {
      if (chunk.file == plan.files[dropped_head]) cut_head_ms = std::max<int64_t>(0, static_cast<int64_t>(chunk.start_ms) - start_ms);
    }
  }
  const ClipCheck verified = check_clip_file(staged);
  if (!verified.ok) {
    fs::remove_file(staged);
    remove_audio_layout(staged);
    error = "the saved clip did not verify: " + verified.reason;
    BX_LOG_WARN("%s", error.c_str());
    return false;
  }
  // Verified whole: only now does it take the name the library lists. The name is claimed at the moment of the
  // move, not before the join, because a replay save or any other writer may take a name the save would have
  // picked while a long range joins. The move never replaces, so a name taken since is refused and the copy
  // tries the next configured name: the other writer keeps its file and this save keeps every byte of its own.
  //
  // A rename within one folder is a directory entry change, so a reader sees the clip or nothing, never half of it.
  SaveNameClaim name_claim;
  const bx::SavePublishResult published = bx::publish_staged_clip(
      staged, [&] { return claim_save_path(clips_dir + fs::kSep + timeline_save_folder(entry), stem, "." + container, name_claim); },
      [](const std::string& from, const std::string& to, unsigned long* move_error) {
        if (fs::move_file(from, to, fs::Move::keep)) return true;
        if (move_error) *move_error = fs::last_error();
        return false;
      });
  if (published.path.empty()) {
    // Every name was refused. The footage stays in its staging file, out of the library and named here, so a copy
    // that could not be published is never deleted to make the failure look tidy.
    error = "the saved clip could not be put in place; its footage is kept at " + staged;
    BX_LOG_WARN("timeline save of %s failed: %s (%lu)", session_id.c_str(), error.c_str(), published.error);
    return false;
  }
  const std::string path = published.path;
  // The saved clip's track labels describe the chunks the child copied and only those: they were decided
  // from the run that holds the range's end, never from every planned chunk or from this moment's settings
  // (audio_layout.h). They sat beside the staged copy and move to the name the library lists.
  move_staged_audio_layout(staged, path);
  if (!joined.missed.empty()) {
    std::string names;
    for (const std::string& name : joined.missed) {
      if (!names.empty()) names += ", ";
      names += name;
    }
    BX_LOG_INFO("some sound was not recorded into %s: %s", path.c_str(), names.c_str());
    if (host_.on_notice) host_.on_notice("Some sound wasn't recorded", names);
  }
  BX_LOG_INFO("timeline save of %s: %s (%lld bytes, %zu chunks)", session_id.c_str(), path.c_str(),
              static_cast<long long>(verified.bytes), plan.files.size());
  if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
  // The saved range is a clip marker at its start, so the strip shows what was already taken.
  std::string clip_name = path.substr(path.find_last_of("\\/") + 1);
  clip_name = clip_name.substr(0, clip_name.find_last_of('.'));
  std::string mark_error;
  if (mark_timeline(session_id, "clip", clip_name, start_ms, mark_error).empty()) {
    BX_LOG_WARN("the clip marker was not indexed: %s", mark_error.c_str());
  }
  out = Json::object();
  out.set("file", Json(path));
  out.set("bytes", Json(verified.bytes));
  out.set("chunks", Json(static_cast<int64_t>(plan.files.size() - dropped_head)));
  // The start the clip really has when a settings change cut the front off: the session clock, like the range it was asked for.
  out.set("start_ms", Json(start_ms + cut_head_ms));
  out.set("cut_head_ms", Json(cut_head_ms));
  // Pauses inside the saved range: the clip skips them, so it is this much shorter than the range asked for.
  int64_t gap_ms = 0;
  for (size_t index = dropped_head + 1; index < plan.gap_before_ms.size(); ++index) gap_ms += plan.gap_before_ms[index];
  out.set("gap_ms", Json(gap_ms));
  return true;
}

// The Record key starts or stops a standalone recording in every Timeline state.
buffrx::RecordAction Protocol::record_pressed(std::string& error) {
  const bool manual = host_.stats().recording;  // manual only: a Timeline segment is not a recording
  const buffrx::RecordAction action = buffrx::record_action(manual);
  switch (action) {
    case buffrx::RecordAction::ManualStop:
      host_.stop_recording();
      if (broadcaster) broadcaster(make_event("recording.changed", Json(false)));
      break;
    case buffrx::RecordAction::ManualStart:
      host_.allow_video_init_now();  // a press may try the graphics device once, even inside the backoff
      if (!host_.start_recording(error)) break;
      mark("recording.start", "start");
      if (broadcaster) broadcaster(make_event("recording.changed", Json(true)));
      break;
  }
  return action;
}

bool Protocol::game_only_includes(const std::string& exe) const {
  return config_.game_only && config_.auto_game_capture &&
         game_windowed_eligible(exe, config_.game_inclusions, config_.game_exclusions);
}

bool Protocol::active_game_alive(uint32_t now_ms) {
  if (active_game_included_windowed_ && !game_only_includes(game_capture_.active_exe)) return false;
  if (window_still_exists(active_game_hwnd_)) return true;  // the usual answer, with no window list
  if (alive_checked_ms_ != 0 && now_ms - alive_checked_ms_ < 1000) return alive_cached_;
  alive_checked_ms_ = now_ms;
  alive_cached_ = game_window_alive(game_capture_.active_exe);
  return alive_cached_;
}

// Ends the follow swap: the host's layer is cleared, and the source goes back to the user's own target at once when a source
// is wanted. The config was never changed by the swap, so there is nothing to write back.
void Protocol::restore_follow_capture(const char* why, bool reconfigure) {
  std::string error;
  if (!host_.set_capture_follow(false, reconfigure, error)) {
    BX_LOG_WARN("capture could not be restored after the Timeline: %s", error.c_str());  // still following: asked again next tick
    return;
  }
  follow_display_ = false;
  BX_LOG_INFO("capture restored after the Timeline: %s (%s)", config_.capture_mode.c_str(), why);
}

void Protocol::poll_game_capture(uint32_t now_ms) {
  // Nothing wants frames: the foreground is only read to remember the last game (a buffer started from the panel
  // starts on it), and once a second is plenty. While the buffer runs, every tick.
  const bool wanted = host_.capture_wanted();
  if (!wanted && idle_sample_ms_ != 0 && now_ms - idle_sample_ms_ < 1000) return;
  idle_sample_ms_ = now_ms;
  ForegroundWindow sample;
  const bool have = foreground_window(sample);
  const std::string exe = have ? sample.exe : std::string();
  const bool fullscreen = have && sample.fullscreen;
  // The links' upload cap and the panel's detected line read this: nothing else polls the foreground.
  if (have) {
    observed_exe_ = sample.exe;
    observed_title_ = sample.title;
    observed_fullscreen_ = sample.fullscreen;
    observed_exclusive_ = sample.exclusive;
  }
  // The built-in list already carries this product line and the capture tools, so the engine's own
  // window can never be mistaken for a game.
  const bool excluded = game_process_excluded(exe, config_.game_exclusions);
  const bool included_windowed = !fullscreen && sample.capturable && game_only_includes(exe);
  const bool eligible_window = fullscreen || included_windowed;
  if (eligible_window && !exe.empty() && !excluded) {
    last_game_id_ = sample.id;
    last_game_exe_ = exe;
    last_game_title_ = sample.title;
    last_game_exclusive_ = sample.exclusive;
    last_game_included_windowed_ = included_windowed;
    last_game_seen_ms_ = tick_ms();
  } else if (!wanted && game_wait_ && config_.game_only && config_.auto_game_capture) {
    // A windowed game may open behind the panel. The idle sample rate also bounds this window scan.
    for (const WindowInfo& window : enumerate_game_windows(config_.game_inclusions)) {
      if (!game_only_includes(window.exe)) continue;
      last_game_id_ = window.title;
      last_game_exe_ = window.exe;
      last_game_title_ = window.label;
      last_game_exclusive_ = false;
      last_game_included_windowed_ = window.included_windowed;
      last_game_seen_ms_ = tick_ms();
      break;
    }
  }
  // Remembered games follow detection, not capture: a buffer that is off or a capture refused by policy
  // still leaves the opened game on the list. Only a game that holds the foreground through the settle
  // window is added; leaving or switching starts the candidate over.
  if (!eligible_window || exe.empty() || excluded) {
    remember_watch_ = GameCaptureState{};
  } else if (remember_game_exe_.empty() &&
             game_capture_observe(remember_watch_, now_ms, exe, sample.title, true, false, true) ==
                 GameCaptureDecision::enter &&
             game_can_auto_remember(exe, config_.game_inclusions, config_.game_exclusions,
                                    config_.game_auto_remember_ignored)) {
    remember_game_exe_ = exe;
    remember_game_title_ = sample.title;
  }
  if constexpr (buffrx::kLaunchQuietBuild) {
    // Every new game process gets its pause, also one that ran when BuffrX started or restarted itself, and a game reopened at once.
    // shortcut: Games only starts its buffer elsewhere (resume_for_game) and has no launch pause; add it there if this leaves tester builds.
    if (launch_quiet_.active() || !eligible_window || exe.empty() || excluded) {
      launch_watch_ = GameCaptureState{};
    } else if (game_capture_observe(launch_watch_, now_ms, exe, sample.title, true, false, true) == GameCaptureDecision::enter) {
      const uint32_t pid = window_pid(sample.hwnd);
      if (!wanted || config_.game_only || host_.recording_busy() || !host_.renders_on_amd()) launch_quiet_.know(pid);
      else if (launch_quiet_.arm(pid, exe, now_ms)) launch_quiet_process_.open(pid);
    }
  }
  // The buffer is off and nothing is being recorded: the engine does not capture the game. The game
  // is still detected and still shown, but a capture source with nobody watching costs CPU and GPU
  // for frames that are thrown away - and it holds the sound card open, which puts BuffrX in the
  // user's mixer. The capture waits for the buffer (and buffer.start picks the game it starts on).
  if (!wanted) {
    // A stopped buffer must not leave capture swapped to the display: the next start would snapshot the
    // swap as the user's own target and keep recording the desktop with the Timeline off.
    if (follow_display_) restore_follow_capture("the buffer stopped", false);
    if (game_capture_.capturing && !active_game_alive(now_ms)) {
      // Keep the dead game's executable as a marker while Games only config still points at it, so replacing
      // it later preserves the original pre-game target instead of overwriting it with the dead game.
      game_capture_.capturing = false;
      game_capture_.active_title.clear();
      game_capture_.candidate_exe.clear();
      game_capture_.candidate_title.clear();
      game_capture_.candidate_since_ms = 0;
    }
    if (!game_capture_.capturing) {
      const bool keep_dead_target =
          !game_capture_.active_exe.empty() && config_.game_only && config_.auto_game_capture &&
          buffrx::game_only_config_points_to_captured_game(config_.capture_mode, config_.game_title,
                                                            game_capture_.active_exe);
      if (keep_dead_target) {
        game_capture_.candidate_exe.clear();
        game_capture_.candidate_title.clear();
        game_capture_.candidate_since_ms = 0;
      } else {
        game_capture_ = GameCaptureState{};
      }
    }
    return;
  }
  // A lost device takes no capture source: the hook would attach to the game again and again for frames that cannot be opened.
  if (host_.capture_device_blocked() || launch_quiet_.active()) return;
  if (game_refused_ms_ != 0 && now_ms - game_refused_ms_ < kGameRefusedRetryMs) return;
  game_refused_ms_ = 0;
  const bool was_capturing = game_capture_.capturing;
  const std::string active_before = game_capture_.active_exe;
  const std::string active_title_before = game_capture_.active_title;
  const uintptr_t active_hwnd_before = active_game_hwnd_;
  const bool game_only_held_before = game_only_held_;
  const bool active_in_front = !exe.empty() && normalized_exe_name(exe) == normalized_exe_name(game_capture_.active_exe);
  // The Timeline's own follow moves the picture to the display already, and Games only never shows the desktop.
  const uint32_t without_picture = follow_display_ || config_.game_only ? 0 : host_.capture_without_picture_ms();
  const bool active_alive =
      !was_capturing || !game_capture_lost(active_game_alive(now_ms), active_in_front, without_picture);
  if (was_capturing && !active_alive && without_picture >= kGamePictureLostMs) {
    BX_LOG_NOTE("%s sends no picture and is not in front: the capture goes back", game_capture_.active_exe.c_str());
  }
  const GameCaptureDecision decision =
      game_capture_observe(game_capture_, now_ms, exe, sample.title, eligible_window, excluded, active_alive);
  if (decision == GameCaptureDecision::none) {
    // Nothing to detect, but the picture still has to follow the foreground while the Timeline records:
    // a game that lost focus hands capture to the display, and takes it back when it is in front again.
    // Detection state is untouched, so the return needs no new hook settle.
    const bool same_game = game_capture_.capturing && !exe.empty() &&
                           normalized_exe_name(exe) == normalized_exe_name(game_capture_.active_exe);
    // The preview is excluded from every capture, so a game behind it is still the picture its user opened
    // it to see: counting the preview as "not the game" would swap the ring to the desktop under it.
    const bool in_front =
        game_capture_.capturing && ((same_game && eligible_window) || timeline_preview_is_foreground());
    const CaptureTarget want =
        capture_follow_target(config_.timeline_minutes > 0, true, game_capture_.capturing, in_front, config_.game_only);
    if (want == CaptureTarget::display && config_.capture_mode == "game") {
      // The layer in the host, over the config: nothing is written, so a crash mid-follow leaves the user's target as it was,
      // and a rebuild (a settings change, a governor step) keeps the swap instead of undoing it.
      std::string follow_error;
      if (host_.set_capture_follow(true, true, follow_error)) {
        follow_display_ = true;
        BX_LOG_INFO("capture follows focus: display");
      } else {
        BX_LOG_WARN("capture could not follow focus: %s", follow_error.c_str());
      }
    } else if (want == CaptureTarget::game && follow_display_) {
      // The entered game's own "title:class:exe" id is still in the config (it was never replaced), so the source returns to the
      // hook that resolves it; a bare window title never hooks and left the ring on black. Cleared only once the swap happened, so
      // a refused one is asked again next tick.
      std::string follow_error;
      if (host_.set_capture_follow(false, true, follow_error)) {
        follow_display_ = false;
        BX_LOG_INFO("capture follows focus: game");
      } else {
        BX_LOG_WARN("capture could not follow focus back: %s", follow_error.c_str());
      }
    } else if (want == CaptureTarget::leave && follow_display_) {
      restore_follow_capture(config_.game_only ? "Games only is on" : "the Timeline turned off", true);
    }
    return;
  }

  if (follow_display_) {
    // A detection decides the target itself: the layer goes before the patch below swaps the source.
    follow_display_ = false;
    std::string ignored;
    host_.set_capture_follow(false, false, ignored);
  }
  std::string error;
  if (decision == GameCaptureDecision::enter) {
    // A hand-over (another game while one is captured) keeps the target that was there before the first one. The follow swap
    // never touched the config, so the snapshot is the user's own target.
    if (!was_capturing && !game_only_held_) {
      before_capture_mode_ = config_.capture_mode;
      before_capture_title_ = config_.game_title;
    }
    game_only_held_ = false;  // this game replaces the one that was held
    Json patch = Json::object();
    patch.set("capture_mode", Json("game"));
    // The full "title:class:exe" id: game capture resolves its target by class and exe, so a bare
    // title never hooks and the buffer would sit on an empty source.
    patch.set("game_title", Json(sample.id));
    // Keep the anti-cheat hint and the game's name for the hook-miss card. Only names beside the game are read.
    hook_miss_exe_ = bx::normalized_exe_name(exe);
    hook_miss_anticheat_ = bx::anticheat_near(game_image_path(exe));
    hook_miss_exclusive_ = sample.exclusive;
    hook_miss_notified_ = false;
    // The runtime exclusivity of this game is kept with the source, not read from a UI flag. The shared decision
    // refuses injection only for a real block; an allowed exclusive game hooks just as OBS hooks it.
    host_.set_runtime_exclusive(sample.exclusive);
    host_.set_target_pid(window_pid(sample.hwnd));
    // OBS parity: the anti-cheat hint decides which process reads the engine makes for this game (ObsHost::target_elevation).
    host_.set_target_anticheat(!hook_miss_anticheat_.empty());
    buffrx::HookDecisionInput input;
    input.exclusive = sample.exclusive;
    input.opted_out = bx::game_hook_off(exe, config_.hook_off_games, config_.hook_allowed_games);
    input.files = host_.hook_files_verdict();
    input.crash_policy = host_.hook_crash_policy(buffrx::hook_exe_of(exe));
    input.elevation_mismatch = bx::elevation_mismatch(bx::process_is_elevated(), host_.target_elevation());
    const buffrx::HookDecision decision = buffrx::decide_game_capture(input);
    const uint32_t started = tick_ms();
    if (!decision.inject) {
      std::string reason = buffrx::hook_block_reason(decision.block, hook_miss_anticheat_);
      if (decision.borderless_notice) reason += " " + buffrx::hook_block_reason(buffrx::HookBlock::exclusive_fullscreen);
      host_.set_hook_block_reason(reason);
      if (decision.borderless_notice && notifier) {
        notifier("Set this game to Borderless Windowed",
                 "BuffrX did not inject, and window capture cannot take an exclusive-fullscreen game.");
      }
    }
    // A blocked hook still captures the game's window (never-inject, a remembered crash, a game that needs
    // administrator): configure_capture builds that fallback from the same decision. Only a block with no window
    // fallback (an exclusive-fullscreen game) leaves the target alone, and the person is told why above.
    const bool capture_it = buffrx::decision_captures(decision);
    if (capture_it) apply_patch(patch, error);
    if (!error.empty()) {
      // A recording or an accepted save refused the rebuild: do not remember the game as captured,
      // or the next sample would treat it as the active one and never try again.
      game_capture_.capturing = was_capturing;
      game_capture_.active_exe = was_capturing ? active_before : std::string();
      game_capture_.active_title = was_capturing ? active_title_before : std::string();
      active_game_hwnd_ = active_hwnd_before;
      game_only_held_ = game_only_held_before;
      BX_LOG_WARN("game capture not applied: %s", error.c_str());
    } else {
      active_game_hwnd_ = sample.hwnd;
      active_game_included_windowed_ = included_windowed;
      alive_cached_ = true;
      alive_checked_ms_ = now_ms;
      if (!capture_it) {
        BX_LOG_NOTE("game %s: hook not allowed (%s), target left as it was", was_capturing ? "hand-over" : "detected",
                    decision.status);
      } else if (!host_.capture_source_created()) {
        BX_LOG_WARN("game %s: the capture source could not be built; no capturing notice", was_capturing ? "hand-over" : "detected");
      } else {
        BX_LOG_INFO("game %s: capturing \"%s\" (%s), switched in %u ms", was_capturing ? "hand-over" : "detected",
                    sample.title.c_str(), exe.c_str(), tick_ms() - started);
        mark("game.capture", sample.title);
        if (notifier) notifier("Capturing " + media_folder_name(sample.title), "Clips go to its own folder");
      }
    }
  } else if (config_.game_only) {
    // Games only: the desktop is never captured, not even for the few seconds before the pause. The capture stays on the
    // game that closed; pause_for_game_wait puts the target back once the buffer has stopped.
    game_only_held_ = true;
    active_game_hwnd_ = 0;
    host_.set_runtime_exclusive(false);
    BX_LOG_NOTE("game left: games only keeps the capture off the desktop until the buffer pauses");
  } else {
    Json patch = Json::object();
    const std::string mode = before_capture_mode_.empty() ? "display" : before_capture_mode_;
    patch.set("capture_mode", Json(mode));
    if (mode == "game") patch.set("game_title", Json(before_capture_title_));
    apply_patch(patch, error);
    if (!error.empty()) {
      // Keep the dead game as the captured one so the next sample asks to leave again: a recording or an
      // accepted save that held the rebuild must not leave the capture on a game that is gone.
      game_capture_.capturing = true;
      game_capture_.active_exe = active_before;
      game_capture_.active_title = active_title_before;
      active_game_hwnd_ = active_hwnd_before;
      BX_LOG_WARN("capture not restored after the game: %s", error.c_str());
    } else {
      active_game_hwnd_ = 0;
      host_.set_runtime_exclusive(false);
      BX_LOG_INFO("game left: capture restored to %s", mode.c_str());
    }
  }
  if (!error.empty()) {
    game_refused_ms_ = now_ms | 1;  // nothing changed: asked again shortly, without telling anyone
    return;
  }
  if (broadcaster) {
    Json data = Json::object();
    data.set("decision", Json(std::string(decision == GameCaptureDecision::enter ? "enter" : "leave")));
    data.set("exe", Json(decision == GameCaptureDecision::enter ? exe : std::string()));
    data.set("title", Json(decision == GameCaptureDecision::enter ? sample.title : std::string()));
    data.set("handover", Json(decision == GameCaptureDecision::enter && was_capturing));
    broadcaster(make_event("game.changed", data));
  }
}

namespace {

}  // namespace

void Protocol::ask_timeline_preview_to_close() {
  if (!timeline_process_ || timeline_close_asked_ms_ != 0) return;
  // Asked politely first: the page clears its player and exits by itself; poll_timeline_preview ends it if
  // it has not within two seconds.
  timeline_close_asked_ms_ = tick_ms() == 0 ? 1 : tick_ms();
  if (broadcaster) broadcaster(make_event("timeline.close", Json::object()));
}

bool Protocol::open_timeline_preview(const std::string& session, std::string& error) {
  if (timeline_process_) {
    error = "the Timeline preview is already open";
    return false;
  }
  // Let timeline.get choose the current writer after the window starts. Scanning for published
  // chunks here can select yesterday's session while today's first chunk is still being written.
  const std::string id = session;
  // No session is not a refusal: Alt+4 opens the Timeline on its empty state, which adopts the newest
  // session when one appears. Only a session id that could escape its folder is refused.
  if (!id.empty() && !session_id_is_safe(id)) {
    error = "that is not a timeline session";
    return false;
  }
  void* process = nullptr;
  unsigned long pid = 0;
  // The window that is about to lose the foreground, read before the preview takes it. A game in exclusive
  // fullscreen cannot be covered, and nothing says which kind it is until it is tried (timeline_overlay.h).
  // Read here, never from `foreground_`, which is sampled only while automatic game capture is off. Every
  // opener arms this - Alt+4 and the panel's and editor's `timeline.open` alike - or a game those actions
  // pushed aside is never put back.
  ForegroundWindow in_front;
  const bool have_front = foreground_window(in_front);
  const bool game_in_front =
      have_front && in_front.fullscreen && !game_process_excluded(in_front.exe, config_.game_exclusions);
  const bool explained = game_in_front && !timeline_exclusive_exe_.empty() &&
                         normalized_exe_name(in_front.exe) == timeline_exclusive_exe_;
  if (!launch_timeline(id, process, pid)) {
    error = "the Timeline preview could not be started";
    return false;
  }
  timeline_process_ = process;
  timeline_preview_pid_ = pid;  // the writer's exemption: its window in front is not leaving the game
  timeline_close_asked_ms_ = 0;
  timeline_restore_hwnd_ = game_in_front ? in_front.hwnd : 0;
  timeline_overlay_hwnd_ = timeline_overlay_probe_wanted(game_in_front, explained) ? in_front.hwnd : 0;
  timeline_overlay_due_ms_ = timeline_overlay_hwnd_ ? tick_ms() + kTimelineOverlayProbeMs : 0;
  if (timeline_overlay_hwnd_) {
    timeline_overlay_exe_ = in_front.exe;
    timeline_overlay_title_ = media_folder_name(in_front.title);
  }
  // A note, not an info line: "my game did not come back" is answered by these two lines, and only note and warn
  // reach the log a person reads.
  BX_LOG_NOTE("timeline preview: opened on %s (game_in_front %d, restore 0x%llx)", id.c_str(), static_cast<int>(game_in_front), static_cast<unsigned long long>(timeline_restore_hwnd_));
  return true;
}

void Protocol::timeline_pressed() {
  if (timeline_press_action(timeline_process_ != nullptr) == TimelinePress::close_preview) {
    // Shown to a screen share it is an ordinary window, and Discord or the game may cover it: the press brings it back first.
    if (uncover_window(timeline_preview_pid_)) return;
    ask_timeline_preview_to_close();
    return;
  }
  if (config_.timeline_minutes <= 0) {
    if (notifier) notifier("TIMELINE IS OFF", "Turn on Timeline in Settings to use it.");
    return;
  }
  // The window that is about to lose the foreground is read and armed by open_timeline_preview, so every
  // opener gets it (this one and `timeline.open`).
  std::string error;
  if (!open_timeline_preview(std::string(), error)) {
    // The launch says why in a box when the machine cannot show the page at all; the card is the record the
    // person still has once that box is dismissed, and the only word for every other reason.
    BX_LOG_WARN("the Timeline preview did not open: %s", error.c_str());
    // The card speaks to a person; the engine's own wording stays in the line above.
    if (notifier) {
      const bool already_open = error == "the Timeline preview is already open";
      notifier("TIMELINE DID NOT OPEN", already_open ? "It is already open. Look for it on your screen."
                                                     : "Close BuffrX and open it again, then press Alt+4.");
    }
    return;
  }
}

void Protocol::end_timeline_preview() {
  if (timeline_process_) {
    release_helper(timeline_process_);
    timeline_process_ = nullptr;
  }
  timeline_preview_pid_ = 0;
  timeline_close_asked_ms_ = 0;
  // The preview may have taken the game off the screen before it was known to be exclusive: ending it gives
  // the game back, so the person never lands on the desktop.
  const bool put_back = put_window_back(timeline_restore_hwnd_);
  BX_LOG_NOTE("timeline preview: closed, game back %d (hwnd 0x%llx, still off screen %d)", static_cast<int>(put_back), static_cast<unsigned long long>(timeline_restore_hwnd_), static_cast<int>(window_left_screen(timeline_restore_hwnd_)));
  timeline_restore_hwnd_ = 0;
  timeline_overlay_hwnd_ = 0;
  timeline_overlay_due_ms_ = 0;
  timeline_overlay_exe_.clear();
  timeline_overlay_title_.clear();
}

void Protocol::poll_timeline_preview(uint32_t now_ms) {
  if (!timeline_process_) return;
  if (!helper_running(timeline_process_)) {
    BX_LOG_INFO("timeline preview: closed");
    end_timeline_preview();
    return;
  }
  // The preview's window has had a moment to take the foreground. A game in exclusive fullscreen leaves the
  // screen for it: that game cannot be covered, so it is said once and the preview stays open on the desktop.
  // The next press for the same game opens without probing or saying it again, and the game is put back
  // whenever the preview ends.
  if (timeline_overlay_hwnd_ && static_cast<int32_t>(now_ms - timeline_overlay_due_ms_) >= 0) {
    const uintptr_t game = timeline_overlay_hwnd_;
    timeline_overlay_hwnd_ = 0;
    timeline_overlay_due_ms_ = 0;
    if (timeline_overlay_restore_wanted(true, window_left_screen(game))) {
      timeline_exclusive_exe_ = normalized_exe_name(timeline_overlay_exe_);
      BX_LOG_INFO("timeline preview: %s is exclusive fullscreen; the preview stays on the desktop", timeline_overlay_title_.c_str());
      // One line each: the card cuts what does not fit.
      if (notifier) {
        notifier(timeline_overlay_title_ + " IS EXCLUSIVE FULLSCREEN",
                 "Set Borderless Windowed to see Timeline over it.");
      }
    }
    timeline_overlay_exe_.clear();
    timeline_overlay_title_.clear();
  }
  if (timeline_close_asked_ms_ != 0 && now_ms - timeline_close_asked_ms_ > 2000) {
    BX_LOG_WARN("timeline preview: it did not close when asked; ending it");
    end_helper(timeline_process_);
    end_timeline_preview();
  }
}

// The one manual buffer stop: the Timeline session ends with the buffer, not after its pause grace. Every
// internal stop (a sleep, the lock, a rebuild, a settings change, low memory) keeps the session, because it
// calls ObsHost::stop_buffer directly.
namespace {
void stop_buffer_with_timeline(ObsHost& host) {
  host.end_timeline();
  host.stop_buffer();
}
}  // namespace

bool Protocol::toggle_buffer(std::string& error) {
  if (host_.buffer_wanted() || game_wait_ || launch_quiet_.active()) {
    // Waiting for a game is a buffer that is on, in games only or in a launch pause: the switch turns it off.
    game_wait_ = false;
    launch_quiet_.cancel();
    stop_buffer_with_timeline(host_);
    return true;
  }
  if (wait_for_game_instead(start_on_running_game())) return true;
  poll_audio(tick_ms());  // the Current game slot's target is ready when the pipeline is built
  host_.allow_video_init_now();  // a press may try the graphics device once, even inside the backoff
  std::string start_error;
  // A start only waiting for its first frame is accepted, as buffer.start does.
  if (!host_.start_buffer(start_error) && host_.stats().buffer_state != "starting") {
    error = start_error;
    return false;
  }
  return true;
}

bool Protocol::game_is_performance_listed(const std::string& exe) const {
  if (exe.empty()) return false;
  const std::string name = normalized_exe_name(exe);
  return std::find(config_.performance_games.begin(), config_.performance_games.end(), name) != config_.performance_games.end();
}

void Protocol::update_performance_for_game() {
  const bool listed = config_.performance_when == PerformanceWhen::games && game_capture_.capturing &&
                      game_is_performance_listed(game_capture_.active_exe);
  const PerformanceDecision decision =
      performance_decide(config_.performance_when, listed, host_.recording_busy(), host_.performance_active());
  if (decision.deferred) return;  // after the recording
  std::string error;
  if (!host_.set_performance_game(listed, error)) BX_LOG_WARN("Performance mode could not be switched: %s", error.c_str());
}

bool Protocol::start_on_running_game(const WindowInfo* chosen) {
  if (!config_.auto_game_capture) return false;
  const uint32_t now = tick_ms();
  const bool games_only = config_.game_only && config_.auto_game_capture;
  bool revalidating_game = false;
  bool dead_captured_game = false;
  bool dead_captured_game_in_config = false;
  if (games_only) {
    const bool live_capture = game_capture_.capturing;
    if (live_capture && active_game_alive(now)) {
      revalidating_game = true;
    } else if (live_capture || !game_capture_.active_exe.empty()) {
      // A dead auto-captured game, whether its capture flag is still set or the poll kept the executable
      // marker while buffering was off. Preserve the original pre-game target only while config still
      // points at that game; a manual target change replaces the saved return target.
      dead_captured_game = true;
      dead_captured_game_in_config = buffrx::game_only_config_points_to_captured_game(
          config_.capture_mode, config_.game_title, game_capture_.active_exe);
      if (!dead_captured_game_in_config) {
        game_capture_ = GameCaptureState{};
      } else {
        game_capture_.capturing = false;
        game_capture_.active_title.clear();
      }
    }
  } else if (game_capture_.capturing) {
    if (active_game_alive(now)) return true;  // already on a game that runs
    game_capture_ = GameCaptureState{};  // it closed while the buffer was off
  } else if (!game_capture_.active_exe.empty()) {
    game_capture_ = GameCaptureState{};  // clear a dead Games only marker after the mode turned off
  }
  std::string id, exe, title;
  uintptr_t hwnd = 0;
  uint32_t game_pid = 0;  // live target only; a remembered game has no process to query
  bool exclusive = false;
  bool selected = false;
  bool included_windowed = false;
  ForegroundWindow foreground;
  const bool have_front = foreground_window(foreground);
  const bool include_front = have_front && !foreground.fullscreen && foreground.capturable &&
                             game_only_includes(foreground.exe);
  if (chosen) {
    id = chosen->title;
    exe = chosen->exe;
    title = chosen->label;
    hwnd = chosen->hwnd;
    game_pid = window_pid(hwnd);
    if (!buffrx::game_only_window_target_valid(hwnd != 0, game_pid)) return false;
    exclusive = have_front && foreground.hwnd == hwnd && foreground.exclusive;
    included_windowed = !(have_front && foreground.hwnd == hwnd && foreground.fullscreen);
    selected = true;
  } else if (have_front && (foreground.fullscreen || include_front) &&
             !game_process_excluded(foreground.exe, config_.game_exclusions)) {
    const uint32_t pid = window_pid(foreground.hwnd);
    if (!games_only || buffrx::game_only_window_target_valid(foreground.hwnd != 0, pid)) {
      id = foreground.id;
      exe = foreground.exe;
      title = foreground.title;
      hwnd = foreground.hwnd;
      game_pid = pid;
      exclusive = foreground.exclusive;
      included_windowed = include_front;
      selected = true;
    }
  }
  if (!selected) {
    if (games_only) {
      // Resolve the remembered exact window id and pid among eligible games, or take the first fresh
      // eligible one. A different window of the same program is not the remembered one.
      const bool remember = !last_game_id_.empty() && now - last_game_seen_ms_ < 60000 &&
                            !game_process_excluded(last_game_exe_, config_.game_exclusions) &&
                            (!last_game_included_windowed_ || game_only_includes(last_game_exe_));
      std::vector<WindowInfo> eligible;
      std::vector<buffrx::GameOnlyWindowRef> refs;
      std::vector<uint32_t> pids;
      for (const WindowInfo& window : enumerate_game_windows(config_.game_inclusions)) {
        if (game_process_excluded(window.exe, config_.game_exclusions)) continue;
        const uint32_t pid = window.hwnd != 0 ? window_pid(window.hwnd) : 0;
        eligible.push_back(window);
        buffrx::GameOnlyWindowRef ref;
        ref.id = window.title;
        ref.hwnd_present = window.hwnd != 0;
        ref.pid = static_cast<uint32_t>(pid);
        refs.push_back(std::move(ref));
        pids.push_back(pid);
      }
      const buffrx::GameOnlyWindowPick pick =
          buffrx::game_only_choose_window(refs, remember ? last_game_id_ : std::string());
      if (pick.index >= 0) {
        const size_t chosen = static_cast<size_t>(pick.index);
        const WindowInfo& window = eligible[chosen];
        id = window.title;
        exe = window.exe;
        title = window.label;
        hwnd = window.hwnd;
        game_pid = pids[chosen];
        // A freshly enumerated window is exclusive only if Windows also reports the foreground presentation for it.
        exclusive = pick.remembered ? last_game_exclusive_
                                    : (have_front && foreground.exclusive && foreground.hwnd == window.hwnd);
        included_windowed = window.included_windowed;
        selected = true;
      }
    } else if (!last_game_id_.empty() && !last_game_included_windowed_ && now - last_game_seen_ms_ < 60000 &&
               !game_process_excluded(last_game_exe_, config_.game_exclusions) && game_window_alive(last_game_exe_)) {
      // The panel is in front: the game seen a moment ago, still running, is what the user means.
      id = last_game_id_;
      exe = last_game_exe_;
      title = last_game_title_;
      exclusive = last_game_exclusive_;
      selected = true;
    } else {
      // BuffrX started after the game, and the game is not in front: any fullscreen game already on screen.
      for (const WindowInfo& window : enumerate_game_windows()) {
        if (game_process_excluded(window.exe, config_.game_exclusions)) continue;
        id = window.title;
        exe = window.exe;
        title = window.label;
        game_pid = window_pid(window.hwnd);
        // An enumerated window is exclusive only if Windows also reports the foreground presentation for that window.
        exclusive = have_front && foreground.exclusive && foreground.hwnd == window.hwnd;
        selected = true;
        break;
      }
    }
  }
  if (id.empty()) return false;
  // The same decision the poll uses, so a pinned/remembered game cannot get a hook it was refused, or a false window
  // fallback that cannot show an exclusive game at all.
  host_.set_runtime_exclusive(exclusive);
  host_.set_target_pid(game_pid);
  // OBS parity: the same anti-cheat hint the poll path sets, read from the same file names beside the game.
  host_.set_target_anticheat(!bx::anticheat_near(game_image_path(exe)).empty());
  buffrx::HookDecisionInput input;
  input.exclusive = exclusive;
  input.opted_out = bx::game_hook_off(exe, config_.hook_off_games, config_.hook_allowed_games);
  input.files = host_.hook_files_verdict();
  input.crash_policy = host_.hook_crash_policy(buffrx::hook_exe_of(exe));
  input.elevation_mismatch = bx::elevation_mismatch(bx::process_is_elevated(), host_.target_elevation());
  const buffrx::HookDecision decision = buffrx::decide_game_capture(input);
  if (!buffrx::decision_captures(decision)) {
    std::string reason = buffrx::hook_block_reason(decision.block);
    if (decision.borderless_notice) reason += " " + buffrx::hook_block_reason(buffrx::HookBlock::exclusive_fullscreen);
    host_.set_hook_block_reason(reason);
    BX_LOG_NOTE("start on running game refused: %s", decision.status);
    return false;
  }
  const bool same_target = config_.capture_mode == "game" && config_.game_title == id;
  const std::string previous_mode = config_.capture_mode;
  const std::string previous_title = config_.game_title;
  if (!same_target || chosen) {
    Json patch = Json::object();
    patch.set("capture_mode", Json("game"));
    patch.set("game_title", Json(id));
    if (chosen) {
      const std::string key = normalized_exe_name(exe);
      Json games = Json::array();
      for (const std::string& name : config_.game_inclusions) games.push(Json(name));
      if (!game_process_included(exe, config_.game_inclusions, config_.game_exclusions)) games.push(Json(key));
      patch.set("game_inclusions", std::move(games));
      Json labels = config_.game_inclusion_labels;
      labels.set(key, Json(title));
      patch.set("game_inclusion_labels", std::move(labels));
      // An explicit choice is a re-add: Forget's automatic suppression ends here.
      Json ignored = Json::array();
      for (const std::string& name : game_auto_remember_cleared(config_.game_auto_remember_ignored, key))
        ignored.push(Json(name));
      patch.set("game_auto_remember_ignored", std::move(ignored));
    }
    std::string patch_error;
    const Json applied = apply_patch(patch, patch_error);
    const bool patch_ok =
        patch_error.empty() && applied.is_object() && applied.has("capture_mode") && applied.has("game_title");
    if (!buffrx::game_only_target_applied(patch_ok, applied["capture_mode"].as_string(),
                                         applied["game_title"].as_string(), id)) {
      BX_LOG_WARN("could not start on the game: %s",
                  patch_error.empty() ? "the game target did not apply" : patch_error.c_str());
      return false;
    }
  }
  const bool target_ok = buffrx::game_only_target_applied(true, config_.capture_mode, config_.game_title, id);
  if (!target_ok) {
    BX_LOG_WARN("could not start on the game: capture target is %s, not this game", config_.capture_mode.c_str());
    return false;
  }
  const buffrx::GameOnlyReturnTarget return_target =
      buffrx::game_only_return_target(target_ok, revalidating_game, game_only_held_, dead_captured_game,
                                      dead_captured_game_in_config, same_target);
  if (return_target == buffrx::GameOnlyReturnTarget::display) {
    before_capture_mode_ = "display";  // already on it (a pinned game): leaving goes back to the display
    before_capture_title_.clear();
  } else if (return_target == buffrx::GameOnlyReturnTarget::current) {
    before_capture_mode_ = previous_mode;
    before_capture_title_ = previous_title;
  }
  // The game is the active one from the first frame, so leaving it, handing over and alt-tabbing behave as if
  // the foreground poll had entered it.
  game_capture_.capturing = true;
  game_capture_.active_exe = exe;
  game_capture_.active_title = title;
  game_capture_.candidate_exe.clear();
  game_capture_.candidate_title.clear();
  game_capture_.candidate_since_ms = 0;
  game_only_held_ = false;  // this game replaces the one that was held
  active_game_hwnd_ = hwnd;
  active_game_included_windowed_ = included_windowed;
  game_only_notice_pending_ = games_only && !host_.buffer_wanted();
  hook_miss_exclusive_ = exclusive;
  alive_cached_ = true;
  alive_checked_ms_ = now;
  // A listed game starts the buffer in Performance mode, instead of building it twice. A manual recording in
  // progress is not split for it: the tick applies the switch once the recording ends
  // (update_performance_for_game), the same deferral the game poll uses.
  if (config_.performance_when == PerformanceWhen::games && !host_.recording_busy()) {
    std::string performance_error;
    host_.set_performance_game(game_is_performance_listed(exe), performance_error);
  }
  BX_LOG_INFO("the buffer starts on the game \"%s\" (%s)", title.c_str(), exe.c_str());
  return true;
}

bool Protocol::take_remembered_game(std::string& exe, std::string& title) {
  if (remember_game_exe_.empty()) return false;
  exe = std::move(remember_game_exe_);
  title = std::move(remember_game_title_);
  remember_game_exe_.clear();
  remember_game_title_.clear();
  return true;
}

void Protocol::restore_remembered_game(std::string exe, std::string title) {
  if (!remember_game_exe_.empty()) return;
  remember_game_exe_ = std::move(exe);
  remember_game_title_ = std::move(title);
}

void Protocol::remember_captured_game(const std::string& exe, const std::string& title) {
  // Detection, the game or the user's rules may have changed while this waited on the action queue.
  if (!config_.auto_game_capture) return;
  if (!game_can_auto_remember(exe, config_.game_inclusions, config_.game_exclusions,
                              config_.game_auto_remember_ignored))
    return;
  std::string error;
  if (!update_remembered_game(exe, title, false, error))
    BX_LOG_WARN("could not remember the detected game: %s", error.c_str());
  else
    BX_LOG_NOTE("remembered game %s (%s)", normalized_exe_name(exe).c_str(), title.c_str());
}

bool Protocol::update_remembered_game(const std::string& exe, const std::string& title, bool forget,
                                     std::string& error) {
  const std::string key = normalized_exe_name(exe);
  if (key.empty() || key == ".exe" || key.find_first_of("\\/:*?\"<>|") != std::string::npos) {
    error = per_system("enter an executable name, such as mygame.exe", "enter a program's file name, such as mygame");
    return false;
  }
  Config next = config_;
  const auto matches = [&](const std::string& name) { return normalized_exe_name(name) == key; };
  auto& included = next.game_inclusions;
  auto& ignored = next.game_auto_remember_ignored;
  if (forget) {
    std::erase_if(included, matches);
    next.game_inclusion_labels.erase(key);
    if (!std::any_of(ignored.begin(), ignored.end(), matches)) ignored.push_back(key);
  } else {
    if (!std::any_of(included.begin(), included.end(), matches)) included.push_back(key);
    if (!title.empty()) next.game_inclusion_labels.set(key, Json(title));
    ignored = game_auto_remember_cleared(ignored, key);
  }
  if (!save_config(config_path_, next, error)) return false;
  config_ = std::move(next);
  if (broadcaster) broadcaster(make_event("config.changed", Json::object()));
  return true;
}

bool Protocol::wait_for_game_instead(bool game_found) {
  const bool enabled = config_.game_only && config_.auto_game_capture;
  if (buffrx::game_only_start_decide(enabled, game_found) == buffrx::GameOnlyStart::start) return false;
  game_wait_ = true;
  game_gone_since_ms_ = 0;
  // A fresh start is tried at once; an old refusal's backoff stays with the wait it belonged to.
  game_only_gave_up_ms_ = 0;
  game_only_gave_up_count_ = 0;
  BX_LOG_NOTE("games only: the buffer waits for a game");
  return true;
}

buffrx::GameOnlyAction Protocol::game_only_tick(uint32_t now_ms) {
  if (game_only_pending_) {
    if (now_ms - game_only_asked_ms_ < 10000) return buffrx::GameOnlyAction::none;
    game_only_pending_ = false;  // the action never ran (the queue was full): ask again
  }
  // A game is here while it is captured and alive, or the detector found an eligible game recently.
  const bool here = (game_capture_.capturing && active_game_alive(now_ms)) ||
                    (last_game_seen_ms_ != 0 && tick_ms() - last_game_seen_ms_ < 2000 &&
                     (!last_game_included_windowed_ || game_only_includes(last_game_exe_)));
  if (game_only_notice_pending_) {
    if (!config_.game_only || !config_.auto_game_capture || !game_capture_.capturing || !host_.buffer_wanted() || game_wait_) {
      game_only_notice_pending_ = false;
    } else if (!host_.buffer_starting()) {
      const auto stats = host_.stats();
      if (stats.buffer_active && stats.capture_ready) {
        game_only_notice_pending_ = false;
        if (notifier) notifier("Capturing " + media_folder_name(game_capture_.active_title), "Replay buffer is running");
      }
    }
  }
  if (here) game_gone_since_ms_ = 0;
  else if (game_gone_since_ms_ == 0) game_gone_since_ms_ = now_ms;
  // How long the buffer has waited for its first frame. A game whose window is alive but never draws keeps `here` true,
  // so without this the policy never pauses and the person sits on "waiting for frames" with nothing to press.
  if (!host_.buffer_starting()) game_only_starting_since_ms_ = 0;
  else if (game_only_starting_since_ms_ == 0) game_only_starting_since_ms_ = now_ms;
  // A buffer that is running got its first frame: the game it has was a game, and the next give-up starts the count again.
  if (host_.buffer_wanted() && !host_.buffer_starting()) game_only_gave_up_count_ = 0;
  buffrx::GameOnlyView view;
  view.enabled = config_.game_only && config_.auto_game_capture;
  view.buffer_wanted = host_.buffer_wanted();
  view.waiting = game_wait_;
  view.game_here = here;
  view.recording_busy = host_.recording_busy();
  view.no_game_ms = game_gone_since_ms_ == 0 ? 0 : now_ms - game_gone_since_ms_;
  view.frame_wait_ms = game_only_starting_since_ms_ == 0 ? 0 : now_ms - game_only_starting_since_ms_;
  view.since_gave_up_ms = game_only_gave_up_ms_ == 0 ? UINT32_MAX : now_ms - game_only_gave_up_ms_;
  view.gave_up_in_a_row = game_only_gave_up_count_;
  const buffrx::GameOnlyAction action = buffrx::game_only_decide(view);
  if (action != buffrx::GameOnlyAction::none) {
    game_only_pending_ = true;
    game_only_asked_ms_ = now_ms;
    // A note, not an info line: info never reaches engine.log, and "stuck waiting for frames" went unexplained for
    // want of exactly this line.
    BX_LOG_NOTE("games only: %s (game here %d, no game for %u ms, no first frame for %u ms, buffer wanted %d)",
                action == buffrx::GameOnlyAction::resume ? "resume" : "pause", here ? 1 : 0, view.no_game_ms,
                view.frame_wait_ms, view.buffer_wanted ? 1 : 0);
    if (action == buffrx::GameOnlyAction::pause && view.frame_wait_ms >= buffrx::kGameOnlyFrameWaitMs) {
      buffrx::game_only_note_give_up(now_ms, game_only_gave_up_ms_, game_only_gave_up_count_);
      BX_LOG_WARN("games only: no first frame in %u s (capture %s); waiting for a game again, give-up %d, next try in %u s",
                  view.frame_wait_ms / 1000, host_.capture_mode_now().c_str(), game_only_gave_up_count_,
                  buffrx::game_only_retry_ms(game_only_gave_up_count_) / 1000);
      // Said once per run of give-ups, and only for a game capture: a driver backoff or a rebuild is also "starting", and
      // telling the person the game did not draw would be wrong there.
      if (notifier && game_only_gave_up_count_ == 1 && host_.capture_mode_now() == "game" && !host_.rebuilding()) {
        notifier("Waiting for the game", "It has not drawn a frame. BuffrX tries again in a moment.");
      }
    }
  }
  return action;
}

buffrx::LaunchQuietStep Protocol::launch_quiet_tick(uint32_t now_ms) {
  // A probe, not a setting: BUFFRX_TEST_LAUNCH_QUIET_MS runs one five-second pause that long into an isolated engine's run, so the
  // stop and the way back can be checked without a game or an AMD card.
  static const uint32_t test_after_ms = [] {
    char text[32];
    if (read_env("BUFFRX_DATA_ROOT", nullptr, 0) == 0 || read_env("BUFFRX_TEST_LAUNCH_QUIET_MS", text, sizeof(text)) == 0) return 0u;
    return static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
  }();
  static const uint32_t run_started = now_ms;
  if (test_after_ms && now_ms - run_started > test_after_ms) launch_quiet_.arm(process_id(), "", now_ms, 5000);
  if (!launch_quiet_.active()) return buffrx::LaunchQuietStep::none;
  // The process, not its window: a game that loads often replaces its window. One that cannot be watched gets the whole pause.
  uint32_t exit_code = 0;
  return launch_quiet_.step(now_ms, !launch_quiet_process_.exited(exit_code));
}

void Protocol::begin_launch_quiet() {
  if (!launch_quiet_.active() || launch_quiet_.has_begun()) return;
  if (host_.recording_busy() || !host_.buffer_wanted()) {  // the person started a recording or stopped the buffer since
    launch_quiet_.cancel();
    return;
  }
  if (host_.save_busy()) {  // an accepted save is written first
    launch_quiet_.retry();
    return;
  }
  BX_LOG_NOTE("launch pause: %s is loading; the buffer, the capture and the encoder are off until it has run a minute",
              launch_quiet_.exe().c_str());
  host_.quiet_for_launch();
  launch_quiet_.begun();
  if (notifier) notifier("Waiting for the game to load", "The buffer starts in about a minute");
  if (broadcaster) broadcaster(make_event("status", status_json()));
}

void Protocol::end_launch_quiet() {
  if (!launch_quiet_.has_begun()) return;
  if (host_.recovery_paused()) {  // locked or asleep: the buffer comes back after that
    launch_quiet_.retry();
    return;
  }
  const uint32_t now = tick_ms();
  const unsigned seconds = launch_quiet_.elapsed_ms(now) / 1000;
  if (const uint32_t lost = host_.check_device_after_launch()) {
    BX_LOG_WARN("launch pause: the graphics driver was reset (0x%08x) within %u s of the launch, with BuffrX's capture and encoder paused",
                static_cast<unsigned>(lost), seconds);
  } else {
    BX_LOG_NOTE("launch pause: over after %u s, the graphics device is fine; the buffer starts", seconds);
  }
  // Only the game that had its pause is captured from the start. A launcher that handed over to a new process left that one to
  // poll_game_capture, which gives it a pause of its own.
  ForegroundWindow front;
  const uint32_t front_pid = foreground_window(front) ? window_pid(front.hwnd) : 0;
  const bool paused_game_in_front = front_pid != 0 && front_pid == launch_quiet_.pid();
  launch_quiet_.cancel();
  launch_quiet_process_.close();
  poll_audio(now);
  if (paused_game_in_front) start_on_running_game();
  std::string error;
  if (!host_.start_buffer(error)) BX_LOG_NOTE("launch pause: the buffer is not on yet: %s", error.c_str());
  if (broadcaster) broadcaster(make_event("status", status_json()));
}

void Protocol::pause_for_game_wait() {
  game_only_pending_ = false;
  // The tick queued this earlier: turning the mode off, starting a manual recording or stopping the buffer since
  // then wins over the queued pause.
  if (!config_.game_only || !config_.auto_game_capture) return;
  if (host_.recording_busy()) return;
  if (!host_.buffer_wanted() && !game_wait_) return;
  // Stops the output only: the Timeline session keeps its place, as any internal stop does.
  host_.stop_buffer();
  game_wait_ = true;
  // The buffer is stopped, so putting the target back costs nothing and records nothing.
  if (game_only_held_ || (game_capture_.capturing == false && config_.capture_mode == "game")) {
    game_only_held_ = false;
    Json patch = Json::object();
    const std::string mode = before_capture_mode_.empty() || before_capture_mode_ == "game" ? "display" : before_capture_mode_;
    patch.set("capture_mode", Json(mode));
    std::string patch_error;
    apply_patch(patch, patch_error);
    if (!patch_error.empty()) BX_LOG_WARN("capture not restored when games only paused: %s", patch_error.c_str());
  }
  BX_LOG_NOTE("games only: the buffer is paused and waits for a game (capture target %s)", config_.capture_mode.c_str());
  if (broadcaster) broadcaster(make_event("status", status_json()));
}

bool Protocol::resume_for_game(std::string& error, const WindowInfo* chosen) {
  game_only_pending_ = false;
  if (!game_wait_) {
    // A manual stop cleared the wait while this resume was queued: it must not start the buffer again.
    BX_LOG_NOTE("games only: resume ignored because the buffer is no longer waiting");
    return true;
  }
  const uint32_t now = tick_ms();
  const bool enabled = config_.game_only && config_.auto_game_capture;
  const bool game_found = start_on_running_game(chosen);
  const buffrx::GameOnlyResume action = buffrx::game_only_resume_decide(game_wait_, enabled, game_found);
  if (action == buffrx::GameOnlyResume::wait) {
    // Refused, stale or disappearing target: stay waiting rather than falling back to the target left in config.
    buffrx::game_only_note_give_up(now, game_only_gave_up_ms_, game_only_gave_up_count_);
    BX_LOG_NOTE("games only: the game target was not accepted; still waiting (give-up %d, next try in %u s)",
                game_only_gave_up_count_, buffrx::game_only_retry_ms(game_only_gave_up_count_) / 1000);
    if (broadcaster) broadcaster(make_event("status", status_json()));
    if (chosen) error = "Could not start capture on that window.";
    return !chosen;
  }
  if (action == buffrx::GameOnlyResume::none) return true;
  game_wait_ = false;
  game_gone_since_ms_ = 0;
  poll_audio(now);
  host_.allow_video_init_now();
  std::string start_error;
  const bool ok = host_.start_buffer(start_error) || host_.stats().buffer_state == "starting";
  if (!ok) error = start_error;
  BX_LOG_NOTE("games only: a game is on screen, the buffer starts (ok %d, state %s)", ok ? 1 : 0, host_.stats().buffer_state.c_str());
  if (broadcaster) broadcaster(make_event("status", status_json()));
  return ok;
}

Json Protocol::game_state_json() {
  Json observed = Json::object();
  observed.set("exe", Json(observed_exe_));
  observed.set("title", Json(observed_title_));
  observed.set("fullscreen", Json(observed_fullscreen_));
  observed.set("exclusive", Json(observed_exclusive_));
  Json state = Json::object();
  state.set("observed", std::move(observed));
  state.set("auto_game_capture", Json(config_.auto_game_capture));
  state.set("capturing_game", Json(game_capture_.capturing));
  state.set("active_game", Json(game_capture_.active_title));
  Json exclusions = Json::array();
  for (const std::string& exe : config_.game_exclusions) exclusions.push(Json(exe));
  state.set("exclusions", std::move(exclusions));
  return state;
}

void Protocol::follow_library_paths(const Config& before) {
  if (before.clips_dir == config_.clips_dir && before.screenshots_dir == config_.screenshots_dir &&
      recordings_base_dir(before) == recordings_base_dir(config_)) {
    return;
  }
  // The library lists, guards and deletes by these paths, and sessions live under the recordings folder:
  // a moved folder has to move them too, or the library keeps showing the old one.
  library_init(library_paths_from(config_, data_root_));
  fs::make_dir(config_.clips_dir);
  fs::make_dir(config_.screenshots_dir);
  // A session being recorded keeps its index beside its chunks; the host moves the store when it ends.
  if (host_.current_session_id().empty()) session_store_init(sessions_dir(config_));
  if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
}

void Protocol::apply_hotkeys() {
  std::vector<HotkeyBinding> bindings;
  auto add = [&bindings](const std::string& action, const std::string& chord) {
    HotkeyBinding binding;
    binding.action = action;
    binding.chord = chord;
    std::string problem;
    binding.valid = parse_chord(chord, binding.modifiers, binding.virtual_key, problem);
    binding.problem = problem;
    bindings.push_back(binding);
  };
  for (const HotkeyField& field : kHotkeyFields) add(field.action, config_.*(field.keyboard));
  window_.apply_hotkeys(bindings);

  // The controller half. Every action with a pad chord that parses becomes a binding; one that does not
  // says why on its row, like a keyboard chord in use by another app. A binding whose buttons contain
  // another's would fire both on the same press, so the later one is refused and said so.
  pad_problems_.clear();
  std::vector<PadBinding> pads;
  for (const std::string& action : all_hotkey_actions()) {
    const std::string chord = pad_chord_for(config_, action);
    if (chord.empty()) continue;
    std::string problem;
    const std::optional<uint32_t> combo = parse_pad_chord(chord, problem);
    if (!combo) {
      pad_problems_[action] = problem;
      continue;
    }
    bool clashes = false;
    for (size_t i = 0; i < pads.size(); ++i) {
      if (!pad_chords_conflict(pads[i].combo, *combo)) continue;
      pad_problems_[action] = std::string("overlaps ") + hotkey_action_name(pads[i].action);
      clashes = true;
      break;
    }
    if (clashes) continue;
    pads.push_back({action, *combo});
  }
  pad_poller_.set_bindings(std::move(pads));
}

void Protocol::set_pad_sinks(PadPoller::ActionSink action, PadPoller::CaptureSink capture) {
  pad_poller_.set_action_sink(std::move(action));
  pad_poller_.set_capture_sink(std::move(capture));
}

void Protocol::mark(const std::string& command, const std::string& label) {
  const std::string kind = marker_kind_for_command(command);
  if (kind.empty()) return;
  std::string session_id;
  SessionMarker marker;
  std::string error;
  if (!host_.add_marker(kind, label, session_id, marker, error) && error != "no session open") {
    BX_LOG_WARN("the %s marker was not indexed: %s", kind.c_str(), error.c_str());
  }
}

std::string Protocol::mark_timeline(const std::string& session_id, const std::string& kind,
                                    const std::string& label, int64_t session_ms, std::string& error) {
  SessionEntry entry;
  if (!load_timeline_entry(session_id, entry, error, "is marked this way")) return std::string();
  const uint32_t tick = entry.started_ms + static_cast<uint32_t>(std::max<int64_t>(0, session_ms));
  SessionMarker marker;
  if (host_.add_marker_at(session_id, kind, label, tick, marker, error)) return marker.id;
  // A closed session has no writer, so its index is written here; the host owns only the open one, and
  // writing that one from this copy would be overwritten at its next chunk.
  if (error != "not the open session") return std::string();
  error.clear();
  if (!session_store_add_marker(entry, kind, label, tick, error)) return std::string();
  Json data = Json::object();
  data.set("id", Json(session_id));
  data.set("at_ms", Json(static_cast<int64_t>(tick)));
  data.set("kind", Json(kind));
  data.set("label", Json(label));
  if (broadcaster) broadcaster(make_event("markers.changed", data));
  return entry.markers.back().id;
}

bool Protocol::read_profiles(Json& profiles) {
  std::string text;
  if (!read_file(profiles_path_, text) || text.empty()) {
    profiles = Json::array();
    return true;
  }
  std::string error;
  if (!Json::parse(text, profiles, error)) {
    BX_LOG_WARN("profiles file unreadable: %s", error.c_str());
    profiles = Json::array();
  }
  // Profiles keep their name, optional auto-switch game list, and capture/encoding patch.
  auto clean_games = [](const Json& list) {
    Json out = Json::array();
    std::set<std::string> seen;
    for (const Json& item : list.items()) {
      const std::string norm = normalized_exe_name(item.as_string());
      if (!norm.empty() && seen.insert(norm).second) out.push(Json(norm));
    }
    return out;
  };
  for (Json& entry : profiles.items()) {
    Json kept = Json::object();
    std::string name = entry["name"].as_string();
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(name.begin());
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
    if (name.size() > 32) name.resize(32);
    if (!name.empty()) kept.set("name", Json(name));
    if (entry.has("games") && entry["games"].is_array()) kept.set("games", clean_games(entry["games"]));
    if (entry.has("patch")) kept.set("patch", entry["patch"]);
    entry = kept;
  }
  return true;
}

bool Protocol::write_profiles(const Json& profiles, std::string& error) {
  if (!write_file_atomic(profiles_path_, profiles.dump(2))) {
    error = "could not write profiles";
    return false;
  }
  return true;
}

Json Protocol::profiles_json() {
  Json profiles;
  const bool exists = fs::exists(profiles_path_);
  if (exists && read_profiles(profiles) && profiles.is_array()) return profiles;
  // First run: four named starting points covering everyday play, long replays, high-fps competitive,
  // and lightweight compact capture.
  struct Seed {
    const char* name;
    int buffer;
    int fps;
    const char* quality;
  };
  const Seed seeds[] = {
      {"Balanced", 60, 60, "high"},
      {"Long Buffer", 180, 60, "high"},
      {"High FPS", 60, 120, "high"},
      {"Compact", 60, 30, "standard"},
  };
  Json seeded = Json::array();
  for (const Seed& seed : seeds) {
    Json patch = Json::object();
    patch.set("buffer_seconds", Json(seed.buffer));
    patch.set("capture_fps", Json(seed.fps));
    patch.set("quality", Json(std::string(seed.quality)));
    patch.set("video_preset", Json(std::string(seed.quality)));
    Json entry = Json::object();
    entry.set("name", Json(std::string(seed.name)));
    entry.set("games", Json::array());
    entry.set("patch", patch);
    seeded.push(entry);
  }
  std::string error;
  write_profiles(seeded, error);
  return seeded;
}

bool Protocol::restore_startup_display_follow(std::string& error) {
  if (!host_.set_capture_follow(true, false, error)) return false;
  follow_display_ = true;
  return true;
}

bool Protocol::begin_restart(std::string& error, bool allow_timeline_boundary) {
  if (host_.recording_busy()) { error = "stop the recording first"; return false; }
  if (!allow_timeline_boundary && host_.timeline_writer_active()) { error = "stop Timeline first"; return false; }
  if (host_.save_busy()) { error = "wait for the save to finish first"; return false; }
  if (!restart_gate_.begin_restart()) { error = "BuffrX is busy or already restarting; try again in a moment"; return false; }
  return true;
}

std::string Protocol::handle(const std::string& payload) {
  Json request;
  std::string parse_error;
  if (!Json::parse(payload, request, parse_error)) {
    Json response = Json::object();
    response.set("id", Json(0));
    response.set("ok", Json(false));
    response.set("error", Json("malformed request: " + parse_error));
    return response.dump();
  }
  const int64_t id = request["id"].as_int(0);
  const std::string command = request["cmd"].as_string();
  const Json args = request["args"];

  const bool protected_command = bx::restart_command_protected(command);
  auto admission = protected_command ? restart_gate_.admit() : bx::RestartGate::Lease();
  if (protected_command && !admission) {
    Json response = Json::object();
    response.set("id", Json(id));
    response.set("ok", Json(false));
    response.set("error", Json("BuffrX is restarting; try again in a moment"));
    return response.dump();
  }

  std::string error;
  Json data;
  const uint32_t asked = tick_ms();
  uint32_t locked = asked;
  const bool needs_lock = command_needs_engine_lock(command);
  try {
    // See command_policy.h: the main thread's tick holds the same lock around its libobs work.
    std::unique_lock<std::mutex> lock(engine_mutex_, std::defer_lock);
    if (needs_lock) lock.lock();
    if (needs_lock && update_shutting_down() && command == "recording.start") {
      error = "BuffrX is restarting to install an update";
    }
    locked = tick_ms();
    if (!error.empty()) {
      data = Json::object();
    } else if (needs_lock) {
      const LockWatch::Scope held(engine_lock_watch(), command);
      data = handle_command(command, args, error);
    } else {
      data = handle_command(command, args, error);
    }
  } catch (const std::exception& exception) {
    error = std::string("engine error: ") + exception.what();
  }
  // The window, the tray and the tick all wait on this lock, so a command that holds it for long is the
  // panel freezing. Written down with its name: "the app stopped responding for a second" then has a
  // cause in the log instead of a guess. A folder picker waits for the person, not the engine.
  const uint32_t waited = locked - asked;
  const uint32_t ran = tick_ms() - locked;
  if (command != "app.pick_folder" && command != "app.pick_file" && command != "import.choose" && (waited > 750 || (needs_lock && ran > 750) || ran > 5000)) {
    BX_LOG_WARN("slow command %s: waited %u ms for the engine, ran %u ms%s", command.c_str(), waited, ran,
                needs_lock ? " holding it" : "");
  }

  Json response = Json::object();
  response.set("id", Json(id));
  response.set("ok", Json(error.empty()));
  if (error.empty()) {
    response.set("data", data);
  } else {
    response.set("error", Json(error));
  }
  return response.dump();
}

namespace {

// The last `max_bytes` of a file, from the start of a line.
std::string log_file_tail(const std::string& path, size_t max_bytes) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) return "";
  const std::streamoff size = in.tellg();
  const std::streamoff from = size > static_cast<std::streamoff>(max_bytes) ? size - static_cast<std::streamoff>(max_bytes) : 0;
  in.seekg(from);
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (from > 0) {
    const size_t newline = text.find('\n');
    text = newline == std::string::npos ? "" : text.substr(newline + 1);
  }
  return text;
}

// Engine log lines at `min_level` and above since `since` (a prefix of a log timestamp, "" for all): the older file first,
// so a run that rotated away its start still reads in order. Private prefixes are replaced, whichever build wrote the line.
std::string engine_log_text(const std::string& data_root, int min_level, const std::string& since, size_t lines,
                            const std::string& file = "engine.log") {
  const std::string base = data_root + fs::kSep + "logs" + fs::kSep + file;
  const std::string text = log_file_tail(base + ".1", 1024 * 1024) + log_file_tail(base, 1024 * 1024);
  return Log::instance().redact(log_filter(text, min_level, since, lines));
}

std::string read_small_file(const std::string& path, size_t max_bytes) { return log_file_tail(path, max_bytes); }

}  // namespace

// One text file a person can paste into an issue: the compatibility report, the problems of the last day, the last lines of
// both logs. Nothing is sent. What it holds went through the same private-prefix replacement as the log, and it leaves out
// what names a game or a person (the config, the hook memory, the share settings).
bool Protocol::logs_bundle(Json& data, std::string& error) {
  Json report = Json::object();
  if (!diagnostics_report(report, error)) return false;
  const std::string now = Log::stamp_text(Log::wall_ms());
  // Three days: a fault is often reported after the weekend it happened.
  const std::string day_ago = Log::stamp_text(Log::wall_ms() - 72ll * 3600 * 1000).substr(0, 16);
  const std::string logs = data_root_ + fs::kSep + "logs" + fs::kSep;
  std::string text;
  text += "BuffrX debug bundle\nmade " + now + ", run " + Log::instance().run_id() + ", BuffrX " + kEngineVersion + "\n";
  text += "Nothing here was sent anywhere. Folder names under your profile are shortened; the settings and state below name no game or window.\n\n";
  // The settings, the state and the machine first: they answer most reports before a log line is read.
  Json settings, state;
  std::string clips_dir;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    const Json config = config_json();
    settings = bundle_settings_json(config);
    state = bundle_state_json(status_json(), config);
    clips_dir = config_.clips_dir;
  }
  text += "== this PC ==\n" + support_machine_text(data_root_, clips_dir) +
          "running as administrator: " + (process_is_elevated() ? "yes" : "no") + "\n\n";
  text += "== state now ==\n" + Log::instance().redact(state.dump(2)) + "\n";
  text += "== settings ==\n" + Log::instance().redact(settings.dump(2)) + "\n";
  Json selftest;
  std::string selftest_error;
  if (Json::parse(read_small_file(data_root_ + fs::kSep + "BuffrX self-test report.json", 64 * 1024), selftest, selftest_error)) {
    text += "== last GPU self-test ==\n" + Log::instance().redact(selftest["about"].as_string()) + "\n";
  } else {
    text += "== last GPU self-test ==\nnever run: Settings > System > GPU self-test\n\n";
  }
  text += "== compatibility report ==\n" + Log::instance().redact(read_small_file(report["file"].as_string(), 64 * 1024)) + "\n";
  text += "== engine log: warnings and errors since " + day_ago + " (last 600 lines) ==\n" + engine_log_text(data_root_, 3, day_ago, 600) + "\n";
  text += "== engine log: the last 400 lines, any level kept in the file ==\n" + engine_log_text(data_root_, 0, "", 400) + "\n";
  // The areas with a file of their own (an area that said nothing has none), and the shell's.
  for (const char* file : {"timeline.log", "media.log", "share.log", "ui.log"}) {
    const std::string area = log_file_tail(logs + file, 256 * 1024);
    if (area.empty()) continue;
    text += std::string("== ") + file + ": the last 80 lines ==\n" + Log::instance().redact(log_filter(area, 0, "", 80)) + "\n";
  }
  text += "== encoder memory (capacity.json) ==\n" + Log::instance().redact(read_small_file(data_root_ + fs::kSep + "capacity.json", 16 * 1024)) + "\n";
  text += "== last libobs crash (driver_crash.json) ==\n" + Log::instance().redact(read_small_file(data_root_ + fs::kSep + "driver_crash.json", 16 * 1024)) + "\n";
  const std::string file = data_root_ + fs::kSep + "BuffrX debug bundle.txt";
  if (!write_file_atomic(file, text)) {
    error = "the bundle could not be written";
    return false;
  }
  BX_LOGT_NOTE("log", "debug bundle written (%zu bytes)", text.size());
  data = Json::object();
  data.set("file", Json(file));
  data.set("bytes", Json(static_cast<int64_t>(text.size())));
  return true;
}

bool Protocol::diagnostics_report(Json& data, std::string& error) {
  CompatFacts facts;
  ObsHost::EncodeCounters before;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    host_.compat_fill(facts);
    facts.buffrx_version = kEngineVersion;
    before = host_.encode_counters();
  }
  facts.hags = facts.hags.empty() ? "unknown" : facts.hags;
  // Read the watcher's last completed window without making the report wait for a sample.
  if (before.active && before.rendered > 0) {
    facts.speed_measured = true;
    facts.speed_rendered = before.rendered;
    facts.speed_encoded = std::min(before.encoded, before.rendered);
  } else {
    facts.speed_note = before.active ? "not measured: waiting for an encoder sample" : "not measured: start the buffer first";
  }
  std::string file;
  std::string summary;
  if (!write_compat_report(data_root_, facts, file, summary, error)) return false;
  BX_LOG_NOTE("compatibility report written");
  data = Json::object();
  data.set("file", Json(file));
  data.set("summary", Json(summary));
  return true;
}

bool Protocol::diagnostics_selftest(Json& data, std::string& error) {
  std::string file;
  const auto progress = [this](int percent) {
    Json event = Json::object();
    event.set("percent", Json(percent));
    if (broadcaster) broadcaster(make_event("diagnostics.progress", event));
  };
  if (!compat_selftest_child(data_root_, file, error, progress)) {
    if (notifier) notifier("GPU self-test failed", error);
    return false;
  }
  BX_LOG_NOTE("self-test report written");
  Json report;
  std::string parse_error;
  SelfTestVerdict verdict;
  if (Json::parse(read_small_file(file, 256 * 1024), report, parse_error)) verdict = selftest_verdict(report["selftest"]);
  else verdict = {false, "The report could not be read."};
  if (notifier) notifier("GPU self-test finished", verdict.line);
  data = Json::object();
  data.set("file", Json(file));
  data.set("passed", Json(verdict.ok));
  data.set("verdict", Json(verdict.line));
  return true;
}

Json Protocol::handle_command(const std::string& command, const Json& args, std::string& error) {
  // The panel asks for the status many times a second: those would fill the recent-lines ring with nothing.
  if (command != "status.get" && command != "config.get") BX_LOG_INFO("command: %s", command.c_str());
  if (command == "hello") {
    Json data = Json::object();
    data.set("protocol", Json(kProtocolVersion));
    data.set("engine", Json(kEngineVersion));
    data.set("obs", Json(host_.obs_version()));
    data.set("data_root", Json(data_root_));
    data.set("portable", Json(portable_));
    data.set("gpu", gpu_json());
    Json capability = Json::array();
    for (const auto& name : capabilities()) capability.push(Json(name));
    data.set("capabilities", capability);
    data.set("max_audio_tracks", Json(kMaxAudioTracks));
    return data;
  }
  if (command == "status.get") return status_json();
  if (command == "config.get") return config_json();
  // {patch:{...}} as docs/protocol.md specifies; a bare object of fields is still accepted (older
  // clients and the acceptance harness send that).
  if (command == "config.set") return apply_patch(args["patch"].is_object() ? args["patch"] : args, error);
  if (command == "encoder.properties") return host_.encoder_properties(args["configured"].as_bool(false));
  if (command == "diagnostics.report") {
    Json report = Json::object();
    if (!diagnostics_report(report, error)) return Json::object();
    // The panel's button asks for the file on the clipboard, so it pastes straight into a chat or an issue.
    if (args["copy"].as_bool(false)) {
      report.set("copied", Json(copy_files_to_clipboard({report["file"].as_string()})));
    }
    return report;
  }
  if (command == "diagnostics.selftest") {
    Json report = Json::object();
    if (!diagnostics_selftest(report, error)) return Json::object();
    if (args["copy"].as_bool(false)) {
      report.set("copied", Json(copy_files_to_clipboard({report["file"].as_string()})));
    }
    return report;
  }
  if (command == "logs.tail") {
    // {level: "debug|info|note|warn|error" (note), since: "2026-11-15 18:00" (all), lines: 200}: the engine log's lines for a
    // client that has no file access (a probe, the editor). Private prefixes are already replaced.
    const int level = args.has("level") ? log_level_rank(args["level"].as_string()) : 2;
    if (level < 0) {
      error = "logs.tail: level is debug, info, note, warn or error";
      return Json::object();
    }
    const size_t lines = static_cast<size_t>(std::max<int64_t>(1, std::min<int64_t>(2000, args["lines"].as_int(200))));
    // {area: "engine" (default) | "timeline" | "media" | "share" | "ui"}: which log file.
    const std::string area = args["area"].as_string("engine");
    if (area != "engine" && area != "timeline" && area != "media" && area != "share" && area != "ui") {
      error = "logs.tail: area is engine, timeline, media, share or ui";
      return Json::object();
    }
    Json out = Json::object();
    out.set("text", Json(engine_log_text(data_root_, level, args["since"].as_string(), lines, area + ".log")));
    out.set("run", Json(Log::instance().run_id()));
    out.set("detail_seconds_left", Json(Log::instance().detail_seconds_left()));
    return out;
  }
  if (command == "logs.detail") {
    // {minutes: 0..720}: info lines go to the engine log for that long, then it turns itself off. 0 ends it.
    const int minutes = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(720, args["minutes"].as_int(0))));
    Log::instance().set_detail(minutes);
    Json out = Json::object();
    out.set("detail_seconds_left", Json(Log::instance().detail_seconds_left()));
    return out;
  }
  if (command == "logs.bundle") {
    Json bundle = Json::object();
    if (!logs_bundle(bundle, error)) return Json::object();
    if (args["copy"].as_bool(false)) bundle.set("copied", Json(copy_files_to_clipboard({bundle["file"].as_string()})));
    return bundle;
  }
  if (command == "encoder.set") {
    // One advanced encoder knob, by its libobs setting name: exactly what encoder.properties listed.
    const std::string name = args["name"].as_string();
    if (name.empty()) {
      error = "encoder.set needs a setting name";
      return Json::object();
    }
    Json patch = Json::object();
    Json options = config_.encoder_options;
    options.set(name, args.has("value") ? args["value"] : Json());
    patch.set("encoder_options", options);
    patch.set("encoder_mode", Json("custom"));  // a row set by hand is the person's own choice
    patch.set("video_preset", Json("custom"));
    apply_patch(patch, error);
    if (!error.empty()) return Json::object();
    return host_.encoder_properties(true);
  }
  if (command == "config.reset") {
    Config defaults;
    apply_first_run_audio(defaults);
    apply_path_defaults(defaults, data_root_);
    return apply_patch(config_to_json(defaults), error);
  }

  if (command == "sources.displays") {
    Json array = Json::array();
    for (const auto& display : host_.displays()) {
      Json entry = Json::object();
      entry.set("id", Json(display.id));
      entry.set("name", Json(display.name));
      entry.set("device", Json(display.device));
      entry.set("width", Json(display.width));
      entry.set("height", Json(display.height));
      entry.set("primary", Json(display.primary));
      array.push(entry);
    }
    return array;
  }
  if (command == "sources.windows") {
    Json array = Json::array();
    for (const auto& window : host_.windows()) {
      Json entry = Json::object();
      entry.set("id", Json(window.title));
      entry.set("name", Json(window.label));
      entry.set("exe", Json(window.exe));
      entry.set("minimized", Json(window.minimized));
      array.push(entry);
    }
    return array;
  }
  if (command == "sources.games") {
    Json array = Json::array();
    for (const auto& window : host_.game_windows()) {
      Json entry = Json::object();
      entry.set("title", Json(window.title));
      entry.set("name", Json(window.label));
      array.push(entry);
    }
    return array;
  }
  if (command == "capture.set") {
    Json patch = Json::object();
    if (args.has("mode")) patch.set("capture_mode", Json(args["mode"].as_string("display")));
    if (args.has("display_id")) patch.set("display_id", Json(static_cast<int64_t>(args["display_id"].as_int(0))));
    if (args.has("display_name")) patch.set("display_name", Json(args["display_name"].as_string()));
    if (args.has("capture_all_displays")) patch.set("capture_all_displays", Json(args["capture_all_displays"].as_bool()));
    if (args.has("window_id")) patch.set("window_id", Json(args["window_id"].as_string()));
    if (args.has("window_name")) patch.set("window_name", Json(args["window_name"].as_string()));
    if (args.has("game_title")) patch.set("game_title", Json(args["game_title"].as_string()));
    // The detection switches travel with the target in one patch: picking a window sent them as a second command, and the
    // game poll in between put the capture back on the display (or left a held game under a window pick).
    if (args.has("auto_game_capture")) patch.set("auto_game_capture", Json(args["auto_game_capture"].as_bool(true)));
    if (args.has("game_only")) patch.set("game_only", Json(args["game_only"].as_bool(false)));
    // An explicit choice is a fresh ask: a display the device refused before must not be suppressed by the retry
    // cap, even when the card clicked is the one already saved.
    // Where the desktop's own dialog picks the window, a window with no id is "ask me again".
    const bool window_again = args.has("window_id") && args["window_id"].as_string().empty() && config_.capture_mode == "window" &&
                              !captures_window_by_id();
    if (args.has("display_id") || args.has("display_name") || window_again) {
      host_.retry_display_device();
      pick_screens_again(false);
      if (!captures_window_by_id()) host_.make_capture_again();
    }
    apply_patch(patch, error);
    if (!error.empty()) return Json::object();
    return status_json();
  }

  if (command == "buffer.start") {
    launch_quiet_.cancel();  // a press starts it now
    // Games only with no game on screen: the start is armed, and the buffer begins on the next game.
    if (game_wait_ || wait_for_game_instead(start_on_running_game())) {
      if (broadcaster) broadcaster(make_event("status", status_json()));
      return status_json();
    }
    poll_audio(tick_ms());  // the Current game slot's target is ready when the pipeline is built
    pick_screens_again(true);
    host_.allow_video_init_now();  // a press may try the graphics device once, even inside the backoff
    host_.retry_refused_encoders();
    // A start that is only waiting for its first frame is accepted: the intent is recorded and the
    // watchdog starts the ring when the source has a frame (status reads buffer_state "starting").
    std::string start_error;
    if (!host_.start_buffer(start_error) && host_.stats().buffer_state != "starting") {
      error = start_error;
      return Json::object();
    }
    if (broadcaster) broadcaster(make_event("status", status_json()));
    return status_json();
  }
  if (command == "buffer.stop") {
    game_wait_ = false;
    launch_quiet_.cancel();
    stop_buffer_with_timeline(host_);
    if (broadcaster) broadcaster(make_event("status", status_json()));
    return status_json();
  }
  if (command == "buffer.save") {
    const int seconds = static_cast<int>(args["seconds"].as_int(config_.buffer_seconds));
    const int code = host_.save_clip(seconds, error);
    if (code != 0) return Json::object();
    mark(command, std::to_string(seconds) + " s");
    Json data = Json::object();
    data.set("queued", Json(true));
    data.set("seconds", Json(seconds));
    return data;
  }
  if (command == "recording.start") {
    // The record key, whatever asked for it, starts or stops a standalone recording.
    record_pressed(error);
    return status_json();
  }
  if (command == "recording.stop") {
    // A stop affects the manual recording only, regardless of Timeline state.
    const bool was_recording = host_.stats().recording;
    host_.stop_recording();
    if (was_recording && broadcaster) broadcaster(make_event("recording.changed", Json(false)));
    return status_json();
  }
  if (command == "screenshot.take") {
    std::string path;
    // The dispatcher holds no lock for this command; the format is read under it and the marker
    // is left under it, around the capture phase take_screenshot locks itself.
    std::string format;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      format = args["format"].as_string(config_.screenshot_format);
    }
    if (!take_screenshot(format, path, error)) return Json::object();
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      mark(command, file_name_of(path));
    }
    Json data = Json::object();
    data.set("file", Json(path));
    return data;
  }

  if (command == "clips.list") {
    // Clips only: manual recordings live in the Recordings list and tab (recordings.list).
    // Phase 0.8: each part is timed, and a list over 200 ms says where its time went.
    const auto started = std::chrono::steady_clock::now();
    auto ms_since = [](std::chrono::steady_clock::time_point at) {
      return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - at).count();
    };
    std::vector<MediaItem> clips = list_clips();
    const double listed_ms = ms_since(started);
    // The listing decodes no thumbnail: the ones on disk are attached, and each card the panel draws
    // without one asks for it (clips.thumbnail). Decoding here cost 195-673 ms of every 230-clip list.
    library_annotate(clips, 0);
    const double total_ms = ms_since(started);
    if (total_ms > 200.0) {
      BX_LOG_WARN("clips.list took %.0f ms for %d clips: listing %.0f, thumbnails %.0f", total_ms,
                  static_cast<int>(clips.size()), listed_ms, total_ms - listed_ms);
    }
    return media_json(clips, true);
  }
  if (command == "recordings.list") {
    const auto started = std::chrono::steady_clock::now();
    std::vector<MediaItem> recordings = list_recordings();
    // Like clips.list, no thumbnail is decoded in the list: each card asks for its own as it draws.
    library_annotate(recordings, 0);
    const double total_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    if (total_ms > 200.0) {
      BX_LOG_WARN("recordings.list took %.0f ms for %d recordings", total_ms, static_cast<int>(recordings.size()));
    }
    return media_json(recordings, true);
  }
  if (command == "clips.thumbnail") {
    // One clip's thumbnail, generated on demand because its card is on screen.
    if (!library_owns_path(args["file"].as_string())) {
      error = "that file is not in the BuffrX library";
      return Json::object();
    }
    std::string reason;
    const std::string thumbnail = ensure_thumbnail(args["file"].as_string(), &reason);
    // The media lock's own answer is passed on, because it is the one failure the card retries: any
    // other reason is final and the card keeps its film icon.
    if (thumbnail.empty() && reason.find("busy") != std::string::npos) error = reason;
    Json data = Json::object();
    data.set("thumbnail", Json(thumbnail));
    return data;
  }
  if (command == "clips.frames") {
    // The share sheet's looping preview: stills across one clip, made on the lock-free worker.
    if (!library_owns_path(args["file"].as_string())) {
      error = "that file is not in the BuffrX library";
      return Json::object();
    }
    Json frames = Json::array();
    for (const std::string& frame : ensure_preview_frames(args["file"].as_string())) frames.push(Json(frame));
    Json data = Json::object();
    data.set("frames", frames);
    return data;
  }
  if (command == "screenshots.list") {
    std::vector<MediaItem> shots = list_screenshots();
    // The same budget clips.list passes: a few 480 px thumbnails up front, so the rail never ships
    // multi-MB PNGs to the page.
    library_annotate(shots, thumbnail_budget(kDefaultVisibleCards, static_cast<int>(shots.size())));
    return media_json(shots, true);
  }
  if (command == "storage.usage") {
    int64_t clips_bytes = 0, screenshots_bytes = 0;
    int clip_count = 0, screenshot_count = 0;
    library_storage_usage(clips_bytes, screenshots_bytes, clip_count, screenshot_count);
    int64_t recordings_bytes = 0, sessions_bytes = 0;
    int recordings_count = 0, sessions_count = 0;
    library_recordings_usage(recordings_bytes, recordings_count);
    library_sessions_usage(sessions_bytes, sessions_count);
    Json result = Json::object();
    result.set("clips_bytes", Json(clips_bytes));
    result.set("clips_count", Json(clip_count));
    result.set("screenshots_bytes", Json(screenshots_bytes));
    result.set("screenshots_count", Json(screenshot_count));
    result.set("recordings_bytes", Json(recordings_bytes));
    result.set("recordings_count", Json(recordings_count));
    result.set("sessions_bytes", Json(sessions_bytes));
    result.set("sessions_count", Json(sessions_count));
    result.set("sessions_root", Json(session_store_root()));
    result.set("free_bytes", Json(volume_free_bytes(config_.clips_dir)));
    result.set("clips_dir", Json(config_.clips_dir));
    result.set("screenshots_dir", Json(config_.screenshots_dir));
    return result;
  }
  if (command == "sessions.list") {
    Json result = Json::object();
    Json sessions = Json::array();
    for (const SessionEntry& entry : session_store_load(error)) {
      Json s = Json::object();
      s.set("id", Json(entry.id));
      s.set("kind", Json(entry.kind));
      s.set("app_id", Json(entry.app_id));
      s.set("profile", Json(entry.profile));
      s.set("started_ms", Json(static_cast<int64_t>(entry.started_ms)));
      s.set("ended_ms", Json(static_cast<int64_t>(entry.ended_ms)));
      s.set("closed", Json(entry.closed));
      s.set("hdr", Json(entry.hdr));
      s.set("interrupted", Json(entry.interrupted));
      s.set("bytes", Json(entry.bytes()));
      s.set("chunk_count", Json(static_cast<int64_t>(entry.chunks.size())));
      s.set("marker_count", Json(static_cast<int64_t>(entry.markers.size())));
      sessions.push(std::move(s));
    }
    result.set("sessions", std::move(sessions));
    return result;
  }
  if (command == "session.get") {
    const std::string id = args.has("id") ? args["id"].as_string() : "";
    SessionEntry entry;
    if (!session_store_load_one(id, entry, error)) return Json::object();
    Json result = Json::object();
    result.set("id", Json(entry.id));
    result.set("kind", Json(entry.kind));
    result.set("app_id", Json(entry.app_id));
    result.set("profile", Json(entry.profile));
    result.set("started_ms", Json(static_cast<int64_t>(entry.started_ms)));
    result.set("ended_ms", Json(static_cast<int64_t>(entry.ended_ms)));
    result.set("closed", Json(entry.closed));
    result.set("hdr", Json(entry.hdr));
    result.set("interrupted", Json(entry.interrupted));
    result.set("bytes", Json(entry.bytes()));
    result.set("chunk_count", Json(static_cast<int64_t>(entry.chunks.size())));
    result.set("marker_count", Json(static_cast<int64_t>(entry.markers.size())));
    Json chunks = Json::array();
    for (const SessionChunk& chunk : entry.chunks) {
      Json c = Json::object();
      c.set("file", Json(chunk.file));
      c.set("bytes", Json(chunk.bytes));
      c.set("start_ms", Json(static_cast<int64_t>(chunk.start_ms)));
      c.set("end_ms", Json(static_cast<int64_t>(chunk.end_ms)));
      chunks.push(std::move(c));
    }
    result.set("chunks", std::move(chunks));
    Json markers = Json::array();
    for (const SessionMarker& marker : entry.markers) {
      Json m = Json::object();
      m.set("marker_id", Json(marker.id));
      m.set("at_ms", Json(static_cast<int64_t>(marker.at_ms)));
      m.set("kind", Json(marker.kind));
      m.set("label", Json(marker.label));
      markers.push(std::move(m));
    }
    result.set("markers", std::move(markers));
    return result;
  }
  if (command == "timeline.get") {
    // A bounded snapshot of the Timeline's own store, for the preview to refresh while it plays. Every
    // time is the session's own clock - milliseconds since it began - because the index keeps absolute
    // tick times no client can interpret. Only published chunks are footage: the newest one's writer
    // still holds its file, so it never moves `available_end_ms`.
    Json data = Json::object();
    int minutes = 0;
    std::string state;
    ObsHost::LiveChunk live;
    std::string live_session;
    bool waiting_for_session = false;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      minutes = config_.timeline_minutes;
      state = timeline_state_id(host_.timeline_state());
      live = host_.live_chunk();
      if (host_.timeline_writer_active()) live_session = host_.current_session_id();
      // Until the writer's session is open, an older one is never offered in its place, whether the writer is about to
      // start or is being rebuilt for the new game (the encoders change as a game is captured).
      waiting_for_session = minutes > 0 && host_.buffer_wanted() && live_session.empty() &&
                            (state == "writing" || state == "stopped" || state == "paused_rebuild");
    }
    data.set("enabled", Json(minutes > 0));
    data.set("state", Json(state));
    data.set("minutes", Json(minutes));
    // The chunk a writer holds right now is not footage yet, but its flushed fragments are: the preview
    // reads them by byte range so live play is one fragment behind, not one chunk.
    data.set("chunk_seconds", Json(live.chunk_seconds));
    data.set("current_session", Json(live_session));

    std::string load_error;
    std::vector<SessionEntry> sessions;
    const std::string asked = args.has("session") ? args["session"].as_string() : "";
    // `list:false` with a session: the page's every-second refresh reads that one index, not every
    // session's, and keeps the list it already has (it asks for the list again every few polls).
    const bool listed = asked.empty() || !args.has("list") || args["list"].as_bool(true);
    const DirListing chunk_listing;
    if (listed) {
      for (SessionEntry& entry : session_store_load(load_error)) {
        if (entry.kind == "timeline") sessions.push_back(std::move(entry));
      }
    } else {
      SessionEntry one;
      std::string one_error;
      if (session_store_load_one(asked, one, one_error, chunk_listing) && one.kind == "timeline") {
        sessions.push_back(std::move(one));
      }
    }
    if (listed) {
      Json list = Json::array();
      for (const SessionEntry& entry : sessions) {
        size_t published = 0;
        for (const SessionChunk& chunk : entry.chunks) {
          if (chunk.published) ++published;
        }
        const int64_t ended_at =
            entry.closed && entry.ended_ms >= entry.started_ms
                ? entry.started_at + static_cast<int64_t>(static_cast<uint32_t>(entry.ended_ms - entry.started_ms)) / 1000
                : 0;
        Json summary = Json::object();
        summary.set("id", Json(entry.id));
        // The first game captured in it names the session; a desktop-only session has no title of its own.
        std::string title;
        for (const SessionMarker& marker : entry.markers) {
          if (marker.kind == "game" && !marker.label.empty()) {
            title = marker.label;
            break;
          }
        }
        summary.set("title", Json(title));
        summary.set("started_at", Json(entry.started_at));
        summary.set("ended_at", Json(ended_at));
        summary.set("bytes", Json(entry.bytes()));
        summary.set("published_chunks", Json(static_cast<int64_t>(published)));
        // How much footage is still in the session, from its index alone: the panel's cards say how long a
        // session is, and a session whose writer has not published a chunk yet is zero seconds of it. The
        // disk is checked for the session that is played, never for every session listed.
        int64_t span_start = 0, span_end = 0, span_bytes = 0;
        timeline_published_span(entry, span_start, span_end, span_bytes);
        summary.set("duration_ms", Json(span_end > span_start ? span_end - span_start : 0));
        summary.set("hdr", Json(entry.hdr));
        list.push(std::move(summary));
      }
      data.set("sessions", std::move(list));
    }

    const SessionEntry* selected = timeline_choose_session(sessions, asked, live_session, waiting_for_session);
    if (!asked.empty() && !selected) {
      error = "no such timeline session";
      return Json::object();
    }
    int64_t available_start = 0, available_end = 0, bytes = 0;
    Json chunks = Json::array();
    bool unchanged = false;
    if (selected) {
      // A chunk named here must open. A published chunk whose file was deleted, pruned or moved is not
      // footage any more: it is left out of the list and out of the span - so `available_start_ms` and
      // `available_end_ms` stay true - and said once in the log. Leaving it in would give the page a
      // segment that never decodes and a save a file FFmpeg cannot open.
      const std::vector<size_t> playable = timeline_playable_chunks(*selected, chunk_listing);
      timeline_published_span(*selected, playable, available_start, available_end, bytes);
      size_t published = 0;
      for (const SessionChunk& chunk : selected->chunks) {
        if (chunk.published) ++published;
      }
      if (playable.size() != published) {
        BX_LOG_WARN("%d published chunk(s) of %s are no longer on disk and are not offered as footage",
                    static_cast<int>(published - playable.size()), selected->id.c_str());
      }
      // A page that already holds this exact list (`have_revision`) is not sent it again, twice a second in Live.
      const std::string revision = timeline_chunks_revision(*selected, playable);
      unchanged = args.has("have_revision") && args["have_revision"].as_string() == revision;
      data.set("chunks_revision", Json(revision));
      for (size_t index : playable) {
        if (unchanged) break;
        const SessionChunk& chunk = selected->chunks[index];
        const int64_t chunk_start = timeline_session_ms(chunk.start_ms, selected->started_ms);
        const int64_t chunk_end = timeline_session_ms(chunk.end_ms, selected->started_ms);
        Json c = Json::object();
        c.set("file", Json(chunk.file));
        c.set("start_ms", Json(chunk_start));
        c.set("end_ms", Json(chunk_end));
        c.set("duration_ms", Json(chunk_end > chunk_start ? chunk_end - chunk_start : 0));
        c.set("bytes", Json(chunk.bytes));
        c.set("epoch", Json(static_cast<int64_t>(chunk.epoch)));
        c.set("published", Json(true));
        chunks.push(std::move(c));
      }
      if (!live.file.empty() && live_session == selected->id) {
        Json l = Json::object();
        l.set("file", Json(live.file));
        l.set("start_ms", Json(timeline_session_ms(live.start_ms, selected->started_ms)));
        l.set("bytes", Json(live.bytes));
        data.set("live", std::move(l));
      }
    }
    data.set("session", Json(selected ? selected->id : std::string()));
    data.set("hdr", Json(selected ? selected->hdr : false));
    data.set("available_start_ms", Json(available_start));
    data.set("available_end_ms", Json(available_end));
    data.set("bytes", Json(bytes));
    if (unchanged) data.set("chunks_unchanged", Json(true));
    else data.set("chunks", std::move(chunks));
    if (!load_error.empty()) BX_LOG_WARN("the timeline listing was incomplete: %s", load_error.c_str());
    return data;
  }
  if (command == "timeline.poster") {
    // One picture for a session's card in the panel's Timeline tab: the middle of its surviving footage,
    // cut and cached through the strip's own path (timeline_thumbs.h), so a card costs one decode and then
    // one stat. File work, outside the engine lock, and bounded by the media lock's deadline.
    const std::string id = args.has("session") ? args["session"].as_string() : "";
    if (id.empty()) {
      error = "timeline.poster needs a session";
      return Json::object();
    }
    SessionEntry entry;
    if (!load_timeline_entry(id, entry, error, "has a poster")) return Json::object();
    const auto on_disk = [](const std::string& file) {
      return fs::exists(file);
    };
    const std::vector<size_t> playable = timeline_playable_chunks(entry, DirListing());
    const std::vector<TimelineThumbSpan> spans = timeline_thumb_spans(entry, playable);
    int64_t span_start = 0, span_end = 0, span_bytes = 0;
    timeline_published_span(entry, playable, span_start, span_end, span_bytes);
    if (span_end <= span_start) {
      error = "that timeline session has no footage left";
      return Json::object();
    }
    const int64_t at_ms = span_start + (span_end - span_start) / 2;
    const std::vector<TimelineThumb> plan = timeline_thumb_plan(spans, {at_ms}, span_start, span_end);
    if (plan.empty()) {
      error = "that timeline session has no footage left";
      return Json::object();
    }
    const std::string directory = session_thumbs_dir(entry.id);
    fs::make_dir(directory);
    const TimelineThumb& thumb = plan.front();
    const std::string file = directory + fs::kSep + thumb.name;
    bool ready = on_disk(file);  // the cache is the picture: a repeat is this stat and nothing else
    std::string make_error;
    if (!ready) {
      const std::string& source = entry.chunks[thumb.chunk_index].file;
      if (check_clip_file(source).has_video_track) {
        media_thumbnail(source, file, kTimelineThumbWidth, static_cast<double>(thumb.offset_ms) / 1000.0,
                        make_error);
        ready = on_disk(file);
      }
    }
    if (!ready) {
      // A busy media lock is passed on as itself: the card retries that answer and no other.
      error = make_error.find("busy") != std::string::npos ? make_error : "the poster could not be made";
      return Json::object();
    }
    Json data = Json::object();
    data.set("session", Json(entry.id));
    data.set("file", Json(file));
    data.set("at_ms", Json(at_ms));
    return data;
  }
  if (command == "timeline.edit") {
    std::lock_guard<std::mutex> editor_gate(timeline_editor_gate_);
    const std::string id = args["session"].as_string();
    if (id.empty()) {
      error = "timeline.edit needs a session";
      return Json::object();
    }
    if (timeline_erasing_ == id) {
      // An erase of this footage is already under way and has let go of the gate to wait for its files.
      // Opening an editor on it now would hold a lease on files that are being deleted.
      error = "that footage is being erased; try again in a moment";
      return Json::object();
    }
    SessionEntry entry;
    if (!load_timeline_entry(id, entry, error, "opens this way")) return Json::object();
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      if (host_.timeline_writer_active() && host_.current_session_id() == id) {
        error = "Live footage is not editable yet. Trim it in Timeline and save a clip.";
        return Json::object();
      }
    }
    // Protect the handoff before the editor starts. The editor renews this owner-scoped lease while
    // its sequence uses the footage; an editor that never starts lets it expire on its own.
    Json lease = Json::object();
    lease.set("session", Json(id));
    lease.set("owner", Json("editor:" + id));
    lease.set("start_ms", Json(static_cast<int64_t>(0)));
    lease.set("end_ms", Json(static_cast<int64_t>(315360000000LL)));
    handle_command("timeline.pin", lease, error);
    if (!error.empty()) return Json::object();
    const std::vector<std::string> files{session_media_dir(id)};
    Json data = Json::object();
    data.set("session", Json(id));
    if (editor_router && editor_router(files, false)) {
      data.set("forwarded", Json(true));
      return data;
    }
    unsigned long pid = 0;
    if (!launch_editor(files, data_root_, pid, false)) {
      // The lease keeps this session's chunks pinned for its ten minutes, and its owner is how it is freed:
      // an editor that never opened must not leave the footage locked against erase.
      Json release = Json::object();
      release.set("owner", Json("editor:" + id));
      std::string ignored;
      handle_command("timeline.unpin", release, ignored);
      error = "the editor could not be started";
      return Json::object();
    }
    data.set("pid", Json(static_cast<int64_t>(pid)));
    return data;
  }
  if (command == "timeline.edit_source") {
    const std::string id = args["session"].as_string();
    if (id.empty()) {
      error = "timeline.edit_source needs a session";
      return Json::object();
    }
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      if (host_.timeline_writer_active() && host_.current_session_id() == id) {
        error = "Live footage is not editable yet. Trim it in Timeline and save a clip.";
        return Json::object();
      }
    }
    SessionEntry entry;
    if (!load_timeline_entry(id, entry, error, "opens this way")) return Json::object();
    for (const SessionChunk& chunk : entry.chunks) {
      if (chunk.published && !fs::exists(chunk.file)) {
        error = "a timeline chunk is no longer on disk: " + chunk.file;
        return Json::object();
      }
    }
    Json get = Json::object();
    get.set("session", Json(id));
    get.set("list", Json(false));
    Json data = handle_command("timeline.get", get, error);
    if (error.empty() && data["chunks"].items().empty()) error = "that timeline session has no footage left";
    return data;
  }
  if (command == "timeline.preview") {
    // The ordinary preview window, playing a session instead of a file. The session's media folder is the
    // handle: `editor.open` forwards it unchanged to a window that is already open, and the page recognises
    // it as a session (ui/src/views/Preview.tsx). The folder is under the data root, which the editor's
    // media scheme already serves.
    const std::string id = args.has("session") ? args["session"].as_string() : "";
    if (id.empty()) {
      error = "timeline.preview needs a session";
      return Json::object();
    }
    SessionEntry entry;
    if (!load_timeline_entry(id, entry, error, "opens this way")) return Json::object();
    if (timeline_playable_chunks(entry, DirListing()).empty()) {
      error = "that timeline session has no footage left";
      return Json::object();
    }
    const std::vector<std::string> files{session_media_dir(entry.id)};
    Json data = Json::object();
    data.set("session", Json(entry.id));
    if (editor_router && editor_router(files, true)) {
      data.set("forwarded", Json(true));
      return data;
    }
    unsigned long pid = 0;
    if (!launch_editor(files, data_root_, pid, true)) {
      error = "the preview could not be started";
      return Json::object();
    }
    data.set("pid", Json(static_cast<int64_t>(pid)));
    return data;
  }
  if (command == "timeline.open") {
    // The fullscreen overlay on a chosen session, which is only what the preview's Trim reaches: reading a
    // session's footage never leaves the ordinary preview window.
    const std::string id = args.has("session") ? args["session"].as_string() : "";
    if (!open_timeline_preview(id, error)) return Json::object();
    Json data = Json::object();
    data.set("session", Json(id));
    data.set("opened", Json(true));
    return data;
  }
  if (command == "timeline.thumbs") {
    // The preview's strip: one JPEG per requested moment, cut from the published chunk that holds it and
    // written under the session's own `thumbs` folder. File work only, and outside the engine lock
    // (command_policy.h); the media lock already bounds the decode and gives it a deadline, so a strip that
    // cannot be made costs a strip cell, never a stalled engine. At most kTimelineThumbsDecoded new pictures
    // per call: the first refresh of a long strip is short, and the rest arrives on the next poll.
    std::string session_id = args.has("session") ? args["session"].as_string() : "";
    if (session_id.empty()) {
      std::string list_error;
      for (const SessionEntry& candidate : session_store_load(list_error)) {
        if (candidate.kind != "timeline") continue;
        session_id = candidate.id;
        break;
      }
    }
    std::vector<int64_t> times;
    const bool asked_times = args.has("times_ms") && args["times_ms"].is_array();
    if (asked_times) {
      for (const Json& item : args["times_ms"].items()) {
        if (!item.is_number()) continue;
        times.push_back(item.as_int(0));
        if (times.size() >= kTimelineThumbsPerCall) break;  // 24 is what one strip may ask for
      }
    } else {
      error = "timeline.thumbs needs times_ms";
      return Json::object();
    }
    if (session_id.empty()) {
      // Nothing has been recorded yet: no session is not a failure, it is an empty strip.
      Json data = Json::object();
      data.set("session", Json(std::string()));
      data.set("thumbs", Json::array());
      return data;
    }
    SessionEntry entry;
    if (!load_timeline_entry(session_id, entry, error, "has thumbnails")) return Json::object();
    // Only a published chunk that is still on disk may be decoded: an unpublished one is being written, and
    // a missing one has nothing to read. A gap between two chunks names no picture.
    const auto on_disk = [](const std::string& file) {
      return fs::exists(file);
    };
    const std::vector<size_t> playable = timeline_playable_chunks(entry, DirListing());
    const std::vector<TimelineThumbSpan> spans = timeline_thumb_spans(entry, playable);
    int64_t span_start = 0, span_end = 0, span_bytes = 0;
    timeline_published_span(entry, playable, span_start, span_end, span_bytes);
    const std::vector<TimelineThumb> plan = timeline_thumb_plan(spans, times, span_start, span_end);
    const std::string directory = session_thumbs_dir(entry.id);
    // Its parent is the session's own folder, which exists: one level, never a tree invented somewhere else.
    if (!plan.empty()) fs::make_dir(directory);
    size_t made = 0;
    Json list = Json::array();
    for (const TimelineThumb& thumb : plan) {
      const std::string file = directory + fs::kSep + thumb.name;
      bool ready = on_disk(file);  // the picture is the cache: a repeat costs this stat and nothing else
      if (!ready && made < kTimelineThumbsDecoded) {
        ++made;
        const std::string& source = entry.chunks[thumb.chunk_index].file;
        // The engine's own container check before any decoder sees the file, as the library does: a chunk
        // recovered from a crashed session can be half a container, and FFmpeg's demuxer does not survive
        // one. The frame is at the requested offset inside that chunk, never inside the session.
        if (check_clip_file(source).has_video_track) {
          std::string make_error;
          media_thumbnail(source, file, kTimelineThumbWidth, static_cast<double>(thumb.offset_ms) / 1000.0,
                          make_error);
          ready = on_disk(file);
        }
      }
      if (!ready) continue;  // silent: a cell with no picture is the answer, never a failed command
      Json item = Json::object();
      item.set("at_ms", Json(thumb.at_ms));
      item.set("file", Json(file));
      list.push(std::move(item));
    }
    Json data = Json::object();
    data.set("session", Json(entry.id));
    data.set("thumbs", std::move(list));
    return data;
  }
  if (command == "timeline.loudness") {
    // The bar's loud moments: one byte per second of each published chunk, read from its sound once and kept
    // beside the chunk's thumbnails (timeline_loudness.h). File work, outside the engine lock like the
    // thumbnails; at most kTimelineLoudnessPerCall new chunks are read per call, near the playhead first, and `pending`
    // says how many are still unread, so the page asks again until it is zero.
    std::string session_id = args.has("session") ? args["session"].as_string() : "";
    if (session_id.empty()) {
      Json data = Json::object();
      data.set("session", Json(std::string()));
      data.set("chunks", Json::array());
      data.set("pending", Json(0));
      return data;
    }
    SessionEntry entry;
    if (!load_timeline_entry(session_id, entry, error, "has levels")) return Json::object();
    const auto on_disk = [](const std::string& file) {
      return fs::exists(file);
    };
    std::vector<size_t> playable = timeline_playable_chunks(entry, DirListing());
    // The page asks for the stretch it is drawing (and a view of margin either side), not the whole session: a two-hour
    // session is 1440 chunks, and reading every one's cache and sound on each call is work for a bar that shows a few minutes.
    if (args.has("from_ms") && args.has("to_ms")) {
      const int64_t from_ms = args["from_ms"].as_int(0), to_ms = args["to_ms"].as_int(0);
      playable.erase(std::remove_if(playable.begin(), playable.end(),
                                    [&](size_t index) {
                                      const SessionChunk& chunk = entry.chunks[index];
                                      return timeline_session_ms(chunk.end_ms, entry.started_ms) < from_ms ||
                                             timeline_session_ms(chunk.start_ms, entry.started_ms) > to_ms;
                                    }),
                     playable.end());
    }
    const std::string directory = session_thumbs_dir(entry.id);
    if (!playable.empty()) fs::make_dir(directory);
    size_t made = 0, pending = 0;
    Json list = Json::array();
    std::vector<int64_t> starts;
    starts.reserve(playable.size());
    for (size_t index : playable) starts.push_back(timeline_session_ms(entry.chunks[index].start_ms, entry.started_ms));
    const int64_t preferred = args.has("at_ms") ? args["at_ms"].as_int(-1) : -1;
    for (size_t at : timeline_loudness_order(starts, preferred)) {
      const SessionChunk& chunk = entry.chunks[playable[at]];
      const std::string cache = directory + fs::kSep + timeline_thumb_key(chunk.file) + ".lv";
      std::vector<uint8_t> levels;
      bool have = false;
      if (on_disk(cache)) {
        std::ifstream in(cache, std::ios::binary);
        levels.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        have = !levels.empty();
        // An empty cache is what a full disk or a crash left: read again rather than trusted for ever.
        if (!have) fs::remove_file(cache);
      }
      if (!have && made < kTimelineLoudnessPerCall) {
        ++made;
        if (check_clip_file(chunk.file).has_video_track) {
          std::vector<float> rms;
          std::string read_error;
          if (media_loudness(chunk.file, rms, read_error)) {
            levels = timeline_loudness_bytes(rms);
            // Whole or not at all: a reader never meets half a file, and a failed write is just not cached.
            if (!write_file_atomic(cache, std::string(levels.begin(), levels.end()))) {
              BX_LOG_WARN("the loudness of %s could not be cached", chunk.file.c_str());
            }
            have = !levels.empty();
          }
        }
      }
      if (!have) {
        ++pending;
        continue;
      }
      Json item = Json::object();
      item.set("start_ms", Json(static_cast<int64_t>(timeline_session_ms(chunk.start_ms, entry.started_ms))));
      Json values = Json::array();
      for (uint8_t level : levels) values.push(Json(static_cast<int64_t>(level)));
      item.set("levels", std::move(values));
      list.push(std::move(item));
    }
    Json data = Json::object();
    data.set("session", Json(entry.id));
    data.set("bucket_ms", Json(kTimelineLoudnessBucketMs));
    data.set("chunks", std::move(list));
    data.set("pending", Json(static_cast<int64_t>(pending)));
    return data;
  }
  if (command == "timeline.pin") {
    // A bounded lease on a range: a preview, a selection or an export asks retention to keep the files it
    // reads for ten minutes and renews it while it still needs them. The lease is the owner's: a second pin
    // from the same owner on the same session renews rather than stacks.
    const std::string asked = args.has("session") ? args["session"].as_string() : "";
    // Clamped before the session's start is added: a hand-written or hostile millisecond count would
    // overflow that sum and land a lease on footage nobody asked for.
    const int64_t start_ms = std::clamp<int64_t>(args["start_ms"].as_int(-1), 0, UINT32_MAX);
    const int64_t end_ms = std::clamp<int64_t>(args["end_ms"].as_int(-1), 0, UINT32_MAX);
    if (end_ms <= start_ms) {
      error = "the range is empty";
      return Json::object();
    }
    std::string session_id = asked;
    if (session_id.empty()) {
      std::string list_error;
      for (const SessionEntry& candidate : session_store_load(list_error)) {
        if (candidate.kind != "timeline") continue;
        session_id = candidate.id;
        break;
      }
    }
    if (session_id.empty()) {
      error = "there is no timeline footage to pin";
      return Json::object();
    }
    // The number the lease is checked against, read before the index: a removal that begins or ends between this read
    // and the grant refuses the lease, so a client is never told it holds footage a sweep has already taken away
    // (timeline_retention.h).
    const uint64_t removal_seen = timeline_removal_seen(session_id);
    SessionEntry entry;
    if (!load_timeline_entry(session_id, entry, error, "is pinned this way")) return Json::object();
    const std::string owner =
        args.has("owner") && !args["owner"].as_string().empty() ? args["owner"].as_string() : "client";
    const int64_t now_wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
    TimelinePin pin;
    pin.owner = owner;
    pin.session_id = session_id;
    // Session milliseconds to the wall clock the retention rule compares with the chunk index.
    pin.start_ms = entry.started_at * 1000 + start_ms;
    pin.end_ms = entry.started_at * 1000 + end_ms;
    pin.expires_ms = now_wall_ms + 10 * 60000;
    std::string lease_id;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      pin.id = "lease " + std::to_string(now_wall_ms) + " " + std::to_string(++timeline_lease_seq_);
      lease_id = host_.take_timeline_lease(pin, now_wall_ms, removal_seen);
      if (lease_id.empty()) {
        error = "that footage is being removed; try again in a moment";
        return Json::object();
      }
    }
    Json data = Json::object();
    data.set("id", Json(lease_id));
    data.set("owner", Json(owner));
    data.set("session", Json(session_id));
    data.set("start_ms", Json(start_ms));
    data.set("end_ms", Json(end_ms));
    data.set("ttl_ms", Json(static_cast<int64_t>(600000)));
    data.set("expires_ms", Json(pin.expires_ms));
    BX_LOG_INFO("timeline lease %s held by %s on %s [%lld, %lld)", lease_id.c_str(), owner.c_str(),
                session_id.c_str(), static_cast<long long>(start_ms), static_cast<long long>(end_ms));
    return data;
  }
  if (command == "timeline.unpin") {
    // Released by lease id, or by owner (one session's lease when `session` is given: what a closing
    // preview does). An unknown id releases nothing and says so with `released: 0`, not an error.
    const std::string id = args.has("id") ? args["id"].as_string() : "";
    const std::string owner = args.has("owner") ? args["owner"].as_string() : "";
    if (id.empty() && owner.empty()) {
      error = "timeline.unpin needs a lease id or an owner";
      return Json::object();
    }
    const std::string session_id = args.has("session") ? args["session"].as_string() : "";
    const int64_t now_wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
    size_t released = 0;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      if (!id.empty()) {
        released = host_.release_timeline_lease(id, now_wall_ms) ? 1 : 0;
      } else {
        released = host_.release_timeline_leases(owner, session_id, now_wall_ms);
      }
    }
    Json data = Json::object();
    data.set("released", Json(static_cast<int64_t>(released)));
    return data;
  }
  if (command == "timeline.save") {
    // Task 8's body: a range on the session's clock, copied into the library as a normal clip. Already
    // outside the engine lock (command_policy.h), so its wait for the open segment stalls nothing.
    Json out = Json::object();
    // `notify`: the preview has already gone back to the game, so the engine's own notice is the answer.
    const bool notify = args.has("notify") && args["notify"].as_bool(false);
    if (!timeline_save(args, out, error)) {
      if (notify && notifier) notifier("CLIP NOT SAVED", error);
      return Json::object();
    }
    if (timeline_saved) timeline_saved(out["file"].as_string(), notify);
    else if (notify && notifier) {
      const std::string file = out["file"].as_string();
      notifier("CLIP SAVED", file.substr(file.find_last_of("\\/") + 1));
    }
    return out;
  }
  if (command == "timeline.erase") {
    // Stops this session's writer under the lock, then deletes outside it: a stop needs the engine, a
    // delete waits on the file system. Only the Timeline's own temporary store is ever removed; a normal
    // recording and a saved clip are refused by the store. `all: true` erases every timeline session.
    const bool all = args.has("all") && args["all"].as_bool(false);
    const std::string id = args.has("session") ? args["session"].as_string() : "";
    if (!all && id.empty()) {
      error = "timeline.erase needs a session";
      return Json::object();
    }
    std::string load_error;
    const std::vector<std::string> ids = bx::timeline_erase_targets(all, id, load_error);
    if (!load_error.empty()) BX_LOG_WARN("the timeline listing was incomplete: %s", load_error.c_str());
    const auto erase_one = [&](const std::string& target, std::string& one_error) -> bool {
      // Held for the whole erase, the settle wait and every retry: a lease asked for meanwhile is refused, and a save
      // or preview that was already reading the footage keeps the erase out.
      TimelineRetentionTicket erasing;
      {
        // The gate is held for the decision only, never for the wait below: a writer letting go and then a
        // file system letting go can take seconds, and an editor opening behind that 6-second gate said
        // nothing for all of it. What the wait needs instead is the claim, which the edit below answers.
        std::lock_guard<std::mutex> editor_gate(timeline_editor_gate_);
        std::lock_guard<std::mutex> lock(engine_mutex_);
        const int64_t now_wall_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
        if (timeline_editor_holds(host_.timeline_pins(), target, now_wall_ms)) {
          one_error = "that footage is open in the editor; close the editor before erasing it";
          return false;
        }
        // The claim is the whole session, decided under the retention gate against the leases in force: a save, a
        // preview or an editor lease granted before this point is a reader still using the footage, and the erase is
        // refused rather than pulling its files away. A lease asked for after this point is refused by the claim
        // instead, so the two can never both be granted (timeline_retention.h). The ring's own dedupe lease is
        // ignored here: it renews every second and would otherwise keep the erase out for as long as the buffer runs.
        std::string leased_by;
        erasing = TimelineRetentionTicket::claim_session(target, now_wall_ms, kTimelineRingLeaseOwner, leased_by);
        if (!erasing.active()) {
          one_error = leased_by.empty() ? "that footage is being removed; try again in a moment"
                                        : "that footage is in use by a save or a preview; try again in a moment";
          return false;
        }
        if (host_.timeline_writer_active() && host_.current_session_id() == target) {
          BX_LOG_INFO("timeline erase stops the writer on %s", target.c_str());
          host_.close_timeline(tick_ms());
        }
        timeline_erasing_ = target;
      }
      // A stop the writer answered releases its file in the muxer's own time; the session's index closes
      // with it. Wait for that moment, then delete - retried, because Windows holds a file until it lets go.
      const uint32_t settle_deadline = tick_ms() + 4000;
      while (host_.current_session_id() == target && static_cast<int32_t>(tick_ms() - settle_deadline) < 0) {
        sleep_ms(100);
      }
      std::vector<std::string> locked;
      std::string erase_error;
      bool erased = session_store_erase_timeline(target, locked, erase_error, &erasing);
      for (int attempt = 0; !erased && !locked.empty() && attempt < 8; ++attempt) {
        sleep_ms(250);
        erased = session_store_erase_timeline(target, locked, erase_error, &erasing);
      }
      {
        // The claim ends with the attempt, whatever it answered, or a later edit of this session would be
        // refused by an erase that already gave up.
        std::lock_guard<std::mutex> editor_gate(timeline_editor_gate_);
        if (timeline_erasing_ == target) timeline_erasing_.clear();
      }
      if (!erased) {
        one_error = erase_error.empty() ? "the timeline session could not be erased" : erase_error;
        return false;
      }
      Json changed;
      {
        std::lock_guard<std::mutex> lock(engine_mutex_);
        changed = timeline_status_json();
      }
      if (broadcaster) broadcaster(make_event("timeline.changed", changed));
      return true;
    };
    Json data = Json::object();
    if (!all) {
      std::string one_error;
      if (!erase_one(id, one_error)) {
        error = one_error;
        return Json::object();
      }
      data.set("session", Json(id));
      data.set("erased", Json(true));
      return data;
    }
    Json erased = Json::array();
    Json failed = Json::array();
    for (const std::string& target : ids) {
      std::string one_error;
      if (erase_one(target, one_error)) {
        erased.push(Json(target));
      } else {
        Json item = Json::object();
        item.set("session", Json(target));
        item.set("error", Json(one_error));
        failed.push(std::move(item));
      }
    }
    data.set("erased", std::move(erased));
    data.set("failed", std::move(failed));
    return data;
  }
  if (command == "markers.add") {
    // Through the host, which owns the open session's index; see ObsHost::add_marker.
    const std::string kind = args.has("kind") ? args["kind"].as_string() : "marker";
    const std::string label = args.has("label") ? args["label"].as_string() : "";
    if (args.has("session") && args.has("at_ms")) {
      // The Timeline's own mark: at its playhead, in the session it shows, on the session's clock.
      const std::string session = args["session"].as_string();
      const int64_t at_ms = args["at_ms"].as_int(-1);
      if (at_ms < 0) {
        error = "at_ms must be a moment in the session";
        return Json::object();
      }
      const std::string marker_id = mark_timeline(session, kind, label, at_ms, error);
      if (marker_id.empty()) return Json::object();
      Json result = Json::object();
      result.set("id", Json(session));
      result.set("marker_id", Json(marker_id));
      result.set("at_ms", Json(at_ms));
      result.set("kind", Json(kind));
      result.set("label", Json(label));
      return result;
    }
    std::string id;
    SessionMarker marker;
    if (!host_.add_marker(kind, label, id, marker, error)) return Json::object();
    Json result = Json::object();
    result.set("id", Json(id));
    result.set("marker_id", Json(marker.id));
    result.set("at_ms", Json(static_cast<int64_t>(marker.at_ms)));
    result.set("kind", Json(marker.kind));
    result.set("label", Json(marker.label));
    return result;
  }
  if (command == "markers.remove") {
    const std::string id = args["session"].as_string();
    // A marker's own id, or - as every client before ids sent it - the moment, kind and label.
    const std::string marker_id = args["marker_id"].as_string();
    const int64_t at_ms = args["at_ms"].as_int(-1);
    const std::string kind = args["kind"].as_string();
    const std::string label = args["label"].as_string();
    if (id.empty() || (marker_id.empty() && (at_ms < 0 || at_ms > UINT32_MAX || kind.empty()))) {
      error = "markers.remove needs a session, and a marker_id or a time and kind";
      return Json::object();
    }
    SessionEntry entry;
    if (!session_store_load_one(id, entry, error)) return Json::object();
    if (entry.kind != "timeline") { error = "only timeline markers can be removed here"; return Json::object(); }
    if (marker_id.empty()) {
      const uint32_t tick = entry.started_ms + static_cast<uint32_t>(at_ms);
      if (!host_.remove_marker_at(id, tick, kind, label, error)) {
        if (error != "not the open session") return Json::object();
        error.clear();
        if (!session_store_remove_marker(entry, tick, kind, label, error)) return Json::object();
      }
    } else if (!host_.remove_marker_by_id(id, marker_id, error)) {
      // The open session's list lives in the host: a removal written behind its back would come back at
      // its next chunk, and only the host can pick the duplicate the id names.
      if (error != "not the open session") return Json::object();
      error.clear();
      if (!session_store_remove_marker(entry, marker_id, error)) return Json::object();
    }
    Json changed = Json::object();
    changed.set("id", Json(id));
    if (broadcaster) broadcaster(make_event("markers.changed", changed));
    Json result = Json::object();
    result.set("removed", Json(true));
    return result;
  }
  if (command == "clips.export_range") {
    // A moment in a session becomes a clip: the chunks that cover the window, stream-copied into one
    // file in the clips directory. Never from an open session, whose last chunk is still being written.
    const std::string id = args["id"].as_string();
    // Clamped before the session's start is added: `INT64_MAX` from a client overflowed the sum and the
    // cast that follows, so the range met the chunks as some other window.
    const int64_t start_ms = std::clamp<int64_t>(args["start_ms"].as_int(-1), 0, UINT32_MAX);
    const int64_t end_ms = std::clamp<int64_t>(args["end_ms"].as_int(-1), 0, UINT32_MAX);
    SessionEntry entry;
    if (!session_store_load_one(id, entry, error)) return Json::object();
    // The live session reads back as "interrupted" (its index is not closed yet), so ask the host.
    if (id == host_.current_session_id() || (!entry.closed && !entry.interrupted)) {
      error = "the session is still recording";
      return Json::object();
    }
    ConcatPlan plan;
    // The window is session time - the clock timeline.get, the markers and the editor's cut use - so it
    // becomes absolute ticks before it meets the chunks. Reading the two clocks as one refused every
    // documented range with "the range covers no recorded footage".
    const int64_t started_ms = entry.started_ms;
    const int64_t start_abs = started_ms + start_ms;
    const int64_t end_abs = started_ms + end_ms;
    if (start_ms < 0 || end_ms <= start_ms || end_abs > UINT32_MAX ||
        !concat_plan_for_range(entry.chunks, static_cast<uint32_t>(start_abs), static_cast<uint32_t>(end_abs),
                               plan)) {
      error = "the range covers no recorded footage";
      return Json::object();
    }
    const std::string first = plan.files.front();
    const size_t dot = first.find_last_of('.');
    // This command runs outside the engine lock (it can take seconds); copy the two settings it needs.
    std::string clips_dir, container;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      clips_dir = config_.clips_dir;
      container = config_.container;
    }
    const std::string extension = dot == std::string::npos ? "." + container : first.substr(dot);
    const std::string stem = args.has("name") && !args["name"].as_string().empty() ? args["name"].as_string()
                                                                                    : "BuffrX " + id.substr(id.find(' ') + 1);
    // What the output's sound can honestly be is decided from the chunks this export will really join, each
    // read with its own audio stream count - never the output's - and before a copy or an encode starts. A
    // chunk holding a full mix joined with one holding only independent tracks cannot be described by any
    // one sidecar and is refused here, before anything is written, exactly as a Timeline save's join child
    // refuses it (audio_layout.h). The same decision labels the published file below.
    std::vector<AudioLayout> layouts;
    layouts.reserve(plan.files.size());
    for (const std::string& file : plan.files) {
      const MediaDetails details = media_details(file);
      if (!details.ok) {
        error = "a clip in the range could not be read: " + file + " (" + details.reason + ")";
        BX_LOG_WARN("range export from %s refused: %s", id.c_str(), error.c_str());
        return Json::object();
      }
      layouts.push_back(details.layout);
    }
    const JoinAudioLayout joined = join_audio_layout(layouts);
    if (!joined.error.empty()) {
      error = joined.error;
      BX_LOG_WARN("range export from %s refused: %s", id.c_str(), error.c_str());
      return Json::object();
    }
    SpareDecision spare_decision;
    const bool has_spare =
        joined.carries && join_spare_decision(joined.layout, layouts, 0, plan.start_in_first, plan.end_in_last,
                                              spare_decision);
    const std::vector<int>* audio_map = has_spare && !spare_decision.map.empty() ? &spare_decision.map : nullptr;
    std::vector<std::string> own_first;
    for (size_t index = 0; has_spare && index < spare_decision.keep_own.size(); ++index) {
      if (spare_decision.keep_own[index]) own_first.push_back(plan.files[index]);
    }
    // Two workers can export at once, so the staged copy is this export's own name, claimed by creating it: a
    // name another writer made in between is refused and the attempt moves on, never truncated. The join writes
    // under a name the library never lists, and only a verified file takes the name a person sees: a crash
    // mid-export leaves a .part, never a broken clip.
    const std::string staged = reserve_staging_path(clips_dir, stem, extension, false);
    if (staged.empty()) {
      error = "the exported clip could not be staged beside the clips";
      BX_LOG_WARN("range export from %s failed: %s", id.c_str(), error.c_str());
      return Json::object();
    }
    // A stream copy across chunks can carry the first chunk's AV1 sequence header into later chunks
    // that have a different one; the MP4 muxer then leaves an unfinalized file. Re-encode the range
    // to one common target instead, so the export still works.
    auto reencode_range = [&]() -> bool {
      // The staged name is this export's from before the join: the export writes it in place (its own temporaries sit
      // beside it), so the claim is never dropped and re-taken in between.
      ExportJob job;
      job.output = staged;
      if (plan.files.size() == 1) {
        job.input = plan.files.front();
        job.start = plan.start_in_first;
        job.end = plan.end_in_last;
      } else {
        job.inputs.reserve(plan.files.size());
        for (size_t index = 0; index < plan.files.size(); ++index) {
          ExportInput input;
          input.input = plan.files[index];
          if (index == 0) input.start = plan.start_in_first;
          if (index + 1 == plan.files.size()) input.end = plan.end_in_last;
          job.inputs.push_back(std::move(input));
        }
      }
      std::string encoder_name;
      if (!media_export(job, [](double) {}, encoder_name, error)) {
        if (error.empty()) error = "the range could not be re-encoded";
        return false;
      }
      // The re-encode joined every chunk into one file, so the chunks cannot be told apart any more: with any that
      // must keep its own track, none of the backup copy is used.
      if (audio_map && !own_first.empty()) {
        spare_decision.map[0] = 0;
        spare_decision.used = false;
      }
      if (audio_map) {
        const std::string remuxed = reserve_staging_path(clips_dir, stem, extension, false);
        if (remuxed.empty()) {
          error = "the re-encoded range could not be staged for its audio tracks";
          return false;
        }
        if (!media_concat({staged}, remuxed, 0.0, 1e9, error, nullptr, nullptr, false, audio_map)) {
          if (error.empty()) error = "the re-encoded range's audio tracks could not be remuxed";
          fs::remove_file(remuxed);
          return false;
        }
        if (!fs::move_file(remuxed, staged, fs::Move::replace)) {
          const unsigned long move_error = fs::last_error();
          fs::remove_file(remuxed);
          error = "the re-encoded range's audio tracks could not be moved into place (" +
                  std::to_string(move_error) + ")";
          return false;
        }
      }
      return true;
    };
    if (!media_concat(plan.files, staged, plan.start_in_first, plan.end_in_last, error, nullptr, nullptr, true,
                      audio_map, false, &own_first)) {
      BX_LOG_WARN("range export from %s failed: %s; re-encoding the range", id.c_str(), error.c_str());
      error.clear();
      if (!reencode_range()) {
        fs::remove_file(staged);
        remove_audio_layout(staged);
        BX_LOG_WARN("range export from %s could not be re-encoded: %s", id.c_str(), error.c_str());
        return Json::object();
      }
    }
    ClipCheck verified = check_clip_file(staged);
    if (!verified.ok) {
      BX_LOG_WARN("range export from %s did not verify (%s); re-encoding the range", id.c_str(),
                  verified.reason.c_str());
      error.clear();
      if (!reencode_range()) {
        fs::remove_file(staged);
        remove_audio_layout(staged);
        BX_LOG_WARN("range export from %s could not be re-encoded: %s", id.c_str(), error.c_str());
        return Json::object();
      }
      verified = check_clip_file(staged);
    }
    if (!verified.ok) {
      fs::remove_file(staged);
      remove_audio_layout(staged);
      error = "the exported clip did not verify: " + verified.reason;
      BX_LOG_WARN("%s (file: %s)", error.c_str(), staged.c_str());
      return Json::object();
    }
    // The labels describe the chunks this export really copied, and only those. A re-encoded range already
    // wrote them beside its staging name; a stream copy did not. Writing them here, once, from the same
    // decision that refused an undescribable join above, is the one rule for both paths.
    if (joined.carries) {
      const AudioLayout labeled = has_spare ? layout_after_spare(joined.layout, spare_decision) : joined.layout;
      if (!write_audio_layout(staged, labeled)) {
        BX_LOG_WARN("the audio track labels for the range export from %s were not written", id.c_str());
      }
    } else {
      remove_audio_layout(staged);
    }
    // Verified whole: only now does it take the name the library lists. The name is claimed at the moment of the move,
    // not before a join that can take minutes, because a replay save or another export can take a name meanwhile: the
    // move never replaces, so a refused name keeps that writer's bytes and this export settles on the next name. A
    // reader sees the clip or nothing, never half of it.
    SaveNameClaim name_claim;
    const bx::SavePublishResult published = bx::publish_staged_clip(
        staged, [&] { return claim_save_path(clips_dir + fs::kSep + timeline_save_folder(entry), stem, extension, name_claim); },
        [](const std::string& from, const std::string& to, unsigned long* move_error) {
          if (fs::move_file(from, to, fs::Move::keep)) return true;
          if (move_error) *move_error = fs::last_error();
          return false;
        });
    if (published.path.empty()) {
      // Every name was refused. The footage stays in its staging file, out of the library and named here, so a copy
      // that could not be published is never deleted to make the failure look tidy.
      error = "the exported clip could not be put in place";
      BX_LOG_WARN("%s (staged: %s, %lu)", error.c_str(), staged.c_str(), published.error);
      return Json::object();
    }
    const std::string path = published.path;
    // The range's labels describe the chunks it was copied from, decided above from those chunks' own
    // layouts: a re-encoded range rewrote them beside its staging name, and they follow the copy to the name
    // the library lists. Nothing here re-reads the output's stream count as if it described its inputs.
    move_staged_audio_layout(staged, path);
    BX_LOG_INFO("range export from %s: %s (%lld bytes, %zu chunks)", id.c_str(), path.c_str(),
                static_cast<long long>(verified.bytes), plan.files.size());
    if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
    Json data = Json::object();
    data.set("file", Json(path));
    data.set("bytes", Json(verified.bytes));
    data.set("chunks", Json(static_cast<int64_t>(plan.files.size())));
    return data;
  }
  if (command == "game.state") return game_state_json();
  if (command == "game.choices" || command == "game.choose") {
    if (!config_.game_only || !config_.auto_game_capture || !game_wait_) {
      error = "The buffer is no longer waiting for a game.";
      return Json::object();
    }
    const auto windows = enumerate_windows();
    if (command == "game.choices") {
      Json choices = Json::array();
      for (const auto& window : windows) {
        if (!game_picker_window_allowed(window, config_.game_exclusions)) continue;
        Json item = Json::object();
        item.set("id", Json(window.title));
        item.set("name", Json(window.label));
        item.set("exe", Json(window.exe));
        choices.push(std::move(item));
      }
      return choices;
    }
    const std::string id = args["window_id"].as_string();
    for (const auto& window : windows) {
      if (window.title != id || !game_picker_window_allowed(window, config_.game_exclusions)) continue;
      if (resume_for_game(error, &window)) return status_json();
      return Json::object();
    }
    error = "That window is unavailable. Refresh the list and choose again.";
    return Json::object();
  }
  if (command == "game.window_capture") {
    if (!config_.game_only || !config_.auto_game_capture) {
      error = "Games only is off.";
      return Json::object();
    }
    if (!host_.try_game_window_capture(error)) return Json::object();
    game_only_starting_since_ms_ = 0;
    return status_json();
  }
  if (command == "game.exclusions") {
    // The denylist the product ships and the entries the user added, so the panel can show what is already excluded instead
    // of leaving a person to find out by watching a browser take the capture.
    Json list = Json::array();
    for (const std::string& name : exclusion_entries(config_.game_exclusions, builtin_exclusions())) {
      Json entry = Json::object();
      entry.set("name", Json(name));
      entry.set("builtin", Json(exclusion_is_builtin(name)));
      list.push(entry);
    }
    Json data = Json::object();
    data.set("exclusions", std::move(list));
    return data;
  }
  if (command == "game.remembered.set") {
    if (update_remembered_game(args["exe"].as_string(), "", args["forget"].as_bool(), error)) return config_json();
    return Json::object();
  }
  if (command == "game.hook_off") {
    // The per-game "never inject" list. Stored through apply_patch like every other setting, so a write during a
    // recording obeys the same gate. Names are normalised like the game exclusions; duplicates collapse.
    std::vector<std::string> names;
    if (args["games"].is_array()) {
      for (const Json& item : args["games"].items()) {
        const std::string name = normalized_exe_name(item.as_string());
        if (name.empty() || std::find(names.begin(), names.end(), name) != names.end()) continue;
        names.push_back(name);
      }
    }
    Json patch = Json::object();
    Json list = Json::array();
    for (const std::string& name : names) list.push(Json(name));
    patch.set("hook_off_games", std::move(list));
    std::string patch_error;
    apply_patch(patch, patch_error);
    if (!patch_error.empty()) {
      error = patch_error;
      return Json::object();
    }
    return game_state_json();
  }
  if (command == "game.hook_crash_clear") {
    // The Undo behind the Settings row. Engine-owned memory, not config: clearing an entry also allows a fresh
    // watch on that game's next capture. The exe is normalised like the other game names; no entry is not an error.
    const std::string exe = normalized_exe_name(args["exe"].as_string());
    if (exe.empty()) {
      error = "a game executable is required";
      return Json::object();
    }
    Json data = Json::object();
    data.set("cleared", Json(host_.clear_hook_crash(exe)));
    return data;
  }
  if (command == "sessions.prune") {
    // Zero is unlimited to the pruner, so a budget that is not a positive number must reach it as zero:
    // a negative `recordings_budget_gb` handed through would delete every recording but the newest.
    const int64_t budget = config_.recordings_budget_gb > 0
                               ? static_cast<int64_t>(config_.recordings_budget_gb) * 1024 * 1024 * 1024
                               : 0;
    std::vector<std::string> removed;
    int64_t freed = 0;
    int64_t total = 0;
    if (!session_prune(budget, host_.current_session_id(), removed, freed, total, error)) return Json::object();
    if (!removed.empty() && broadcaster) broadcaster(make_event("library.changed", Json::object()));
    Json ids = Json::array();
    for (const std::string& id : removed) ids.push(Json(id));
    Json data = Json::object();
    data.set("removed", std::move(ids));
    data.set("freed_bytes", Json(freed));
    data.set("total_bytes", Json(total));
    data.set("budget_bytes", Json(budget));
    return data;
  }
  if (command == "markers.list") {
    Json result = Json::array();
    const std::string id = args.has("id") ? args["id"].as_string() : "";
    for (const SessionEntry& entry : session_store_load(error)) {
      if (!id.empty() && entry.id != id) continue;
      for (const SessionMarker& marker : entry.markers) {
        Json m = Json::object();
        m.set("id", Json(entry.id));
        m.set("marker_id", Json(marker.id));
        m.set("at_ms", Json(static_cast<int64_t>(marker.at_ms)));
        m.set("kind", Json(marker.kind));
        m.set("label", Json(marker.label));
        result.push(std::move(m));
      }
    }
    return result;
  }
  if (command == "clips.rename" || command == "screenshots.rename") {
    std::string result;
    if (!library_rename(args["file"].as_string(), args["name"].as_string(), result)) {
      error = "the file could not be renamed";
      return Json::object();
    }
    if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
    Json data = Json::object();
    data.set("file", Json(result));
    return data;
  }
  if (command == "clips.trash" || command == "screenshots.trash") {
    if (args.has("files") && args["files"].is_array()) {
      std::vector<std::string> requested;
      for (const Json& item : args["files"].items()) {
        if (!item.as_string().empty()) requested.push_back(item.as_string());
      }
      if (requested.empty()) {
        error = "no files selected";
        return Json::object();
      }
      std::vector<std::string> trashed;
      library_trash_many(requested, trashed);
      if (trashed.empty()) {
        error = per_system("the selected files could not be moved to the Recycle Bin", "the selected files could not be moved to the Trash");
        return Json::object();
      }
      if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
      Json out = Json::object();
      Json list = Json::array();
      for (const std::string& path : trashed) list.push(Json(path));
      out.set("trashed", std::move(list));
      out.set("failed", Json(static_cast<int64_t>(requested.size() - trashed.size())));
      return out;
    }
    if (!library_trash(args["file"].as_string())) {
      error = per_system("the file could not be moved to the Recycle Bin", "the file could not be moved to the Trash");
      return Json::object();
    }
    if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
    return Json::object();
  }
  if (command == "clips.delete") {
    if (!library_delete(args["file"].as_string())) {
      error = "the file could not be deleted";
      return Json::object();
    }
    if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
    return Json::object();
  }
  if (command == "clips.reveal" || command == "screenshots.reveal") {
    // Only files in the library: this hands a path to the shell to reveal, which must never be any path.
    if (!library_owns_path(args["file"].as_string())) {
      error = "that file is not in the BuffrX library";
      return Json::object();
    }
    reveal_file(args["file"].as_string());
    return Json::object();
  }
  if (command == "clips.open") {
    // Only files in the library: this hands a path to the shell to open, which must never be any path.
    if (!library_owns_path(args["file"].as_string())) {
      error = "that file is not in the BuffrX library";
      return Json::object();
    }
    open_file(args["file"].as_string());
    return Json::object();
  }
  if (command == "clips.copy") {
    std::vector<std::string> files;
    for (const auto& item : args["files"].items()) {
      if (!item.as_string().empty()) files.push_back(item.as_string());
    }
    if (files.empty() && !args["file"].as_string().empty()) files.push_back(args["file"].as_string());
    for (const std::string& file : files) {
      if (!library_owns_path(file)) {
        error = "that file is not in the BuffrX library";
        return Json::object();
      }
    }
    if (files.empty()) {
      error = "the clipboard could not be set";
      return Json::object();
    }
    auto is_image = [](const std::string& p) {
      const size_t dot = p.find_last_of('.');
      if (dot == std::string::npos) return false;
      std::string ext = p.substr(dot + 1);
      for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return ext == "png" || ext == "jpg" || ext == "jpeg";
    };
    if (files.size() == 1 && is_image(files[0])) {
      if (!copy_screenshot_to_clipboard(files[0], error)) {
        if (error.empty()) error = "the clipboard could not be set";
        return Json::object();
      }
      return Json::object();
    }
    if (!copy_files_to_clipboard(files)) {
      error = "the clipboard could not be set";
      return Json::object();
    }
    return Json::object();
  }
  if (command == "clips.copy_image") {
    const std::string file = args["file"].as_string();
    const std::string expected = data_root_ + fs::kSep + "cache" + fs::kSep + "clipboard.png";
    if (file.empty() || (!library_owns_path(file) && file != expected)) {
      error = "that image cannot be copied";
      return Json::object();
    }
    if (!copy_screenshot_to_clipboard(file, error)) {
      if (error.empty()) error = "the clipboard could not be set";
      return Json::object();
    }
    return Json::object();
  }
  if (command.rfind("link.", 0) == 0) {
    // BuffrX links (link.h): app-to-app sharing through the sharing helper. Outside the engine lock;
    // only the two settings it needs are read under it.
    if (!links_) {
      error = "links are not available";
      return Json::object();
    }
    Json data = Json::object();
    const std::string id = args["id"].as_string();
    if (command == "link.share") {
      links_->share(args["file"].as_string(), static_cast<int>(args["minutes"].as_int(60)), data, error);
      // The long link is already complete and in `data`. A short one is an improvement on it, never a
      // prerequisite: every failure leaves the reply exactly as the share made it.
      if (error.empty()) {
        // A reused link may already be short: only a link page link that still carries its ticket can be
        // shortened, or the service is asked about something it cannot read and the sheet says so for no
        // reason.
        const std::string long_url = data["url"].as_string();
        const std::string fragment = link_fragment(long_url);
        if (!fragment.empty()) {
          const ShortLink attempt = shorten_link(long_url, data["expires"].as_int());
          if (attempt.url != long_url) {
            links_->set_short_url(data["id"].as_string(), attempt.url, fragment);
            data.set("url", Json(attempt.url));
          }
          if (!attempt.note.empty()) data.set("note", Json(attempt.note));
        }
      }
    } else if (command == "link.copy") {
      const Json state = links_->list();
      std::string url;
      for (const Json& link : state["links"].items()) {
        if (!id.empty() && link["id"].as_string() == id && link["expires"].as_int() > static_cast<int64_t>(std::time(nullptr))) {
          url = link["url"].as_string();
          break;
        }
      }
      if (url.empty()) error = "that link is no longer live";
      else {
        // The native clipboard watcher must recognise our own link before Windows reports the change.
        if (broadcaster) broadcaster(make_event("link.changed", state));
        if (!copy_text_to_clipboard(url)) error = "the clipboard could not be set";
      }
    } else if (command == "link.stop") {
      links_->stop(id, error);
    } else if (command == "link.list") {
      data = links_->list();
    } else if (command == "link.open") {
      std::string clips_dir;
      std::string screenshots_dir;
      {
        std::lock_guard<std::mutex> lock(engine_mutex_);
        clips_dir = config_.clips_dir;
        screenshots_dir = config_.screenshots_dir;
      }
      links_->open(args["url"].as_string(), clips_dir, screenshots_dir, data, error);
    } else if (command == "link.answer") {
      links_->answer(id, args["accept"].as_bool(false), error);
    } else if (command == "link.cancel") {
      links_->cancel(id, error);
    } else {
      error = "unknown command: " + command;
    }
    return error.empty() ? data : Json::object();
  }
  if (command.rfind("share.", 0) == 0) {
    // Sharing (share.h): a clip made to fit an upload limit, copied or posted to the user's webhook.
    // Outside the engine lock: it reads files and starts an export process, never libobs.
    if (!share_) {
      error = "sharing is not available";
      return Json::object();
    }
    Json data = Json::object();
    const std::string id = args["id"].as_string();
    if (command == "share.prepare") {
      int limit = 0;
      {
        std::lock_guard<std::mutex> lock(engine_mutex_);
        limit = config_.share_limit_mib;
      }
      // The same bounds the stored setting is kept in: a request may ask for a different fit, not for a
      // limit the sheet could never show or one too small to hold any picture.
      if (args.has("limit_mib")) limit = std::clamp(static_cast<int>(args["limit_mib"].as_int(limit)), 5, 500);
      share_->prepare(args["file"].as_string(), limit, args["fit"].as_bool(false), args["site"].as_bool(false), data, error);
    } else if (command == "share.site") {
      share_->open_site(id, args["site"].as_string(), error);
    } else if (command == "share.get") {
      share_->get(id, data, error);
    } else if (command == "share.copy") {
      share_->copy(id, error);
    } else if (command == "share.discord") {
      share_->post_discord(id, args["message"].as_string(), args["webhook_id"].as_string(), data, error);
    } else if (command == "share.cancel") {
      share_->cancel(id, error);
    } else if (command == "share.webhook.get") {
      data = share_->webhook_json();
    } else if (command == "share.webhook.set") {
      if (share_->set_webhook(args["url"].as_string(), args["name"].as_string(), args["add"].as_bool(false), error)) data = share_->webhook_json();
    } else if (command == "share.webhook.clear") {
      if (share_->clear_webhook(args["webhook_id"].as_string(), error)) data = share_->webhook_json();
    } else {
      error = "unknown command: " + command;
    }
    return error.empty() ? data : Json::object();
  }
  if (command.rfind("import.", 0) == 0) {
    // Videos from other clip apps (import_clips.h). Outside the engine lock: it reads folders and writes into the clips one.
    if (!import_) {
      error = "importing is not available";
      return Json::object();
    }
    if (command == "import.scan") {
      import_->scan(error);
    } else if (command == "import.choose") {
      // The engine asks for the folder itself, so no client can name one.
      char chosen[1024];
      std::string folder;
      if (read_env("BUFFRX_TEST_PICK_FILE", chosen, sizeof(chosen)) > 0 && read_env("BUFFRX_DATA_ROOT", nullptr, 0) > 0) folder = chosen;
      else folder = pick_folder("Choose the folder with your videos", "");
      if (!folder.empty()) import_->choose(args["app"].as_string("folder"), folder, error);
    } else if (command == "import.start") {
      import_->start(args, error);
    } else if (command == "import.cancel") {
      import_->cancel();
    } else if (command != "import.get") {
      error = "unknown command: " + command;
    }
    return error.empty() ? import_->state() : Json::object();
  }
  if (command == "library.notify") {
    // The editor wrote a file into the library: every interface lists it again.
    if (broadcaster) broadcaster(make_event("library.changed", Json::object()));
    return Json::object();
  }
  if (command == "app.pick_folder") {
    Json data = Json::object();
    data.set("path", Json(pick_folder(args["title"].as_string("Choose a folder"), args["start"].as_string())));
    return data;
  }
  if (command == "app.pick_file") {
    Json data = Json::object();
    const std::string kind = args["kind"].as_string("program");
    char chosen[1024];
    if (read_env("BUFFRX_TEST_PICK_FILE", chosen, sizeof(chosen)) > 0 && read_env("BUFFRX_DATA_ROOT", nullptr, 0) > 0) {
      data.set("path", Json(chosen));  // a probe has nobody to press the system's window
    } else if (kind == "sound") {
      data.set("path", Json(pick_sound(args["title"].as_string("Choose a sound"), args["start"].as_string())));
    } else {
      data.set("path", Json(pick_executable(args["title"].as_string("Choose a program"), args["start"].as_string())));
    }
    return data;
  }
  // A sound file as the person picked it, up to its first ten minutes.
  const auto open_sound = [&](std::vector<float>& samples, double seconds) {
    const std::string path = args["path"].as_string();
    fs::Info file;
    if (path.empty() || !fs::info(path, file) || file.dir) error = "The file was not found.";
    else if (file.size > 64ll * 1024 * 1024) error = "The file is too large.";
    else return media_decode_sound(path, seconds, samples, error);
    return false;
  };
  // The piece named by `start` and `seconds`, ready to play. Without them: the start of the file, as short files are used.
  const auto cut_sound = [&](std::vector<float>& samples) {
    const bool piece = args.has("start");
    const double start = std::clamp(args["start"].as_double(0.0), 0.0, kSoundOpenSeconds);
    if (!open_sound(samples, piece ? start + kSoundMaxSeconds + 1.0 : 5.0)) return false;
    if (piece) samples = sound_piece(samples, start, args["seconds"].as_double(kSoundMaxSeconds));
    if (sound_prepare(samples, error)) return true;
    if (piece) error = "This piece has no sound.";  // the file has: `sounds.open` checked it
    return false;
  };
  if (command == "sounds.open") {
    std::vector<float> samples;
    if (!open_sound(samples, kSoundOpenSeconds)) return Json::object();
    if (sound_peak(samples) < 0.003f) {
      error = "The file has no sound.";
      return Json::object();
    }
    Json data = Json::object();
    data.set("seconds", Json(static_cast<double>(samples.size()) / 48000.0));
    Json envelope = Json::array();
    for (float value : samples_envelope(samples, 120)) envelope.push(Json(static_cast<double>(value)));
    data.set("envelope", envelope);
    return data;
  }
  if (command == "sounds.import") {
    SoundEvent event = SoundEvent::saved;
    if (!sound_event_from_key(args["event"].as_string(), event)) {
      error = "Unknown sound event.";
      return Json::object();
    }
    const std::string path = args["path"].as_string();
    std::vector<float> samples;
    if (!cut_sound(samples)) return Json::object();
    const std::vector<uint8_t> wav = wav_from_samples(samples, 48000);
    const std::string key = sound_event_key(event);
    const std::string stem = sound_leaf_stem(path);
    const std::string directory = sounds_directory(data_root_);
    fs::make_dir(directory);
    std::string leaf;
    std::string final_path;
    bool written = false;
    for (int attempt = 0; attempt < 8 && !written; ++attempt) {
      const std::string suffix = random_hex6();
      if (suffix.size() != 6) {
        error = "The sound could not be saved.";
        return Json::object();
      }
      leaf = key + "-" + stem + "-" + suffix + ".wav";
      final_path = directory + fs::kSep + leaf;
      const std::string temp_path = final_path + ".tmp";
      if (fs::exists(final_path)) continue;
      if (!write_bytes_file(temp_path, wav)) {
        fs::remove_file(temp_path);
        error = "The sound could not be saved.";
        return Json::object();
      }
      if (fs::move_file(temp_path, final_path, fs::Move::keep)) {
        written = true;
      } else {
        const unsigned long move_error = fs::last_error();
        fs::remove_file(temp_path);
        if (!fs::error_is_exists(move_error)) {
          error = "The sound could not be saved.";
          return Json::object();
        }
      }
    }
    if (!written) {
      error = "The sound could not be saved.";
      return Json::object();
    }
    std::string previous;
    Json applied;
    {
      std::unique_lock<std::mutex> lock(engine_mutex_);
      const auto found = config_.sound_custom.find(key);
      if (found != config_.sound_custom.end()) previous = found->second;
      Json custom = Json::object();
      for (const auto& [name, existing] : config_.sound_custom) custom.set(name, Json(existing));
      custom.set(key, Json(leaf));
      Json patch = sound_mix_patch(config_);
      patch.set("sound_custom", custom);
      applied = apply_patch(patch, error);
    }
    if (!error.empty()) {
      fs::remove_file(final_path);
      return Json::object();
    }
    if (!previous.empty() && previous != leaf && sound_leaf_valid(previous)) delete_sound_leaf(data_root_, previous);
    return applied;
  }
  // One sound of the person's own mix: a set's sound in place of what it had. `sounds.clear` only takes its file away.
  if (command == "sounds.clear" || command == "sounds.choose") {
    const std::string chosen = args["set"].as_string();
    if (command == "sounds.choose" && !sound_set_known(chosen)) {
      error = "Unknown sound set.";
      return Json::object();
    }
    SoundEvent event = SoundEvent::saved;
    if (!sound_event_from_key(args["event"].as_string(), event)) {
      error = "Unknown sound event.";
      return Json::object();
    }
    const std::string key = sound_event_key(event);
    std::string previous;
    Json applied;
    {
      std::unique_lock<std::mutex> lock(engine_mutex_);
      const auto found = config_.sound_custom.find(key);
      if (found != config_.sound_custom.end()) previous = found->second;
      Json custom = Json::object();
      for (const auto& [name, existing] : config_.sound_custom) {
        if (name != key) custom.set(name, Json(existing));
      }
      Json patch = command == "sounds.choose" ? sound_mix_patch(config_) : Json::object();
      if (command == "sounds.choose") {
        Json picks = patch["sound_event_set"];
        picks.set(key, Json(chosen));
        patch.set("sound_event_set", picks);
      }
      patch.set("sound_custom", custom);
      applied = apply_patch(patch, error);
    }
    if (!error.empty()) return Json::object();
    if (!previous.empty() && sound_leaf_valid(previous)) delete_sound_leaf(data_root_, previous);
    return applied;
  }
  if (command == "sounds.preview") {
    SoundEvent event = SoundEvent::saved;
    if (!sound_event_from_key(args["event"].as_string(), event)) {
      error = "Unknown sound event.";
      return Json::object();
    }
    const std::string requested_set = args["set"].as_string();
    const bool known_set = sound_set_known(requested_set);
    const bool play = args["play"].as_bool(true);
    SoundBytes wav;
    int volume = 100;
    {
      std::lock_guard<std::mutex> lock(engine_mutex_);
      volume = config_.sound_volume;
    }
    volume = static_cast<int>(std::clamp<int64_t>(args["volume"].as_int(volume), 0, 200));
    if (args.has("path")) {
      std::vector<float> samples;
      if (!cut_sound(samples)) return Json::object();
      wav = std::make_shared<const std::vector<uint8_t>>(wav_from_samples(samples, 48000));
    } else if (known_set) {
      wav = set_sound(requested_set, event);
    } else {
      std::string set;
      std::string leaf;
      {
        std::lock_guard<std::mutex> lock(engine_mutex_);
        const std::string base = requested_set == kSoundMix ? kSoundMix : config_.sound_set;
        set = sound_set_for(event, base, config_.sound_event_set);
        leaf = sound_file_for(event, base, config_.sound_custom);
      }
      wav = notice_sound(event, set, leaf, data_root_);
    }
    if (play && wav && volume > 0)
      play_sound(volume == 100 ? wav : std::make_shared<const std::vector<uint8_t>>(wav_at_volume(*wav, volume)));
    Json data = Json::object();
    data.set("seconds", Json(wav ? wav_seconds(*wav) : 0.0));
    Json envelope = Json::array();
    const std::vector<float> shape =
        wav ? wav_envelope(wav->data(), wav->size(), 32) : std::vector<float>(32, 0.0f);
    for (float value : shape) envelope.push(Json(static_cast<double>(value)));
    data.set("envelope", envelope);
    return data;
  }

  // The same as the key: for a desktop that gives apps no hotkeys, where the person binds `buffrx --save` in its own settings.
  if (command == "hotkeys.press") {
    const std::string action = args["action"].as_string();
    if (!hotkey_field_for(action) && action != "quit") error = "there is no action called " + action;
    else if (args.has("at") && held_keys_.repeated(action, static_cast<uint64_t>(args["at"].as_int(0)), key_repeat_wait_ms())) return Json::object();
    else if (!action_queue || !action_queue(QueuedAction{action, false, true})) error = "too many actions are waiting";
    return Json::object();
  }

  if (command == "hotkeys.get") {
    return hotkeys_json(config_, window_, pad_problems_, pad_poller_.connected(), pad_poller_.available());
  }
  if (command == "hotkeys.capture") {
    // While the recorder listens, a pad press is a chord to show, not an action to run.
    pad_poller_.set_capturing(args["on"].as_bool(true));
    return Json::object();
  }
  if (command == "pad.navigate") {
    // The interface is in front: the pad moves it, and the poller runs for that alone.
    pad_poller_.set_navigating(args["on"].as_bool(true));
    return Json::object();
  }
  if (command == "pad.watch") {
    // A page asks for the whole pad (pad.frame), and again every few seconds while it wants it.
    pad_poller_.watch(args["on"].as_bool(true) ? 10000 : 0);
    return Json::object();
  }
  if (command == "hotkeys.suspend") {
    window_.suspend_hotkeys(args["suspended"].as_bool(true));
    return Json::object();
  }
  if (command == "hotkeys.set") {
    const std::string action = args["action"].as_string();
    const std::string chord = args["chord"].as_string();
    const bool controller = args["input"].as_string() == "controller";
    // Named before the chord is judged: a caller that sent a config field name instead of an action was
    // told "a chord needs a modifier and a key", which describes nothing it got wrong.
    if (!known_hotkey_action(action)) {
      error = "unknown hotkey action: " + action;
      return Json::object();
    }
    if (controller) {
      // An empty chord clears the binding; that is a valid state, not a bad one.
      if (chord.empty()) {
        set_hotkey_chord(config_, action, true, std::string());
      } else {
        std::string problem;
        const std::optional<uint32_t> combo = parse_pad_chord(chord, problem);
        if (!combo) {
          error = problem;
          return Json::object();
        }
        for (const std::string& other : all_hotkey_actions()) {
          if (action == other) continue;
          const std::string other_chord = pad_chord_for(config_, other);
          if (other_chord.empty()) continue;
          std::string ignored;
          const std::optional<uint32_t> other_combo = parse_pad_chord(other_chord, ignored);
          if (!other_combo || !pad_chords_conflict(*other_combo, *combo)) continue;
          error = "overlaps " + hotkey_action_name(other);
          return Json::object();
        }
        set_hotkey_chord(config_, action, true, format_pad_chord(*combo));
      }
    } else {
      if (!chord.empty()) {
        uint32_t modifiers = 0;
        uint32_t key = 0;
        std::string problem;
        if (!parse_chord(chord, modifiers, key, problem)) {
          error = problem;
          return Json::object();
        }
        std::string ignored;
        for (const auto& other : kHotkeyFields) {
          if (action == other.action) continue;
          uint32_t m = 0, k = 0;
          if (parse_chord(config_.*(other.keyboard), m, k, ignored) && modifiers == m && key == k) {
            error = "already assigned to " + hotkey_action_name(other.action);
            return Json::object();
          }
        }
      }
      set_hotkey_chord(config_, action, false, chord);
    }
    apply_hotkeys();
    // As for config.set, persist warns and retries. The live binding already changed.
    if (!persist(error)) {
      BX_LOG_WARN("settings could not be written: %s", error.c_str());
      error.clear();
    }
    if (broadcaster) broadcaster(make_event("config.changed", Json::object()));
    return hotkeys_json(config_, window_, pad_problems_, pad_poller_.connected(), pad_poller_.available());
  }

  if (command == "devices.list") {
    if (args["refresh"].as_bool(false)) host_.invalidate_audio_device_cache();
    Json data = Json::object();
    Json outputs = Json::array();
    for (const auto& device : host_.audio_devices(false)) {
      Json entry = Json::object();
      entry.set("id", Json(device.id));
      entry.set("name", Json(device.name));
      entry.set("default", Json(device.is_default));
      outputs.push(entry);
    }
    Json inputs = Json::array();
    for (const auto& device : host_.audio_devices(true)) {
      Json entry = Json::object();
      entry.set("id", Json(device.id));
      entry.set("name", Json(device.name));
      entry.set("default", Json(device.is_default));
      inputs.push(entry);
    }
    data.set("outputs", outputs);
    data.set("inputs", inputs);
    // Which listed device "Default" is right now, so a screen can say its name.
    data.set("default_output_id", Json(host_.default_audio_device_id(false)));
    data.set("default_input_id", Json(host_.default_audio_device_id(true)));
    return data;
  }
  if (command == "audio.get") {
    Json data = audio_json(config_);
    data.set("auto", auto_audio_json(host_.auto_audio_view(), auto_watcher_.ready(),
                                     auto_watch_error(auto_watcher_), false));
    data.set("source_states", host_.mixer_source_states());
    return data;
  }
  if (command == "audio.sessions") {
    // The picker's evidence: every render output's sessions, with each program's own peak so "making
    // sound" is measured rather than guessed from a running stream. Read only while a page asks.
    std::string probe_error;
    const std::vector<AudioSessionEntry> sessions = audio_session_snapshot(probe_error);
    Json data = Json::object();
    Json list = Json::array();
    for (const AudioSessionEntry& session : sessions) {
      if (!audio_process_choice_allowed(session.exe)) continue;
      Json entry = Json::object();
      entry.set("pid", Json(static_cast<int64_t>(session.pid)));
      entry.set("exe", Json(session.exe));
      entry.set("active", Json(session.active));
      entry.set("system", Json(session.system_sounds));
      entry.set("peak", Json(static_cast<double>(session.peak)));
      list.push(entry);
    }
    data.set("sessions", list);
    if (!probe_error.empty()) data.set("error", Json(probe_error));
    return data;
  }
  if (command == "audio.set") {
    Json patch = Json::object();
    patch.set("audio", args);
    apply_patch(patch, error);
    if (!error.empty()) return Json::object();
    return audio_json(config_);
  }

  if (command == "profiles.list") return profiles_json();
  if (command == "profiles.add") {
    Json profiles = profiles_json();
    if (profiles.items().size() >= 4) {
      error = "up to four profiles";  // the panel's 1-4 chips
      return Json::object();
    }
    Json entry = Json::object();
    std::string name = args["name"].as_string();
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(name.begin());
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
    if (name.size() > 32) name.resize(32);
    if (!name.empty()) entry.set("name", Json(name));
    const Json patch = args.has("patch") && args["patch"].is_object()
                           ? profile_patch(args["patch"])
                           : profile_patch(config_json());
    const std::string range_error = dynamic_range_patch_error(patch);
    if (!range_error.empty()) {
      error = range_error;
      return Json::object();
    }
    entry.set("patch", patch);
    profiles.push(entry);
    if (!write_profiles(profiles, error)) return Json::object();
    return profiles;
  }
  if (command == "profiles.update") {
    // {index, name?, patch?} updates metadata and/or merges capture/encoding settings.
    const bool has_patch = args.has("patch") && args["patch"].is_object();
    const Json incoming = has_patch ? profile_patch(args["patch"]) : Json::object();
    if (has_patch) {
      const std::string range_error = dynamic_range_patch_error(incoming);
      if (!range_error.empty()) {
        error = range_error;
        return Json::object();
      }
    }
    Json profiles = profiles_json();
    const int64_t index = args["index"].as_int(-1);
    if (index < 0 || index >= static_cast<int64_t>(profiles.items().size())) {
      error = "no such profile";
      return Json::object();
    }
    Json updated = Json::array();
    int64_t at = 0;
    for (const auto& profile : profiles.items()) {
      Json entry = profile;
      if (at == index) {
        if (args.has("name")) {
          std::string name = args["name"].as_string();
          while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(name.begin());
          while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
          if (name.size() > 32) name.resize(32);
          if (name.empty()) entry.erase("name");
          else entry.set("name", Json(name));
        }
        if (has_patch) {
          Json patch = profile["patch"].is_object() ? profile["patch"] : Json::object();
          for (const auto& [key, value] : incoming.fields()) patch.set(key, value);
          entry.set("patch", patch);
        }
      }
      updated.push(entry);
      ++at;
    }
    // Known recording guard is checked before the profile file is touched. The
    // engine can still refuse for its own reasons after the write; that path restores the file below.
    if (has_patch && !incoming.fields().empty() && index == config_.active_profile) {
      Config previewed = config_;
      config_from_json(incoming, previewed);
      const unsigned preview_changed = config_change_bits(config_, previewed);
      const std::string preflight_error =
          capture_patch_guard_error((preview_changed & kConfigRebuilds) != 0,
                                    config_.performance_when != previewed.performance_when,
                                    host_.recording_busy());
      if (!preflight_error.empty()) {
        error = preflight_error;
        return Json::object();
      }
    }
    if (!write_profiles(updated, error)) return Json::object();
    // Editing the profile in force applies the edit (Rewind's behaviour). If the engine refuses the
    // patch (recording guard, encoder refusal), the profile file is restored
    // so a combined profile/config edit leaves neither half changed.
    if (has_patch && !incoming.fields().empty() && index == config_.active_profile) {
      apply_patch(incoming, error);
      if (!error.empty()) {
        std::string rollback_error;
        if (!write_profiles(profiles, rollback_error)) {
          BX_LOG_WARN("the profile edit could not be rolled back: %s", rollback_error.c_str());
          error += " The profile file could not be restored: " + rollback_error;
        }
        return Json::object();
      }
    }
    return updated;
  }
  if (command == "profiles.save") {
    Json profiles = profiles_json();
    const int64_t index = args["index"].as_int(-1);
    if (index < 0 || index >= static_cast<int64_t>(profiles.items().size())) {
      error = "no such profile";
      return Json::object();
    }
    Json updated = Json::array();
    int64_t at = 0;
    for (const auto& profile : profiles.items()) {
      Json entry = profile;
      if (at == index) entry.set("patch", profile_patch(config_json()));
      updated.push(entry);
      ++at;
    }
    if (!write_profiles(updated, error)) return Json::object();
    return updated;
  }
  if (command == "profiles.remove") {
    Json profiles = profiles_json();
    const int64_t index = args["index"].as_int(-1);
    Json updated = Json::array();
    int64_t at = 0;
    if (index < 0 || index >= static_cast<int64_t>(profiles.items().size())) {
      error = "no such profile";
      return Json::object();
    }
    if (profiles.items().size() <= 1) {
      error = "the last profile stays";
      return Json::object();
    }
    for (const auto& profile : profiles.items()) {
      if (at != index) updated.push(profile);
      ++at;
    }
    if (!write_profiles(updated, error)) return Json::object();
    // The active index follows the list: removing the active one leaves none active.
    if (config_.active_profile == index) config_.active_profile = -1;
    else if (config_.active_profile > index) --config_.active_profile;
    if (!persist(error)) return Json::object();
    return updated;
  }
  if (command == "profiles.apply") {
    Json profiles = profiles_json();
    const int64_t index = args["index"].as_int(-1);
    if (index < 0 || index >= static_cast<int64_t>(profiles.items().size())) {
      error = "no such profile";
      return Json::object();
    }
    const Json& profile = profiles.items()[static_cast<size_t>(index)];
    const Json patch = profile_patch(profile["patch"]);
    const std::string range_error = dynamic_range_patch_error(patch);
    if (!range_error.empty()) {
      error = range_error;
      return Json::object();
    }
    apply_patch(patch, error);
    if (!error.empty()) return Json::object();
    config_.active_profile = static_cast<int>(index);
    if (!persist(error)) BX_LOG_WARN("settings could not be written: %s", error.c_str());
    error.clear();
    mark(command, "profile " + std::to_string(index + 1));
    return status_json();
  }

  if (command == "ui.show") {
    // From a second interface launch (or any client): ask the running interface to bring a view up.
    const std::string view = args["view"].as_string("main");
    if (view == "timeline") {
      // The Timeline preview is a process of its own, not a view of this window: this is the press Alt+4 makes (open on
      // the newest footage or on its empty state, close one that is open), so the interface's TIMELINE entry and the
      // hotkey can never disagree about what the key does.
      timeline_pressed();
      Json data = Json::object();
      data.set("view", Json(view));
      return data;
    }
    if (view != "main" && view != "tray" && view != "compact" && view != "hide") {
      error = "unknown view: " + view;
      return Json::object();
    }
    Json data = Json::object();
    data.set("view", Json(view));
    if (broadcaster) broadcaster(make_event("ui.show", data));
    return data;
  }
  if (command == "ui.share") {
    // The editor's clip preview asks for the Share sheet. The native panel draws it, so the request
    // becomes an event the interface acts on, the way ui.show does. Library files only: the sheet
    // fits and sends the file it is given.
    const std::string file = args["file"].as_string();
    if (!library_owns_path(file)) {
      error = "that file is not in the BuffrX library";
      return Json::object();
    }
    Json data = Json::object();
    data.set("file", Json(file));
    if (broadcaster) broadcaster(make_event("ui.share", data));
    return data;
  }
  if (command == "ui.favorite") {
    // The stars belong to the native interface (ui.json): the Timeline asks it to set one, the way ui.share does.
    const std::string file = args["file"].as_string();
    if (!library_owns_path(file)) {
      error = "that file is not in the BuffrX library";
      return Json::object();
    }
    Json data = Json::object();
    data.set("file", Json(file));
    data.set("on", Json(args["on"].as_bool()));
    if (broadcaster) broadcaster(make_event("ui.favorite", data));
    return data;
  }
  if (command == "ui.favorites") {
    Json files = Json::array();
    std::string text, parse_error;
    Json layout;
    if (read_file(data_root_ + fs::kSep + "ui.json", text) && Json::parse(text, layout, parse_error))
      for (const Json& file : layout["favorites"].items()) files.push(file);
    Json data = Json::object();
    data.set("files", files);
    return data;
  }
  if (command == "ui.capture") {
    // A panel regression is checked without hands: the view is drawn by the interface itself and saved.
    const std::string view = args["view"].as_string("main");
    const std::string file = args["file"].as_string();
    if (file.empty()) {
      error = "a file to write is needed";
      return Json::object();
    }
    // The probe's output is a PNG and nothing else: a command that writes a file must not write any
    // other kind of file to any path it is handed.
    const size_t slash = file.find_last_of("/\\");
    const size_t dot = file.find_last_of('.');
    std::string extension;
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) extension = file.substr(dot);
    for (char& character : extension) character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    if (extension != ".png") {
      error = "the capture file must end in .png";
      return Json::object();
    }
    if (!ui_capturer) {
      error = "the interface is not running";
      return Json::object();
    }
    std::string capture_error;
    if (!ui_capturer(view, file, capture_error)) {
      error = "the interface could not be captured: " + capture_error;
      return Json::object();
    }
    Json data = Json::object();
    data.set("file", Json(file));
    return data;
  }
  if (command == "ui.input") {
    std::string input_error;
    if (!ui_inputter || !ui_inputter(args, input_error)) {
      error = input_error.empty() ? std::string("the interface is not running") : input_error;
      return Json::object();
    }
    return Json::object();
  }
  if (command == "ui.frame_stats") {
    if (!ui_frame_stats) {
      error = "the interface is not running";
      return Json::object();
    }
    return ui_frame_stats(args["reset"].as_bool());
  }
  if (command == "editor.open") {
    std::vector<std::string> files;
    for (const auto& item : args["files"].items()) {
      if (!item.as_string().empty()) files.push_back(item.as_string());
    }
    if (files.empty() && !args["file"].as_string().empty()) files.push_back(args["file"].as_string());
    // The same rule every other command that names a file follows: a client may open what the library owns,
    // never a path of its own choosing. Everything else about the editor is handed over untouched.
    for (const auto& file : files) {
      if (!library_owns_path(file)) {
        error = "that file is not in the BuffrX library";
        return Json::object();
      }
    }
    // No files opens the editor empty, ready for a drop. An editor that is already open gets the files
    // instead of a second window starting. `preview`: a clip clicked in the panel plays first.
    const bool preview = args["preview"].as_bool();
    if (editor_router && editor_router(files, preview)) {
      Json data = Json::object();
      data.set("forwarded", Json(true));
      return data;
    }
    unsigned long pid = 0;
    if (!launch_editor(files, data_root_, pid, preview)) {
      error = "the editor could not be started";
      return Json::object();
    }
    Json data = Json::object();
    data.set("pid", Json(static_cast<int64_t>(pid)));
    return data;
  }

  if (command == "app.open_url") {
    // Only the web opens here: a link the interface shows is http(s), and nothing else is a "link".
    const std::string url = args["url"].as_string();
    if (!is_public_link(url)) {
      error = "that address is not a BuffrX link";
      return Json::object();
    }
    if (!open_url(url)) {
      error = "the address did not open";
      return Json::object();
    }
    return Json::object();
  }

  if (command == "update.notes") {
    // The version is the running engine's own, never a caller-supplied URL.
    const std::string version = kEngineVersion;
    UpdateFeed feed = fetch_update_feed("https://api.github.com/repos/bulhaa1/BuffrX/releases/tags/" + version,
                                        5000, std::string("BuffrX/") + version);
    if (!feed.ok && feed.error == "no release published yet")
      feed = fetch_update_feed("https://api.github.com/repos/bulhaa1/BuffrX/releases/tags/v" + version,
                               5000, std::string("BuffrX/") + version);
    Json result = Json::object();
    result.set("found", Json(feed.ok));
    result.set("version", Json(version));
    result.set("notes", Json(feed.notes));
    result.set("error", Json(feed.ok ? std::string() : feed.error));
    return result;
  }

  if (command == "update.check") {
    // One request to GitHub on the worker that already serves this command. The panel keeps its own frame.
    const int64_t now = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::system_clock::now().time_since_epoch()).count());
    Json reply;
#ifndef _WIN32
    if (!update_checks_enabled(update_package_kind())) {
      // Flatpak updates come from the desktop's own store: no request leaves the machine.
      Json data = Json::object();
      data.set("found", Json(false));
      data.set("latest", Json(""));
      data.set("notes", Json(""));
      data.set("url", Json(""));
      data.set("digest", Json(""));
      data.set("error", Json(""));
      data.set("checked_ms", Json(now));
      data.set("install", update_json());
      return data;
    }
#endif
    {
      std::lock_guard<std::mutex> update_lock(update_mutex_);
      if (!args["force"].as_bool(false) && !update_cache_.is_null() &&
          !update_check_due(update_cache_["checked_ms"].as_int(), now, !update_cache_["found"].as_bool())) {
        reply = update_cache_;
      }
    }
    if (reply.is_null()) {
      const UpdateFeed feed = fetch_update_feed(update_feed_url(), 5000, std::string("BuffrX/") + kEngineVersion);
      Json data = Json::object();
      data.set("found", Json(feed.ok));
      data.set("latest", Json(feed.latest));
      data.set("notes", Json(feed.notes));
      data.set("url", Json(feed.url));
      data.set("digest", Json(feed.digest));
      data.set("error", Json(feed.error));
      data.set("checked_ms", Json(static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count())));
      {
        std::lock_guard<std::mutex> update_lock(update_mutex_);
        update_cache_ = data;
      }
      reply = data;
    }
    // The fetch is over before this: the download is a thread of its own and a cached answer starts it too,
    // so an app that stayed open overnight still picks the release up on the next panel open.
    maybe_start_update_download(reply, args["force"].as_bool(false));
    reply.set("install", update_json());
    return reply;
  }

  if (command == "update.install") {
    // Restart now: verify the file once more, then let the main loop stop the outputs and close. The
    // installer is started from the action worker, after the writing has stopped.
    if (!kAutoUpdate) {
      error = "this build does not install updates by itself";
      return Json::object();
    }
#ifndef _WIN32
    if (!update_self_installs(update_package_kind())) {
      const std::string notice = update_package_notice(update_package_kind());
      error = notice.empty() ? "this install is updated by the system it came from" : notice;
      return Json::object();
    }
#endif
    {
      std::lock_guard<std::mutex> lock(update_mutex_);
      if (update_running_) {
        error = "the update is still downloading";
        return Json::object();
      }
    }
    PendingUpdate pending;
    std::string pending_error;
    if (!update_pending_read(data_root_, pending, pending_error)) {
      error = pending_error;
      return Json::object();
    }
    if (update_install_exhausted(pending.install_attempts)) {
      error = "the update did not install after three tries; open the release page to install it by hand";
      return Json::object();
    }
    std::string verify_error;
    if (!update_pending_verify(pending, verify_error)) {
      error = verify_error.empty() ? "the downloaded update did not check out" : verify_error;
      fs::remove_file(pending.setup);
      update_pending_clear(data_root_);
      set_update_state("failed", error + ". Try again to download it again.");
      return Json::object();
    }
    // `update.install` needs the engine lock, so `handle` already holds it here: locking it again would
    // deadlock the command worker.
    if (host_.recording_busy()) {
      error = "stop the recording first: the update will wait until it ends";
      return Json::object();
    }
    if (!action_queue || !action_queue(QueuedAction{"install_update"})) {
      error = "BuffrX is busy. Try restarting for the update again.";
      return Json::object();
    }
    Json accepted = Json::object();
    accepted.set("accepted", Json(true));
    return accepted;
  }

  if (command == "app.open_folder") {
    const std::string kind = args["kind"].as_string("clips");
    // A folder that does not exist yet (Recordings is made by the first recording) is created first: ShellExecute on a
    // missing path opens Explorer on the engine's own working directory instead.
    const auto open_made = [](const std::string& path) {
      fs::make_dir(path);
      open_folder(path);
    };
    if (kind == "clips") open_made(config_.clips_dir);
    else if (kind == "recordings") open_made(recordings_folder(config_));
    else if (kind == "screenshots") open_made(config_.screenshots_dir);
    else if (kind == "data") open_folder(data_root_);
    else if (kind == "logs") open_folder(data_root_ + fs::kSep + "logs");
    else if (kind == "timeline") {
      // The Timeline's own store: a session's media folder when one is named, else the store's root. Never
      // a path the caller built, so the argument cannot reach outside the store.
      const std::string session = args.has("session") ? args["session"].as_string() : "";
      if (!session.empty() && !session_id_is_safe(session)) {
        error = "that is not a timeline session";
        return Json::object();
      }
      open_folder(session.empty() ? session_store_root() : session_media_dir(session));
    } else {
      error = "unknown folder";
      return Json::object();
    }
    return Json::object();
  }

  if (command == "engine.restart") {
    if (restarting()) { error = "BuffrX is already restarting"; return Json::object(); }
    if (!request_restart(host_.recording_busy(), host_.timeline_writer_active(), host_.buffer_wanted(),
                         action_queue ? action_queue : [](QueuedAction) { return false; }, error, host_.save_busy()))
      return Json::object();
    Json result = Json::object();
    result.set("accepted", Json(true));
    return result;
  }

  error = "unknown command: " + command;
  return Json::object();
}

}  // namespace bx

