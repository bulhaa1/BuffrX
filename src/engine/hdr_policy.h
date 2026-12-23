// H2's pure engine color decision. It chooses the output range only; conversion and signaling
// belong to the host and media paths. Pure C++ so it has no libobs, Windows, config or UI dependency.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace bx {

// The classified source signal. Unknown is distinct from SDR.
enum class HdrSource { unknown, sdr, scrgb, pq, hlg };

// Explicit host codec choice. H.264 stays SDR-only.
enum class HdrCodec { h264, hevc, av1 };

// The dynamic range held by an output, or none when no live session holds one.
enum class HdrRange { none, sdr, hdr };

enum class HdrDecisionState {
  allowed,   // effective_hdr may be used now
  deferred,  // keep the active output (or safe SDR) and decide again later
  refused,   // explicit HDR is incompatible or the mode is invalid; never a silent downgrade
};

struct HdrPolicyInput {
  std::string mode = "sdr";                 // "sdr", "auto" or "hdr"; empty legacy is SDR
  HdrSource source = HdrSource::unknown;
  HdrCodec codec = HdrCodec::h264;
  bool qualified_10bit = false;             // current codec + encoder + adapter + output combination qualifies
  HdrRange active_output = HdrRange::none;  // non-none while a live session holds it; none at a safe boundary
};

struct HdrPolicyDecision {
  bool effective_hdr = false;
  HdrDecisionState state = HdrDecisionState::allowed;
  std::string reason;                       // user-facing when refused, deferred or auto falls back
};

namespace hdr_policy_detail {

inline bool source_is_hdr(HdrSource source) {
  return source == HdrSource::scrgb || source == HdrSource::pq || source == HdrSource::hlg;
}

// Empty only for a qualified HDR-capable combination. A 10-bit capability alone is not HDR support.
inline std::string path_problem(HdrCodec codec, bool qualified_10bit) {
  if (codec == HdrCodec::h264) return "BuffrX cannot output HDR with H.264.";
  if (!qualified_10bit) return "BuffrX cannot output HDR with the selected codec and output.";
  return {};
}

inline std::string path_advice(HdrCodec codec) {
  if (codec == HdrCodec::h264) return " Choose HEVC or AV1, or use SDR.";
  return " Choose a supported codec and output, or use SDR.";
}

}  // namespace hdr_policy_detail

inline HdrPolicyDecision hdr_policy_decide(const HdrPolicyInput& in) {
  using namespace hdr_policy_detail;

  HdrPolicyDecision target;
  const std::string problem = path_problem(in.codec, in.qualified_10bit);
  const bool path_ok = problem.empty();

  if (in.mode == "auto") {
    if (source_is_hdr(in.source)) {
      if (path_ok) {
        target.effective_hdr = true;
      } else {
        target.reason = "HDR source detected. " + problem + " Using SDR.";
      }
    } else if (in.source == HdrSource::unknown) {
      target.state = HdrDecisionState::deferred;
      target.reason = "Source signal is not identified yet. Using SDR until HDR is confirmed.";
    }
  } else if (in.mode == "hdr") {
    if (!path_ok) {
      target.state = HdrDecisionState::refused;
      target.reason = problem + path_advice(in.codec);
    } else {
      // Explicit HDR chooses the output contract even before the source is known. It does not
      // infer the input signal: the host still maps SDR or HDR once classification arrives.
      target.effective_hdr = true;
    }
  } else if (!in.mode.empty() && in.mode != "sdr") {
    target.state = HdrDecisionState::refused;
    target.reason = "Unknown dynamic range mode. Choose SDR, Auto or HDR.";
  }

  if (in.active_output == HdrRange::none) return target;

  const bool active_hdr = in.active_output == HdrRange::hdr;
  if (target.state == HdrDecisionState::refused) {
    target.effective_hdr = active_hdr;
    target.reason += " Current output stays until the current session ends.";
    return target;
  }
  if (active_hdr == target.effective_hdr) return target;

  HdrPolicyDecision held;
  held.effective_hdr = active_hdr;
  held.state = HdrDecisionState::deferred;
  if (target.state == HdrDecisionState::deferred) {
    held.reason = active_hdr ? "Source signal is not identified yet. Keeping current output until it is known."
                             : target.reason;
  } else if (target.effective_hdr) {
    held.reason = "HDR will start when the current session ends. Current output stays until then.";
  } else if (in.mode == "auto" && source_is_hdr(in.source) && !path_ok) {
    held.reason = "HDR source detected. " + problem + " Current output stays until the current session ends.";
  } else {
    held.reason = "SDR will start when the current session ends. Current output stays until then.";
  }
  return held;
}

