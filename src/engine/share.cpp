// Every BX_LOG_* in this file belongs to the share log (shared/log.h).
#define BX_LOG_AREA "share"
#include "share.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "../shared/files.h"
#include "../shared/fs.h"
#include "../shared/log.h"
#include "audio_layout.h"
#include "child_process.h"
#include "discord_webhook.h"
#include "library.h"
#include "media.h"
#include "media_export.h"
#include "platform.h"
#include "share_math.h"
#include "share_sites.h"

namespace bx {
namespace {

int64_t file_size(const std::string& path) {
  fs::Info info;
  return fs::info(path, info) ? info.size : 0;
}

std::string stem_of(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
}

// A job folder holds only what the job wrote (the fitted file, its .part, the job file): every file in
// it goes, then the folder. Never recursive, never outside the cache.
void remove_job_folder(const std::string& folder) {
  std::vector<fs::Entry> found;
  fs::list(folder, found);
  for (const fs::Entry& entry : found) {
    if (!entry.dir) fs::remove_file(folder + fs::kSep + entry.name);
  }
  fs::remove_dir(folder);
}

std::string read_text(const std::string& path) {
  std::string text;
  if (FILE* file = std::fopen(path.c_str(), "rb")) {
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
    std::fclose(file);
  }
  return text;
}

// A recognised screenshot even when the media probe could not read it: its extension and its bytes
// agree. A private multi-track video renamed .png is not a screenshot.
bool image_signature(const std::string& path) {
  unsigned char head[8] = {0};
  const size_t read = [&] {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return size_t{0};
    const size_t count = std::fread(head, 1, sizeof(head), file);
    std::fclose(file);
    return count;
  }();
  static const unsigned char png[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  if (read >= sizeof(png) && std::equal(png, png + sizeof(png), head)) return true;
  return read >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF;
}

}  // namespace

struct ShareService::Job {
  std::string id;
  std::string source;       // the library file
  std::string path;         // what is sent: the source itself for a copy, else the fitted file
  std::string folder;       // the job's cache folder, "" for a copy
  std::string state = "fitting";  // fitting | ready | posting | posted | failed
  std::string destination;       // the destination captured when Post was pressed
  std::string error;
  double progress = 0.0;
  double duration = 0.0;
  int64_t source_bytes = 0;
  int64_t bytes = 0;
  int64_t limit_bytes = 0;
  int source_width = 0, source_height = 0;
  ShareFit fit;       // how it is sent: as it is (copy) or re-encoded to these
  ShareFit plan;      // what "Make it ready for Discord" would do, shown before anything is encoded
  bool fitting = false;  // the user asked for the Discord fit
  bool site = false;     // the copy is for a social site: H.264 MP4, 1080p60 at most
  double source_fps = 0.0;
  bool remux = false;    // under-limit multitrack fit: copy video and the mix, dropping the stems
  int expected_audio_streams = 0;  // the fitted file must carry this many audio streams (0 or 1)
  bool used = false;        // copied or posted: the file must outlive the sheet
  std::atomic<bool> cancel{false};
  PipedChild* process = nullptr;  // the export while it runs, guarded by the service's mutex
};

ShareService::ShareService(std::string data_root, std::string engine_exe)
    : data_root_(std::move(data_root)), engine_exe_(std::move(engine_exe)) {
  cache_root_ = data_root_ + fs::kSep + "share-cache";
  clean_cache();
}

ShareService::~ShareService() { shutdown(); }

void ShareService::clean_cache() {
  // Anything a day old is gone: a clip copied yesterday has been pasted by now.
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  std::vector<fs::Entry> found;
  fs::list(cache_root_, found);
  for (const fs::Entry& entry : found) {
    if (entry.dir && !entry.link && now - entry.modified_ms > 24ll * 3600 * 1000) remove_job_folder(cache_root_ + fs::kSep + entry.name);
  }
}

Json ShareService::job_json_locked(const Job& job) const {
  Json json = Json::object();
  json.set("id", Json(job.id));
  json.set("file", Json(job.source));
  json.set("path", Json(job.state == "fitting" || job.state == "failed" ? std::string() : job.path));
  json.set("state", Json(job.state));
  json.set("progress", Json(job.progress));
  if (!job.destination.empty()) json.set("destination", Json(job.destination));
  if (!job.error.empty()) json.set("error", Json(job.error));
  json.set("copy", Json(job.fit.copy));
  json.set("duration", Json(job.duration));
  json.set("source_bytes", Json(job.source_bytes));
  json.set("bytes", Json(job.bytes));
  json.set("limit_bytes", Json(job.limit_bytes));
  json.set("width", Json(job.fit.width));
  json.set("height", Json(job.fit.height));
  json.set("video_kbps", Json(job.fit.video_kbps));
  // The share of the source's bits per pixel the sent file keeps: what the sheet's quality line reads.
  double kept = 1.0;
  if (!job.fit.copy && !job.remux && job.duration > 0.0 && job.source_bytes > 0 && job.fit.width > 0 && job.source_width > 0) {
    const double source_rate = static_cast<double>(job.source_bytes) * 8.0 / job.duration / (job.source_width * job.source_height);
    const double sent_rate = (job.fit.video_kbps + job.fit.audio_kbps) * 1000.0 / (job.fit.width * job.fit.height);
    kept = source_rate > 0.0 ? std::min(1.0, sent_rate / source_rate) : 1.0;
  }
  json.set("kept", Json(kept));
  json.set("used", Json(job.used));
  // Whether what is sent fits the upload limit, and what the Discord fit would make of it.
  json.set("fitting", Json(job.fitting));
  json.set("site", Json(job.site));
  json.set("fits_limit", Json(job.fit.copy ? job.source_bytes <= job.limit_bytes : true));
  json.set("plan_possible", Json(job.plan.fits));
  json.set("plan_copy", Json(job.plan.copy));
  json.set("plan_width", Json(job.plan.width));
  json.set("plan_height", Json(job.plan.height));
  return json;
}

void ShareService::publish(const std::shared_ptr<Job>& job) {
  Json data;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    data = job_json_locked(*job);
  }
  if (emit) emit("share.changed", data);
}

std::shared_ptr<ShareService::Job> ShareService::find(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = jobs_.find(id);
  return found == jobs_.end() ? nullptr : found->second;
}

bool ShareService::prepare(const std::string& file, int limit_mib, bool fit, bool site, Json& reply, std::string& error) {
  if (site) {
    fit = true;
    limit_mib = kShareSiteLimitMib;
  }
  if (!library_owns_path(file)) {
    error = "that file is not in the BuffrX library";
    return false;
  }
  auto job = std::make_shared<Job>();
  job->source = file;
  job->site = site;
  job->source_bytes = file_size(file);
  job->limit_bytes = share_limit_bytes(limit_mib);
  if (job->source_bytes <= 0) {
    error = "the file is empty or gone";
    return false;
  }
  bool remux_plan = false;
  int expected_audio = 0;
  const MediaInfo info = media_probe(file);
  const bool image = share_is_image_path(file) && image_signature(file);
  if (image && !(info.ok && info.audio_stream_count > 0)) {
    // A recognised screenshot: it is sent as it is when it fits, and a fit cannot change a picture.
    if (info.ok && info.width > 0) {
      job->source_width = info.width;
      job->source_height = info.height;
    }
    if (job->source_bytes <= job->limit_bytes) {
      job->plan.fits = true;
      job->plan.copy = true;
    } else if (fit) {
      error = info.reason.empty() ? "the file is too large to share and is not a clip" : info.reason;
      return false;
    }
  } else if (info.ok && info.width > 0) {
    job->duration = info.duration_seconds;
    job->source_width = info.width;
    job->source_height = info.height;
    job->plan = share_fit(info.duration_seconds, job->source_bytes, info.width, info.height, job->limit_bytes);
    const bool trusted = share_probe_trusted(info.ok, info.audio_stream_count) && !info.video_codec.empty();
    if (fit && !trusted) {
      // An explicit fit must know every stream before it may copy or remux a file: a probe failure
      // or an unknown audio count is never read as "no audio".
      error = "the clip's video and audio streams could not be read safely";
      return false;
    }
    if (trusted) {
      const int audio_streams = info.audio_stream_count;
      if (fit) expected_audio = audio_streams > 0 ? 1 : 0;
      const bool hdr_source = info.video_color.classification == VideoColorClass::pq ||
                              info.video_color.classification == VideoColorClass::hlg;
      // The source's own stream count decides whether an explicit fit would pass stems through; a
      // missing, stale or partial sidecar never makes that safe. Video compatibility decides whether
      // a fitting multitrack file can be remuxed instead of re-encoded. An HDR source is never sent
      // by copy or remux: a Discord fit re-encodes it to SDR.
      if (site) {
        job->source_fps = media_details(file).fps;
        const size_t dot = file.find_last_of('.');
        const bool mp4 = dot != std::string::npos && (file.substr(dot) == ".mp4" || file.substr(dot) == ".MP4");
        const bool ready = job->plan.copy && share_site_ready(info.video_codec, info.width, info.height, job->source_fps, hdr_source);
        if (!ready) {
          job->plan = share_site_fit(job->duration, job->source_width, job->source_height, job->limit_bytes);
        } else if (!mp4 || share_has_stems(audio_streams)) {
          job->plan.copy = false;
          job->plan.video_kbps = 0;
          job->plan.audio_kbps = kShareAudioKbps;
          remux_plan = true;
        }
      } else if (hdr_source && fit) {
        job->plan = share_fit_reencode(job->duration, job->source_width, job->source_height, job->limit_bytes);
      } else {
        switch (share_fit_action(job->plan.copy, audio_streams, share_video_copyable(info.video_codec))) {
          case ShareFitAction::remux:
            job->plan.copy = false;
            job->plan.video_kbps = 0;
            job->plan.audio_kbps = kShareAudioKbps;
            remux_plan = true;
            break;
          case ShareFitAction::reencode:
            if (job->plan.copy) {
              job->plan = share_fit_reencode(job->duration, job->source_width, job->source_height, job->limit_bytes);
            }
            break;
          case ShareFitAction::copy:
            break;
        }
      }
    }
  } else if (job->source_bytes <= job->limit_bytes) {
    if (fit) {
      // Not a recognised screenshot or readable video: never pass it through on an explicit fit.
      error = info.reason.empty() ? "the file could not be read as a clip" : info.reason;
      return false;
    }
    job->plan.fits = true;
    job->plan.copy = true;
  } else if (fit) {
    error = info.reason.empty() ? "the file is too large to share and is not a clip" : info.reason;
    return false;
  }
  job->fitting = fit;
  if (!fit) {
    // The original, as it is: nothing is encoded until the user asks for the Discord fit.
    job->fit = ShareFit{};
    job->fit.fits = true;
    job->fit.copy = true;
    job->fit.width = job->source_width;
    job->fit.height = job->source_height;
  } else {
    job->fit = job->plan;
    job->remux = remux_plan;
    job->expected_audio_streams = expected_audio;
  }
  if (!job->fit.fits) {
    error = "this clip is too long to fit in " + std::to_string(job->limit_bytes / (1024 * 1024)) +
            " MB - trim it in the editor first";
    return false;
  }
  bool launch = false;
  std::string job_id;
  int64_t log_source_bytes = 0, log_limit_bytes = 0;
  bool log_copy = false, log_remux = false;
  ShareFit log_fit;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) {
      error = "BuffrX is closing";
      return false;
    }
    job->id = "s" + std::to_string(uptime_ms()) + "-" + std::to_string(++next_id_);
    if (job->fit.copy) {
      job->path = file;
      job->bytes = job->source_bytes;
      job->state = "ready";
      job->progress = 1.0;
    } else {
      job->folder = cache_root_ + fs::kSep + job->id;
      job->path = job->folder + fs::kSep + stem_of(file) + ".mp4";
      ++running_;
      launch = true;
    }
    jobs_[job->id] = job;
    reply = job_json_locked(*job);
    job_id = job->id;
    log_source_bytes = job->source_bytes;
    log_limit_bytes = job->limit_bytes;
    log_copy = job->fit.copy;
    log_remux = job->remux;
    log_fit = job->fit;
  }
  if (launch) {
    // The thread holds the service, not the other way round: shutdown may give up waiting before this
    // one reaches its next checkpoint, and it must not then write into a destroyed service.
    std::shared_ptr<ShareService> self = shared_from_this();
    std::thread([self, job] {
      self->run_fit(job);
      std::lock_guard<std::mutex> lock(self->mutex_);
      if (--self->running_ == 0) self->idle_.notify_all();
    }).detach();
  }
  BX_LOG_INFO("share %s: %lld bytes, limit %lld, %s %dx%d at %d kbps", job_id.c_str(),
              static_cast<long long>(log_source_bytes), static_cast<long long>(log_limit_bytes),
              log_copy ? "sent as it is" : log_remux ? "remuxing to" : "fitting to", log_fit.width,
              log_fit.height, log_fit.video_kbps);
  return true;
}

