// H2 pure HDR color decision cases (src/engine/hdr_policy.h).
// Include after check() in tests/engine_tests.cpp and call test_hdr_policy() from main().
#pragma once

#include "../src/engine/hdr_policy.h"

#include <string>

namespace hdr_policy_test {

struct Row {
  const char* name;
  bx::HdrPolicyInput in;
  bool effective_hdr;
  bx::HdrDecisionState state;
  bool has_reason;
};

bool contains(const std::string& text, const char* part) {
  return text.find(part) != std::string::npos;
}

}  // namespace hdr_policy_test

void test_hdr_policy() {
  using namespace bx;
  using namespace hdr_policy_test;

  auto input = [](const char* mode, HdrSource source, HdrCodec codec, bool qualified,
                  HdrRange active = HdrRange::none) {
    HdrPolicyInput in;
    in.mode = mode;
    in.source = source;
    in.codec = codec;
    in.qualified_10bit = qualified;
    in.active_output = active;
    return in;
  };

  const Row rows[] = {
      // No active output: what the request and source choose at a safe boundary.
      {"SDR request tone-maps an HDR source", input("sdr", HdrSource::pq, HdrCodec::hevc, true), false,
       HdrDecisionState::allowed, false},
      {"missing legacy mode defaults to SDR", input("", HdrSource::unknown, HdrCodec::h264, false), false,
       HdrDecisionState::allowed, false},
      {"a nonempty invalid mode is refused", input("warm", HdrSource::sdr, HdrCodec::hevc, true), false,
       HdrDecisionState::refused, true},
      {"a nonempty invalid mode keeps active output", input("warm", HdrSource::pq, HdrCodec::hevc, true,
                                                                 HdrRange::hdr),
       true, HdrDecisionState::refused, true},
      {"auto stays SDR for confirmed SDR even with a qualified 10-bit path",
       input("auto", HdrSource::sdr, HdrCodec::hevc, true), false, HdrDecisionState::allowed, false},
      {"auto does not infer HDR from a 10-bit path with an unknown source",
       input("auto", HdrSource::unknown, HdrCodec::hevc, true), false, HdrDecisionState::deferred, true},
      {"auto waits for source classification", input("auto", HdrSource::unknown, HdrCodec::h264, false),
       false, HdrDecisionState::deferred, true},
      {"auto uses HDR for PQ on a qualified HEVC path",
       input("auto", HdrSource::pq, HdrCodec::hevc, true), true, HdrDecisionState::allowed, false},
      {"auto uses HDR for scRGB on a qualified AV1 path",
       input("auto", HdrSource::scrgb, HdrCodec::av1, true), true, HdrDecisionState::allowed, false},
      {"auto uses HDR for HLG on a qualified HEVC path",
       input("auto", HdrSource::hlg, HdrCodec::hevc, true), true, HdrDecisionState::allowed, false},
      {"auto falls back to SDR when H.264 cannot carry HDR",
       input("auto", HdrSource::pq, HdrCodec::h264, false), false, HdrDecisionState::allowed, true},
      {"auto never treats H.264 as HDR even if a caller passes qualified",
       input("auto", HdrSource::pq, HdrCodec::h264, true), false, HdrDecisionState::allowed, true},
      {"auto falls back to SDR when HEVC is not qualified",
       input("auto", HdrSource::pq, HdrCodec::hevc, false), false, HdrDecisionState::allowed, true},
      {"auto falls back to SDR when AV1 is not qualified",
       input("auto", HdrSource::scrgb, HdrCodec::av1, false), false, HdrDecisionState::allowed, true},
      {"explicit HDR upmaps SDR on a qualified HEVC path",
       input("hdr", HdrSource::sdr, HdrCodec::hevc, true), true, HdrDecisionState::allowed, false},
      {"explicit HDR upmaps SDR on a qualified AV1 path",
       input("hdr", HdrSource::sdr, HdrCodec::av1, true), true, HdrDecisionState::allowed, false},
      {"explicit HDR accepts scRGB on a qualified path",
       input("hdr", HdrSource::scrgb, HdrCodec::hevc, true), true, HdrDecisionState::allowed, false},
      {"explicit HDR accepts PQ on a qualified path",
       input("hdr", HdrSource::pq, HdrCodec::av1, true), true, HdrDecisionState::allowed, false},
      {"explicit HDR accepts HLG on a qualified path",
       input("hdr", HdrSource::hlg, HdrCodec::hevc, true), true, HdrDecisionState::allowed, false},
      {"explicit HDR chooses HDR for unknown input on a qualified path",
       input("hdr", HdrSource::unknown, HdrCodec::hevc, true), true, HdrDecisionState::allowed, false},
      {"explicit HDR refuses an unqualified path even with an unknown source",
       input("hdr", HdrSource::unknown, HdrCodec::av1, false), false, HdrDecisionState::refused, true},
      {"explicit HDR refuses H.264 rather than silently downgrading",
       input("hdr", HdrSource::sdr, HdrCodec::h264, false), false, HdrDecisionState::refused, true},
      {"explicit HDR refuses H.264 even if a caller passes qualified",
       input("hdr", HdrSource::pq, HdrCodec::h264, true), false, HdrDecisionState::refused, true},
      {"explicit HDR refuses unqualified HEVC rather than silently downgrading",
       input("hdr", HdrSource::pq, HdrCodec::hevc, false), false, HdrDecisionState::refused, true},
      {"explicit HDR refuses unqualified AV1 rather than silently downgrading",
       input("hdr", HdrSource::sdr, HdrCodec::av1, false), false, HdrDecisionState::refused, true},

      // Live output: keep the active range until a safe boundary.
      {"active SDR holds while auto sees HDR",
       input("auto", HdrSource::pq, HdrCodec::hevc, true, HdrRange::sdr), false, HdrDecisionState::deferred, true},
      {"active HDR holds through auto with a qualified HDR path",
       input("auto", HdrSource::pq, HdrCodec::hevc, true, HdrRange::hdr), true, HdrDecisionState::allowed, false},
      {"active HDR holds through auto with an SDR source",
       input("auto", HdrSource::sdr, HdrCodec::hevc, true, HdrRange::hdr), true, HdrDecisionState::deferred, true},
      {"active HDR holds through auto SDR with H.264",
       input("auto", HdrSource::sdr, HdrCodec::h264, false, HdrRange::hdr), true, HdrDecisionState::deferred, true},
      {"active SDR stays through auto with an SDR source",
       input("auto", HdrSource::sdr, HdrCodec::hevc, true, HdrRange::sdr), false, HdrDecisionState::allowed, false},
      {"explicit SDR waits behind an active HDR session",
       input("sdr", HdrSource::pq, HdrCodec::hevc, true, HdrRange::hdr), true, HdrDecisionState::deferred, true},
      {"explicit SDR waits behind active HDR with H.264 and an SDR source",
       input("sdr", HdrSource::sdr, HdrCodec::h264, false, HdrRange::hdr), true, HdrDecisionState::deferred, true},
      {"explicit SDR waits behind active HDR with H.264 and an unknown source",
       input("sdr", HdrSource::unknown, HdrCodec::h264, false, HdrRange::hdr), true, HdrDecisionState::deferred,
       true},
      {"explicit SDR needs no change when SDR is active",
       input("sdr", HdrSource::pq, HdrCodec::hevc, true, HdrRange::sdr), false, HdrDecisionState::allowed, false},
      {"explicit HDR upmap waits behind an active SDR session",
       input("hdr", HdrSource::sdr, HdrCodec::hevc, true, HdrRange::sdr), false, HdrDecisionState::deferred, true},
      {"explicit HDR stays when already active and supported",
       input("hdr", HdrSource::pq, HdrCodec::hevc, true, HdrRange::hdr), true, HdrDecisionState::allowed, false},
      {"active HDR stays while explicit HDR source is unknown",
       input("hdr", HdrSource::unknown, HdrCodec::hevc, true, HdrRange::hdr), true, HdrDecisionState::allowed,
       false},
      {"active SDR waits for explicit HDR with unknown input",
       input("hdr", HdrSource::unknown, HdrCodec::hevc, true, HdrRange::sdr), false, HdrDecisionState::deferred,
       true},
      {"active HDR stays through auto with an unknown source",
       input("auto", HdrSource::unknown, HdrCodec::hevc, true, HdrRange::hdr), true, HdrDecisionState::deferred,
       true},
      {"active SDR stays through auto with an unknown source",
       input("auto", HdrSource::unknown, HdrCodec::hevc, true, HdrRange::sdr), false, HdrDecisionState::deferred,
       true},
      {"active HDR is not silently downgraded to H.264",
       input("hdr", HdrSource::pq, HdrCodec::h264, false, HdrRange::hdr), true, HdrDecisionState::refused, true},
      {"active SDR is kept when explicit HDR is incompatible",
       input("hdr", HdrSource::pq, HdrCodec::h264, false, HdrRange::sdr), false, HdrDecisionState::refused, true},
      {"auto fallback SDR needs no change when SDR is active",
       input("auto", HdrSource::pq, HdrCodec::h264, false, HdrRange::sdr), false, HdrDecisionState::allowed, true},
      {"active HDR holds through auto when the path loses qualification",
       input("auto", HdrSource::pq, HdrCodec::hevc, false, HdrRange::hdr), true, HdrDecisionState::deferred, true},
      {"auto unqualified fallback stays SDR when SDR is active",
       input("auto", HdrSource::pq, HdrCodec::hevc, false, HdrRange::sdr), false, HdrDecisionState::allowed, true},
  };

  for (const Row& row : rows) {
    const HdrPolicyDecision decision = hdr_policy_decide(row.in);
    const bool plain_reason =
        !contains(decision.reason, "path") && !contains(decision.reason, "safe boundary");
    check(decision.effective_hdr == row.effective_hdr && decision.state == row.state &&
              (row.has_reason ? !decision.reason.empty() : decision.reason.empty()) && plain_reason,
          row.name);
  }

  // Reasons name the actual blocker or pending condition for the person, not just a generic refusal.
  const std::string h264 = hdr_policy_decide(input("hdr", HdrSource::pq, HdrCodec::h264, true)).reason;
  check(contains(h264, "BuffrX") && contains(h264, "H.264") && contains(h264, "HEVC or AV1"),
        "H.264 refusal names BuffrX, the codec and a supported recovery");
  const std::string unqualified = hdr_policy_decide(input("hdr", HdrSource::pq, HdrCodec::hevc, false)).reason;
  check(contains(unqualified, "BuffrX") && contains(unqualified, "cannot output HDR"),
        "unqualified refusal says BuffrX cannot output HDR");
  const std::string fallback = hdr_policy_decide(input("auto", HdrSource::pq, HdrCodec::hevc, false)).reason;
  check(contains(fallback, "HDR source detected") && contains(fallback, "Using SDR"),
        "auto fallback explains the HDR source and the SDR result");
  const std::string pending = hdr_policy_decide(input("auto", HdrSource::unknown, HdrCodec::hevc, true)).reason;
  check(contains(pending, "not identified"), "unknown auto source reports pending classification");
  const std::string invalid = hdr_policy_decide(input("warm", HdrSource::sdr, HdrCodec::hevc, true)).reason;
  check(contains(invalid, "Choose SDR, Auto or HDR"), "invalid mode names the valid choices");
  const std::string held = hdr_policy_decide(input("auto", HdrSource::pq, HdrCodec::hevc, true, HdrRange::sdr)).reason;
  check(contains(held, "current session ends"), "deferred change names when it starts");
  const std::string still_unknown =
      hdr_policy_decide(input("auto", HdrSource::unknown, HdrCodec::hevc, true, HdrRange::hdr)).reason;
  check(contains(still_unknown, "Keeping current output"), "held output is named while detection waits");
  const std::string sdr_h264 =
      hdr_policy_decide(input("sdr", HdrSource::sdr, HdrCodec::h264, false, HdrRange::hdr)).reason;
  check(contains(sdr_h264, "SDR will start") && !contains(sdr_h264, "HDR source detected"),
        "held SDR request with H.264 does not invent an HDR source");
  const std::string unknown_sdr_h264 =
      hdr_policy_decide(input("sdr", HdrSource::unknown, HdrCodec::h264, false, HdrRange::hdr)).reason;
  check(contains(unknown_sdr_h264, "SDR will start") && !contains(unknown_sdr_h264, "HDR source detected"),
        "held SDR request with H.264 and unknown input does not invent an HDR source");
  const std::string auto_sdr_h264 =
      hdr_policy_decide(input("auto", HdrSource::sdr, HdrCodec::h264, false, HdrRange::hdr)).reason;
  check(contains(auto_sdr_h264, "SDR will start") && !contains(auto_sdr_h264, "HDR source detected"),
        "held auto SDR request with H.264 does not invent an HDR source");
}
