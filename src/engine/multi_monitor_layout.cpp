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

Layout build(const std::vector<MonitorRect>& mons,
             const std::vector<size_t>& order, uint32_t H, uint32_t gap) {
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

}

Layout compute_layout(const std::vector<MonitorRect>& mons,
                      const LayoutOptions& opt) {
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
        tallest  = std::max(tallest, mons[i].height);
        shortest = std::min(shortest, mons[i].height);
    }

    uint32_t base = tallest;
    if (opt.height == HeightPolicy::Shortest) base = shortest;
    if (opt.height == HeightPolicy::Fixed && opt.fixed_height > 0)
        base = opt.fixed_height;

    uint32_t H = round_even(base);
    Layout L = build(mons, order, H, opt.gap);

    // shrink canvas if too big for encoder
    auto too_big = [&](const Layout& l) {
        return l.canvas_width > opt.max_width || l.canvas_height > opt.max_height;
    };
    if (too_big(L)) {
        double f = std::min(static_cast<double>(opt.max_width) / L.canvas_width,
                            static_cast<double>(opt.max_height) / L.canvas_height);
        H = floor_even(H * f);
        L = build(mons, order, H, opt.gap);
        while (too_big(L) && H > 2) {  // rounding
            H -= 2;
            L = build(mons, order, H, opt.gap);
        }
        L.shrunk_to_fit = true;
    }
    return L;
}

}