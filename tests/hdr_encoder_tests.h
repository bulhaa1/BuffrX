// H3 encoder eligibility and output contract cases (src/engine/hdr_encoder.h).
// Include after check() in tests/engine_tests.cpp and call test_hdr_encoder() from main().
#pragma once

#include "../src/engine/hdr_encoder.h"

#include <string>
#include <vector>

namespace hdr_encoder_test {

bool contains(const std::string& text, const char* part) {
  return text.find(part) != std::string::npos;
}

bx::HdrEncoderFacts facts(const char* id, const char* codec, bool registered = true,
                          std::vector<std::string> profile_options = {}) {
  bx::HdrEncoderFacts out;
  out.encoder_id = id;
  out.codec = codec;
  out.registered = registered;
  out.has_profile_property = !profile_options.empty();
  out.profile_options = std::move(profile_options);
  return out;
}

}  // namespace hdr_encoder_test

void test_hdr_encoder() {
  using namespace bx;
  using namespace hdr_encoder_test;

  const HdrVideoContract video = hdr_video_contract();
  check(std::string(video.pixel_format) == "P010" && std::string(video.transfer) == "PQ" &&
            std::string(video.primaries) == "BT.2020" && std::string(video.matrix) == "BT.2020_NCL" &&
            std::string(video.range) == "limited",
        "HDR contract is P010 Rec. 2100 PQ BT.2020 non-constant luminance limited range");
  check(hdr_required_profile("hevc") == "main10" && hdr_required_profile("av1") == "main" &&
            hdr_required_profile("h264").empty(),
        "HDR profile values match the OBS encoder plugins");

  const HdrEncoderContract nvenc_hevc =
      hdr_encoder_contract(facts("obs_nvenc_hevc_tex", "hevc", true, {"main10", "main"}));
  check(nvenc_hevc.eligible && nvenc_hevc.profile == "main10" && nvenc_hevc.profile_property &&
            nvenc_hevc.reason.empty(),
        "NVENC HEVC qualifies only with the Main10 profile offered");

  const HdrEncoderContract nvenc_hevc_sdr =
      hdr_encoder_contract(facts("obs_nvenc_hevc_tex", "hevc", true, {"main"}));
  check(!nvenc_hevc_sdr.eligible && contains(nvenc_hevc_sdr.reason, "Main10"),
        "a HEVC encoder without Main10 is refused, never treated as HDR");

  const HdrEncoderContract nvenc_av1 =
      hdr_encoder_contract(facts("obs_nvenc_av1_soft", "av1", true, {"main"}));
  check(nvenc_av1.eligible && nvenc_av1.profile == "main" && nvenc_av1.profile_property,
        "NVENC AV1 Main with P010 qualifies on its system-memory path");

  const HdrEncoderContract qsv_hevc =
      hdr_encoder_contract(facts("obs_qsv11_hevc", "hevc", true, {"main", "main10"}));
  const HdrEncoderContract qsv_av1 =
      hdr_encoder_contract(facts("obs_qsv11_av1_soft", "av1", true, {"main"}));
  check(qsv_hevc.eligible && qsv_hevc.profile == "main10" && qsv_av1.eligible && qsv_av1.profile == "main",
        "QSV HEVC Main10 and AV1 Main qualify");

  const HdrEncoderContract vaapi_hevc =
      hdr_encoder_contract(facts("hevc_ffmpeg_vaapi_tex", "hevc", true, {"main", "main10"}));
  const HdrEncoderContract vaapi_av1 =
      hdr_encoder_contract(facts("av1_ffmpeg_vaapi_tex", "av1", true, {"main"}));
  const HdrEncoderContract vaapi_hevc_sdr =
      hdr_encoder_contract(facts("hevc_ffmpeg_vaapi", "hevc", true, {"main"}));
  check(vaapi_hevc.eligible && vaapi_hevc.profile == "main10" && vaapi_av1.eligible && vaapi_av1.profile == "main" &&
            !vaapi_hevc_sdr.eligible,
        "Linux VA-API HEVC Main10 and AV1 Main qualify as hardware while Main-only VA-API is refused");

  // OBS's AMF HEVC plugin has no profile property and forces Main10 internally for P010.
  const HdrEncoderContract amf_hevc =
      hdr_encoder_contract(facts("h265_texture_amf", "hevc", true, {}));
  check(amf_hevc.eligible && amf_hevc.profile == "main10" && !amf_hevc.profile_property,
        "AMF HEVC qualifies through OBS's P010-forced Main10 path");
  const HdrEncoderContract amf_av1 =
      hdr_encoder_contract(facts("av1_fallback_amf", "av1", true, {"main"}));
  check(amf_av1.eligible && amf_av1.profile == "main", "AMF AV1 Main qualifies");

  const HdrEncoderContract amf_hevc_profile =
      hdr_encoder_contract(facts("h265_texture_amf", "hevc", true, {"main"}));
  check(!amf_hevc_profile.eligible,
        "an AMF HEVC plugin that advertises only Main is refused when it exposes a profile list");

  const HdrEncoderContract no_profile_other =
      hdr_encoder_contract(facts("obs_nvenc_hevc_tex", "hevc", true, {}));
  check(!no_profile_other.eligible && contains(no_profile_other.reason, "Main10"),
        "a non-AMF HEVC encoder with no Main10 profile property is refused");

  const HdrEncoderContract av1_no_profile =
      hdr_encoder_contract(facts("av1_texture_amf", "av1", true, {}));
  check(!av1_no_profile.eligible && contains(av1_no_profile.reason, "Main"),
        "an AV1 encoder with no Main profile property is refused");

  const HdrEncoderContract h264 =
      hdr_encoder_contract(facts("obs_nvenc_h264_tex", "h264", true, {"high"}));
  const HdrEncoderContract x264 = hdr_encoder_contract(facts("obs_x264", "h264", true, {}));
  check(!h264.eligible && contains(h264.reason, "H.264") && !x264.eligible && contains(x264.reason, "H.264"),
        "H.264 and x264 are refused for explicit HDR with the codec reason");

  const HdrEncoderContract software_av1 =
      hdr_encoder_contract(facts("libsvtav1", "av1", true, {"main"}));
  const HdrEncoderContract ffmpeg_av1 =
      hdr_encoder_contract(facts("ffmpeg_av1_nvenc", "av1", true, {"main"}));
  check(!software_av1.eligible && !ffmpeg_av1.eligible,
        "software and FFmpeg-wrapper AV1 paths are not HDR candidates");

  const HdrEncoderContract unregistered =
      hdr_encoder_contract(facts("obs_nvenc_hevc_tex", "hevc", false, {"main10"}));
  const HdrEncoderContract mismatch =
      hdr_encoder_contract(facts("obs_nvenc_av1_tex", "hevc", true, {"main10", "main"}));
  check(!unregistered.eligible && !mismatch.eligible,
        "an unregistered encoder or an id/codec mismatch is refused");

  // The policy takes the contract's qualification without treating a codec name alone as hardware support.
  HdrPolicyInput policy;
  policy.mode = "hdr";
  policy.codec = HdrCodec::hevc;
  policy.qualified_10bit = nvenc_hevc.eligible;
  check(hdr_policy_decide(policy).state == HdrDecisionState::allowed && hdr_policy_decide(policy).effective_hdr,
        "an eligible HEVC Main10 contract lets explicit HDR proceed");
  policy.qualified_10bit = nvenc_hevc_sdr.eligible;
  check(hdr_policy_decide(policy).state == HdrDecisionState::refused,
        "a refused encoder contract keeps explicit HDR refused");

  // Startup-only SDR layer when explicit HDR cannot start. The saved mode is never rewritten.
  HdrStartupInput startup;
  startup.mode = "hdr";
  startup.hdr_video_ok = false;
  startup.failure_reason = "video initialisation failed";
  const HdrStartupDecision video_failed = hdr_startup_decide(startup);
  check(video_failed.sdr_layer && !video_failed.native_hdr &&
            video_failed.reason == "HDR is unavailable: video initialisation failed. Recording in SDR." &&
            startup.mode == "hdr",
        "HDR video reset failure runs SDR via a layer with the concrete reason and keeps the saved mode");

  startup.hdr_video_ok = true;
  startup.hdr_preflight_ok = false;
  startup.failure_reason = "No compatible HDR encoder is available";
  const HdrStartupDecision preflight_failed = hdr_startup_decide(startup);
  check(preflight_failed.sdr_layer && !preflight_failed.native_hdr &&
            preflight_failed.reason ==
                "HDR is unavailable: No compatible HDR encoder is available. Recording in SDR.",
        "HDR encoder preflight failure runs SDR via a layer with the concrete reason");

  startup.hdr_preflight_ok = true;
  startup.failure_reason.clear();
  const HdrStartupDecision hdr_ok = hdr_startup_decide(startup);
  check(!hdr_ok.sdr_layer && hdr_ok.native_hdr && hdr_ok.reason.empty(),
        "explicit HDR with verified video and preflight runs native HDR with no layer");

  startup.mode = "sdr";
  startup.hdr_video_ok = false;
  startup.hdr_preflight_ok = false;
  const HdrStartupDecision sdr_direct = hdr_startup_decide(startup);
  check(!sdr_direct.sdr_layer && !sdr_direct.native_hdr && sdr_direct.reason.empty(),
        "SDR startup is unaffected by the HDR startup layer rule");

  HdrLayerApplyInput apply_layer;
  apply_layer.layer_active = true;
  apply_layer.explicit_apply = true;
  apply_layer.requested_hdr = true;
  apply_layer.hdr_allowed = true;
  const HdrLayerApplyDecision layer_cleared = hdr_apply_layer_decide(apply_layer);
  check(!layer_cleared.layer_active && layer_cleared.cleared && layer_cleared.native_hdr,
        "a later explicit apply that succeeds clears the startup SDR layer");

  apply_layer.hdr_allowed = false;
  const HdrLayerApplyDecision layer_kept = hdr_apply_layer_decide(apply_layer);
  check(layer_kept.layer_active && !layer_kept.cleared && !layer_kept.native_hdr,
        "a failed explicit HDR retry keeps the running SDR layer");

  apply_layer.explicit_apply = false;
  apply_layer.hdr_allowed = true;
  const HdrLayerApplyDecision internal_kept = hdr_apply_layer_decide(apply_layer);
  check(internal_kept.layer_active && !internal_kept.cleared && !internal_kept.native_hdr,
        "internal recovery rebuilds keep the startup SDR layer");

  apply_layer.layer_active = true;
  apply_layer.explicit_apply = true;
  apply_layer.requested_hdr = false;
  apply_layer.hdr_allowed = false;
  const HdrLayerApplyDecision switched_sdr = hdr_apply_layer_decide(apply_layer);
  check(!switched_sdr.layer_active && switched_sdr.cleared && !switched_sdr.native_hdr,
        "an explicit switch to SDR clears the startup layer");
}
