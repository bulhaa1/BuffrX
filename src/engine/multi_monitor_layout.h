#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace buffrx::mm {

struct MonitorRect {
  std::string id;  // the display's device name
  int enum_index = 0;
  int x = 0, y = 0;
  uint32_t width = 0, height = 0;  // native resolution
  bool primary = false;
};

enum class HeightPolicy {
  Tallest,   // scale up to the tallest monitor
  Shortest,  // scale down to the shortest monitor
  Fixed,
};

struct LayoutOptions {
  HeightPolicy height = HeightPolicy::Tallest;
  uint32_t fixed_height = 0;
  uint32_t max_width = 7680;  // safety cap for the encoder
  uint32_t max_height = 4320;
  uint64_t max_area = 0;  // pixels in the whole picture; 0 = no limit beyond the width and height
  uint32_t gap = 0;
};

struct Tile {
  size_t monitor;
  int x, y;
  uint32_t width, height;
  double scale;
};

struct Layout {
  uint32_t canvas_width = 0, canvas_height = 0;
  std::vector<Tile> tiles;     // left to right
  bool shrunk_to_fit = false;  // the layout had to shrink to stay inside the encoder limit
  bool empty() const { return tiles.empty(); }
};

// Monitors placed left to right by desktop position, all at one height.
Layout compute_layout(const std::vector<MonitorRect>& monitors, const LayoutOptions& options = {});

// The same layout drawn into a canvas of another size: scaled uniformly to fit inside it and centred, so the picture
// is whole whatever canvas the video was planned at (an output size the person chose, or a fallback canvas).
Layout fit_to_canvas(const Layout& layout, uint32_t canvas_width, uint32_t canvas_height);

// The size limit the chosen encoder accepts. Hardware H.264 stops at 4096 on a side and at the 4096x2304 area of level
// 5.2; HEVC and AV1 reach 8K; the software encoder (x264) has no limit of its own, so it keeps the 8K box. `encoder` is
// the config's vendor choice (auto, nvenc, amf, qsv, software). An unknown codec takes the H.264 limit.
LayoutOptions options_for_codec(const std::string& codec, const std::string& encoder);

// One line naming every monitor with its position and size: equal for the same desk, different when a screen is added,
// removed, moved or changes size. How the engine tells that a stitched capture was built for another desk.
std::string layout_signature(const std::vector<MonitorRect>& monitors);

}  // namespace buffrx::mm
