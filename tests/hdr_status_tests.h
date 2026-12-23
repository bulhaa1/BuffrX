// Lane A: status.hdr JSON built from HdrOutputState (src/engine/hdr_status_json.h).
// Include after check(); call test_hdr_status() from main().
#pragma once

#include "../src/engine/hdr_status_json.h"

inline void test_hdr_status() {
  // A default state is SDR, allowed, unknown video facts, and no encoder.
  {
    bx::HdrOutputState state;
    const bx::Json json = bx::hdr_status_json(state);
    check(json["requested"].as_string() == "sdr", "default HDR requested mode is sdr");
    check(json["effective"].as_string() == "sdr", "default effective mode is sdr");
    check(json["state"].as_string() == "allowed", "default HDR policy state is allowed");
    check(json["reason"].as_string().empty(), "default HDR reason is empty");
    check(json["pending"].as_bool(true) == false, "default HDR pending is false");
    check(json["source"].as_string() == "unknown", "default HDR source is unknown");
    check(json["codec"].as_string().empty(), "default actual codec is empty");
    check(json["encoder"].as_string().empty(), "default encoder id is empty");
    check(json["profile"].as_string().empty(), "default encoder profile is empty");
    check(json["pixel_format"].as_string() == "unknown", "default pixel format is unknown");
    check(json["colorspace"].as_string() == "unknown", "default colorspace is unknown");
    check(json["range"].as_string() == "unknown", "default range is unknown");
  }

  // A verified HDR output reports every HDR fact under its exact wire name.
  {
    bx::HdrOutputState state;
    state.requested_mode = "hdr";
    state.effective_mode = "hdr";
    state.policy_state = "allowed";
    state.reason = "";
    state.pending = false;
    state.source = "hdr";
    state.native_hdr = true;
    state.hdr_video_verified = true;
    state.hdr_encoder_verified = true;
    state.requested_codec = "hevc";
    state.actual_codec = "hevc";
    state.encoder_id = "obs_nvenc_hevc_tex";
    state.encoder_profile = "main10";
    state.pixel_format = "p010";
    state.colorspace = "rec2100_pq";
    state.range = "partial";
    const bx::Json json = bx::hdr_status_json(state);
    check(json["requested"].as_string() == "hdr", "HDR requested mode is carried");
    check(json["effective"].as_string() == "hdr", "HDR effective mode is carried");
    check(json["state"].as_string() == "allowed", "HDR policy state is carried");
    check(json["reason"].as_string().empty(), "HDR allowed has no reason");
    check(json["pending"].as_bool(true) == false, "HDR allowed is not pending");
    check(json["source"].as_string() == "hdr", "HDR source classification is carried");
    check(json["codec"].as_string() == "hevc", "actual codec is carried");
    check(json["encoder"].as_string() == "obs_nvenc_hevc_tex", "encoder id is carried");
    check(json["profile"].as_string() == "main10", "encoder profile is carried");
    check(json["pixel_format"].as_string() == "p010", "pixel format is carried");
    check(json["colorspace"].as_string() == "rec2100_pq", "colorspace is carried");
    check(json["range"].as_string() == "partial", "range is carried");
  }

  // An SDR fallback with its reason reports the requested mode separately from the effective one.
  {
    bx::HdrOutputState state;
    state.requested_mode = "hdr";
    state.effective_mode = "sdr";
    state.policy_state = "refused";
    state.reason = "no 10-bit HEVC/AV1 encoder";
    state.pending = false;
    state.source = "unknown";
    state.actual_codec = "h264";
    state.encoder_id = "obs_x264";
    state.encoder_profile = "high";
    state.pixel_format = "nv12";
    state.colorspace = "rec709";
    state.range = "partial";
    const bx::Json json = bx::hdr_status_json(state);
    check(json["requested"].as_string() == "hdr", "SDR fallback keeps the requested mode");
    check(json["effective"].as_string() == "sdr", "SDR fallback reports effective sdr");
    check(json["state"].as_string() == "refused", "SDR fallback reports refused");
    check(json["reason"].as_string() == "no 10-bit HEVC/AV1 encoder", "SDR fallback reason is carried");
    check(json["pending"].as_bool(true) == false, "SDR fallback is not pending");
    check(json["source"].as_string() == "unknown", "SDR fallback source is unknown");
    check(json["codec"].as_string() == "h264", "SDR fallback actual codec is carried");
    check(json["encoder"].as_string() == "obs_x264", "SDR fallback encoder id is carried");
    check(json["profile"].as_string() == "high", "SDR fallback encoder profile is carried");
    check(json["pixel_format"].as_string() == "nv12", "SDR fallback pixel format is carried");
    check(json["colorspace"].as_string() == "rec709", "SDR fallback colorspace is carried");
    check(json["range"].as_string() == "partial", "SDR fallback range is carried");
  }
}
