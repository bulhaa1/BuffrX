// Pure export dynamic-range policy: whether an export leaves SDR alone, keeps HDR untouched or
// converts to SDR. No FFmpeg or file I/O so the engine tests can cover every rule.
#pragma once

#include <string>
#include <vector>

namespace bx {

enum class HdrExportPath {
  unchanged,    // no HDR input: today's behaviour exactly
  keep_hdr,     // re-encode with 10-bit HDR tags and metadata
  tonemap_sdr,  // convert every picture to SDR before encoding
};

struct HdrExportInput {
  int hdr_inputs = 0;
  int sdr_inputs = 0;
  bool hdr_signals_differ = false;  // e.g. a PQ part and an HLG part in one join
  std::string requested = "keep";   // the job's dynamic_range: "keep" | "sdr"
  bool graded = false;
  bool force_h264 = false;
};

struct HdrExportDecision {
  HdrExportPath path = HdrExportPath::unchanged;
  std::string reason;
};

inline HdrExportDecision hdr_export_decide(const HdrExportInput& input) {
  HdrExportDecision decision;
  // An SDR-only export is today's path, whatever else the job asks: requested sdr is harmless there.
  if (input.hdr_inputs == 0) {
    decision.path = HdrExportPath::unchanged;
    decision.reason = "no HDR input";
    return decision;
  }
  if (input.requested == "sdr") {
    decision.path = HdrExportPath::tonemap_sdr;
    decision.reason = "SDR was asked";
    return decision;
  }
  if (input.graded) {
    decision.path = HdrExportPath::tonemap_sdr;
    decision.reason = "colour grading works in SDR";
    return decision;
  }
  if (input.sdr_inputs > 0) {
    decision.path = HdrExportPath::tonemap_sdr;
    decision.reason = "SDR and HDR parts are joined in SDR";
    return decision;
  }
  if (input.hdr_signals_differ) {
    decision.path = HdrExportPath::tonemap_sdr;
    decision.reason = "HDR parts use different transfer signals";
    return decision;
  }
  if (input.force_h264) {
    decision.path = HdrExportPath::tonemap_sdr;
    decision.reason = "H.264 cannot carry HDR";
    return decision;
  }
  decision.path = HdrExportPath::keep_hdr;
  decision.reason = "keeping HDR";
  return decision;
}

// Encoders that can keep HDR, in the order tried, for a target codec. Both HDR codecs end at
// libsvtav1 (a name this system's FFmpeg does not have is passed over): a machine without a working HEVC 10-bit encoder keeps HDR as AV1, never SDR.
inline std::vector<std::string> hdr_video_encoder_candidates(const std::string& target_codec) {
  if (target_codec == "hevc") return {"hevc_nvenc", "hevc_amf", "hevc_d3d12va", "hevc_vaapi", "libsvtav1"};
  if (target_codec == "av1") return {"av1_nvenc", "av1_amf", "av1_d3d12va", "av1_vaapi", "libsvtav1"};
  return {};
}

}  // namespace bx
