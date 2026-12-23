// Pure failover policy (plan 011 A3 and A4): failed starts, stalls, refused encoders and wide pictures, decided without
// libobs so every rule is tested. Time comes in as uint32_t GetTickCount milliseconds, which wraps: elapsed time is
// always now - then, never now > then.

#ifndef BUFFRX_ENCODER_FAILOVER_H
#define BUFFRX_ENCODER_FAILOVER_H

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace buffrx {

// --- Failed starts -----------------------------------------------------------------------------------------------
// Three failed starts over at least six seconds step down. A gap of more than a minute means the failures are not in
// a row, so the count starts over.
constexpr int kStartFailureStep = 3;
constexpr uint32_t kStartFailureSpanMs = 6000;
constexpr uint32_t kStartFailureBreakMs = 60000;

struct StartFailures {
  int count = 0;
  uint32_t first_ms = 0;
};

inline bool note_start_failure(StartFailures& failures, uint32_t now_ms) {
  if (failures.count == 0 || now_ms - failures.first_ms > kStartFailureBreakMs) {
    failures.count = 1;
    failures.first_ms = now_ms;
    return false;
  }
  ++failures.count;
  if (failures.count >= kStartFailureStep && now_ms - failures.first_ms >= kStartFailureSpanMs) {
    failures = StartFailures{};
    return true;
  }
  return false;
}

inline void note_first_packet(StartFailures& failures) { failures = StartFailures{}; }

// --- Watchdog verdict --------------------------------------------------------------------------------------------
// A start that renders but delivers no packet is silent. A running encoder that stops delivering while libobs still
// renders is stalled. If rendering stopped too, today's capture-stall limit applies. A hook never shortens a rendering
// limit.
constexpr uint32_t kEncoderSilentMs = 8000;
constexpr uint32_t kEncoderStallMs = 6000;

struct WatchdogInput {
  bool rendering = false;
  uint64_t packets = 0;
  uint32_t quiet_ms = 0;
  bool hook = false;
  uint32_t capture_limit_ms = 0;
};

enum class WatchdogVerdict { none, encoder_silent, encoder_stalled, capture_stalled };

inline WatchdogVerdict watchdog_verdict(const WatchdogInput& in) {
  if (in.rendering) {
    if (in.packets == 0) {
      return in.quiet_ms >= kEncoderSilentMs ? WatchdogVerdict::encoder_silent : WatchdogVerdict::none;
    }
    return in.quiet_ms >= kEncoderStallMs ? WatchdogVerdict::encoder_stalled : WatchdogVerdict::none;
  }
  if (in.packets > 0 && in.quiet_ms >= in.capture_limit_ms) return WatchdogVerdict::capture_stalled;
  return WatchdogVerdict::none;
}

// One encoder, looked at on every tick. Only time in which pictures were drawn counts as its silence: a PC that slept, a frozen capture or a
// tick that came late is not the encoder's doing.
constexpr uint32_t kWatchLateMs = 2000;

struct SilenceWatch {
  const void* encoder = nullptr;
  uint64_t packets = 0;
  uint32_t quiet_since_ms = 0;
  uint32_t looked_ms = 0;

  WatchdogVerdict look(const void* now_encoder, uint64_t now_packets, bool rendering, uint32_t now_ms) {
    if (now_encoder != encoder || now_packets != packets || !rendering || now_ms - looked_ms > kWatchLateMs) {
      *this = SilenceWatch{now_encoder, now_packets, now_ms, now_ms};
      return WatchdogVerdict::none;
    }
    looked_ms = now_ms;
    WatchdogInput in;
    in.rendering = true;
    in.packets = packets;
    in.quiet_ms = now_ms - quiet_since_ms;
    return watchdog_verdict(in);
  }
};

// --- Hold for a step ---------------------------------------------------------------------------------------------
constexpr uint32_t kStepResetHoldMs = 10000;

inline bool encoder_step_held(bool device_ok, bool reset_seen, uint32_t last_reset_ms, uint32_t now_ms) {
  if (!device_ok) return true;
  return reset_seen && now_ms - last_reset_ms < kStepResetHoldMs;
}

// --- Refused encoders --------------------------------------------------------------------------------------------
// Keyed by codec, requested size, fps and HDR: a refusal at 5120 wide does not refuse the same encoder at 4096.
struct RefusedEncoder {
  std::string id;
  std::string codec;
  int width = 0;
  int height = 0;
  int fps = 0;
  bool hdr = false;
};

inline bool same_refused_encoder(const RefusedEncoder& a, const RefusedEncoder& b) {
  return a.id == b.id && a.codec == b.codec && a.width == b.width && a.height == b.height && a.fps == b.fps &&
         a.hdr == b.hdr;
}

inline void refuse_encoder(std::vector<RefusedEncoder>& list, const RefusedEncoder& entry) {
  if (std::find_if(list.begin(), list.end(), [&](const RefusedEncoder& at) { return same_refused_encoder(at, entry); }) ==
      list.end()) {
    list.push_back(entry);
  }
}

inline bool encoder_refused(const std::vector<RefusedEncoder>& list, const std::string& id, const std::string& codec,
                            int width, int height, int fps, bool hdr) {
  return std::any_of(list.begin(), list.end(), [&](const RefusedEncoder& at) {
    return at.id == id && at.codec == codec && at.width == width && at.height == height && at.fps == fps &&
           at.hdr == hdr;
  });
}

inline bool codec_refused(const std::vector<RefusedEncoder>& list, const std::vector<std::string>& ids_of_codec,
                          const std::string& codec, int width, int height, int fps, bool hdr) {
  if (ids_of_codec.empty()) return false;
  for (const std::string& id : ids_of_codec) {
    if (!encoder_refused(list, id, codec, width, height, fps, hdr)) return false;
  }
  return true;
}

// --- Wide pictures -----------------------------------------------------------------------------------------------
constexpr int kHardwareH264MaxWidth = 4096;
constexpr char kH264WideReason[] = "H.264 cannot record wider than 4096 pixels";

struct WidePlan {
  std::string codec;
  int width = 0;
  int height = 0;
  bool codec_changed = false;
  bool scaled = false;
};

// Height for a 4096-wide picture, rounded to the nearest even number and never below 2.
inline int wide_scaled_height(int width, int height) {
  const int64_t numerator = static_cast<int64_t>(height) * kHardwareH264MaxWidth;
  const int64_t even = (numerator + width) / (static_cast<int64_t>(width) * 2) * 2;
  return even < 2 ? 2 : static_cast<int>(even);
}

inline WidePlan plan_wide(const std::string& codec, int width, int height, bool hardware, bool av1_ok, bool hevc_ok) {
  WidePlan plan{codec, width, height, false, false};
  if (!hardware || width <= kHardwareH264MaxWidth) return plan;
  const auto scale = [&] {
    plan.width = kHardwareH264MaxWidth;
    plan.height = wide_scaled_height(width, height);
    plan.scaled = true;
    return plan;
  };
  if (codec == "h264") {
    if (av1_ok) {
      plan.codec = "av1";
      plan.codec_changed = true;
      return plan;
    }
    if (hevc_ok) {
      plan.codec = "hevc";
      plan.codec_changed = true;
      return plan;
    }
    return scale();
  }
  if (codec == "av1") {
    if (av1_ok) return plan;
    if (hevc_ok) {
      plan.codec = "hevc";
      plan.codec_changed = true;
      return plan;
    }
    return scale();
  }
  if (codec == "hevc") {
    if (hevc_ok) return plan;
    if (av1_ok) {
      plan.codec = "av1";
      plan.codec_changed = true;
      return plan;
    }
    return scale();
  }
  return plan;
}

inline bool h264_locked(bool hardware, int width) { return hardware && width > kHardwareH264MaxWidth; }

// --- Retry gap ---------------------------------------------------------------------------------------------------
inline uint32_t encoder_retry_gap_ms(bool every_encoder_failed) { return every_encoder_failed ? 60000 : 2000; }

}  // namespace buffrx

#endif  // BUFFRX_ENCODER_FAILOVER_H
