// The editor's motion blur: each pixel is smeared along its own motion since the frame before. No frames are mixed, so
// nothing leaves ghost copies. Motion is block matched on a picture 320 pixels wide, so every size blurs alike. What
// stays put over a moving picture (a HUD) is left sharp and kept out of the smear. The editor's preview
// (ui/src/lib/motion_blur_gl.ts) runs the same steps with the same numbers.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace bx {

// One component of a frame: a plane of its own, or every second sample of a shared one (NV12's U and V).
struct BlurPlane {
  const uint8_t* src = nullptr;
  uint8_t* dst = nullptr;
  int src_stride = 0, dst_stride = 0;  // bytes from row to row
  int width = 0, height = 0;           // samples
  int step = 1;                        // bytes from sample to sample
  int bytes = 1;                       // bytes of one sample, 1 or 2
  int shift = 0;                       // P010 keeps its ten bits at the top
  int bits = 8;
};

class MotionBlur {
 public:
  static constexpr int kWidth = 320;        // the picture motion is found on
  static constexpr int kBlock = 4;          // of that picture, one vector each
  static constexpr int kCoarseRange = 7;    // at half that size: 14 of it each way
  static constexpr int kTile = 8;           // pixels of the frame that share one smear
  static constexpr int kStill = 8;          // luma steps of 255 a still pixel may differ by
  static constexpr int kProof = 20;         // ... and by how much the motion must fail to explain it
  static constexpr int kRepeats = 3;        // repeated frames that keep the last motion

  // Forgets the frame before: after a seek or a cut there is nothing to compare with.
  void reset() { frames_ = 0; }

  // planes[0] is luma. Writes every plane's dst from its src; the two never share memory. `shutter` is the share of the
  // motion between two frames that is smeared: 0 copies, 1 is the whole of it.
  void apply(const BlurPlane* planes, int count, double shutter) {
    if (count <= 0) return;
    const BlurPlane& luma = planes[0];
    if (luma.width != width_ || luma.height != height_) {
      width_ = luma.width;
      height_ = luma.height;
      reset();
    }
    read_luma(luma, next_);
    shrink(next_, width_, height_, small_width(), small_height(), next_small_);
    if (frames_ == 0) {
      current_ = next_;
      current_small_ = next_small_;
      previous_.clear();
      vectors_.clear();
      repeats_ = 0;
      frames_ = 1;
    } else if (repeated()) {
      // A game slower than the capture repeats frames: the same motion holds, for a short while.
      if (++repeats_ > kRepeats) vectors_.clear();
    } else {
      previous_.swap(current_);
      previous_small_.swap(current_small_);
      current_ = next_;
      current_small_ = next_small_;
      repeats_ = 0;
      frames_ = 2;
      estimate();
    }
    const bool moving = !vectors_.empty() && !previous_.empty() && shutter > 0.0;
    if (moving) lay_tiles(shutter);
    if (moving) find_fixed();
    for (int i = 0; i < count; ++i) {
      if (moving) smear(planes[i]);
      else copy(planes[i]);
    }
  }

 private:
  struct Vector { float x = 0.0f, y = 0.0f; };

  int small_width() const { return std::min(kWidth, width_); }
  int small_height() const { return std::max(1, static_cast<int>(std::lround(double(height_) * small_width() / width_))); }