void ShareService::run_fit(std::shared_ptr<Job> job) {
  std::string job_id, source, folder, path;
  int64_t limit_bytes = 0;
  double duration = 0.0;
  int source_width = 0, source_height = 0, expected_audio = 0;
  ShareFit fit, plan;
  bool remux = false, site = false;
  double source_fps = 0.0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    site = job->site;
    source_fps = job->source_fps;
    job_id = job->id;
    source = job->source;
    folder = job->folder;
    path = job->path;
    limit_bytes = job->limit_bytes;
    duration = job->duration;
    source_width = job->source_width;
    source_height = job->source_height;
    expected_audio = job->expected_audio_streams;
    fit = job->fit;
    plan = job->plan;
    remux = job->remux;
  }
  fs::make_dir(cache_root_);
  fs::make_dir(folder);
  int kbps = fit.video_kbps;
  auto publish_fields = [&]() {
    std::lock_guard<std::mutex> lock(mutex_);
    job->fit = fit;
    job->plan = plan;
    job->remux = remux;
    job->expected_audio_streams = expected_audio;
  };
  auto discard_output = [&]() {
    if (folder.empty() || path.rfind(folder + fs::kSep, 0) != 0) return;
    fs::remove_file(path);
    fs::remove_file(path + ".part");
    fs::remove_file(path + ".part.mp4");
    remove_audio_layout(path);
  };
  auto fail = [&](const char* message) {
    std::lock_guard<std::mutex> lock(mutex_);
    job->state = "failed";
    job->error = message;
  };
  auto prepare_reencode = [&](const char* why) {
    const ShareFit reencode = site ? share_site_fit(duration, source_width, source_height, limit_bytes)
                                   : share_fit_reencode(duration, source_width, source_height, limit_bytes);
    if (!reencode.fits || reencode.copy || reencode.video_kbps <= 0) return false;
    fit = reencode;
    plan = reencode;
    remux = false;
    kbps = reencode.video_kbps;
    discard_output();
    publish_fields();
    BX_LOG_INFO("share %s: %s; re-encoding at %d kbps", job_id.c_str(), why, kbps);
    return true;
  };
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (job->cancel) return;
    if (!remux && kbps <= 0) {
      if (!prepare_reencode("the fit had no video rate")) {
        fail("the clip did not come out small enough - trim it in the editor first");
        break;
      }
    }
    const bool remux_attempt = remux;
    const int audio_kbps = fit.audio_kbps > 0 ? fit.audio_kbps : kShareAudioKbps;
    fit.audio_kbps = audio_kbps;
    publish_fields();
    // The job file: ExportJob's fields. mix_only keeps only track 1, the recorded mix, and no
    // volume edits: the stems are never written and the mix is never scaled to zero.
    Json spec = Json::object();
    spec.set("input", Json(source));
    spec.set("output", Json(path));
    // A remux copies the picture (no video_kbps); an encode names its rate.
    if (!remux_attempt) spec.set("video_kbps", Json(kbps));
    spec.set("audio_kbps", Json(audio_kbps));
    if (fit.width != source_width || fit.height != source_height) {
      spec.set("out_width", Json(fit.width));
      spec.set("out_height", Json(fit.height));
    }
    if (site && !remux_attempt && source_fps > kShareSiteFps + 0.5) spec.set("fps", Json(kShareSiteFps));
    spec.set("mix_only", Json(true));
    // SDR sources keep today's path; HDR sources are tone-mapped in the share process.
    spec.set("dynamic_range", Json("sdr"));
    const std::string spec_path = folder + fs::kSep + "job.json";
    if (!write_file_atomic(spec_path, spec.dump())) {
      fail("the share cache could not be written");
      break;
    }

    // Below the usual priority: a fit runs while a game may still be running, and the game comes first.
    const std::unique_ptr<PipedChild> process = PipedChild::start({engine_exe_, "--media-export", spec_path}, true);
    if (!process) {
      fail("the export could not be started");
      break;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      job->process = process.get();
      if (job->cancel) process->end();
    }
    std::string pending, failure;
    bool exported = false;
    double reported = -1.0;
    char buffer[512];
    while (const size_t read = process->read(buffer, sizeof(buffer))) {
      pending.append(buffer, read);
      size_t newline = 0;
      while ((newline = pending.find('\n')) != std::string::npos) {
        std::string line = pending.substr(0, newline);
        pending.erase(0, newline + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("PROGRESS ", 0) == 0) {
          // The second pass (a file that came out over the limit) is the last stretch of the bar.
          const double share = std::atof(line.c_str() + 9);
          const double overall = attempt == 0 ? share * 0.9 : 0.9 + share * 0.1;
          if (overall - reported >= 0.02) {
            reported = overall;
            {
              std::lock_guard<std::mutex> lock(mutex_);
              job->progress = overall;
            }
            publish(job);
          }
        } else if (line.rfind("EXPORT_OK", 0) == 0) {
          exported = true;
        } else if (line.rfind("EXPORT_FAIL ", 0) == 0) {
          failure = line.substr(12);
        }
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      job->process = nullptr;
    }
    process->finish(10000);
    if (job->cancel) return;  // the sheet closed: cancel() cleans up
    if (!exported) {
      if (remux_attempt && prepare_reencode("the remux did not finish")) continue;
      fail(failure.empty() ? "the export stopped" : failure.c_str());
      break;
    }
    const int64_t bytes = file_size(path);
    if (bytes > 0 && bytes <= limit_bytes) {
      // A fitted file is ready only when it really carries the stream count the fit selected:
      // no audio for a silent source, one mix track otherwise, never a leftover stem.
      const MediaInfo produced = media_probe(path, kSaveWait);
      if (!produced.ok || produced.audio_stream_count != expected_audio) {
        discard_output();
        fail(produced.ok ? "the prepared clip did not have the expected audio tracks"
                         : "the prepared clip could not be verified");
        break;
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        fit.video_kbps = kbps;
        job->fit = fit;
        job->plan = plan;
        job->remux = remux;
        job->bytes = bytes;
        job->state = "ready";
        job->progress = 1.0;
      }
      break;
    }
    // Over the limit (an encoder that overshoots its rate, or a remux whose audio grew): once more,
    // smaller or re-encoded. An encoder that will not go below the rate its picture costs ignores a
    // lower number rather than honouring it - measured, the same file came out at every rate under
    // that floor - so the picture steps down the ladder and the rate follows only when there is no
    // step left.
    BX_LOG_INFO("share %s came out at %lld bytes over a %lld limit; fitting again", job_id.c_str(),
                static_cast<long long>(bytes), static_cast<long long>(limit_bytes));
    if (attempt == 1 || bytes <= 0) {
      discard_output();
      fail("the clip did not come out small enough - trim it in the editor first");
      break;
    }
    if (remux_attempt) {
      if (!prepare_reencode("the remux came out over the limit")) {
        discard_output();
        fail("the clip did not come out small enough - trim it in the editor first");
        break;
      }
      continue;
    }
    const ShareFit smaller = share_fit_smaller(fit);
    if (smaller.width > 0) {
      fit.width = smaller.width;
      fit.height = smaller.height;
    } else {
      const double scale = static_cast<double>(limit_bytes) / static_cast<double>(bytes) * 0.92;
      kbps = std::max(250, static_cast<int>(kbps * scale));
    }
    fit.video_kbps = kbps;
    plan = fit;
    publish_fields();
  }
  fs::remove_file(folder + fs::kSep + "job.json");
  std::string state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state = job->state;
  }
  if (state == "failed") discard_output();
  BX_LOG_INFO("share %s: %s", job_id.c_str(), state.c_str());
  publish(job);
}

