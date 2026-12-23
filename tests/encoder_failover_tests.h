// Failover policy checks (plan 011 A3 and A4).
// Include after check(); call test_encoder_failover() from main().
#pragma once

#include "../src/engine/encoder_failover.h"
#include "../src/engine/encoder_ladder.h"
#include "../src/engine/test_encoder.h"

#include <string>
#include <vector>

inline void test_encoder_failover() {
  using namespace buffrx;

  // Failed starts: one does not step, three over at least 6 s do, three within 1 s wait.
  {
    StartFailures one;
    check(!note_start_failure(one, 1000), "one failed start does not step");

    StartFailures span;
    check(!note_start_failure(span, 1000), "first failed start does not step");
    check(!note_start_failure(span, 4000), "second failed start does not step");
    check(note_start_failure(span, 7000), "three failed starts over 6 s step");
    check(span.count == 0, "a step resets the failed-start count");

    StartFailures quick;
    check(!note_start_failure(quick, 1000), "quick failure one does not step");
    check(!note_start_failure(quick, 1300), "quick failure two does not step");
    check(!note_start_failure(quick, 2000), "three failed starts within 1 s do not step yet");
    check(note_start_failure(quick, 7000), "a later failure over the 6 s span steps");

    StartFailures reset;
    check(!note_start_failure(reset, 1000), "reset failure one");
    check(!note_start_failure(reset, 4000), "reset failure two");
    note_first_packet(reset);
    check(!note_start_failure(reset, 5000), "the first packet resets the failed-start count");
    check(!note_start_failure(reset, 8000), "two failures after the reset do not step");
    check(note_start_failure(reset, 11000), "three failures after the reset over 6 s step");

    StartFailures apart;
    check(!note_start_failure(apart, 0), "apart failure one");
    check(!note_start_failure(apart, 61000), "a failure more than 60 s later is not in a row");
    check(!note_start_failure(apart, 122000), "the next one more than 60 s later is not either");
    check(apart.count == 1, "the failed-start count restarted at the latest failure");

    StartFailures wrap;
    check(!note_start_failure(wrap, 0xFFFFF000u), "wrapped failure one");
    check(!note_start_failure(wrap, 0xFFFFF7D0u), "wrapped failure two");
    check(note_start_failure(wrap, 0x00001000u), "the failed-start span crosses the tick wrap");

    StartFailures wrap_break;
    check(!note_start_failure(wrap_break, 0xFFFFF000u), "wrapped break failure one");
    check(!note_start_failure(wrap_break, 0x00010000u), "the 60 s break crosses the tick wrap");
    check(wrap_break.count == 1, "a wrapped 60 s break restarts the count");
  }

  // Deaths: two different starts make a step, the same start twice does not.
  {
    EncoderDeaths deaths;
    check(!encoder_death_note(deaths, "av1_texture_amf", 1000, 1), "first start's death is not a pattern");
    check(encoder_death_note(deaths, "av1_texture_amf", 3000, 2),
          "deaths every 2 s from different starts step on the second");

    EncoderDeaths same;
    check(!encoder_death_note(same, "av1_texture_amf", 1000, 7), "one start's first death");
    check(!encoder_death_note(same, "av1_texture_amf", 3000, 7), "one start reporting death twice does not step");
    check(encoder_death_note(same, "av1_texture_amf", 5000, 8),
          "a different start after the duplicate steps with no time gap");

    EncoderDeaths instant;
    check(!encoder_death_note(instant, "av1_texture_amf", 1000, 1), "instant first start");
    check(encoder_death_note(instant, "av1_texture_amf", 1000, 2),
          "two different starts dying at the same tick step with no time gap");

    EncoderDeaths wrap;
    check(!encoder_death_note(wrap, "av1_texture_amf", 0xFFFFF000u, 10), "wrapped death one");
    check(encoder_death_note(wrap, "av1_texture_amf", 0x00001000u, 11), "two starts dying across the tick wrap step");

    EncoderDeaths legacy;
    check(!encoder_death_note(legacy, "a", 1000), "old rule: one death is not a pattern");
    check(!encoder_death_note(legacy, "a", 5000), "old rule: a death within 20 s is the same one");
    check(encoder_death_note(legacy, "a", 60000), "old rule: a second death later inside ten minutes steps");
    check(!encoder_death_note(legacy, "a", 90000), "old rule: and the count starts over");
  }

  // Watchdog verdicts.
  {
    const auto w = [](bool rendering, uint64_t packets, uint32_t quiet, bool hook, uint32_t capture_limit) {
      return WatchdogInput{rendering, packets, quiet, hook, capture_limit};
    };
    check(watchdog_verdict(w(true, 0, 7999, false, 3250)) == WatchdogVerdict::none,
          "no packets at 7999 ms while rendering is not silent yet");
    check(watchdog_verdict(w(true, 0, 8000, false, 3250)) == WatchdogVerdict::encoder_silent,
          "no packets at 8000 ms while rendering is a silent encoder");
    check(watchdog_verdict(w(true, 0, 7999, true, 1750)) == WatchdogVerdict::none,
          "the hook does not shorten the 8 s start limit");
    check(watchdog_verdict(w(true, 0, 8000, true, 1750)) == WatchdogVerdict::encoder_silent,
          "a silent encoder with a hook is silent at 8 s");

    check(watchdog_verdict(w(true, 10, 3000, false, 3250)) == WatchdogVerdict::none,
          "a 3 s block while rendering does nothing");
    check(watchdog_verdict(w(true, 10, 3000, true, 1750)) == WatchdogVerdict::none,
          "a 3 s block while rendering does nothing with a game hook");
    check(watchdog_verdict(w(true, 10, 5999, false, 3250)) == WatchdogVerdict::none,
          "a rendering encoder stall waits 6 s");
    check(watchdog_verdict(w(true, 10, 6000, false, 3250)) == WatchdogVerdict::encoder_stalled,
          "a rendering encoder stall at 6 s restarts and counts a death");
    check(watchdog_verdict(w(true, 10, 6000, true, 1750)) == WatchdogVerdict::encoder_stalled,
          "a rendering encoder stall with a hook still uses 6 s");

    check(watchdog_verdict(w(false, 10, 3249, false, 3250)) == WatchdogVerdict::none,
          "capture stall keeps the caller's limit below it");
    check(watchdog_verdict(w(false, 10, 3250, false, 3250)) == WatchdogVerdict::capture_stalled,
          "capture stall keeps today's caller limit");
    check(watchdog_verdict(w(false, 10, 1750, true, 1750)) == WatchdogVerdict::capture_stalled,
          "capture stall uses the caller's hook-shortened limit");
    check(watchdog_verdict(w(false, 0, 9000, false, 3250)) == WatchdogVerdict::none,
          "no packets while not rendering is not a capture stall");
  }

  // Hold for a step.
  {
    check(encoder_step_held(false, false, 0, 5000), "a failed device check holds a step");
    check(!encoder_step_held(true, false, 0, 5000), "a good device with no reset does not hold a step");
    check(encoder_step_held(true, true, 1000, 1000), "a device reset holds a step at once");
    check(encoder_step_held(true, true, 1000, 10999), "a device reset holds a step for under 10 s");
    check(!encoder_step_held(true, true, 1000, 11000), "a step is free 10 s after a device reset");
    check(encoder_step_held(true, true, 0xFFFFF000u, 0x00000100u), "the reset hold crosses the tick wrap");
    check(!encoder_step_held(true, true, 0xFFFFF000u, 0x00001710u), "the wrapped reset hold ends after 10 s");
  }

  // Refused encoders.
  {
    std::vector<RefusedEncoder> refused;
    check(!encoder_refused(refused, "av1_texture_amf", "av1", 5120, 1440, 60, false),
          "an empty refusal list refuses nothing");
    const RefusedEncoder entry{"av1_texture_amf", "av1", 5120, 1440, 60, false};
    refuse_encoder(refused, entry);
    refuse_encoder(refused, entry);
    check(refused.size() == 1, "refusing the same entry twice adds no duplicate");
    check(encoder_refused(refused, "av1_texture_amf", "av1", 5120, 1440, 60, false),
          "a matching refusal is remembered");
    check(!encoder_refused(refused, "av1_texture_amf", "av1", 4096, 1440, 60, false),
          "a refusal at 5120 does not refuse the same id at 4096 wide");
    check(!encoder_refused(refused, "av1_texture_amf", "av1", 4096, 1152, 60, false),
          "a refusal at 5120 does not refuse the same id at the scaled size");
    check(!encoder_refused(refused, "av1_texture_amf", "av1", 5120, 1440, 30, false),
          "a refusal does not carry to another fps");
    check(!encoder_refused(refused, "av1_texture_amf", "av1", 5120, 1440, 60, true),
          "a refusal does not carry to HDR");
    check(!encoder_refused(refused, "av1_fallback_amf", "av1", 5120, 1440, 60, false),
          "a refusal does not carry to another id");
    check(!encoder_refused(refused, "av1_texture_amf", "hevc", 5120, 1440, 60, false),
          "a refusal does not carry to another codec");

    const std::vector<std::string> ids = {"av1_texture_amf", "av1_fallback_amf"};
    const std::vector<std::string> no_ids;
    check(!codec_refused(refused, no_ids, "av1", 5120, 1440, 60, false),
          "an empty id list is never refused");
    check(!codec_refused(refused, ids, "av1", 5120, 1440, 60, false),
          "one id not refused means the codec is not refused");
    refuse_encoder(refused, RefusedEncoder{"av1_fallback_amf", "av1", 5120, 1440, 60, false});
    check(codec_refused(refused, ids, "av1", 5120, 1440, 60, false),
          "every id of the codec refused at this size is codec refused");
    check(!codec_refused(refused, ids, "av1", 5120, 1440, 30, false),
          "codec refused follows the requested fps");
  }

  // Wide pictures: 5120x1440 and 7680x2160, every codec, both codec flags, hardware and software.
  {
    struct WideRow {
      const char* codec;
      bool av1_ok;
      bool hevc_ok;
      const char* want_codec;
      bool want_changed;
      bool want_scaled;
    };
    const WideRow rows[] = {
        {"h264", true, true, "av1", true, false},
        {"h264", true, false, "av1", true, false},
        {"h264", false, true, "hevc", true, false},
        {"h264", false, false, "h264", false, true},
        {"av1", true, true, "av1", false, false},
        {"av1", true, false, "av1", false, false},
        {"av1", false, true, "hevc", true, false},
        {"av1", false, false, "av1", false, true},
        {"hevc", true, true, "hevc", false, false},
        {"hevc", true, false, "av1", true, false},
        {"hevc", false, true, "hevc", false, false},
        {"hevc", false, false, "hevc", false, true},
    };
    const int sizes[][2] = {{5120, 1440}, {7680, 2160}};
    for (const auto& size : sizes) {
      for (const WideRow& row : rows) {
        const WidePlan plan = plan_wide(row.codec, size[0], size[1], true, row.av1_ok, row.hevc_ok);
        const int want_width = row.want_scaled ? 4096 : size[0];
        const int want_height = row.want_scaled ? 1152 : size[1];
        check(plan.codec == row.want_codec && plan.width == want_width && plan.height == want_height &&
                  plan.codec_changed == row.want_changed && plan.scaled == row.want_scaled,
              "hardware wide plan follows codec, size and availability");
      }
      for (const char* codec : {"h264", "av1", "hevc"}) {
        for (bool av1_ok : {false, true}) {
          for (bool hevc_ok : {false, true}) {
            const WidePlan plan = plan_wide(codec, size[0], size[1], false, av1_ok, hevc_ok);
            check(plan.codec == codec && plan.width == size[0] && plan.height == size[1] && !plan.codec_changed &&
                      !plan.scaled,
                  "software wide plan is unchanged for every codec");
          }
        }
      }
    }

    const WidePlan already = plan_wide("h264", 4096, 2160, true, true, true);
    check(already.codec == "h264" && already.width == 4096 && already.height == 2160 && !already.codec_changed &&
              !already.scaled,
          "a 4096-wide picture is never changed or scaled");
    const WidePlan wide4098 = plan_wide("h264", 4098, 2160, true, false, false);
    check(wide4098.codec == "h264" && wide4098.width == 4096 && wide4098.height == 2158 && !wide4098.codec_changed &&
              wide4098.scaled,
          "4098 wide scales to 4096 with the nearest even height");
    const WidePlan narrow = plan_wide("h264", 4095, 2160, true, true, true);
    check(narrow.codec == "h264" && narrow.width == 4095 && narrow.height == 2160 && !narrow.codec_changed &&
              !narrow.scaled,
          "a picture narrower than 4096 is unchanged");

    const int widths[] = {4097, 4098, 4100, 5120, 5121, 7680, 8192};
    const int heights[] = {1, 2, 3, 1001, 1079, 1080, 1440, 2160};
    for (int width : widths) {
      for (int height : heights) {
        const WidePlan plan = plan_wide("h264", width, height, true, false, false);
        check(plan.scaled && plan.width == 4096 && plan.height >= 2 && plan.height % 2 == 0,
              "scaled heights are always even and at least 2");
      }
    }

    for (const char* codec : {"h264", "av1", "hevc"}) {
      const WidePlan scaled = plan_wide(codec, 5120, 1440, true, false, false);
      const WidePlan again = plan_wide(scaled.codec, scaled.width, scaled.height, true, false, false);
      check(scaled.scaled && !again.scaled && !again.codec_changed && again.codec == scaled.codec &&
                again.width == scaled.width && again.height == scaled.height,
            "the scaled 4096-wide result fed back in changes nothing");
    }

    check(h264_locked(true, 5120) && h264_locked(true, 4097), "H.264 is locked on hardware wider than 4096");
    check(!h264_locked(true, 4096) && !h264_locked(false, 5120),
          "H.264 stays open at 4096 wide and on the processor");
    check(std::string(kH264WideReason) == "H.264 cannot record wider than 4096 pixels",
          "the H.264 wide reason is exact");
  }

  // Retry gap.
  {
    check(encoder_retry_gap_ms(true) == 60000 && encoder_retry_gap_ms(false) == 2000,
          "retry gap is 60 s when every encoder failed and 2 s otherwise");
  }
}

