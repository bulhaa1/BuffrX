// Monotonic microphone packet timing. Process loopback has no packets during silence.
#pragma once

#include <cstdint>

namespace bx {

inline constexpr uint32_t kStallGapMs = 2000;
inline constexpr uint32_t kStallNeverArrivedMs = 5000;
inline constexpr uint32_t kStallHealthyMs = 10000;
inline constexpr uint32_t kStallBackoffBaseMs = 1000;
inline constexpr uint32_t kStallBackoffMaxMs = 10000;

// `last_packet_ms == 0` means no packet has arrived yet: the capture gets 5 s to produce one (a Bluetooth
// headset takes a moment), otherwise a 2 s gap is a stall. A source that is not ready yet has its own
// activation timeout, so it is never stalled here. Packet arrival counts even when the packet is marked
// SILENT: silence is data, not a stall.
inline bool stall_due(uint32_t now_ms, uint32_t started_ms, uint32_t last_packet_ms, bool ready) {
  if (!ready) return false;
  const uint32_t reference = last_packet_ms ? last_packet_ms : started_ms;
  const uint32_t limit = last_packet_ms ? kStallGapMs : kStallNeverArrivedMs;
  return static_cast<uint32_t>(now_ms - reference) >= limit;
}

// 1, 2, 4, 8 s, then every 10 s. Attempt 0 is treated as the first retry.
inline uint32_t stall_backoff_ms(uint32_t attempt) {
  if (attempt >= 5) return kStallBackoffMaxMs;
  if (attempt == 0) return kStallBackoffBaseMs;
  return kStallBackoffBaseMs << (attempt - 1);
}

// A run lasting 10 s with a packet seen at or after its start is healthy: the backoff may be forgotten.
// Called when a packet arrives, so a stalled capture never reaches this point.
inline bool healthy_long_enough(uint32_t now_ms, uint32_t healthy_since_ms, uint32_t last_packet_ms) {
  return last_packet_ms != 0 &&
         static_cast<uint32_t>(now_ms - healthy_since_ms) >= kStallHealthyMs;
}

// The libobs timestamp of a loopback packet, in ns. WASAPI's clock is in 100 ns units; a packet flagged as having a bad time
// is stamped from the engine's clock instead (as OBS does), or libobs grows its audio buffering to chase it.
inline uint64_t loopback_packet_ns(bool bad_time, uint64_t qpc_100ns, uint64_t now_ns, uint32_t frames, uint32_t rate) {
  if (!bad_time || rate == 0) return qpc_100ns * 100;
  const uint64_t length = static_cast<uint64_t>(frames) * 1000000000ull / rate;
  return now_ns > length ? now_ns - length : 0;
}

// The caller's book across restarts. `stalls` survives a reopen; 10 s of healthy delivery clears it.
struct StallClock {
  uint32_t started_ms = 0;
  uint32_t last_packet_ms = 0;
  uint32_t healthy_since_ms = 0;
  uint32_t stalls = 0;
  bool ready = false;

  void mark_ready(uint32_t now_ms) {
    started_ms = now_ms;
    last_packet_ms = 0;
    healthy_since_ms = now_ms;
    ready = true;
  }
  void note_packet(uint32_t now_ms) {
    if (healthy_long_enough(now_ms, healthy_since_ms, last_packet_ms)) {
      stalls = 0;
      healthy_since_ms = now_ms;
    }
    last_packet_ms = now_ms;
  }
  void note_stall(uint32_t now_ms) {
    ++stalls;
    healthy_since_ms = now_ms;
    last_packet_ms = 0;
  }
  bool due(uint32_t now_ms) const { return stall_due(now_ms, started_ms, last_packet_ms, ready); }
  uint32_t backoff() const { return stall_backoff_ms(stalls); }
  bool retry_due(uint32_t now_ms, uint32_t reopened_ms) const {
    return now_ms - reopened_ms >= backoff() && due(now_ms);
  }
};

}  // namespace bx