bool ShareService::get(const std::string& id, Json& reply, std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = jobs_.find(id);
  if (found == jobs_.end()) {
    error = "no such share";
    return false;
  }
  reply = job_json_locked(*found->second);
  return true;
}

bool ShareService::copy(const std::string& id, std::string& error) {
  const std::shared_ptr<Job> job = find(id);
  std::string path;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!job || (job->state != "ready" && job->state != "posted")) {
      error = job ? "the clip is not ready yet" : "no such share";
      return false;
    }
    path = job->path;
  }
  if (!copy_files_to_clipboard({path})) {
    error = "the clipboard could not be set";
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    job->used = true;
  }
  publish(job);
  return true;
}

bool ShareService::open_site(const std::string& id, const std::string& site_id, std::string& error) {
  const ShareSite* site = share_site(site_id);
  if (!site) {
    error = "no such site";
    return false;
  }
  const std::shared_ptr<Job> job = find(id);
  std::string path;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!job || (job->state != "ready" && job->state != "posted")) {
      error = job ? "the clip is not ready yet" : "no such share";
      return false;
    }
    if (share_is_image_path(job->source) ? !site->images : !site->original && !job->site) {
      error = std::string("this file is not ready for ") + site->name;
      return false;
    }
    path = job->path;
    job->used = true;  // before the page opens: closing the sheet must not delete the file being dragged
  }
  if (read_env("BUFFRX_TEST_NO_DIALOGS", nullptr, 0) == 0) {  // a probe opens no browser on the person's PC
    if (!open_url(site->url)) {
      error = "the browser did not open";
      return false;
    }
    reveal_file(path);  // after the page, so the folder is in front of it
  }
  BX_LOG_INFO("share %s: opened %s", id.c_str(), site->id);
  publish(job);
  return true;
}

