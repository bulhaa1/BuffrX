// What the save path asks of the recent past: was sound heard that no clean track carries (a leak, which the
// spare copy can restore), and was sound heard that must never be restored (a removed or muted app, a router,
// BuffrX itself), which forbids using the spare.
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace bx {

enum class LeakKind { leak, blocked, unavailable };

struct LeakInterval {
  LeakKind kind;
  std::string name;
  uint64_t start_ms = 0;
  uint64_t end_ms = 0;
};

class LeakJournal {
 public:
  // Adds [start, end]; merges into an interval of the same kind and name that overlaps or is within 1000 ms.
  void add(LeakKind kind, const std::string& name, uint64_t start_ms, uint64_t end_ms) {
    if (end_ms < start_ms) std::swap(start_ms, end_ms);
    std::vector<bool> absorbed(intervals_.size(), false);
    bool changed = true;
    while (changed) {
      changed = false;
      for (size_t i = 0; i < intervals_.size(); ++i) {
        if (absorbed[i]) continue;
        const LeakInterval& other = intervals_[i];
        if (other.kind != kind || other.name != name) continue;
        if (!within_1000(start_ms, other.end_ms) || !within_1000(other.start_ms, end_ms)) continue;
        absorbed[i] = true;
        start_ms = std::min(start_ms, other.start_ms);
        end_ms = std::max(end_ms, other.end_ms);
        changed = true;
      }
    }
    std::vector<LeakInterval> kept;
    kept.reserve(intervals_.size() + 1);
    bool inserted = false;
    for (size_t i = 0; i < intervals_.size(); ++i) {
      if (absorbed[i]) {
        if (!inserted) {
          kept.push_back(LeakInterval{kind, name, start_ms, end_ms});
          inserted = true;
        }
        continue;
      }
      kept.push_back(std::move(intervals_[i]));
    }
    if (!inserted) kept.push_back(LeakInterval{kind, name, start_ms, end_ms});
    intervals_ = std::move(kept);
  }

  // Any leak interval overlapping the span.
  bool leak_in(uint64_t start_ms, uint64_t end_ms) const {
    if (end_ms < start_ms) std::swap(start_ms, end_ms);
    for (const LeakInterval& interval : intervals_) {
      if (interval.kind != LeakKind::leak) continue;
      if (interval.start_ms <= end_ms && interval.end_ms >= start_ms) return true;
    }
    return false;
  }

  // Names of blocked intervals overlapping the span, sorted and unique.
  std::vector<std::string> blocked_in(uint64_t start_ms, uint64_t end_ms) const {
    if (end_ms < start_ms) std::swap(start_ms, end_ms);
    std::vector<std::string> names;
    for (const LeakInterval& interval : intervals_) {
      if (interval.kind != LeakKind::blocked) continue;
      if (interval.start_ms <= end_ms && interval.end_ms >= start_ms) names.push_back(interval.name);
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
  }

  // Any unavailable interval overlapping the span.
  bool unavailable_in(uint64_t start_ms, uint64_t end_ms) const {
    if (end_ms < start_ms) std::swap(start_ms, end_ms);
    for (const LeakInterval& interval : intervals_) {
      if (interval.kind != LeakKind::unavailable) continue;
      if (interval.start_ms <= end_ms && interval.end_ms >= start_ms) return true;
    }
    return false;
  }

  // Names of leak intervals overlapping the span, sorted and unique.
  std::vector<std::string> leak_names_in(uint64_t start_ms, uint64_t end_ms) const {
    if (end_ms < start_ms) std::swap(start_ms, end_ms);
    std::vector<std::string> names;
    for (const LeakInterval& interval : intervals_) {
      if (interval.kind != LeakKind::leak) continue;
      if (interval.start_ms <= end_ms && interval.end_ms >= start_ms) names.push_back(interval.name);
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
  }

  // Drops intervals that ended before now - keep.
  void prune(uint64_t now_ms, uint64_t keep_ms) {
    const uint64_t floor = now_ms > keep_ms ? now_ms - keep_ms : 0;
    intervals_.erase(std::remove_if(intervals_.begin(), intervals_.end(),
                                    [floor](const LeakInterval& interval) { return interval.end_ms < floor; }),
                     intervals_.end());
  }

  // Every interval overlapping [start_ms, end_ms], clipped to it and shifted so start_ms becomes 0.
  std::vector<LeakInterval> slice(uint64_t start_ms, uint64_t end_ms) const {
    if (end_ms < start_ms) std::swap(start_ms, end_ms);
    std::vector<LeakInterval> out;
    for (const LeakInterval& interval : intervals_) {
      if (interval.start_ms > end_ms || interval.end_ms < start_ms) continue;
      out.push_back(LeakInterval{interval.kind, interval.name, std::max(interval.start_ms, start_ms) - start_ms,
                                 std::min(interval.end_ms, end_ms) - start_ms});
    }
    return out;
  }

  void clear() { intervals_.clear(); }
  const std::vector<LeakInterval>& intervals() const { return intervals_; }

 private:
  // Whether a <= b + 1000 without overflowing.
  static bool within_1000(uint64_t a, uint64_t b) { return a <= b || a - b <= 1000; }

  std::vector<LeakInterval> intervals_;
};

// The kind of one audible app, from facts the host knows. `own` = a BuffrX player; `router` = an audio router
// (audio_router.h); `removed` = excluded by the person; `muted` = its own mute, its lane's mute, or the Desktop
// group turned off or muted for a Desktop member; `captured` = a ready, routed capture carries it.
struct AudibleFacts {
  // The engine's own process: Windows lists its loopback captures as sessions metering what they read, and the
  // spare excludes it. Neither a leak nor a block. Its players (editor, clip page) are `own`.
  bool self = false;
  bool own = false;
  bool router = false;
  bool removed = false;
  bool muted = false;
  bool captured = false;
  // The backup copy is leaving this program's process tree out, so its sound is in no track and never was.
  bool left_out = false;
  // Its capture says ready but has delivered no sound for a while (StaleHeard decides whether that is a fault).
  bool stale = false;
};

// nullopt for the engine itself; blocked when own, router, removed or muted; leak when none of those and not
// captured; nullopt when captured cleanly.
inline std::optional<LeakKind> classify_audible(const AudibleFacts& facts) {
  if (facts.self || facts.left_out) return std::nullopt;
  if (facts.own || facts.router || facts.removed || facts.muted) return LeakKind::blocked;
  if (!facts.captured) return LeakKind::leak;
  return std::nullopt;
}

// A program that is heard while its own capture stays silent for this long is not being recorded.
struct StaleHeard {
  static constexpr uint64_t kSustainMs = 1000;
  std::map<std::string, std::pair<uint64_t, uint64_t>> heard;  // first and last time heard while stale

  // The first moment it was heard, once that has gone on long enough; a gap of over a second starts again.
  std::optional<uint64_t> note(const std::string& key, uint64_t start_ms, uint64_t end_ms) {
    auto [found, added] = heard.try_emplace(key, start_ms, end_ms);
    if (!added && start_ms > found->second.second + 1000) found->second.first = start_ms;
    found->second.second = std::max(end_ms, start_ms);
    if (found->second.second - found->second.first < kSustainMs) return std::nullopt;
    return found->second.first;
  }
  void cleared(const std::string& key) { heard.erase(key); }
};

// A stretch of time, in the clock of whoever made it.
struct SpareSpan {
  int64_t start = 0;
  int64_t end = 0;
};

inline bool in_spare_spans(const std::vector<SpareSpan>& spans, int64_t at) {
  for (const SpareSpan& span : spans) {
    if (at >= span.start && at < span.end) return true;
  }
  return false;
}

// The moments of [start_ms, end_ms] where the backup copy should stand in: something was missed there and nothing
// forbids the copy. `guard_ms` is kept clear before each forbidden stretch, because a sound is noticed a little
// after it starts. Same clock as the journal.
inline std::vector<SpareSpan> spare_spans(const std::vector<LeakInterval>& intervals, uint64_t start_ms, uint64_t end_ms,
                                          uint64_t guard_ms) {
  constexpr int64_t kLeakPadMs = 500, kJoinMs = 1000, kShortestMs = 100;
  std::vector<SpareSpan> wanted, forbidden;
  for (const LeakInterval& one : intervals) {
    const int64_t start = static_cast<int64_t>(one.start_ms);
    const int64_t end = static_cast<int64_t>(one.end_ms);
    if (one.kind == LeakKind::leak)
      wanted.push_back({start - kLeakPadMs, end + kLeakPadMs});
    else
      forbidden.push_back({start - static_cast<int64_t>(guard_ms), end + kLeakPadMs});
  }
  const auto by_start = [](const SpareSpan& a, const SpareSpan& b) { return a.start < b.start; };
  std::sort(wanted.begin(), wanted.end(), by_start);
  std::sort(forbidden.begin(), forbidden.end(), by_start);
  std::vector<SpareSpan> merged;
  for (const SpareSpan& one : wanted) {
    if (!merged.empty() && one.start <= merged.back().end + kJoinMs)
      merged.back().end = std::max(merged.back().end, one.end);
    else
      merged.push_back(one);
  }
  std::vector<SpareSpan> out;
  for (SpareSpan one : merged) {
    one.start = std::max(one.start, static_cast<int64_t>(start_ms));
    one.end = std::min(one.end, static_cast<int64_t>(end_ms));
    // Forbidden stretches are cut out after the joining, so exclusion always wins.
    for (const SpareSpan& no : forbidden) {
      if (no.end <= one.start || no.start >= one.end) continue;
      if (no.start - one.start >= kShortestMs) out.push_back({one.start, no.start});
      one.start = std::max(one.start, no.end);
    }
    if (one.end - one.start >= kShortestMs) out.push_back(one);
  }
  return out;
}

struct SpareDecision {
  std::vector<int> map;             // output audio track i reads source track map[i] (0-based); empty = write every track as is
  bool used = false;                // the spare replaces track 1
  std::vector<std::string> missed;  // sound heard that no track carries (leak names), when the spare was not used
  // Joins only, one per file of the run: that file feeds output track 1 from its own first track, not the spare.
  std::vector<char> keep_own;
  // Not empty when the copy stands in only here: track 1 is source track 1 outside these and `spare_track` inside.
  std::vector<SpareSpan> spans;
  int spare_track = -1;
};

// The backup copy is muted while a removed or muted program is heard, and for a short hold after it, so its sound
// is not written at all. `end_ms` is when a blocked sound was last heard.
struct SpareMute {
  static constexpr uint64_t kHoldMs = 1500;
  uint64_t until_ms = 0;
  void heard(uint64_t end_ms) { until_ms = std::max(until_ms, end_ms + kHoldMs); }
  bool muted(uint64_t now_ms) const { return now_ms < until_ms; }
};

// track_count: audio tracks in the source; spare_index: 0-based spare position or -1.
inline SpareDecision decide_spare(int track_count, int spare_index, bool leak, bool unavailable,
                                  const std::vector<std::string>& blocked,
                                  const std::vector<std::string>& leak_names) {
  SpareDecision decision;
  if (track_count < 2 || spare_index <= 0 || spare_index >= track_count) return decision;
  std::vector<int> base;
  base.reserve(static_cast<size_t>(track_count - 1));
  for (int track = 0; track < track_count; ++track) {
    if (track != spare_index) base.push_back(track);
  }
  if (leak && !unavailable && blocked.empty()) {
    decision.map.push_back(spare_index);
    for (size_t i = 1; i < base.size(); ++i) decision.map.push_back(base[i]);
    decision.used = true;
  } else {
    decision.map = std::move(base);
    if (leak) decision.missed = leak_names;
  }
  return decision;
}

// A replay save or a manual recording over [start_ms, end_ms]. With nothing forbidden in the range the copy
// replaces the whole of track 1 (decide_spare); otherwise it stands in only for the moments something was missed.
inline SpareDecision decide_spare_range(int track_count, int spare_index, const LeakJournal& journal, uint64_t start_ms,
                                        uint64_t end_ms, uint64_t guard_ms) {
  const bool leak = journal.leak_in(start_ms, end_ms);
  SpareDecision decision = decide_spare(track_count, spare_index, leak, journal.unavailable_in(start_ms, end_ms),
                                        journal.blocked_in(start_ms, end_ms), journal.leak_names_in(start_ms, end_ms));
  if (!leak || decision.used || decision.map.empty()) return decision;
  decision.spans = spare_spans(journal.intervals(), start_ms, end_ms, guard_ms);
  if (decision.spans.empty()) return decision;
  decision.used = true;
  decision.spare_track = spare_index;
  // Only what the copy could not fully stand in for is still reported.
  std::vector<std::string> lost;
  for (const LeakInterval& missed : journal.intervals()) {
    if (missed.kind != LeakKind::leak || missed.end_ms < start_ms || missed.start_ms > end_ms) continue;
    const uint64_t from = std::max(missed.start_ms, start_ms);
    const uint64_t to = std::min(missed.end_ms, end_ms);
    bool covered = false;
    for (const SpareSpan& span : decision.spans)
      covered = covered || (span.start <= static_cast<int64_t>(from) && span.end >= static_cast<int64_t>(to));
    if (!covered) lost.push_back(missed.name);
  }
  std::sort(lost.begin(), lost.end());
  lost.erase(std::unique(lost.begin(), lost.end()), lost.end());
  decision.missed = std::move(lost);
  return decision;
}

// "track;start-end,start-end", the form the replay ring is asked in. Stretches before zero are cut to it.
inline std::string format_spare_spans(int spare_track, const std::vector<SpareSpan>& spans) {
  std::string text = std::to_string(spare_track) + ";";
  for (size_t i = 0; i < spans.size(); ++i) {
    if (i) text += ',';
    text += std::to_string(std::max<int64_t>(0, spans[i].start)) + "-" + std::to_string(std::max<int64_t>(0, spans[i].end));
  }
  return text;
}

inline bool parse_spare_spans(const std::string& text, int& spare_track, std::vector<SpareSpan>& spans) {
  spans.clear();
  spare_track = -1;
  size_t at = 0;
  const auto number = [&](int64_t& value) {
    const size_t first = at;
    value = 0;
    while (at < text.size() && text[at] >= '0' && text[at] <= '9' && at - first < 18) value = value * 10 + (text[at++] - '0');
    return at > first;
  };
  int64_t track = 0;
  if (!number(track) || track > 32 || at >= text.size() || text[at++] != ';') return false;
  while (at < text.size()) {
    SpareSpan span;
    if (!number(span.start) || at >= text.size() || text[at++] != '-' || !number(span.end) ||
        (at < text.size() && text[at++] != ',')) {
      spans.clear();
      return false;
    }
    spans.push_back(span);
  }
  if (spans.empty()) return false;
  spare_track = static_cast<int>(track);
  return true;
}

// Source track s -> output index i with map[i] == s, or -1. Out-of-range entries are ignored and
// output indices stay compacted to 0..k-1 in map order.
inline std::vector<int> audio_track_remap(const std::vector<int>& map, size_t source_count) {
  std::vector<int> remap(source_count, -1);
  int output = 0;
  for (int source : map) {
    if (source < 0 || static_cast<size_t>(source) >= source_count) continue;
    remap[static_cast<size_t>(source)] = output++;
  }
  return remap;
}

// Comma-separated non-negative track indices; empty text is an empty map.
inline bool parse_audio_map(const std::string& text, std::vector<int>& map) {
  map.clear();
  if (text.empty()) return true;
  size_t start = 0;
  while (start <= text.size()) {
    const size_t comma = text.find(',', start);
    const size_t end = comma == std::string::npos ? text.size() : comma;
    if (end == start) {
      map.clear();
      return false;
    }
    long long value = 0;
    for (size_t i = start; i < end; ++i) {
      const char c = text[i];
      if (c < '0' || c > '9') {
        map.clear();
        return false;
      }
      value = value * 10 + (c - '0');
      if (value > std::numeric_limits<int>::max()) {
        map.clear();
        return false;
      }
    }
    map.push_back(static_cast<int>(value));
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return true;
}

}  // namespace bx
