// H3 explicit HDR encoder eligibility and output contract. Pure, so the rules are checked
// without libobs, Windows or a GPU. The host reads the encoder's real property list and passes
// the facts here; no codec name or 10-bit-capable adapter is treated as HDR support by itself.
#pragma once

#include <string>
#include <vector>

#include "hdr_policy.h"

namespace bx {

// The single explicit HDR output contract this path builds: P010 10-bit, Rec. 2100 PQ,
// BT.2020 primaries and non-constant-luminance matrix, limited range.
struct HdrVideoContract {
  const char* pixel_format = "P010";
  const char* transfer = "PQ";
  const char* primaries = "BT.2020";
  const char* matrix = "BT.2020_NCL";
  const char* range = "limited";
};

inline HdrVideoContract hdr_video_contract() { return HdrVideoContract{}; }

inline std::string hdr_required_profile(const std::string& codec) {
  if (codec == "hevc") return "main10";
  if (codec == "av1") return "main";
  return std::string();
}

// Facts the host reads from the registered encoder: its id, the codec its plugin produces, and
// its real `profile` property list. AMF HEVC exposes no profile property: OBS forces Main10 for
// P010 in texture-amf.cpp, which the contract below handles explicitly.
struct HdrEncoderFacts {
  std::string encoder_id;
  std::string codec;  // "hevc", "av1", "h264", or empty
  bool registered = false;
  bool has_profile_property = false;
  std::vector<std::string> profile_options;
};

struct HdrEncoderContract {
  bool eligible = false;
  std::string codec;
  std::string profile;          // "main10" for HEVC, "main" for AV1
  bool profile_property = false;  // false when OBS's AMF HEVC path forces Main10 for P010
  std::string reason;           // why an encoder is refused
};

namespace hdr_encoder_detail {

inline std::string codec_hint(const std::string& id) {
  if (id.find("av1") != std::string::npos) return "av1";
  if (id.find("hevc") != std::string::npos || id.find("h265") != std::string::npos) return "hevc";
  if (id.find("h264") != std::string::npos || id == "obs_x264") return "h264";
  return std::string();
}

inline std::string vendor_of(const std::string& id) {
  if (id.find("vaapi") != std::string::npos) return "vaapi";
  if (id.rfind("ffmpeg_", 0) == 0 || id.rfind("lib", 0) == 0) return "software";
  if (id.find("nvenc") != std::string::npos) return "nvenc";
  if (id.find("amf") != std::string::npos) return "amf";
  if (id.find("qsv") != std::string::npos) return "qsv";
  return "unsupported";
}

inline bool has_option(const std::vector<std::string>& options, const std::string& wanted) {
  for (const std::string& option : options) {
    if (option == wanted) return true;
  }
  return false;
}

inline std::string missing_profile_reason(const std::string& codec, bool property_exposed) {
  if (codec == "hevc") return property_exposed ? "encoder does not offer HEVC Main10" : "encoder exposes no HEVC Main10 profile";
  return property_exposed ? "encoder does not offer AV1 Main" : "encoder exposes no AV1 Main profile";
}

}  // namespace hdr_encoder_detail

inline HdrEncoderContract hdr_encoder_contract(const HdrEncoderFacts& facts) {
  using namespace hdr_encoder_detail;

  HdrEncoderContract out;
  out.codec = facts.codec;
  if (!facts.registered) {
    out.reason = "encoder is not registered";
    return out;
  }
  if (facts.encoder_id.empty()) {
    out.reason = "no encoder selected";
    return out;
  }
  if (facts.codec == "h264") {
    out.reason = hdr_policy_detail::path_problem(HdrCodec::h264, false);
    return out;
  }
  const std::string vendor = vendor_of(facts.encoder_id);
  if (vendor == "unsupported" || vendor == "software") {
    out.reason = "explicit HDR needs a hardware HEVC Main10 or AV1 10-bit encoder";
    return out;
  }
  if (facts.codec != "hevc" && facts.codec != "av1") {
    out.reason = "BuffrX cannot output HDR with the selected codec and output.";
    return out;
  }
  const std::string hint = codec_hint(facts.encoder_id);
  if (!hint.empty() && hint != facts.codec) {
    out.reason = "encoder id and codec do not match";
    return out;
  }

  const std::string profile = hdr_required_profile(facts.codec);
  out.profile = profile;
  out.profile_property = facts.has_profile_property;

  if (facts.has_profile_property) {
    if (!has_option(facts.profile_options, profile)) {
      out.reason = missing_profile_reason(facts.codec, true);
      return out;
    }
    out.eligible = true;
    return out;
  }
  // OBS 33.0.3's AMD HEVC encoder has no `profile` property; it forces Main10 when the input is P010.
  if (vendor == "amf" && facts.codec == "hevc") {
    out.eligible = true;
    return out;
  }
  out.reason = missing_profile_reason(facts.codec, false);
  return out;
}

}  // namespace bx