bool ShareService::post_discord(const std::string& id, const std::string& message, const std::string& webhook_id,
                                Json& reply, std::string& error) {
  std::string url, destination;
  if (!load_webhook(webhook_id, url, destination, error)) return false;
  const std::shared_ptr<Job> job = find(id);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!job || (job->state != "ready" && job->state != "posted")) {
      error = job ? "the clip is not ready yet" : "no such share";
      return false;
    }
    if (job->fit.copy && job->source_bytes > job->limit_bytes) {
      error = "it is larger than the channel takes";
      return false;
    }
    if (stopped_) {
      error = "BuffrX is closing";
      return false;
    }
    job->state = "posting";
    job->destination = destination;
    job->progress = 0.0;
    job->error.clear();
    ++running_;
    reply = job_json_locked(*job);
  }
  std::shared_ptr<ShareService> self = shared_from_this();
  std::thread([self, job, url, message] {
    self->run_post(job, url, message);
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (--self->running_ == 0) self->idle_.notify_all();
  }).detach();
  return true;
}

void ShareService::run_post(std::shared_ptr<Job> job, std::string url, std::string message) {
  double reported = -1.0;
  auto progress = [&](double share) {
    if (share < 1.0 && share - reported < 0.02) return;
    reported = share;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      job->progress = share;
    }
    publish(job);
  };
  WebhookPost post = discord_webhook_post(url, job->path, message, progress, &job->cancel);
  if (!post.ok && post.status == 429 && !job->cancel) {
    // Discord's own rate limit: wait what it asked (ten seconds at most) and try once more.
    const double wait = std::clamp(post.retry_after, 0.5, 10.0);
    for (double waited = 0; waited < wait && !job->cancel; waited += 0.1) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!job->cancel) post = discord_webhook_post(url, job->path, message, progress, &job->cancel);
  }
  if (job->cancel) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (post.ok) {
      job->state = "posted";
      job->used = true;
      job->progress = 1.0;
    } else {
      // Back to ready: the file is still good, and the sheet can try again or copy it instead.
      job->state = "ready";
      job->error = post.error;
    }
  }
  BX_LOG_INFO("share %s: %s", job->id.c_str(), post.ok ? "posted to Discord" : post.error.c_str());
  publish(job);
}