// Startup-only SDR layer when explicit HDR cannot start this session. The saved mode stays "hdr";
// internal rebuilds keep using SDR, and only a later explicit apply can clear the layer.
struct HdrStartupInput {
  std::string mode = "sdr";       // config.dynamic_range; empty legacy is SDR
  bool hdr_video_ok = false;      // HDR reset and actual video-info verification succeeded
  bool hdr_preflight_ok = false;  // encoder preflight qualified after modules
  std::string failure_reason;     // concrete reason from the failed video or preflight step
};

struct HdrStartupDecision {
  bool sdr_layer = false;  // run this session in SDR without rewriting the saved choice
  bool native_hdr = false;
  std::string reason;      // "HDR is unavailable: <reason>. Recording in SDR."
};

inline std::string hdr_startup_layer_reason(const std::string& failure_reason) {
  std::string detail = failure_reason;
  while (!detail.empty() && (detail.back() == '.' || detail.back() == ' ')) detail.pop_back();
  if (detail.empty()) detail = "the HDR video path could not start";
  return "HDR is unavailable: " + detail + ". Recording in SDR.";
}

inline HdrStartupDecision hdr_startup_decide(const HdrStartupInput& in) {
  HdrStartupDecision out;
  const std::string mode = in.mode.empty() ? std::string("sdr") : in.mode;
  if (mode != "hdr") return out;
  if (!in.hdr_video_ok || !in.hdr_preflight_ok) {
    out.sdr_layer = true;
    out.reason = hdr_startup_layer_reason(in.failure_reason);
    return out;
  }
  out.native_hdr = true;
  return out;
}

struct HdrLayerApplyInput {
  bool layer_active = false;   // startup SDR layer is in force
  bool explicit_apply = false; // person-initiated apply, not an internal recovery rebuild
  bool requested_hdr = false;  // saved/requested dynamic_range is "hdr"
  bool hdr_allowed = false;    // HDR video and encoder preflight succeeded for this apply
};

struct HdrLayerApplyDecision {
  bool layer_active = false;  // layer state after this apply
  bool cleared = false;       // this apply removed an existing layer
  bool native_hdr = false;
};

inline HdrLayerApplyDecision hdr_apply_layer_decide(const HdrLayerApplyInput& in) {
  HdrLayerApplyDecision out;
  out.layer_active = in.layer_active;
  if (in.layer_active) {
    if (in.explicit_apply && (!in.requested_hdr || in.hdr_allowed)) {
      out.layer_active = false;
      out.cleared = true;
      out.native_hdr = in.requested_hdr && in.hdr_allowed;
    }
    return out;
  }
  if (in.explicit_apply && in.requested_hdr && in.hdr_allowed) out.native_hdr = true;
  return out;
}

// Auto dynamic range: Windows HDR (Advanced Color) on the screen being captured decides HDR or SDR.
// A change waits out a short debounce and never interrupts a manual recording or a rebuild/handoff.
enum class HdrAutoScreen { unknown, sdr, hdr };