inline void test_silence_watch() {
  using namespace buffrx;
  const int one = 0, two = 0;
  const auto run = [](SilenceWatch& w, const void* id, uint64_t packets, bool rendering, uint32_t from, uint32_t to) {
    WatchdogVerdict last = WatchdogVerdict::none;
    for (uint32_t at = from; at <= to; at += 250) {
      last = w.look(id, packets, rendering, at);
      if (last != WatchdogVerdict::none) break;
    }
    return last;
  };
  SilenceWatch w;
  check(run(w, &one, 0, true, 1000, 8750) == WatchdogVerdict::none, "an encoder has eight seconds for its first packet");
  check(run(w, &one, 0, true, 9000, 9000) == WatchdogVerdict::encoder_silent, "and is silent after them");
  w = SilenceWatch{};
  check(run(w, &one, 50, true, 1000, 7000) == WatchdogVerdict::encoder_stalled, "a running encoder that stops for six seconds is stalled");
  w = SilenceWatch{};
  run(w, &one, 50, true, 1000, 6000);
  check(w.look(&one, 50, true, 3600000) == WatchdogVerdict::none, "a PC that slept an hour is not an encoder that stalled");
  check(run(w, &one, 50, true, 3600250, 3605750) == WatchdogVerdict::none, "and the count starts again after it");
  w = SilenceWatch{};
  run(w, &one, 50, false, 1000, 20000);
  check(w.look(&one, 50, true, 20250) == WatchdogVerdict::none, "time in which nothing was drawn is not the encoder's");
  run(w, &one, 50, true, 20500, 25000);
  check(w.look(&two, 50, true, 27000) == WatchdogVerdict::none, "a new encoder starts its own count");
  w = SilenceWatch{};
  WatchdogVerdict wrapped = WatchdogVerdict::none;
  for (uint32_t step = 0; step <= 24; ++step) wrapped = w.look(&one, 7, true, UINT32_MAX - 2999u + step * 250u);
  check(wrapped == WatchdogVerdict::encoder_stalled, "the count survives the tick clock starting over");
}