bool ShareService::cancel(const std::string& id, std::string& error) {
  std::shared_ptr<Job> job;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = jobs_.find(id);
    if (found == jobs_.end()) {
      error = "no such share";
      return false;
    }
    job = found->second;
    // Set before anything else: this is the flag the post's upload checks between chunks, and what the
    // fit's export process is stopped with.
    job->cancel = true;
    jobs_.erase(found);
    if (job->process) job->process->end();
  }
  if (job->used || job->folder.empty()) return true;
  // A file nobody used goes now. A running fit or post is stopped first; its thread may still hold the
  // file for a moment (a post can sit in a stalled socket write for up to 30 s), so the folder is
  // removed from a thread that waits for it, and says so once when it never goes.
  const std::string folder = job->folder;
  const std::string job_id = job->id;
  std::thread([folder, job_id] {
    for (int tries = 0; tries < 300; ++tries) {
      remove_job_folder(folder);
      if (!fs::exists(folder)) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    BX_LOG_WARN("share %s: its cached folder could not be removed - a file in it is still open", job_id.c_str());
  }).detach();
  return true;
}

// These helpers run under webhook_mutex_. The old single-webhook file is read in place and is only
// converted on the next successful write, so an upgrade does not lose the saved address.
bool ShareService::read_webhooks(std::vector<WebhookEntry>& hooks, std::string& error) {
  hooks.clear();
  Json stored;
  std::string parse_error;
  const std::string text = read_text(data_root_ + fs::kSep + "share.json");
  if (text.empty() && !fs::exists(data_root_ + fs::kSep + "share.json")) return true;
  if (!Json::parse(text, stored, parse_error) || !stored.is_object()) {
    error = "saved Discord destinations could not be read";
    return false;
  }
  if (stored.has("webhooks")) {
    if (!stored["webhooks"].is_array()) { error = "saved Discord destinations could not be read"; return false; }
    for (const Json& item : stored["webhooks"].items()) {
      WebhookEntry entry{item["id"].as_string(), item["name"].as_string(), item["webhook"].as_string()};
      if (entry.id.empty() || entry.name.empty() || entry.sealed.empty() || webhook_find(hooks, entry.id)) {
        error = "saved Discord destinations could not be read";
        return false;
      }
      hooks.push_back(std::move(entry));
    }
  } else if (!stored["webhook"].as_string().empty()) {
    std::string url;
    if (!unprotect_secret(stored["webhook"].as_string(), url) || !discord_webhook_valid(url)) {
      error = "the saved Discord webhook could not be opened";
      return false;
    }
    hooks.push_back({discord_webhook_id(url), discord_webhook_hint(url), stored["webhook"].as_string()});
  }
  return true;
}

