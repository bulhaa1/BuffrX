// Regression checks for #24 (a Discord fit kept the recorded mix and dropped stems) and #22's
// metadata guard (an explicit fit never passes extra tracks through by copying the original).
// Pure policy/job checks: the real media assertion runs in the engine media worker or an
// engine-linked probe, which links FFmpeg and is not part of buffrx-tests.
#include <cstdio>
#include <vector>

#include "../src/engine/audio_layout.h"
#include "../src/engine/export_job_json.h"
#include "../src/engine/media_math.h"
#include "../src/engine/share_math.h"
#include "../src/engine/share_sites.h"
#include "../src/shared/json.h"

void test_discord_fit() {
  std::printf("discord fit\n");
  using namespace bx;

  // #22: an explicit fit may send the original bytes only when it already fits and has no stems.
  // An original request is not this policy: ShareService keeps that unchanged.
  check(share_has_stems(2) && share_has_stems(6) && !share_has_stems(1) && !share_has_stems(0),
        "only more than one audio stream has stems to drop");
  check(share_video_copyable("h264") && share_video_copyable("hevc") && share_video_copyable("av1") &&
            share_video_copyable("mpeg4"),
        "MP4 video codecs can be stream-copied into a fitted file");
  check(!share_video_copyable("vp9") && !share_video_copyable("vp8") && !share_video_copyable(""),
        "a codec the MP4 muxer cannot copy is not treated as remuxable");
  check(share_fit_action(true, 1, false) == ShareFitAction::copy,
        "an under-limit single-track file is sent as it is");
  check(share_fit_action(true, 0, false) == ShareFitAction::copy,
        "an under-limit file with no audio is sent as it is");
  check(share_fit_action(true, 2, true) == ShareFitAction::remux,
        "an under-limit multitrack file with a copyable video is remuxed, never copied");
  check(share_fit_action(true, 2, false) == ShareFitAction::reencode,
        "an under-limit multitrack file with incompatible video is re-encoded");
  check(share_fit_action(false, 1, true) == ShareFitAction::reencode &&
            share_fit_action(false, 2, true) == ShareFitAction::reencode,
        "an over-limit file is re-encoded even for one track");
  check(share_is_image_path("C:\\clips\\shot.png") && share_is_image_path("C:\\clips\\shot.JPG") &&
            share_is_image_path("C:\\clips\\shot.jpeg"),
        "recognised screenshot paths are png or jpeg images");
  check(!share_is_image_path("C:\\clips\\clip.mp4") && !share_is_image_path("C:\\clips\\folder.png\\clip.mp4") &&
            !share_is_image_path("C:\\clips\\no_extension"),
        "a clip or a folder with an image name is not a screenshot");
  check(share_probe_trusted(true, 0) && share_probe_trusted(true, 1) && share_probe_trusted(true, 3),
        "a successful probe with an exact audio count is trusted");
  check(!share_probe_trusted(false, -1) && !share_probe_trusted(true, -1) && !share_probe_trusted(false, 0),
        "a failed probe or an unknown audio count is never trusted as zero tracks");
  check(share_fit_action(true, -1, true) == ShareFitAction::reencode,
        "an unknown audio count is never treated as having no stems");

  const int64_t mib20 = share_limit_bytes(20);
  ShareFit under = share_fit(30.0, 5LL * 1024 * 1024, 1920, 1080, mib20);
  check(under.fits && under.copy, "the size helper still marks a fitting file as copy");
  ShareFit forced = share_fit_reencode(30.0, 1920, 1080, mib20);
  check(forced.fits && !forced.copy && forced.video_kbps > 0 && forced.audio_kbps == kShareAudioKbps,
        "a forced fit never plans a zero-rate copy even when the file fits");
  ShareFit impossible = share_fit_reencode(1800.0, 1920, 1080, mib20);
  check(!impossible.fits, "a clip too long for the cap still has no fit plan");

  // The copy for a social site: H.264, 1080p60 at most, and a rate that suits the picture rather than the limit.
  check(share_site_ready("h264", 1920, 1080, 60.0, false) && share_site_ready("h264", 1080, 1920, 59.94, false),
        "a 1080p60 H.264 clip goes to a site as it is, upright too");
  check(!share_site_ready("av1", 1920, 1080, 60.0, false) && !share_site_ready("hevc", 1920, 1080, 60.0, false) &&
            !share_site_ready("h264", 1920, 1080, 60.0, true) && !share_site_ready("h264", 2560, 1440, 60.0, false) &&
            !share_site_ready("h264", 1920, 1080, 120.0, false) && !share_site_ready("h264", 0, 0, 60.0, false),
        "AV1, HEVC, HDR, a larger picture, a higher frame rate and an unread file need a copy");
  const int64_t site_limit = share_limit_bytes(kShareSiteLimitMib);
  check(site_limit < 512000000, "a site copy stays under 512 MB however the site counts it");
  const ShareFit site_short = share_site_fit(30.0, 2560, 1440, site_limit);
  check(site_short.fits && !site_short.copy && site_short.width == 1920 && site_short.height == 1080 &&
            site_short.video_kbps == 20736,
        "a short 1440p clip becomes 1080p at a sensible rate, not the whole limit");
  const ShareFit site_wide = share_site_fit(30.0, 3440, 1440, site_limit);
  check(site_wide.width == 1920 && site_wide.height == 804, "an ultrawide clip keeps its shape inside 1920 wide");
  check(!share_site_ready("h264", 2560, 1080, 60.0, false), "a 2560x1080 clip is too wide to go as it is");
  const ShareFit site_small = share_site_fit(30.0, 1280, 720, site_limit);
  check(site_small.width == 1280 && site_small.height == 720, "a small clip is never enlarged");
  const ShareFit site_long = share_site_fit(1200.0, 1920, 1080, site_limit);
  check(site_long.fits && (site_long.video_kbps + site_long.audio_kbps) * 1000.0 / 8.0 * 1200.0 < site_limit,
        "a long clip still fits the limit");
  check(share_site("youtube") && share_site("youtube")->original && share_site("tiktok") && !share_site("tiktok")->original,
        "YouTube takes the clip as it is, TikTok takes a copy");
  check(!share_site("") && !share_site("https://evil.invalid/"), "only the listed sites open");
  for (const ShareSite& site : kShareSites) {
    check(std::string(site.url).rfind("https://", 0) == 0, "every site opens over https");
  }

  // #24: the internal job flag is parsed, selected by the device, and acoustic edits are ignored.
  Json spec;
  std::string parse_error;
  check(Json::parse(R"({"input":"clip.mp4","output":"out.mp4","mix_only":true})", spec, parse_error),
        "a mix-only job spec parses");
  ExportJob job;
  check(export_job_from_json(spec, job, parse_error) && job.mix_only && job.volumes.empty(),
        "mix_only is carried on the job and brings no volume list with it");
  check(export_plan(job) == ExportPlan::audio_only,
        "a mix-only job copies the picture and re-encodes only the selected audio");
  check(!export_wants_faststart(job), "a mix-only share output leaves its index at the end");
  job.video_kbps = 8000;
  check(export_wants_faststart(job), "a share fit with a video rate still writes its index first");
  Json normal_spec;
  check(Json::parse(R"({"input":"clip.mp4","output":"out.mp4"})", normal_spec, parse_error),
        "a normal export spec parses");
  ExportJob normal;
  check(export_job_from_json(normal_spec, normal, parse_error) && !normal.mix_only &&
            export_plan(normal) == ExportPlan::copy,
        "an ordinary export without edits is still a stream copy");
  check(!export_wants_faststart(normal), "an ordinary save still leaves its index at the end");

  ExportJob voiced;
  voiced.volumes = {1.0, 0.5};
  check(export_plan(voiced) == ExportPlan::audio_only && export_volumes(voiced).size() == 2,
        "a normal volume edit keeps its volumes and audio-only plan");
  ExportJob mixed_volume;
  mixed_volume.mix_only = true;
  mixed_volume.volumes = {1.0, 0.0};
  check(export_volumes(mixed_volume).empty(), "mix_only ignores supplied volume edits");
  check(export_audio_streams({2, 4, 5}, true) == std::vector<int>{2},
        "mix_only selects the first audio stream by its index, not stream position zero");
  check(export_audio_streams({2, 4, 5}, false) == std::vector<int>({2, 4, 5}),
        "a normal export keeps every audio stream");
  check(export_audio_streams({}, true).empty(), "a file with no audio selects no stream");

  // The output carries at most the recorded mix: a complete, partial, imported or stale source
  // layout never makes the result claim stems, and no audio writes no layout at all.
  AudioLayout complete = imported_audio_layout(3);
  complete.buffrx = true;
  complete.aggregate = true;
  complete.complete = true;
  complete.tracks[0].role = "mix";
  complete.tracks[0].title = "BuffrX Mix";
  complete.tracks[0].sources = {"desktop", "microphone"};
  complete.tracks[1].role = "desktop";
  complete.tracks[1].title = "Desktop";
  complete.tracks[1].sources = {"desktop"};
  complete.tracks[2].role = "microphone";
  complete.tracks[2].title = "Microphone";
  complete.tracks[2].sources = {"microphone"};
  const AudioLayout only = export_mix_only_layout(complete, 3);
  check(only.tracks.size() == 1 && only.tracks[0].index == 1 && only.tracks[0].role == "mix" &&
            only.tracks[0].title == "BuffrX Mix" && !only.buffrx && !only.aggregate,
        "a mix-only output claims one recorded mix and no stems");
  AudioLayout partial = complete;
  partial.complete = false;
  partial.tracks[2].sources.clear();
  partial.tracks[2].role = "empty";
  const AudioLayout partial_only = export_mix_only_layout(partial, 3);
  check(partial_only.tracks.size() == 1 && partial_only.tracks[0].title == "BuffrX Mix",
        "a partial aggregate layout still keeps only the first recorded mix");
  const AudioLayout imported = imported_audio_layout(3);
  const AudioLayout import_only = export_mix_only_layout(imported, 3);
  check(import_only.tracks.size() == 1 && import_only.tracks[0].role == "mix" &&
            import_only.tracks[0].title == "BuffrX Mix",
        "an import or stale sidecar still selects its first stream as the mix");
  std::string mix_error;
  check(audio_mix_plan(partial_only, audio_gains({}, {}, {}, 1), mix_error) == AudioMixPlan::keep &&
            mix_error.empty(),
        "a partial aggregate layout never refuses or rebuilds a mix-only output");
  AudioLayout untitled = complete;
  untitled.tracks[0].title.clear();
  check(export_mix_only_layout(untitled, 3).tracks[0].title == "BuffrX Mix",
        "a missing mix title gets the default label");
  AudioLayout stem_named = complete;
  stem_named.tracks[0].role = "desktop";
  stem_named.tracks[0].title = "Desktop";
  check(export_mix_only_layout(stem_named, 3).tracks[0].title == "BuffrX Mix",
        "a first stream labeled as a stem is never kept as the mix title");
  const AudioLayout no_audio = export_mix_only_layout(complete, 0);
  check(no_audio.tracks.empty() && audio_mix_plan(no_audio, audio_gains({}, {}, {}, 0), mix_error) ==
                                       AudioMixPlan::keep,
        "a video with no audio produces no audio layout and no sidecar");
}
