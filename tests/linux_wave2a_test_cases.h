// The pure rules behind wave 2A: the capture's scale filter and the Linux sixteen audio tracks (six on Windows).
// Included by engine_tests.cpp after check(), like the other *_cases.h headers; call test_linux_wave2a() from main().
#pragma once

#include <cstdio>
#include <string>
#include <vector>

#include "../src/engine/audio_auto.h"
#include "../src/engine/audio_mixer.h"
#include "../src/engine/audio_routing.h"
#include "../src/engine/config.h"
#include "../src/engine/mixer_status.h"
#include "../src/engine/ring_spill.h"

inline void test_linux_wave2a() {
  using namespace bx;
  std::printf("scale filter and audio tracks\n");
  const bool wide = kMaxAudioTracks > 6;

  // obs_scale_type: disable 0, bicubic 2, bilinear 3, lanczos 4.
  check(effective_capture_scale_filter(2, 1920, 1080, 1920, 1080) == kScaleDisable &&
            effective_capture_scale_filter(4, 2560, 1440, 2560, 1440) == kScaleDisable,
        "a source of the canvas's size needs no filter pass");
  check(effective_capture_scale_filter(kScaleBilinear, 3840, 2160, 1920, 1080) == kScaleDisable &&
            effective_capture_scale_filter(kScaleBilinear, 1280, 720, 1920, 1080) == kScaleDisable,
        "bilinear up to twice the canvas is sampled straight onto it");
  check(effective_capture_scale_filter(kScaleBilinear, 3842, 2160, 1920, 1080) == kScaleBilinear &&
            effective_capture_scale_filter(kScaleBilinear, 1920, 2400, 1920, 1080) == kScaleBilinear,
        "a bigger downscale keeps bilinear");
  check(effective_capture_scale_filter(2, 2560, 1440, 1920, 1080) == 2 &&
            effective_capture_scale_filter(4, 1280, 720, 1920, 1080) == 4,
        "bicubic and lanczos are kept when the size differs");
  check(effective_capture_scale_filter(2, 0, 0, 0, 0) == 2 && effective_capture_scale_filter(3, 0, 1080, 1920, 1080) == 3,
        "a size not yet known keeps the chosen filter");

#ifdef _WIN32
  check(kMaxAudioTracks == 6 && kAudioAppMax == 4 && kMixerActiveManualMax == 4 && kOwnTrackAppMax == 1,
        "Windows keeps six tracks, four app routes and one app kept apart");
#else
  check(kMaxAudioTracks == 16 && kAudioAppMax == 14 && kMixerActiveManualMax == 14 && kOwnTrackAppMax == 11,
        "Linux has sixteen tracks, fourteen app routes and eleven apps kept apart");
#endif

  // ---- config round trip and clamps
  {
    Config config;
    config.audio_tracks = 16;
    config.mixer_enabled = true;
    MixerSource mic;
    mic.id = "input-1";
    mic.kind = "input";
    mic.device_id = "default";
    mic.track = 12;
    config.audio_sources = {mic};
    Config read;
    config_from_json(config_to_json(config), read);
    check(read.audio_sources.size() == 1 && read.audio_sources[0].track == (wide ? 12 : -1),
          "a source's track past six is kept on Linux and reads as automatic on Windows");
    check(read.audio_tracks >= 1 && read.audio_tracks <= kMaxAudioTracks, "the track count stays inside the build's");
    const int expected = wide ? 12 : 2;
    check(mixer_track_count(read) == expected && audio_track_count(read) == expected,
          "the mixer builds up to the highest track used and no more");
    const AudioRoutingPlan plan = plan_mixer_audio(read);
    check(plan.track_count == expected && static_cast<int>(plan.tracks.size()) == expected &&
              plan.source_mixers.size() == 1 && plan.source_mixers[0] == (1u | (1u << (expected - 1))),
          "the plan routes the source to the track the count built");
    check(mixer_isolated_track(plan.source_mixers[0]) == expected, "the mask reads back as its track");

    read.audio_sources[0].track = -1;
    check(audio_track_count(read) == 2, "one automatic source still builds two tracks, whatever the build allows");
  }

  // ---- the Desktop group: six tracks by default, more only when something sits there
  {
    Config config;
    config.mixer_enabled = true;
    MixerSource desktop;
    desktop.id = "desktop-1";
    desktop.kind = "desktop";
    MixerSource mic;
    mic.id = "input-1";
    mic.kind = "input";
    mic.device_id = "default";
    config.audio_sources = {desktop, mic};
    check(audio_track_count(config) == 6, "the default group layout builds six tracks");

    AutoAudioPref own;
    own.place = "own";
    config.audio_app_prefs["a"] = own;
    check(audio_track_count(config) == 6, "one app kept apart stays on track 5");
    config.audio_app_prefs["b"] = own;
    config.audio_app_prefs["c"] = own;
    check(audio_track_count(config) == (wide ? 8 : 6), "each further app kept apart adds one track from 7");
    check(group_place_error(config.audio_app_prefs).empty() == wide, "several apps kept apart are a Linux choice");

    std::vector<AutoAudioLane> lanes;
    for (const int track : {5, 7, 8}) {
      AutoAudioLane lane;
      lane.track = track;
      lane.exe = lane.name = track == 5 ? "a" : track == 7 ? "b" : "c";
      lane.roots = {AutoAudioRoot{static_cast<uint32_t>(track * 10), 1}};
      lanes.push_back(lane);
    }
    const AudioRoutingPlan plan = plan_mixer_audio(config, GameAudioTarget{}, lanes);
    check(static_cast<int>(plan.tracks.size()) == plan.track_count && plan.track_count == audio_track_count(config),
          "the group plan and the encoder count agree");
    check(spare_track_index(plan) == 5, "the backup copy stays track 6");
#ifndef _WIN32
    check(plan.auto_mixers[4] == (1u | (1u << 6)) && plan.auto_mixers[5] == (1u | (1u << 7)) &&
              plan.tracks[7].sources == std::vector<std::string>{"app:c"},
          "apps kept apart past six feed the mix and their own track");
#endif

    config.audio_sources[1].device_track = 9;
    check(audio_track_count(config) == (wide ? 9 : 6), "a device on a high track builds up to it");
  }

  // ---- the grouping hands out tracks by preference key, so they hold while apps come and go
  {
    AutoAudioInputs inputs;
    inputs.group_layout = true;
    inputs.now_ms = 1000;
    if (wide) inputs.extra_own_tracks = {7, 8, 9};
    AutoAudioPref own;
    own.place = "own";
    inputs.prefs["alpha"] = own;
    inputs.prefs["beta"] = own;
    AutoProcessNode node;
    node.pid = 100;
    node.exe = "beta";
    node.created_ms = 1;
    inputs.processes = {node};
    AutoAudioSession session;
    session.key = "s1";
    session.pid = 100;
    session.exe = "beta";
    session.active = true;
    inputs.sessions = {session};
    AutoLaneMemory memory;
    const AutoAudioPlan plan = plan_auto_audio(inputs, memory);
    int beta_track = 0, alpha_track = 0;
    for (const AutoAudioLane& lane : plan.lanes) {
      if (lane.exe == "beta") beta_track = lane.track;
      if (lane.exe == "alpha") alpha_track = lane.track;
    }
    check(beta_track == (wide ? 7 : 5) && alpha_track == (wide ? 5 : 0),
          "a closed app keeps its track on Linux; on Windows the running one takes the only one");
    int bus = 0;
    check(auto_bus_track(auto_bus_source(16), bus) == wide, "a bus past track 6 is read back only where it exists");
  }

  // ---- a track count that grows live needs new encoders, so the change has to say the outputs rebuild
  {
    Config before;
    before.mixer_enabled = true;
    MixerSource desktop;
    desktop.id = "desktop-1";
    desktop.kind = "desktop";
    MixerSource mic;
    mic.id = "input-1";
    mic.kind = "input";
    mic.device_id = "default";
    before.audio_sources = {desktop, mic};
    AutoAudioPref own;
    own.place = "own";
    before.audio_app_prefs["a"] = own;
    Config second = before;
    second.audio_app_prefs["b"] = own;
    check(((config_change_bits(before, second) & kConfigRebuilds) != 0) == wide,
          "a second app kept apart rebuilds the outputs where it adds a track");
    Config high = before;
    high.audio_sources[1].device_track = 9;
    check((config_change_bits(before, high) & kConfigRebuilds) != 0, "a device moved to its own track rebuilds the outputs");
  }

  // ---- the spill and a save's clocks: every track has its own offset
  {
    check(kMaxSpillTracks == kMaxAudioTracks, "the ring keeps one offset for each track");
    StreamOffsets offsets;
    for (int track = 0; track < kMaxAudioTracks; ++track) {
      PacketFields packet;
      packet.track = static_cast<uint32_t>(track);
      packet.dts = packet.pts = 1000 + track;
      packet.dts_usec = 5000 + track;
      offsets.note(packet);
    }
    bool own_offset = true;
    for (int track = 0; track < kMaxAudioTracks; ++track) {
      PacketFields packet;
      packet.track = static_cast<uint32_t>(track);
      packet.dts = packet.pts = 2000 + track;
      packet.dts_usec = 9000 + track;
      offsets.apply(packet);
      own_offset = own_offset && packet.dts == 1000 && packet.pts == 1000 && packet.dts_usec == 4000 &&
                   offsets.microseconds_for(false, static_cast<uint32_t>(track)) == 5000 + track;
    }
    check(own_offset, "no track starts at another track's clock");

    PacketFields last;
    last.track = static_cast<uint32_t>(kMaxAudioTracks - 1);
    last.size = 7;
    std::vector<uint8_t> header(static_cast<size_t>(kSpillRecordHeaderBytes));
    encode_record_header(last, header.data());
    PacketFields back;
    check(decode_record_header(header.data(), back) && back.track == last.track && back.size == 7,
          "the disk record keeps the highest track");
  }

  // ---- protocol facts above track 6
  {
    check(mixer_isolated_track((1u << 0) | (1u << 6)) == (wide ? 7 : 0) &&
              mixer_isolated_track((1u << 0) | (1u << 15)) == (wide ? 16 : 0) &&
              mixer_isolated_track((1u << 6) | (1u << 7)) == 0,
          "the isolated-track mask reaches the build's last track, and two tracks are none");
    Json state = Json::object();
    state.set("id", Json("app-1"));
    state.set("track", Json(11));
    Json states = Json::array();
    states.push(state);
    check(mixer_source_states_by_id(states).at("app-1").track == (wide ? 11 : 0), "a state's track past six is kept");
  }
}