// The fake encoder's mode list (BUFFRX_TEST_ENCODER). A mode read wrong would make a probe pass without testing anything.
inline void test_fake_encoder_modes() {
  using bx::TestEncoderMode;
  const std::string list = "h264_texture_amf=die:300x2; h265_texture_amf = block:60:3000 ;*=max:4096";
  const auto die = bx::parse_test_encoder_spec(list, "h264_texture_amf");
  check(die.mode == TestEncoderMode::die && die.first == 300 && die.limit == 2, "a fake encoder dies at the packet asked for");
  check(bx::test_encoder_spec_active(die, 2) && !bx::test_encoder_spec_active(die, 3), "only the first creates misbehave");
  const auto block = bx::parse_test_encoder_spec(list, "h265_texture_amf");
  check(block.mode == TestEncoderMode::block && block.first == 60 && block.second == 3000 && block.limit == 0, "a fake encoder blocks as asked");
  const auto wide = bx::parse_test_encoder_spec(list, "av1_texture_amf");
  check(wide.mode == TestEncoderMode::max && wide.first == 4096 && !wide.unreadable, "the star names every other encoder");
  for (const char* bad : {"*=die", "*=die:", "*=die:-1", "*=block:5", "*=explode", "*=max:99999999999"}) {
    const auto spec = bx::parse_test_encoder_spec(bad, "h264_texture_amf");
    check(spec.unreadable && spec.mode == TestEncoderMode::ok, "an unreadable mode is reported, not guessed");
  }
  check(bx::parse_test_encoder_spec("", "h264_texture_amf").mode == TestEncoderMode::ok, "no list means a healthy encoder");
}
