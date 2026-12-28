// Performance mode: the plan it applies, and the rule for when it is on. Pure, so every size and frame rate is tested.
//
// The mode is a layer over the user's settings, never a rewrite of them: ObsHost::effective_config() applies the plan on top
// of the config it reads, the Video page shows the locked rows with the values that are running, and turning the mode off
// puts the user's own back exactly. What it sets is what costs a running game frames: the picture (1920x1080 at 60 fps,
// decided with the user on 2026-11-05), the codec and the encoder's effort, the scaling filter, one audio track and a fixed
// bit rate. docs/measurement.md has the measurements the values come from.
#ifndef BUFFRX_PERFORMANCE_H
#define BUFFRX_PERFORMANCE_H

#include <string>
#include <vector>

#include "config.h"

namespace bx {

struct PerformancePlan {
  // The picture the mode runs and the bit rate was planned for: it fits in 1920x1080, keeps the screen's shape and is never
  // larger than the screen (output_on_screen in config.h). 1920x1080 on every 16:9 screen from 1080p up.
  int width = 1920;
  int height = 1080;
  int fps = 60;
  int peak_kbps = 0;  // the fixed bit rate, for that picture
  int audio_tracks = 1;
  int audio_bitrate_kbps = 128;
  std::string codec = "h264";
  std::string scale_filter = "bilinear";
  std::string encoder_mode = "fast";  // the fast tier of the machine's own encoder
};

// The plan for a clip on a screen of this size; 1920x1080 when the size is not known.
PerformancePlan performance_plan(int screen_width = 0, int screen_height = 0);

// The same plan over a person's own settings: a smaller picture or a lower rate they chose is kept, so the mode never gives the
// encoder more to do than it had.
PerformancePlan performance_plan_for(const Config& user, int screen_width, int screen_height);

// Whether the mode records one mixed track. The mixer and the automatic app lanes keep the tracks the person set up; only the
// older desktop and app-list modes are mixed down. The interface asks this too, so it never says otherwise.
inline bool performance_mixes_down(bool mixer_enabled, const std::string& audio_capture_mode) {
  return !mixer_enabled && audio_capture_mode != "auto";
}

// `user` with the plan's values in place of its own: the picture, the codec, the effort, the scaling and the rate. The
// user's object is not touched.
Config apply_performance_plan(const Config& user, const PerformancePlan& plan);

// Both the full video configuration and the capture-fit poll honor the HDR layer first.
constexpr bool performance_layer_applies(PerformanceWhen when, bool game_active, bool hdr_requested, bool force_sdr) {
  return (!hdr_requested || force_sdr) && (when == PerformanceWhen::always || game_active);
}

struct PerformanceDecision {
  bool active = false;    // whether the mode should be on
  bool deferred = false;  // the change is waiting for a recording to end
};
// When the mode is on. `when`: off, games, or always. `listed_game_running`: the game being captured is on the user's
// list. The always choice applies at once; a change caused by a game coming or going waits while a manual recording
// runs, because applying it rebuilds the pipeline. `currently_active` is what is running now.
PerformanceDecision performance_decide(PerformanceWhen when, bool listed_game_running, bool recording, bool currently_active);

// The config string for a mode, and the mode for a config string. An unknown string is off.
const char* performance_when_name(PerformanceWhen when);
PerformanceWhen parse_performance_when(const std::string& value);

}  // namespace bx

#endif  // BUFFRX_PERFORMANCE_H