bool ShareService::write_webhooks(const std::vector<WebhookEntry>& hooks, std::string& error) {
  Json stored = Json::object(), list = Json::array();
  for (const auto& hook : hooks) {
    Json item = Json::object();
    item.set("id", Json(hook.id));
    item.set("name", Json(hook.name));
    item.set("webhook", Json(hook.sealed));
    list.push(item);
  }
  stored.set("webhooks", list);
  // A rolled-back engine can still read the first destination in its original single-webhook field.
  if (!hooks.empty()) stored.set("webhook", Json(hooks.front().sealed));
  if (write_file_atomic(data_root_ + fs::kSep + "share.json", stored.dump(2))) return true;
  error = "the Discord destinations could not be saved";
  return false;
}

bool ShareService::load_webhook(const std::string& id, std::string& url, std::string& name, std::string& error) {
  std::lock_guard<std::mutex> lock(webhook_mutex_);
  std::vector<WebhookEntry> hooks;
  if (!read_webhooks(hooks, error)) return false;
  const WebhookEntry* hook = webhook_find(hooks, id);
  if (!hook) {
    error = id.empty() ? "no Discord webhook is set - add one in Settings, Sharing"
                       : "that Discord destination is no longer saved - choose another";
    return false;
  }
  if (!unprotect_secret(hook->sealed, url) || discord_webhook_id(url) != hook->id) {
    error = "the saved Discord webhook could not be opened";
    return false;
  }
  name = hook->name;
  return true;
}

