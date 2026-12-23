#include "multi_monitor_layout.h"

#include <algorithm>
#include <cmath>

namespace buffrx::mm {
namespace {

uint32_t round_even(double v) {
  auto n = static_cast<uint32_t>(std::llround(v / 2.0)) * 2u;
  return n < 2u ? 2u : n;
}

uint32_t floor_even(double v) {
  auto n = static_cast<uint32_t>(std::floor(v / 2.0)) * 2u;
  return n < 2u ? 2u : n;
}

Layout build(const std::vector<MonitorRect>& mons, const std::vector<size_t>& order, uint32_t H, uint32_t gap) {
  Layout L;
  L.canvas_height = H;
  uint32_t x = 0;
  for (size_t i = 0; i < order.size(); ++i) {
    const MonitorRect& m = mons[order[i]];
    const double s = static_cast<double>(H) / m.height;
    const uint32_t w = round_even(m.width * s);
    L.tiles.push_back({order[i], static_cast<int>(x), 0, w, H, s});
    x += w + (i + 1 < order.size() ? gap : 0);
  }
  L.canvas_width = x;
  return L;
}

}  // namespace

Layout compute_layout(const std::vector<MonitorRect>& mons, const LayoutOptions& opt) {
  std::vector<size_t> order;
  for (size_t i = 0; i < mons.size(); ++i)
    if (mons[i].width > 0 && mons[i].height > 0) order.push_back(i);
  if (order.empty()) return {};

  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    if (mons[a].x != mons[b].x) return mons[a].x < mons[b].x;
    return mons[a].y < mons[b].y;
  });

  uint32_t tallest = 0, shortest = UINT32_MAX;
  for (size_t i : order) {
    tallest = std::max(tallest, mons[i].height);
    shortest = std::min(shortest, mons[i].height);
  }

  uint32_t base = tallest;
  if (opt.height == HeightPolicy::Shortest) base = shortest;
  if (opt.height == HeightPolicy::Fixed && opt.fixed_height > 0) base = opt.fixed_height;

  uint32_t H = round_even(base);
  Layout L = build(mons, order, H, opt.gap);

  // Shrink the canvas if it is too big for the encoder.
  auto too_big = [&](const Layout& l) {
    return l.canvas_width > opt.max_width || l.canvas_height > opt.max_height ||
           (opt.max_area > 0 && static_cast<uint64_t>(l.canvas_width) * l.canvas_height > opt.max_area);
  };
  if (too_big(L)) {
    double f = std::min(static_cast<double>(opt.max_width) / L.canvas_width,
                        static_cast<double>(opt.max_height) / L.canvas_height);
    if (opt.max_area > 0) {
      f = std::min(f, std::sqrt(static_cast<double>(opt.max_area) /
                                (static_cast<double>(L.canvas_width) * L.canvas_height)));
    }
    H = floor_even(H * f);
    L = build(mons, order, H, opt.gap);
    while (too_big(L) && H > 2) {  // rounding can leave it a pixel over
      H -= 2;
      L = build(mons, order, H, opt.gap);
    }
    L.shrunk_to_fit = true;
  }
  return L;
}

Layout fit_to_canvas(const Layout& layout, uint32_t canvas_width, uint32_t canvas_height) {
  if (layout.empty() || canvas_width == 0 || canvas_height == 0 || layout.canvas_width == 0 || layout.canvas_height == 0)
    return layout;
  const double s = std::min(static_cast<double>(canvas_width) / layout.canvas_width,
                            static_cast<double>(canvas_height) / layout.canvas_height);
  const double used_w = layout.canvas_width * s;
  const double used_h = layout.canvas_height * s;
  const double left = (canvas_width - used_w) / 2.0;
  const double top = (canvas_height - used_h) / 2.0;
  Layout out = layout;
  out.canvas_width = canvas_width;
  out.canvas_height = canvas_height;
  for (Tile& t : out.tiles) {
    t.x = static_cast<int>(std::llround(left + t.x * s));
    t.y = static_cast<int>(std::llround(top + t.y * s));
    t.width = static_cast<uint32_t>(std::llround(t.width * s));
    t.height = static_cast<uint32_t>(std::llround(t.height * s));
    t.scale *= s;
  }
  return out;
}

LayoutOptions options_for_codec(const std::string& codec, const std::string& encoder) {
  LayoutOptions options;
  if (codec == "hevc" || codec == "av1") return options;  // 7680x4320 is the default
  if (codec == "h264" && encoder == "software") return options;  // x264 has no frame size limit of its own
  options.max_width = 4096;
  options.max_height = 4096;
  options.max_area = 4096ull * 2304ull;
  return options;
}

std::string layout_signature(const std::vector<MonitorRect>& monitors) {
  std::string out;
  for (const MonitorRect& m : monitors) {
    out += m.id + "@" + std::to_string(m.x) + "," + std::to_string(m.y) + ":" + std::to_string(m.width) + "x" +
           std::to_string(m.height) + ";";
  }
  return out;
}

}  // namespace buffrx::mm
