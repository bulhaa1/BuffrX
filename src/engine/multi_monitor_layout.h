#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace buffrx::mm {

struct MonitorRect {
    std::string id; // "monitor_id"
    int         enum_index = 0; 
    int         x = 0, y = 0;
    uint32_t    width = 0, height = 0;  //native res
    bool        primary = false;
};

enum class HeightPolicy {
    Tallest, // scale up to tallest monitor
    Shortest, // scale down to smallest monitor
    Fixed,
};

struct LayoutOptions {
    HeightPolicy height = HeightPolicy::Tallest;
    uint32_t fixed_height = 0;
    uint32_t max_width  = 7680; // safety cap for encoder
    uint32_t max_height = 4320;
    uint32_t gap = 0;
};

struct Tile {
    size_t   monitor;
    int      x, y;
    uint32_t width, height;
    double   scale;
};

struct Layout {
    uint32_t canvas_width = 0, canvas_height = 0;
    std::vector<Tile> tiles; // left-to-right
    bool shrunk_to_fit = false; // did we have to shrink down something to fit for encoder
    bool empty() const { return tiles.empty(); }
};

// monitors positioned left-to-right by desktop pos
// all monitors get same height
Layout compute_layout(const std::vector<MonitorRect>& monitors,
                      const LayoutOptions& options = {});

}