Json ShareService::webhook_json() {
  std::lock_guard<std::mutex> lock(webhook_mutex_);
  std::vector<WebhookEntry> hooks;
  std::string error;
  if (!read_webhooks(hooks, error)) hooks.clear();
  Json json = Json::object(), list = Json::array();
  for (const auto& hook : hooks) {
    Json entry = Json::object();
    entry.set("id", Json(hook.id));
    entry.set("name", Json(hook.name));
    entry.set("hint", Json("webhook \xE2\x80\xA6" + hook.id.substr(hook.id.size() > 4 ? hook.id.size() - 4 : 0)));
    list.push(entry);
  }
  json.set("set", Json(!hooks.empty()));
  json.set("hint", Json(hooks.empty() ? std::string() : list.items()[0]["hint"].as_string()));
  json.set("webhooks", list);
  if (!error.empty()) json.set("error", Json(error));
  return json;
}

bool ShareService::set_webhook(const std::string& url, const std::string& name, bool add, std::string& error) {
  if (!discord_webhook_valid(url)) {
    error = "that is not a Discord webhook address (it starts https://discord.com/api/webhooks/)";
    return false;
  }
  if (add && (name.empty() || name.size() > 120 || name.find_first_not_of(" \t\r\n") == std::string::npos)) {
    error = "enter a server name of up to 120 bytes";
    return false;
  }
  const std::string sealed = protect_secret(url);
  if (sealed.empty()) {
    error = "the webhook could not be saved";
    return false;
  }
  std::lock_guard<std::mutex> lock(webhook_mutex_);
  std::vector<WebhookEntry> hooks;
  if (!read_webhooks(hooks, error)) return false;
  if (!add) hooks.clear();  // the original protocol command replaced the one saved webhook
  webhook_upsert(hooks, {discord_webhook_id(url), name.empty() ? discord_webhook_hint(url) : name, sealed});
  if (!write_webhooks(hooks, error)) return false;
  BX_LOG_INFO("a Discord webhook was set (%s)", discord_webhook_hint(url).c_str());
  return true;
}

bool ShareService::clear_webhook(const std::string& id, std::string& error) {
  std::lock_guard<std::mutex> lock(webhook_mutex_);
  std::vector<WebhookEntry> hooks;
  if (!read_webhooks(hooks, error)) return false;
  if (id.empty()) hooks.clear();  // an older client removes its only known destination
  else if (!webhook_remove(hooks, id)) { error = "that Discord destination is no longer saved"; return false; }
  if (!write_webhooks(hooks, error)) return false;
  BX_LOG_INFO("the Discord webhook was removed");
  return true;
}

void ShareService::shutdown() {
  std::unique_lock<std::mutex> lock(mutex_);
  if (stopped_ && running_ == 0) return;
  stopped_ = true;
  for (auto& [id, job] : jobs_) {
    job->cancel = true;
    if (job->process) job->process->end();
  }
  if (!idle_.wait_for(lock, std::chrono::seconds(10), [this] { return running_ == 0; })) {
    BX_LOG_WARN("%d share jobs were still running at shutdown", running_);
  }
}

}  // namespace bx
