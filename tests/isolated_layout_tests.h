// Isolated audio tracks: a stem recorded beside the mix, never a source of it. Included by
// engine_tests.cpp after check(); call test_isolated_layout() from main().
#pragma once

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>


#include "../src/engine/audio_layout.h"
#include "../src/shared/files.h"
#include "../src/shared/json.h"

namespace isolated_layout_test {

bx::AudioTrackLabel label(int index, const char* role, const char* title, std::vector<std::string> sources) {
  bx::AudioTrackLabel track;
  track.index = index;
  track.role = role;
  track.title = title;
  track.sources = std::move(sources);
  return track;
}

bx::AudioLayout base_layout() {
  bx::AudioLayout layout;
  layout.buffrx = true;
  layout.aggregate = true;
  layout.complete = true;
  layout.tracks.push_back(label(1, "mix", "BuffrX Mix", {"desktop", "app:Discord.exe"}));
  layout.tracks.push_back(label(2, "desktop", "BuffrX Desktop", {"desktop"}));
  layout.tracks.push_back(label(3, "application", "BuffrX Discord", {"app:Discord.exe"}));
  layout.tracks.push_back(label(4, "isolated", "BuffrX Spotify", {"app:Spotify.exe"}));
  return layout;
}

bool has_source(const std::vector<std::string>& sources, const std::string& source) {
  return std::find(sources.begin(), sources.end(), source) != sources.end();
}

}  // namespace isolated_layout_test

