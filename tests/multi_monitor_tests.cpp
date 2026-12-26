// The stitched all-displays layout and the replan rule for toggling it. Pure logic: no libobs, no GPU, no window.
#include <cstdio>
#include <vector>

#include "../src/engine/display_target.h"
#include "../src/engine/hdr_policy.h"
#include "../src/engine/multi_monitor_layout.h"

namespace {

int failures = 0;

void check(bool condition, const char* name) {
  std::printf("  %s %s\n", condition ? "ok  " : "FAIL", name);
  if (!condition) ++failures;
}

using buffrx::mm::MonitorRect;

MonitorRect mon(const char* id, int x, uint32_t w, uint32_t h) {
  MonitorRect m;
  m.id = id;
  m.x = x;
  m.width = w;
  m.height = h;
  return m;
}

}  // namespace

int main() {
  using namespace buffrx::mm;

  // Two equal screens sit side by side at their own size.
  {
    const Layout l = compute_layout({mon("A", 0, 1920, 1080), mon("B", 1920, 1920, 1080)});
    check(l.canvas_width == 3840 && l.canvas_height == 1080, "two 1080p screens make 3840x1080");
    check(l.tiles.size() == 2 && l.tiles[1].x == 1920, "the second tile starts where the first ends");
    check(!l.shrunk_to_fit, "a layout inside the limit is not shrunk");
  }
  // Left to right follows the desktop position, not the enumeration order.
  {
    const Layout l = compute_layout({mon("right", 1920, 1920, 1080), mon("left", 0, 1920, 1080)});
    check(l.tiles.size() == 2 && l.tiles[0].monitor == 1 && l.tiles[1].monitor == 0, "tiles follow desktop position");
  }
  // Displays without a known position keep the order they were given, left to right.
  {
    const Layout l = compute_layout({mon("first", 0, 1920, 1080), mon("second", 0, 1920, 1080), mon("third", 0, 1920, 1080)});
    check(l.tiles.size() == 3 && l.tiles[0].monitor == 0 && l.tiles[1].monitor == 1 && l.tiles[2].monitor == 2,
          "displays without a position stay in the order given");
  }
  // A smaller screen is scaled up to the tallest one's height.
  {
    const Layout l = compute_layout({mon("big", 0, 2560, 1440), mon("small", 2560, 1920, 1080)});
    check(l.canvas_height == 1440, "the tallest screen sets the height");
    check(l.tiles[1].width == 2560 && l.tiles[1].height == 1440, "a 1080p screen is scaled up to 2560x1440");
  }
  // Every dimension stays even for the encoder.
  {
    const Layout l = compute_layout({mon("a", 0, 1366, 768), mon("b", 1366, 1920, 1080)});
    bool even = l.canvas_width % 2 == 0 && l.canvas_height % 2 == 0;
    for (const Tile& t : l.tiles) even = even && t.width % 2 == 0 && t.height % 2 == 0;
    check(even, "canvas and tiles are even");
  }
  // Too wide for the encoder: shrunk, never over the limit.
  {
    const Layout l = compute_layout({mon("a", 0, 3840, 2160), mon("b", 3840, 3840, 2160), mon("c", 7680, 3840, 2160)});
    check(l.shrunk_to_fit && l.canvas_width <= 7680 && l.canvas_height <= 4320, "three 4K screens shrink to fit 7680x4320");
  }
  // A screen with no size is skipped; none at all gives an empty layout.
  {
    check(compute_layout({}).empty(), "no screens give an empty layout");
    const Layout l = compute_layout({mon("dead", 0, 0, 0), mon("ok", 0, 1920, 1080)});
    check(l.tiles.size() == 1, "a zero-size screen is skipped");
  }
  // A canvas of another shape gets the whole picture, centred.
  {
    const Layout l = compute_layout({mon("a", 0, 1920, 1080), mon("b", 1920, 1920, 1080)});
    const Layout fit = fit_to_canvas(l, 1920, 1080);  // 32:9 picture into a 16:9 canvas
    check(fit.tiles[0].width == 960 && fit.tiles[1].width == 960, "each screen is halved to fit a 1920 canvas");
    check(fit.tiles[0].y == 270 && fit.tiles[0].height == 540, "the picture is centred top and bottom");
    check(fit.tiles[0].x == 0 && fit.tiles[1].x == 960, "the picture fills the width");
    const Layout same = fit_to_canvas(l, 3840, 1080);
    check(same.tiles[1].x == 1920 && same.tiles[1].width == 1920, "a canvas of the same size changes nothing");
    const Layout big = fit_to_canvas(l, 7680, 2160);
    check(big.tiles[1].x == 3840 && big.tiles[1].width == 3840 && big.tiles[1].height == 2160, "a larger canvas scales up");
    check(fit_to_canvas(l, 0, 0).tiles.size() == 2, "an unknown canvas leaves the layout alone");
  }
  // One screen is one tile: the engine then uses the plain single-display source.
  {
    check(compute_layout({mon("only", 0, 2560, 1440)}).tiles.size() == 1, "one screen gives one tile");
    check(compute_layout({mon("a", 0, 1920, 1080), mon("b", 1920, 1920, 1080)}).tiles.size() == 2, "two screens give two tiles");
  }
  // A screen left of the primary has a negative desktop position and still goes first.
  {
    const Layout l = compute_layout({mon("primary", 0, 1920, 1080), mon("left", -1920, 1920, 1080)});
    check(l.tiles.size() == 2 && l.tiles[0].monitor == 1 && l.tiles[0].x == 0 && l.tiles[1].x == 1920,
          "a screen at a negative position is placed first");
  }
  // A portrait screen next to a landscape one: both reach the tallest height, every size even.
  {
    const Layout l = compute_layout({mon("land", 0, 1920, 1080), mon("port", 1920, 1080, 1920)});
    bool even = l.canvas_width % 2 == 0 && l.canvas_height % 2 == 0;
    for (const Tile& t : l.tiles) even = even && t.width % 2 == 0 && t.height == l.canvas_height;
    check(l.canvas_height == 1920 && even, "a portrait screen sets the height and every tile shares it");
    check(l.tiles[0].width == 3414, "the landscape screen keeps its shape at that height");
  }
  // Losing a screen from the list (one that could not be captured) lays out the rest.
  {
    std::vector<MonitorRect> desk = {mon("a", 0, 1920, 1080), mon("b", 1920, 1920, 1080), mon("c", 3840, 1920, 1080)};
    desk.erase(desk.begin() + 1);
    const Layout l = compute_layout(desk);
    check(l.tiles.size() == 2 && l.canvas_width == 3840, "the remaining screens are laid out without the failed one");
  }
  // The signature changes when a screen is added, removed, moved or changes size.
  {
    const std::vector<MonitorRect> two = {mon("A", 0, 1920, 1080), mon("B", 1920, 1920, 1080)};
    auto swapped = two;
    swapped[0].x = 1920;
    swapped[1].x = 0;
    auto resized = two;
    resized[1].height = 1440;
    check(layout_signature(two) == layout_signature(two), "the signature of the same desk is stable");
    check(layout_signature(two) != layout_signature({two[0]}), "the signature changes when a screen is removed");
    check(layout_signature(two) != layout_signature(swapped), "the signature changes when two screens swap places");
    check(layout_signature(two) != layout_signature(resized), "the signature changes when a screen changes size");
    check(layout_signature({}).empty(), "no screens have no signature");
  }
  // The size limit follows the encoder: hardware H.264 stops at 4096 on a side and at the 4096x2304 area; HEVC and AV1
  // reach 8K; x264 has no limit of its own.
  {
    const LayoutOptions h264 = options_for_codec("h264", "auto");
    const LayoutOptions nvenc = options_for_codec("h264", "nvenc");
    const LayoutOptions soft = options_for_codec("h264", "software");
    const LayoutOptions hevc = options_for_codec("hevc", "auto");
    const LayoutOptions av1 = options_for_codec("av1", "nvenc");
    check(h264.max_width == 4096 && h264.max_height == 4096 && h264.max_area == 4096ull * 2304ull, "hardware H.264 is held to 4096 and the level 5.2 area");
    check(nvenc.max_width == 4096 && options_for_codec("h264", "qsv").max_width == 4096, "every hardware H.264 vendor takes the same limit");
    check(soft.max_width == 7680 && soft.max_area == 0, "x264 keeps the 8K box");
    check(hevc.max_width == 7680 && av1.max_width == 7680, "HEVC and AV1 keep the 8K limit");
    check(options_for_codec("", "auto").max_width == 4096, "an unknown codec takes the safe limit");
    const std::vector<MonitorRect> desk = {mon("a", 0, 2560, 1440), mon("b", 2560, 2560, 1440)};
    const Layout wide = compute_layout(desk, h264);
    check(wide.shrunk_to_fit && wide.canvas_width <= 4096 && uint64_t(wide.canvas_width) * wide.canvas_height <= 4096ull * 2304ull,
          "two 1440p screens shrink for hardware H.264");
    check(!compute_layout(desk, hevc).shrunk_to_fit && compute_layout(desk, hevc).canvas_width == 5120, "the same desk is whole for HEVC");
    check(!compute_layout(desk, soft).shrunk_to_fit && compute_layout(desk, soft).canvas_width == 5120, "the same desk is whole for x264");
    const Layout fine = compute_layout({mon("a", 0, 1920, 1080), mon("b", 1920, 1920, 1080)}, h264);
    check(!fine.shrunk_to_fit && fine.canvas_width == 3840, "two 1080p screens fit hardware H.264 whole");
    // A pair of portrait screens is tall but inside the area: it is not shrunk for being 2560 high.
    const Layout portrait = compute_layout({mon("a", 0, 1440, 2560), mon("b", 1440, 1440, 2560)}, h264);
    check(!portrait.shrunk_to_fit && portrait.canvas_width == 2880 && portrait.canvas_height == 2560,
          "two portrait 1440x2560 screens stay whole inside the H.264 area");
    // The area rule alone: 4096x2400 is inside both sides but over the area.
    const Layout over = compute_layout({mon("a", 0, 4096, 2400)}, h264);
    check(over.shrunk_to_fit && uint64_t(over.canvas_width) * over.canvas_height <= 4096ull * 2304ull, "a picture over the area is shrunk");
  }
  // The HDR state of several screens captured together: HDR when any is HDR, SDR only when all are read and SDR.
  {
    using bx::HdrAutoScreen;
    using bx::hdr_screen_for_displays;
    const HdrAutoScreen H = HdrAutoScreen::hdr, S = HdrAutoScreen::sdr, U = HdrAutoScreen::unknown;
    check(hdr_screen_for_displays({H}) == H && hdr_screen_for_displays({S}) == S && hdr_screen_for_displays({U}) == U,
          "one screen reads as itself");
    check(hdr_screen_for_displays({S, H}) == H && hdr_screen_for_displays({H, S}) == H, "an HDR screen among SDR ones is HDR");
    check(hdr_screen_for_displays({S, S}) == S, "all SDR screens are SDR");
    check(hdr_screen_for_displays({S, U}) == U, "an unread screen keeps the answer unknown");
    check(hdr_screen_for_displays({U, H}) == H, "an unread screen does not hide an HDR one");
    check(hdr_screen_for_displays({}) == U, "no screens are unknown");
  }  // When the stitched capture is built again: another desk, or now and then while a screen was left out.
  {
    using bx::stitch_rebuild_due;
    const uint32_t retry = bx::kStitchRetryMs;
    check(!stitch_rebuild_due(false, "A", "B", true, 999999, 0, retry), "a single display is never rebuilt for the stitch");
    check(stitch_rebuild_due(true, "", "A;B;", false, 100, 0, retry), "one screen turning into two builds the stitch");
    check(stitch_rebuild_due(true, "A;B;", "A;B;C;", false, 100, 0, retry), "a screen added rebuilds");
    check(stitch_rebuild_due(true, "A;B;", "B;A;", false, 100, 0, retry), "a swap of places rebuilds");
    check(!stitch_rebuild_due(true, "A;B;", "A;B;", false, 999999, 0, retry), "the same desk is left alone");
    check(!stitch_rebuild_due(true, "A;B;", "A;B;", true, retry - 1, 0, retry), "a left-out screen is not retried at once");
    check(stitch_rebuild_due(true, "A;B;", "A;B;", true, retry, 0, retry), "a left-out screen is retried after the wait");
    check(stitch_rebuild_due(true, "A;B;", "A;B;", true, 5, 0xFFFFFF00u, retry) == false, "the wait survives the clock wrapping");
  }
  // Toggling the setting plans the canvas again only when the stitched size differs from the canvas.
  {
    using bx::display_all_toggle_needs_replan;
    check(display_all_toggle_needs_replan(true, true, 3840, 1080, 1920, 1080, false, false), "a wider picture re-plans the canvas");
    check(display_all_toggle_needs_replan(true, true, 1920, 1080, 3840, 1080, false, false),
          "turning all displays off re-plans the canvas to the one chosen display");
    check(!display_all_toggle_needs_replan(false, true, 3840, 1080, 1920, 1080, false, false), "no toggle, no re-plan");
    check(!display_all_toggle_needs_replan(true, false, 3840, 1080, 1920, 1080, false, false), "outside display mode, no re-plan");
    check(!display_all_toggle_needs_replan(true, true, 3840, 1080, 3840, 1080, false, false), "the same size, no re-plan");
    check(!display_all_toggle_needs_replan(true, true, 3840, 1080, 1920, 1080, true, true), "an output-shaped canvas is kept");
    check(!display_all_toggle_needs_replan(true, true, 1920, 1080, 3840, 1080, true, true),
          "turning all displays off keeps an output-shaped canvas and fits the chosen display inside it");
  }

  std::printf("%s (%d failure%s)\n", failures == 0 ? "ALL OK" : "FAILED", failures, failures == 1 ? "" : "s");
  return failures == 0 ? 0 : 1;
}
