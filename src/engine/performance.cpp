#include "performance.h"

#include "encoder_settings.h"

namespace bx {

PerformancePlan performance_plan(int screen_width, int screen_height) {
  // 1080p60 (decided with the user, 2026-11-05), without the bars a screen of another shape would get and without scaling a
  // small screen up (2026-12-28): both only gave the encoder more to do. The rate below is planned for exactly this picture.
  PerformancePlan plan;
  const PictureSize picture = output_on_screen(plan.width, plan.height, screen_width, screen_height, true);
  plan.width = picture.width;
  plan.height = picture.height;
  plan.peak_kbps = preset_kbps(plan.codec, plan.width, plan.height, plan.fps, "standard");
  return plan;
}

PerformancePlan performance_plan_for(const Config& user, int screen_width, int screen_height) {
  const bool stretch = user.stretch_mode == "stretch";
  PerformancePlan plan = stretch ? performance_plan() : performance_plan(screen_width, screen_height);
  if (stretch && screen_width > 0 && screen_height > 0 && (screen_width < plan.width || screen_height < plan.height)) {
    // Stretch fills a 16:9 picture on 1080p+ screens, but Performance mode never scales a smaller screen up.
    const PictureSize smaller = output_on_screen(plan.width, plan.height, screen_width, screen_height, true);
    if (int64_t{smaller.width} * smaller.height < int64_t{plan.width} * plan.height) {
      plan.width = smaller.width;
      plan.height = smaller.height;
    }
  }
  const PictureSize own = stretch ? PictureSize{user.output_width, user.output_height}
                                  : output_on_screen(user.output_width, user.output_height, screen_width, screen_height);
  if (own.width > 0 && own.height > 0 && int64_t{own.width} * own.height < int64_t{plan.width} * plan.height) {
    plan.width = own.width;
    plan.height = own.height;
  }
  if (user.capture_fps > 0 && user.capture_fps < plan.fps) plan.fps = user.capture_fps;
  plan.peak_kbps = preset_kbps(plan.codec, plan.width, plan.height, plan.fps, "standard");
  return plan;
}

Config apply_performance_plan(const Config& user, const PerformancePlan& plan) {
  Config out = user;
  out.output_width = plan.width;
  out.output_height = plan.height;
  out.capture_fps = plan.fps;
  out.codec = plan.codec;
  out.encoder = "auto";
  out.encoder_mode = plan.encoder_mode;
  out.encoder_options = Json::object();
  out.scale_filter = plan.scale_filter;
  out.audio_tracks = plan.audio_tracks;
  out.separate_tracks = false;
  // One track is the point of this mode for the legacy desktop mix. Automatic mode keeps its separation:
  // the person asked for separate tracks in the editor, and the video preset must not silently merge them
  // back into one desktop track. Its six encoders cost more; that is measured, not hidden (docs/measurement.md).
  if (performance_mixes_down(user.mixer_enabled, user.audio_capture_mode)) {
    // Application capture would need the loopback off and several encoders, so the effective config records
    // the desktop; the stored mode and routes are untouched and come back when the mode ends.
    out.audio_capture_mode = "desktop";
    out.audio_apps.clear();
    out.audio_bitrate_kbps = plan.audio_bitrate_kbps;
  } else if (user.mixer_enabled) {
    // The universal mixer owns its selected sources, capture mode, legacy routes and track count. Never
    // widen its capture or collapse its tracks: the mixer's own routing remains in force for the plan.
    out.audio_capture_mode = user.audio_capture_mode;
    out.audio_apps = user.audio_apps;
    out.audio_tracks = user.audio_tracks;
    out.separate_tracks = user.separate_tracks;
    out.mixer_enabled = user.mixer_enabled;
    out.audio_sources = user.audio_sources;
    out.audio_bitrate_kbps = plan.audio_bitrate_kbps;
  } else {
    out.audio_capture_mode = "auto";
    out.audio_tracks = 6;
    out.audio_bitrate_kbps = plan.audio_bitrate_kbps;
  }
  out.quality = "standard";
  out.peak_mode = "fixed";
  out.custom_kbps = plan.peak_kbps;
  return out;
}

const char* performance_when_name(PerformanceWhen when) {
  switch (when) {
    case PerformanceWhen::games: return "games";
    case PerformanceWhen::always: return "always";
    case PerformanceWhen::off: break;
  }
  return "off";
}

PerformanceWhen parse_performance_when(const std::string& value) {
  if (value == "games") return PerformanceWhen::games;
  if (value == "always") return PerformanceWhen::always;
  return PerformanceWhen::off;
}

PerformanceDecision performance_decide(PerformanceWhen when, bool listed_game_running, bool recording, bool currently_active) {
  PerformanceDecision decision;
  if (when == PerformanceWhen::always) {
    decision.active = true;
    return decision;
  }
  if (when == PerformanceWhen::off) {
    decision.active = false;
    return decision;
  }
  if (listed_game_running == currently_active) {
    decision.active = currently_active;
    return decision;
  }
  // A game came or went: that is a pipeline rebuild, so not in the middle of a recording.
  if (recording) {
    decision.active = currently_active;
    decision.deferred = true;
    return decision;
  }
  decision.active = listed_game_running;
  return decision;
}

}  // namespace bx