void test_isolated_layout() {
  using namespace bx;
  using namespace isolated_layout_test;
  std::printf("isolated audio layout\n");

  const std::string root = temp_directory() + fs::kSep + "isolated-layout";
  fs::make_dir(temp_directory());
  fs::make_dir(root);

  // A bound sidecar with an isolated stem round trips with its role and sources: track 1 is the
  // desktop/microphone mix, while the isolated programs are recorded beside it and not mixed into it.
  AudioLayout playable;
  playable.buffrx = true;
  playable.tracks = {
      label(1, "mix", "BuffrX Mix", {"desktop", "microphone"}),
      label(2, "desktop", "BuffrX Desktop", {"desktop"}),
      label(3, "microphone", "BuffrX Microphone", {"microphone"}),
      label(4, "isolated", "BuffrX Spotify", {"app:Spotify.exe"}),
  };
  const std::string clip = root + fs::kSep + "playable.mp4";
  write_file_atomic(clip, "playback endpoint and isolated app bytes");
  check(write_audio_layout(clip, playable), "a layout with an isolated stem is written bound");
  const AudioLayout read = read_audio_layout(clip, 4);
  check(read.buffrx && read.aggregate && read.complete,
        "a bound layout with an isolated stem reads as a complete aggregate");
  check(read.tracks.size() == 4 && read.tracks[3].role == "isolated" &&
            read.tracks[3].sources == std::vector<std::string>{"app:Spotify.exe"} &&
            read.tracks[3].title == "BuffrX Spotify",
        "the isolated role, sources and title survive the bound round trip");
  const AudioGains flat = audio_gains({1.0, 1.0, 1.0, 1.0}, {false, false, false, false}, {false, false, false, false}, 4);
  const AudioGains isolated_edit =
      audio_gains({1.0, 1.0, 1.0, 0.5}, {false, false, false, false}, {false, false, false, false}, 4);
  std::string error;
  check(audio_mix_plan(read, flat, error) == AudioMixPlan::keep && error.empty(),
        "an untouched aggregate with an isolated stem keeps its recorded mix");
  check(audio_mix_plan(read, isolated_edit, error) == AudioMixPlan::recompute && error.empty(),
        "editing an isolated stem still rebuilds the complete aggregate from its non-isolated stems");

  // Completeness ignores isolated stems: every mix source must still be found exactly once among the
  // non-isolated stems, and missing, unrelated or duplicated stem membership stays refused.
  AudioLayout missing = playable;
  missing.tracks[2].role = "empty";
  missing.tracks[2].title = "BuffrX Track 3";
  missing.tracks[2].sources.clear();
  const std::string missing_file = root + fs::kSep + "missing-stem.mp4";
  write_file_atomic(missing_file, "missing microphone stem bytes");
  check(write_audio_layout(missing_file, missing), "an incomplete layout with an isolated stem is written");
  const AudioLayout incomplete = read_audio_layout(missing_file, 4);
  check(incomplete.buffrx && incomplete.aggregate && !incomplete.complete,
        "an isolated stem does not satisfy a missing mix source");
  check(audio_mix_plan(incomplete, isolated_edit, error) == AudioMixPlan::refuse && !error.empty(),
        "an incomplete aggregate still refuses a level change with an isolated stem present");

  AudioLayout unrelated;
  unrelated.buffrx = true;
  unrelated.tracks = {
      label(1, "mix", "BuffrX Mix", {"desktop"}),
      label(2, "desktop", "BuffrX Desktop", {"desktop"}),
      label(3, "application", "BuffrX Discord", {"app:Discord.exe"}),
  };
  const std::string unrelated_file = root + fs::kSep + "unrelated.mp4";
  write_file_atomic(unrelated_file, "unrelated non-isolated stem bytes");
  check(write_audio_layout(unrelated_file, unrelated), "an unrelated non-isolated stem can be written");
  check(!read_audio_layout(unrelated_file, 3).complete,
        "a non-isolated stem holding a source outside the mix is still incomplete");

  AudioLayout duplicate;
  duplicate.buffrx = true;
  duplicate.tracks = {
      label(1, "mix", "BuffrX Mix", {"desktop"}),
      label(2, "desktop", "BuffrX Desktop", {"desktop"}),
      label(3, "desktop", "BuffrX Desktop", {"desktop"}),
      label(4, "isolated", "BuffrX Spotify", {"app:Spotify.exe"}),
  };
  const std::string duplicate_file = root + fs::kSep + "duplicate.mp4";
  write_file_atomic(duplicate_file, "duplicate membership bytes");
  check(write_audio_layout(duplicate_file, duplicate), "a duplicated mix source can be written");
  check(!read_audio_layout(duplicate_file, 4).complete,
        "a mix source on two non-isolated stems is still not a complete decomposition");

  // Invalid isolated layouts are not a shape this product wrote: isolated before or without a mix,
  // empty sources, or a source that overlaps the mix.
  AudioLayout isolated_first;
  isolated_first.buffrx = true;
  isolated_first.tracks = {
      label(1, "isolated", "BuffrX Spotify", {"app:Spotify.exe"}),
      label(2, "mix", "BuffrX Mix", {"desktop"}),
  };
  const std::string isolated_first_file = root + fs::kSep + "isolated-first.mp4";
  write_file_atomic(isolated_first_file, "isolated before mix bytes");
  check(write_audio_layout(isolated_first_file, isolated_first), "an isolated-before-mix sidecar can be written");
  check(!read_audio_layout(isolated_first_file, 2).buffrx,
        "an isolated track before the mix is refused as an import");

  AudioLayout isolated_without_mix;
  isolated_without_mix.buffrx = true;
  isolated_without_mix.tracks = {
      label(1, "desktop", "BuffrX Desktop", {"desktop"}),
      label(2, "isolated", "BuffrX Spotify", {"app:Spotify.exe"}),
  };
  const std::string isolated_without_mix_file = root + fs::kSep + "isolated-without-mix.mp4";
  write_file_atomic(isolated_without_mix_file, "isolated without mix bytes");
  check(write_audio_layout(isolated_without_mix_file, isolated_without_mix),
        "an isolated-without-mix sidecar can be written");
  check(!read_audio_layout(isolated_without_mix_file, 2).buffrx,
        "an isolated track in a layout without a mix is refused as an import");

  AudioLayout empty_isolated = playable;
  empty_isolated.tracks[3].sources.clear();
  const std::string empty_isolated_file = root + fs::kSep + "empty-isolated.mp4";
  write_file_atomic(empty_isolated_file, "empty isolated sources bytes");
  check(write_audio_layout(empty_isolated_file, empty_isolated), "an empty isolated stem can be written");
  check(!read_audio_layout(empty_isolated_file, 4).buffrx,
        "an isolated track with no sources is refused as an import");

  AudioLayout overlapping_isolated = playable;
  overlapping_isolated.tracks[3].sources = {"app:Spotify.exe", "desktop"};
  const std::string overlapping_isolated_file = root + fs::kSep + "overlapping-isolated.mp4";
  write_file_atomic(overlapping_isolated_file, "overlapping isolated mix source bytes");
  check(write_audio_layout(overlapping_isolated_file, overlapping_isolated),
        "an overlapping isolated stem can be written");
  check(!read_audio_layout(overlapping_isolated_file, 4).buffrx,
        "an isolated source that overlaps a mix source is refused as an import");

  // Joins preserve isolated roles, keep isolated sources out of the mixed track, and refuse inputs
  // whose isolated positions differ so one clip's stem is never treated as another's mix source.
  const AudioLayout base = base_layout();
  const JoinAudioLayout same = join_audio_layout({base, base});
  check(same.carries && same.error.empty() && same.layout.tracks[3].role == "isolated" &&
            same_audio_layout(same.layout, base),
        "joining identical layouts carries the isolated role unchanged");

  AudioLayout changed = base;
  changed.tracks[0].sources = {"desktop", "app:Other.exe"};
  changed.tracks[2].sources = {"app:Other.exe"};
  changed.tracks[2].title = "BuffrX Other";
  changed.tracks[3].title = "BuffrX Music";
  const JoinAudioLayout mixed = join_audio_layout({base, changed});
  check(mixed.carries && mixed.error.empty() && mixed.layout.complete &&
            mixed.layout.tracks[3].role == "isolated" &&
            mixed.layout.tracks[3].sources == std::vector<std::string>{"app:Spotify.exe"},
        "a join keeps an isolated lane isolated when other lanes change");
  check(mixed.layout.tracks[0].sources == std::vector<std::string>{"desktop", "join:track:3"} &&
            !has_source(mixed.layout.tracks[0].sources, "app:Spotify.exe"),
        "an isolated lane's source never enters the joined mix");

  AudioLayout isolated_changed = base;
  isolated_changed.tracks[3].sources = {"app:Music.exe"};
  isolated_changed.tracks[3].title = "BuffrX Music";
  const JoinAudioLayout relabeled = join_audio_layout({base, isolated_changed});
  check(relabeled.carries && relabeled.error.empty() && relabeled.layout.complete &&
            relabeled.layout.tracks[3].role == "isolated" &&
            relabeled.layout.tracks[3].sources == std::vector<std::string>{"join:track:4"},
        "an isolated lane whose program changes stays isolated with a positional identity");
  check(!has_source(relabeled.layout.tracks[0].sources, "app:Spotify.exe") &&
            !has_source(relabeled.layout.tracks[0].sources, "app:Music.exe") &&
            !has_source(relabeled.layout.tracks[0].sources, "join:track:4"),
        "a changed isolated program is excluded from the joined mix");
  const std::string joined_file = root + fs::kSep + "joined-isolated.mp4";
  write_file_atomic(joined_file, "joined isolated layout bytes");
  check(write_audio_layout(joined_file, relabeled.layout), "the joined isolated layout is written bound");
  const AudioLayout joined_read = read_audio_layout(joined_file, 4);
  check(joined_read.buffrx && joined_read.aggregate && joined_read.complete &&
            joined_read.tracks[3].role == "isolated",
        "a joined layout with an isolated position validates after the bound round trip");

  AudioLayout positions_differ = base;
  positions_differ.tracks[0].sources = {"desktop", "app:Discord.exe", "app:Other.exe"};
  positions_differ.tracks[3] = label(4, "application", "BuffrX Other", {"app:Other.exe"});
  const JoinAudioLayout position_error = join_audio_layout({base, positions_differ});
  check(!position_error.carries && !position_error.error.empty(),
        "a join refuses layouts where an isolated lane becomes a mix stem");

  AudioLayout swapped = base;
  swapped.tracks[2] = label(3, "isolated", "BuffrX Music", {"app:Music.exe"});
  swapped.tracks[3] = label(4, "application", "BuffrX Discord", {"app:Discord.exe"});
  const JoinAudioLayout swap_error = join_audio_layout({base, swapped});
  check(!swap_error.carries && !swap_error.error.empty(),
        "a join refuses layouts whose isolated positions are swapped");

  AudioLayout partial = base;
  partial.complete = false;
  partial.tracks[0].sources = {"desktop"};
  const JoinAudioLayout incomplete_join = join_audio_layout({base, partial});
  check(incomplete_join.carries && !incomplete_join.layout.complete &&
            incomplete_join.layout.tracks[3].role == "isolated" &&
            has_source(incomplete_join.layout.tracks[0].sources, "join:unlisted") &&
            !has_source(incomplete_join.layout.tracks[0].sources, "app:Spotify.exe"),
        "an incomplete join keeps its isolated lane isolated and marks the mix incomplete");

  // A mix made from the backup copy lists "spare" beside its sources: still a complete decomposition of the
  // tracks after it, so it is kept untouched and rebuilt (without the backup-only sound) when a level changes.
  AudioLayout spare_mix;
  spare_mix.buffrx = true;
  spare_mix.tracks = {
      label(1, "mix", "BuffrX Mix", {"desktop", "microphone", "spare"}),
      label(2, "microphone", "BuffrX Microphone", {"microphone"}),
      label(3, "desktop", "BuffrX Desktop", {"desktop"}),
  };
  const std::string spare_file = root + fs::kSep + "spare-mix.mp4";
  write_file_atomic(spare_file, "backup copy mix bytes");
  check(write_audio_layout(spare_file, spare_mix), "a mix made from the backup copy is written");
  const AudioLayout spare_read = read_audio_layout(spare_file, 3);
  check(spare_read.buffrx && spare_read.aggregate && spare_read.complete,
        "a mix made from the backup copy still reads as complete");
  const AudioGains spare_flat = audio_gains({1.0, 1.0, 1.0}, {false, false, false}, {false, false, false}, 3);
  const AudioGains spare_edit = audio_gains({1.0, 0.5, 1.0}, {false, false, false}, {false, false, false}, 3);
  check(audio_mix_plan(spare_read, spare_flat, error) == AudioMixPlan::keep,
        "an untouched backup-copy mix is kept as recorded");
  check(audio_mix_plan(spare_read, spare_edit, error) == AudioMixPlan::recompute,
        "a level change rebuilds a backup-copy mix from its tracks");
  AudioLayout spare_only = spare_mix;
  spare_only.tracks[0].sources = {"spare"};
  const std::string spare_only_file = root + fs::kSep + "spare-only.mp4";
  write_file_atomic(spare_only_file, "backup copy only bytes");
  check(write_audio_layout(spare_only_file, spare_only), "a mix naming only the backup copy is written");
  check(!read_audio_layout(spare_only_file, 3).complete, "a mix naming only the backup copy is not complete");

  // Leak spans travel with a chunk's labels: pending with leaks, bound, then read back with the same spans.
  AudioLayout leaked = playable;
  leaked.leaks = {
      LeakInterval{LeakKind::leak, "Spotify", 1000, 2500},
      LeakInterval{LeakKind::blocked, "Discord", 3000, 3500},
      LeakInterval{LeakKind::unavailable, "", 4000, 4200},
  };
  const std::string leaked_file = root + fs::kSep + "leaked.mp4";
  write_file_atomic(leaked_file, "chunk with leak spans bytes");
  check(write_audio_layout_pending(leaked_file, leaked), "a pending layout with leak spans is written");
  check(bind_audio_layout(leaked_file), "the pending sidecar binds to the final bytes");
  const AudioLayout leaked_read = read_audio_layout(leaked_file, 4);
  check(leaked_read.buffrx && leaked_read.aggregate && leaked_read.complete && leaked_read.leaks.size() == 3 &&
            leaked_read.leaks[0].kind == LeakKind::leak && leaked_read.leaks[0].name == "Spotify" &&
            leaked_read.leaks[0].start_ms == 1000 && leaked_read.leaks[0].end_ms == 2500 &&
            leaked_read.leaks[1].kind == LeakKind::blocked && leaked_read.leaks[1].name == "Discord" &&
            leaked_read.leaks[1].start_ms == 3000 && leaked_read.leaks[1].end_ms == 3500 &&
            leaked_read.leaks[2].kind == LeakKind::unavailable && leaked_read.leaks[2].start_ms == 4000 &&
            leaked_read.leaks[2].end_ms == 4200,
        "leak spans survive a pending write, bind and read");

  // A malformed leaks field is ignored and never makes the tracks an import.
  const std::string bad_leaks_file = root + fs::kSep + "bad-leaks.mp4";
  write_file_atomic(bad_leaks_file, "chunk with malformed leaks bytes");
  check(write_audio_layout(bad_leaks_file, leaked), "a layout with leaks is written bound");
  std::string sidecar_text;
  if (FILE* file = std::fopen((bad_leaks_file + kAudioLayoutSuffix).c_str(), "rb")) {
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) sidecar_text.append(buffer, read);
    std::fclose(file);
  }
  Json sidecar;
  std::string sidecar_error;
  check(Json::parse(sidecar_text, sidecar, sidecar_error), "the written sidecar parses as JSON");
  sidecar.set("leaks", Json("not a list"));
  check(write_file_atomic(bad_leaks_file + kAudioLayoutSuffix, sidecar.dump(2)),
        "the sidecar with a malformed leaks field is written");
  const AudioLayout bad_leaks_read = read_audio_layout(bad_leaks_file, 4);
  check(bad_leaks_read.buffrx && bad_leaks_read.aggregate && bad_leaks_read.tracks.size() == 4 &&
            bad_leaks_read.leaks.empty(),
        "a malformed leaks field is ignored without invalidating the tracks");

  // The join's spare decision looks at the leaks each joined chunk recorded inside the range it contributes.
  const auto spare_layout = [&](std::vector<LeakInterval> leaks) {
    AudioLayout layout;
    layout.buffrx = true;
    layout.aggregate = true;
    layout.complete = true;
    layout.tracks = {
        label(1, "mix", "BuffrX Mix", {"desktop", "microphone"}),
        label(2, "microphone", "BuffrX Microphone", {"microphone"}),
        label(3, "desktop", "BuffrX Desktop", {"desktop"}),
        label(4, "application", "BuffrX Game", {"app:game"}),
        label(5, "application", "BuffrX Chat", {"app:Chat.exe"}),
        label(6, "isolated", "BuffrX Spare", {"spare"}),
    };
    layout.leaks = std::move(leaks);
    return layout;
  };
  const SpareDecision within = decide_join_spare(
      {spare_layout({LeakInterval{LeakKind::leak, "Spotify", 1000, 2000}})}, 0, 0.0, 10.0, 6, 5);
  check(within.used && within.map == std::vector<int>{5, 1, 2, 3, 4} && within.missed.empty(),
        "a leak inside the joined window uses the spare");
  const SpareDecision before = decide_join_spare(
      {spare_layout({LeakInterval{LeakKind::leak, "Spotify", 1000, 2000}})}, 0, 3.0, 10.0, 6, 5);
  check(!before.used && before.missed.empty() && before.map == std::vector<int>{0, 1, 2, 3, 4},
        "a leak before the range's start does not use the spare or count as missed");
  const SpareDecision blocked_spare = decide_join_spare(
      {spare_layout({LeakInterval{LeakKind::leak, "Spotify", 1000, 2000},
                     LeakInterval{LeakKind::blocked, "Discord", 2500, 3000}})},
      0, 0.0, 10.0, 6, 5);
  check(!blocked_spare.used && blocked_spare.missed == std::vector<std::string>{"Spotify"} &&
            blocked_spare.map == std::vector<int>{0, 1, 2, 3, 4},
        "a blocked app overlapping the window forbids the spare and reports the leak names");
  const SpareDecision unavailable_spare = decide_join_spare(
      {spare_layout({LeakInterval{LeakKind::leak, "Spotify", 1000, 2000},
                     LeakInterval{LeakKind::unavailable, "", 500, 600}})},
      0, 0.0, 10.0, 6, 5);
  check(!unavailable_spare.used && unavailable_spare.map == std::vector<int>{0, 1, 2, 3, 4},
        "an unavailable spare is not used");
  const SpareDecision from_later = decide_join_spare(
      {spare_layout({LeakInterval{LeakKind::leak, "Spotify", 100, 200}})}, 2, 5.0, 10.0, 6, 5);
  check(from_later.used, "a run that starts after the request's first file begins its first file at zero");
  const SpareDecision late_leak = decide_join_spare(
      {spare_layout({}), spare_layout({LeakInterval{LeakKind::leak, "Spotify", 2000, 3000}})},
      0, 0.0, 1.0, 6, 5);
  check(!late_leak.used, "a leak after the last file's end is outside the joined window");
  const SpareDecision no_leaks = decide_join_spare({spare_layout({})}, 0, 0.0, 10.0, 6, 5);
  check(!no_leaks.used && no_leaks.missed.empty() && no_leaks.map == std::vector<int>{0, 1, 2, 3, 4},
        "a run with no leak spans drops the spare");

  SpareDecision no_spare_decision;
  check(!join_spare_decision(base_layout(), {base_layout()}, 0, 0.0, 10.0, no_spare_decision),
        "a joined layout with no spare track has no spare decision");
  SpareDecision spare_dropped;
  const bool found_spare = join_spare_decision(spare_layout({}), {spare_layout({})}, 0, 0.0, 10.0, spare_dropped);
  check(found_spare && !spare_dropped.used && spare_dropped.map == std::vector<int>{0, 1, 2, 3, 4},
        "a joined layout's spare track is dropped when the run recorded no leak");
  SpareDecision spare_used;
  const bool found_leak_spare = join_spare_decision(
      spare_layout({LeakInterval{LeakKind::leak, "Spotify", 1000, 2000}}),
      {spare_layout({LeakInterval{LeakKind::leak, "Spotify", 1000, 2000}})}, 0, 0.0, 10.0, spare_used);
  check(found_leak_spare && spare_used.used && spare_used.map == std::vector<int>{5, 1, 2, 3, 4},
        "a joined layout's spare track is used when the run recorded a leak inside the range");

  const AudioLayout six = spare_layout({LeakInterval{LeakKind::leak, "Spotify", 1000, 2000}});
  const SpareDecision drop = decide_spare(6, 5, false, false, {}, {});
  const AudioLayout dropped = layout_after_spare(six, drop);
  check(dropped.tracks.size() == 5 && dropped.aggregate && dropped.tracks[4].role == "application" &&
            dropped.tracks[4].sources == std::vector<std::string>{"app:Chat.exe"} && dropped.tracks[4].index == 5 &&
            dropped.tracks[2].role == "desktop" && dropped.tracks[2].index == 3,
        "layout_after_spare drops the spare track and renumbers the rest");
  const SpareDecision use = decide_spare(6, 5, true, false, {}, {"Spotify"});
  const AudioLayout used = layout_after_spare(six, use);
  check(used.tracks.size() == 5 && used.aggregate && used.tracks[0].role == "mix" &&
            used.tracks[0].title == "BuffrX Mix" && used.tracks[0].index == 1 &&
            used.tracks[0].sources == std::vector<std::string>{"desktop", "microphone", "spare"} &&
            used.tracks[1].role == "microphone" && used.tracks[1].index == 2 &&
            used.tracks[4].role == "application" && used.tracks[4].index == 5,
        "layout_after_spare puts the spare at track 1 as the mix and renumbers the rest");
  const AudioLayout unchanged_layout = layout_after_spare(six, SpareDecision{});
  check(unchanged_layout.tracks.size() == 6 && unchanged_layout.tracks[5].role == "isolated" &&
            unchanged_layout.aggregate,
        "an empty spare decision leaves the layout unchanged");
}