// The screen state of the displays one capture shows together (the stitched all-displays picture; one display is a
// list of one). HDR when any of them is: its signal then stays whole in an HDR canvas, and the SDR screens are mapped
// into it, where an SDR canvas would clip the HDR one. SDR only when every screen was read and is SDR; a screen that
// could not be read keeps the answer unknown unless another is already HDR, so a failed read never flips the output.
inline HdrAutoScreen hdr_screen_for_displays(const std::vector<HdrAutoScreen>& screens) {
  bool any_hdr = false;
  bool all_sdr = !screens.empty();
  for (const HdrAutoScreen screen : screens) {
    if (screen == HdrAutoScreen::hdr) any_hdr = true;
    if (screen != HdrAutoScreen::sdr) all_sdr = false;
  }
  if (any_hdr) return HdrAutoScreen::hdr;
  return all_sdr ? HdrAutoScreen::sdr : HdrAutoScreen::unknown;
}

// The display whose HDR state counts while a window or a game is captured. `target` is where the captured window
// is, `known` the display of the last reading (every name ends in ';', so the stitched picture's list is not one
// display), `foreground` the display of the window in front. The window in front is only a first guess: on a desk
// with an HDR and an SDR screen, a click on the other screen must not flip the recording and empty the buffer.
template <typename ForegroundDisplay>
inline std::string hdr_captured_display(const std::string& target, const std::string& known,
                                        ForegroundDisplay&& foreground) {
  if (!target.empty()) return target;
  if (known.size() > 1 && known.find(';') == known.size() - 1) return known.substr(0, known.size() - 1);
  return foreground();
}

struct HdrAutoInput {
  std::string mode;
  HdrAutoScreen screen = HdrAutoScreen::unknown;
  bool effective_hdr = false;  // verified native HDR output ran the last build
  bool codec_can_hdr = false;
  bool manual_recording = false;
  bool rebuilding = false;
  bool capture_handoff = false;
  uint64_t now_ms = 0;
  uint64_t screen_since_ms = 0;
};

struct HdrAutoDecision {
  bool want_hdr = false;
  bool switch_due = false;
  std::string reason;
};

constexpr uint64_t kHdrAutoDebounceMs = 3000;
constexpr const char* kHdrAutoSdrScreenReason =
    "Windows HDR is off on the captured screen, so BuffrX records SDR. HDR starts when Windows HDR is turned on.";

inline HdrAutoDecision hdr_auto_decide(const HdrAutoInput& in) {
  HdrAutoDecision out;
  if (in.mode != "auto" && in.mode != "hdr") {
    out.want_hdr = in.effective_hdr;
    return out;
  }
  if (in.screen == HdrAutoScreen::unknown) {
    out.want_hdr = in.effective_hdr;
    return out;
  }
  out.want_hdr = in.screen == HdrAutoScreen::hdr && in.codec_can_hdr;
  if (in.screen == HdrAutoScreen::hdr && !in.codec_can_hdr) {
    out.reason = "The captured screen is in HDR, but H.264 cannot record HDR. Recording in SDR.";
  } else if (in.mode == "hdr" && in.screen == HdrAutoScreen::sdr) {
    out.reason = kHdrAutoSdrScreenReason;
  }
  const bool debounced = in.now_ms >= in.screen_since_ms &&
                         in.now_ms - in.screen_since_ms >= kHdrAutoDebounceMs;
  out.switch_due = out.want_hdr != in.effective_hdr && debounced && !in.manual_recording && !in.rebuilding &&
                   !in.capture_handoff;
  return out;
}

// What an encoder that died twice in ten minutes does while HDR runs. HDR has no rung of its own (every rung is
// SDR H.264), so the session records SDR instead: explicit HDR as the startup layer (the saved choice stays,
// choosing HDR again retries), Auto by marking itself failed. `hdr_running`: native HDR, or explicit HDR with no
// layer yet. Neither flag set: the ordinary ladder.
struct HdrDeathFallback {
  bool sdr_layer = false;
  bool auto_failed = false;
};

inline HdrDeathFallback hdr_death_fallback(bool hdr_running, bool explicit_requested) {
  HdrDeathFallback out;
  if (!hdr_running) return out;
  if (explicit_requested) out.sdr_layer = true;
  else out.auto_failed = true;
  return out;
}
}  // namespace bx
