// Several sound streams of one program as one: a browser plays each tab, and a game its music and its voices, on streams of their
// own, and what BuffrX records is all of them at the time each was heard. Pure, so the arithmetic is tested.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <vector>

namespace bx {

class StreamMixer {
 public:
  StreamMixer(uint32_t rate, uint32_t channels) : rate_(rate), channels_(channels) {}

  // `first_ns` is when the first of these frames was heard. A stream's own frames follow each other: a time within 30 ms of where the
  // last piece ended is jitter of the clock and not a gap.
  void feed(uint32_t stream, const float* samples, size_t frames, uint64_t first_ns) {
    if (frames == 0) return;
    int64_t at = frame_of(first_ns);
    const auto known = next_.find(stream);
    if (known != next_.end() && std::abs(at - known->second) <= static_cast<int64_t>(rate_) * 30 / 1000) at = known->second;
    next_[stream] = at + static_cast<int64_t>(frames);
    if (at < taken_) {  // too late for that part: it was given out already
      const auto late = static_cast<size_t>(std::min<int64_t>(taken_ - at, static_cast<int64_t>(frames)));
      samples += late * channels_;
      frames -= late;
      at += static_cast<int64_t>(late);
      if (frames == 0) return;
    }
    if (heard_.empty()) begin_ = at;
    if (at < begin_) {
      const auto before = static_cast<size_t>(begin_ - at);
      heard_.insert(heard_.begin(), before, 0);
      sum_.insert(sum_.begin(), before * channels_, 0.0f);
      begin_ = at;
    }
    const auto offset = static_cast<size_t>(at - begin_);
    if (heard_.size() < offset + frames) {
      heard_.resize(offset + frames, 0);
      sum_.resize((offset + frames) * channels_, 0.0f);
    }
    for (size_t i = 0; i < frames * channels_; ++i) sum_[offset * channels_ + i] += samples[i];
    std::fill_n(heard_.begin() + static_cast<std::ptrdiff_t>(offset), frames, static_cast<uint8_t>(1));
  }

  void forget(uint32_t stream) { next_.erase(stream); }

  // The next unbroken piece from before `until_ns`, with the time of its first frame. False when there is none. A time in which no
  // stream played is left out, not filled with silence.
  bool take(uint64_t until_ns, std::vector<float>& samples, uint64_t& first_ns) {
    const int64_t until = frame_of(until_ns);
    const auto ready = static_cast<size_t>(std::clamp<int64_t>(until - begin_, 0, static_cast<int64_t>(heard_.size())));
    size_t from = 0;
    while (from < ready && !heard_[from]) ++from;
    size_t to = from;
    while (to < ready && heard_[to]) ++to;
    if (to > from) {
      samples.assign(sum_.begin() + static_cast<std::ptrdiff_t>(from * channels_), sum_.begin() + static_cast<std::ptrdiff_t>(to * channels_));
      first_ns = time_of(begin_ + static_cast<int64_t>(from));
      taken_ = begin_ + static_cast<int64_t>(to);
    }
    heard_.erase(heard_.begin(), heard_.begin() + static_cast<std::ptrdiff_t>(to));
    sum_.erase(sum_.begin(), sum_.begin() + static_cast<std::ptrdiff_t>(to * channels_));
    begin_ += static_cast<int64_t>(to);
    return to > from;
  }

 private:
  int64_t frame_of(uint64_t ns) const {
    return static_cast<int64_t>(ns / 1000000000 * rate_ + (ns % 1000000000 * rate_ + 500000000) / 1000000000);
  }
  uint64_t time_of(int64_t frame) const {
    const auto at = static_cast<uint64_t>(frame);
    return at / rate_ * 1000000000 + at % rate_ * 1000000000 / rate_;
  }

  uint32_t rate_, channels_;
  std::map<uint32_t, int64_t> next_;  // where each stream's next frame belongs
  std::vector<float> sum_;
  std::vector<uint8_t> heard_;  // one for each frame of sum_: some stream played then
  int64_t begin_ = 0;           // the frame sum_ starts at
  int64_t taken_ = 0;           // the end of what was given out
};

}  // namespace bx
