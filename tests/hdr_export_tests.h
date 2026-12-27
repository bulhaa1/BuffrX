// Lane C: pure export dynamic-range decisions (src/engine/hdr_export.h).
// Include after check(); call test_hdr_export() from main().
#pragma once

#include <string>

#include "../src/engine/hdr_export.h"

inline void test_hdr_export() {
  using namespace bx;

  {
    HdrExportDecision decision = hdr_export_decide(HdrExportInput{});
    check(decision.path == HdrExportPath::unchanged && !decision.reason.empty(),
          "HDR export: no HDR input leaves the export unchanged");
  }
  {
    HdrExportInput input;
    input.requested = "sdr";
    input.graded = true;
    input.force_h264 = true;
    input.sdr_inputs = 2;
    input.hdr_signals_differ = true;
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::unchanged,
          "HDR export: an SDR-only export stays unchanged even when SDR is asked or edits force a re-encode");
  }
  {
    HdrExportInput input;
    input.hdr_inputs = 1;
    input.requested = "sdr";
    input.graded = true;
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::tonemap_sdr && decision.reason == "SDR was asked",
          "HDR export: requested sdr tone-maps HDR");
  }
  {
    HdrExportInput input;
    input.hdr_inputs = 1;
    input.graded = true;
    input.sdr_inputs = 1;
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::tonemap_sdr && decision.reason == "colour grading works in SDR",
          "HDR export: a grade tone-maps HDR");
  }
  {
    HdrExportInput input;
    input.hdr_inputs = 1;
    input.sdr_inputs = 1;
    input.hdr_signals_differ = true;
    input.force_h264 = true;
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::tonemap_sdr &&
              decision.reason == "SDR and HDR parts are joined in SDR",
          "HDR export: joining SDR and HDR parts converts the join to SDR");
  }
  {
    HdrExportInput input;
    input.hdr_inputs = 2;
    input.hdr_signals_differ = true;
    input.force_h264 = true;
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::tonemap_sdr && !decision.reason.empty(),
          "HDR export: HDR parts with different transfer signals convert to SDR");
  }
  {
    HdrExportInput input;
    input.hdr_inputs = 1;
    input.force_h264 = true;
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::tonemap_sdr && decision.reason == "H.264 cannot carry HDR",
          "HDR export: an H.264 target converts HDR to SDR");
  }
  {
    HdrExportInput input;
    input.hdr_inputs = 1;
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::keep_hdr && !decision.reason.empty(),
          "HDR export: an hevc or av1 original save keeps HDR");
  }
  {
    HdrExportInput input;
    input.hdr_inputs = 2;
    input.requested = "keep";
    const HdrExportDecision decision = hdr_export_decide(input);
    check(decision.path == HdrExportPath::keep_hdr,
          "HDR export: a join of HDR parts with the same transfer keeps HDR");
  }
  {
    const std::vector<std::string> hevc = hdr_video_encoder_candidates("hevc");
    check(hevc == std::vector<std::string>{"hevc_nvenc", "hevc_amf", "hevc_d3d12va", "hevc_vaapi", "libsvtav1"},
          "HDR export: HEVC tries the vendors' encoders and then software AV1 instead of SDR");
    const std::vector<std::string> av1 = hdr_video_encoder_candidates("av1");
    check(av1 == std::vector<std::string>{"av1_nvenc", "av1_amf", "av1_d3d12va", "av1_vaapi", "libsvtav1"},
          "HDR export: AV1 keeps the same order and software floor");
    check(hdr_video_encoder_candidates("h264").empty(), "HDR export: no HDR encoder is offered for H.264");
  }
}
