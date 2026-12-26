// What the panel and the page that plays its clip say to each other (web_clip.h on Windows).
#pragma once

namespace bx::ui {

// What the picture shows now: nothing, the page still starting, the clip playing, or the page could not play it.
enum class ClipPicture { off, loading, playing, failed };

struct PixelRect {
  int left = 0, top = 0, right = 0, bottom = 0;
};

}  // namespace bx::ui