  template <class Work>
  static void rows(int count, Work&& work) {
    const int threads = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 1, 12);
    if (threads == 1 || count < threads * 2) {
      for (int y = 0; y < count; ++y) work(y);
      return;
    }
    std::vector<std::thread> pool;
    pool.reserve(threads);
    for (int k = 0; k < threads; ++k)
      pool.emplace_back([&work, k, threads, count] {
        for (int y = k * count / threads; y < (k + 1) * count / threads; ++y) work(y);
      });
    for (std::thread& thread : pool) thread.join();
  }

  static void read_luma(const BlurPlane& plane, std::vector<uint8_t>& out) {
    out.resize(static_cast<size_t>(plane.width) * plane.height);
    rows(plane.height, [&](int y) {
      const uint8_t* from = plane.src + static_cast<ptrdiff_t>(y) * plane.src_stride;
      uint8_t* to = out.data() + static_cast<size_t>(y) * plane.width;
      if (plane.bytes == 1 && plane.step == 1) {
        std::memcpy(to, from, plane.width);
        return;
      }
      for (int x = 0; x < plane.width; ++x) {
        if (plane.bytes == 1) to[x] = from[x * plane.step];
        else {
          uint16_t sample;
          std::memcpy(&sample, from + x * plane.step, 2);
          to[x] = static_cast<uint8_t>(std::min(255, (sample >> plane.shift) >> (plane.bits - 8)));
        }
      }
    });
  }

  static void shrink(const std::vector<uint8_t>& from, int w, int h, int sw, int sh, std::vector<uint8_t>& out) {
    out.resize(static_cast<size_t>(sw) * sh);
    rows(sh, [&](int y) {
      const int top = y * h / sh, bottom = std::max(top + 1, (y + 1) * h / sh);
      for (int x = 0; x < sw; ++x) {
        const int left = x * w / sw, right = std::max(left + 1, (x + 1) * w / sw);
        const int skip = right - left >= 4 ? 2 : 1;
        int sum = 0, count = 0;
        for (int j = top; j < bottom; j += skip)
          for (int i = left; i < right; i += skip, ++count) sum += from[static_cast<size_t>(j) * w + i];
        out[static_cast<size_t>(y) * sw + x] = static_cast<uint8_t>((sum + count / 2) / count);
      }
    });
  }

  // The same picture again, but for the noise of compression: nearly no pixel has moved.
  bool repeated() const {
    int changed = 0;
    for (size_t i = 0; i < next_small_.size(); ++i) changed += std::abs(next_small_[i] - current_small_[i]) > 6;
    return changed <= static_cast<int>(next_small_.size() / 4000);
  }

  // The mean difference of an 8x8 window of `now` against `before` moved by (dx, dy).
  static float window(const std::vector<uint8_t>& now, const std::vector<uint8_t>& before, int w, int h, int left,
                      int top, int dx, int dy) {
    int sum = 0;
    if (left >= 0 && top >= 0 && left + 8 <= w && top + 8 <= h && left - dx >= 0 && top - dy >= 0 &&
        left - dx + 8 <= w && top - dy + 8 <= h) {
      for (int j = 0; j < 8; ++j) {
        const uint8_t* a = &now[static_cast<size_t>(top + j) * w + left];
        const uint8_t* b = &before[static_cast<size_t>(top + j - dy) * w + left - dx];
        for (int i = 0; i < 8; ++i) sum += std::abs(a[i] - b[i]);
      }
    } else {
      for (int j = 0; j < 8; ++j)
        for (int i = 0; i < 8; ++i) {
          const int x = std::clamp(left + i, 0, w - 1), y = std::clamp(top + j, 0, h - 1);
          const int px = std::clamp(left + i - dx, 0, w - 1), py = std::clamp(top + j - dy, 0, h - 1);
          sum += std::abs(now[static_cast<size_t>(y) * w + x] - before[static_cast<size_t>(py) * w + px]);
        }
    }
    return sum / 64.0f;
  }

  // One vector per block, in pixels of the frame: what is at x now was at x - v before.
  void estimate() {
    const int sw = small_width(), sh = small_height();
    const int hw = std::max(1, sw / 2), hh = std::max(1, sh / 2);
    std::vector<uint8_t> half_now, half_before;
    shrink(current_small_, sw, sh, hw, hh, half_now);
    shrink(previous_small_, sw, sh, hw, hh, half_before);
    blocks_wide_ = std::max(1, sw / kBlock);
    blocks_high_ = std::max(1, sh / kBlock);
    std::vector<Vector> found(static_cast<size_t>(blocks_wide_) * blocks_high_);
    const float scale_x = float(width_) / sw, scale_y = float(height_) / sh;
    // Per block: 1 changed and unexplained, 2 changed and matched. After a cut nearly all are unexplained.
    std::vector<uint8_t> fate(found.size(), 0);
    rows(blocks_high_, [&](int by) {
      for (int bx = 0; bx < blocks_wide_; ++bx) {
        int cx = 0, cy = 0;
        float best = 1e9f;
        for (int dy = -kCoarseRange; dy <= kCoarseRange; ++dy)
          for (int dx = -kCoarseRange; dx <= kCoarseRange; ++dx) {
            const float cost = window(half_now, half_before, hw, hh, bx * 2 - 3, by * 2 - 3, dx, dy) +
                               0.1f * (std::abs(dx) + std::abs(dy));
            if (cost < best) best = cost, cx = dx, cy = dy;
          }
        const int left = bx * kBlock - 2, top = by * kBlock - 2;
        const auto at = [&](int dx, int dy) { return window(current_small_, previous_small_, sw, sh, left, top, dx, dy); };
        const float still = at(0, 0);
        int mx = 0, my = 0;
        float match = still;
        best = still;
        for (int dy = cy * 2 - 2; dy <= cy * 2 + 2; ++dy)
          for (int dx = cx * 2 - 2; dx <= cx * 2 + 2; ++dx) {
            const float difference = at(dx, dy), cost = difference + 0.05f * (std::abs(dx) + std::abs(dy));
            if (cost < best) best = cost, match = difference, mx = dx, my = dy;
          }
        // A poor match, or one barely better than standing still, is left sharp: no blur beats a wrong one.
        if (still > 8.0f) fate[static_cast<size_t>(by) * blocks_wide_ + bx] = 1;
        if (match > 18.0f || match > still * 0.7f) continue;
        if (still > 8.0f) fate[static_cast<size_t>(by) * blocks_wide_ + bx] = 2;
        const auto part = [](float a, float b, float c) {
          const float bend = a - 2 * b + c;
          return bend > 0 ? std::clamp(0.5f * (a - c) / bend, -0.5f, 0.5f) : 0.0f;
        };
        found[static_cast<size_t>(by) * blocks_wide_ + bx] = {
            (mx + part(at(mx - 1, my), match, at(mx + 1, my))) * scale_x,
            (my + part(at(mx, my - 1), match, at(mx, my + 1))) * scale_y};
      }
    });
    const auto lost = std::count(fate.begin(), fate.end(), uint8_t{1});
    const auto matched = std::count(fate.begin(), fate.end(), uint8_t{2});
    if (matched * 4 < lost + matched) found.assign(found.size(), Vector{});
    // The middle of each block and its eight neighbours, so one wrong vector does not tear the picture.
    vectors_ = found;
    for (int y = 0; y < blocks_high_; ++y)
      for (int x = 0; x < blocks_wide_; ++x) {
        float xs[9], ys[9];
        int n = 0;
        for (int j = -1; j <= 1; ++j)
          for (int i = -1; i <= 1; ++i, ++n) {
            const Vector& v = found[static_cast<size_t>(std::clamp(y + j, 0, blocks_high_ - 1)) * blocks_wide_ +
                                    std::clamp(x + i, 0, blocks_wide_ - 1)];
            xs[n] = v.x, ys[n] = v.y;
          }
        std::nth_element(xs, xs + 4, xs + 9);
        std::nth_element(ys, ys + 4, ys + 9);
        vectors_[static_cast<size_t>(y) * blocks_wide_ + x] = {xs[4], ys[4]};
      }
  }

  // The smear of each tile of the frame, between the block vectors around it.
  void lay_tiles(double shutter) {
    tiles_wide_ = (width_ + kTile - 1) / kTile;
    tiles_high_ = (height_ + kTile - 1) / kTile;
    tiles_.resize(static_cast<size_t>(tiles_wide_) * tiles_high_);
    motion_.resize(tiles_.size());
    const float block_x = float(width_) * kBlock / small_width(), block_y = float(height_) * kBlock / small_height();
    const float longest = 96.0f * width_ / 2560.0f;
    for (int ty = 0; ty < tiles_high_; ++ty)
      for (int tx = 0; tx < tiles_wide_; ++tx) {
        const float gx = std::clamp((tx * kTile + kTile * 0.5f) / block_x - 0.5f, 0.0f, float(blocks_wide_ - 1));
        const float gy = std::clamp((ty * kTile + kTile * 0.5f) / block_y - 0.5f, 0.0f, float(blocks_high_ - 1));
        const int ix = int(gx), iy = int(gy);
        const int jx = std::min(ix + 1, blocks_wide_ - 1), jy = std::min(iy + 1, blocks_high_ - 1);
        const float fx = gx - ix, fy = gy - iy;
        const auto v = [&](int x, int y) { return vectors_[static_cast<size_t>(y) * blocks_wide_ + x]; };
        Vector motion{(v(ix, iy).x * (1 - fx) + v(jx, iy).x * fx) * (1 - fy) + (v(ix, jy).x * (1 - fx) + v(jx, jy).x * fx) * fy,
                      (v(ix, iy).y * (1 - fx) + v(jx, iy).y * fx) * (1 - fy) + (v(ix, jy).y * (1 - fx) + v(jx, jy).y * fx) * fy};
        motion_[static_cast<size_t>(ty) * tiles_wide_ + tx] = motion;
        Vector along{motion.x * float(shutter), motion.y * float(shutter)};
        const float length = std::hypot(along.x, along.y);
        if (length > longest) along.x *= longest / length, along.y *= longest / length;
        tiles_[static_cast<size_t>(ty) * tiles_wide_ + tx] = along;
      }
  }

  // Marks the pixels that stay while the picture around them moves. A still pixel counts as fixed only in or beside a
  // tile where the motion clearly fails to explain some of them: a flat wall that moves stays still too.
  void find_fixed() {
    const size_t size = static_cast<size_t>(width_) * height_;
    same_.resize(size);
    fixed_.resize(size);
    rows(height_, [&](int y) {
      const uint8_t* now = &current_[static_cast<size_t>(y) * width_];
      const uint8_t* before = &previous_[static_cast<size_t>(y) * width_];
      uint8_t* to = &same_[static_cast<size_t>(y) * width_];
      for (int x = 0; x < width_; ++x) to[x] = static_cast<uint8_t>(std::abs(now[x] - before[x]) <= kStill);
    });
    // One pixel alone can match by chance in a moving texture, so a pair of near neighbours must match too: above and
    // below, or left and right. Either pair is enough, so a thin line of a crosshair still counts.
    rows(height_, [&](int y) {
      const uint8_t* at = &same_[static_cast<size_t>(y) * width_];
      const uint8_t* up = &same_[static_cast<size_t>(std::max(0, y - 2)) * width_];
      const uint8_t* down = &same_[static_cast<size_t>(std::min(height_ - 1, y + 2)) * width_];
      uint8_t* to = &fixed_[static_cast<size_t>(y) * width_];
      for (int x = 0; x < width_; ++x) to[x] = at[x] & up[x] & down[x];
      for (int x = 2; x + 2 < width_; ++x) to[x] |= at[x] & at[x - 2] & at[x + 2];
    });
    std::vector<uint8_t> proven(tiles_.size(), 0);
    rows(tiles_high_, [&](int ty) {
      for (int tx = 0; tx < tiles_wide_; ++tx) {
        const size_t tile = static_cast<size_t>(ty) * tiles_wide_ + tx;
        const int vx = static_cast<int>(std::lround(motion_[tile].x)), vy = static_cast<int>(std::lround(motion_[tile].y));
        if (!vx && !vy) continue;
        int proof = 0;
        for (int y = ty * kTile; y < std::min(height_, (ty + 1) * kTile); ++y) {
          const size_t row = static_cast<size_t>(y) * width_;
          const size_t back = static_cast<size_t>(std::clamp(y - vy, 0, height_ - 1)) * width_;
          for (int x = tx * kTile; x < std::min(width_, (tx + 1) * kTile); ++x)
            if (fixed_[row + x] && std::abs(current_[row + x] - previous_[back + std::clamp(x - vx, 0, width_ - 1)]) > kProof)
              ++proof;
        }
        proven[tile] = proof >= 8;
      }
    });
    holds_.assign(tiles_.size(), 0);
    rows(tiles_high_, [&](int ty) {
      for (int tx = 0; tx < tiles_wide_; ++tx) {
        bool keep = false;
        for (int j = std::max(0, ty - 1); j <= std::min(tiles_high_ - 1, ty + 1) && !keep; ++j)
          for (int i = std::max(0, tx - 1); i <= std::min(tiles_wide_ - 1, tx + 1) && !keep; ++i)
            keep = proven[static_cast<size_t>(j) * tiles_wide_ + i];
        const int right = std::min(width_, (tx + 1) * kTile);
        uint8_t any = 0;
        for (int y = ty * kTile; y < std::min(height_, (ty + 1) * kTile); ++y) {
          uint8_t* row = &fixed_[static_cast<size_t>(y) * width_];
          for (int x = tx * kTile; x < right; ++x) {
            if (!keep) row[x] = 0;
            any |= row[x];
          }
        }
        holds_[static_cast<size_t>(ty) * tiles_wide_ + tx] = any;
      }
    });
  }

  // Whether any fixed pixel lies within a smear's reach of a tile.
  bool fixed_near(int tx, int ty, float length) const {
    const int reach = static_cast<int>(length / 2) / kTile + 1;
    for (int j = std::max(0, ty - reach); j <= std::min(tiles_high_ - 1, ty + reach); ++j)
      for (int i = std::max(0, tx - reach); i <= std::min(tiles_wide_ - 1, tx + reach); ++i)
        if (holds_[static_cast<size_t>(j) * tiles_wide_ + i]) return true;
    return false;
  }

  static void copy(const BlurPlane& p) {
    rows(p.height, [&](int y) {
      const uint8_t* from = p.src + static_cast<ptrdiff_t>(y) * p.src_stride;
      uint8_t* to = p.dst + static_cast<ptrdiff_t>(y) * p.dst_stride;
      if (p.step == p.bytes) std::memcpy(to, from, static_cast<size_t>(p.width) * p.bytes);
      else for (int x = 0; x < p.width; ++x) std::memcpy(to + x * p.step, from + x * p.step, p.bytes);
    });
  }

  void smear(const BlurPlane& p) const {
    if (p.bytes == 1) smear_as<uint8_t>(p);
    else smear_as<uint16_t>(p);
  }

  template <class Sample>
  void smear_as(const BlurPlane& p) const {
    // A chroma plane is half the size one or both ways: its tiles cover the same part of the picture.
    const int down_x = p.width * 2 <= width_ + 1 ? 2 : 1, down_y = p.height * 2 <= height_ + 1 ? 2 : 1;
    const int tile_w = kTile / down_x, tile_h = kTile / down_y;
    const int step = p.step / static_cast<int>(sizeof(Sample));
    const auto row_of = [&p](int y) { return reinterpret_cast<const Sample*>(p.src + static_cast<ptrdiff_t>(y) * p.src_stride); };
    rows((p.height + tile_h - 1) / tile_h, [&](int row) {
      const int ty = std::min(tiles_high_ - 1, row);
      const int top = row * tile_h, bottom = std::min(p.height, top + tile_h);
      for (int left = 0, tx = 0; left < p.width; left += tile_w, ++tx) {
        const int column = std::min(tx, tiles_wide_ - 1);
        const Vector along = tiles_[static_cast<size_t>(ty) * tiles_wide_ + column];
        const int right = std::min(p.width, left + tile_w);
        const float length = std::hypot(along.x, along.y);
        if (length < 1.5f) {
          for (int y = top; y < bottom; ++y) {
            const Sample* from = row_of(y);
            Sample* to = reinterpret_cast<Sample*>(p.dst + static_cast<ptrdiff_t>(y) * p.dst_stride);
            for (int x = left; x < right; ++x) to[x * step] = from[x * step];
          }
          continue;
        }
        const int shift = length < 6.0f ? 2 : length < 14.0f ? 3 : 4, taps = 1 << shift;
        int ox[16], oy[16], least_x = 0, most_x = 0, least_y = 0, most_y = 0;
        for (int k = 0; k < taps; ++k) {
          const float t = (k + 0.5f) / taps - 0.5f;
          ox[k] = static_cast<int>(std::lround(along.x * t / down_x));
          oy[k] = static_cast<int>(std::lround(along.y * t / down_y));
          least_x = std::min(least_x, ox[k]), most_x = std::max(most_x, ox[k]);
          least_y = std::min(least_y, oy[k]), most_y = std::max(most_y, oy[k]);
        }
        const bool held = fixed_near(column, ty, length);
        const bool inside = left + least_x >= 0 && left + tile_w + most_x <= p.width && top + least_y >= 0 &&
                            bottom - 1 + most_y < p.height && right - left == tile_w;
        for (int y = top; y < bottom; ++y) {
          Sample* to = reinterpret_cast<Sample*>(p.dst + static_cast<ptrdiff_t>(y) * p.dst_stride);
          if (!held && inside) {
            // The common case: whole rows of the tile added at once.
            uint32_t sum[kTile] = {};
            for (int k = 0; k < taps; ++k) {
              const Sample* from = row_of(y + oy[k]) + static_cast<ptrdiff_t>(left + ox[k]) * step;
              for (int i = 0; i < tile_w; ++i) sum[i] += from[i * step] >> p.shift;
            }
            for (int i = 0; i < tile_w; ++i)
              to[(left + i) * step] = static_cast<Sample>(((sum[i] + taps / 2) >> shift) << p.shift);
            continue;
          }
          const uint8_t* fixed_row = &fixed_[static_cast<size_t>(std::min(height_ - 1, y * down_y)) * width_];
          for (int x = left; x < right; ++x) {
            Sample value = row_of(y)[x * step];
            if (!fixed_row[std::min(width_ - 1, x * down_x)]) {
              uint32_t sum = 0, count = 0;
              for (int k = 0; k < taps; ++k) {
                const int sx = std::clamp(x + ox[k], 0, p.width - 1), sy = std::clamp(y + oy[k], 0, p.height - 1);
                if (fixed_[static_cast<size_t>(std::min(height_ - 1, sy * down_y)) * width_ + std::min(width_ - 1, sx * down_x)])
                  continue;
                sum += row_of(sy)[sx * step] >> p.shift;
                ++count;
              }
              if (count) value = static_cast<Sample>(((sum + count / 2) / count) << p.shift);
            }
            to[x * step] = value;
          }
        }
      }
    });
  }

  int width_ = 0, height_ = 0, frames_ = 0, repeats_ = 0;
  int blocks_wide_ = 0, blocks_high_ = 0, tiles_wide_ = 0, tiles_high_ = 0;
  std::vector<uint8_t> next_, current_, previous_, next_small_, current_small_, previous_small_, same_, fixed_, holds_;
  std::vector<Vector> vectors_, tiles_, motion_;
};

}  // namespace bx
