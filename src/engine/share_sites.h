// The sites the share sheet can hand a clip to. BuffrX signs in to none of them and uploads nothing: it opens the site's
// own upload page in the browser and shows the file, ready to drag in. The addresses are fixed here, never a caller's.
#pragma once

#include <string>

#include "../shared/system_words.h"

namespace bx {

struct ShareSite {
  const char* id;
  const char* name;
  const char* url;
  bool original;  // takes AV1, HEVC, HDR and MKV as they are; the others get an H.264 MP4 (share_site_ready)
  bool images;    // takes a screenshot too
  const char* hint;  // what to do on the page that opens: a file dropped on a page that does not expect one just plays
};

// Facebook and Instagram have no upload address that is known to stay, so theirs is the home page.
inline constexpr ShareSite kShareSites[] = {
    {"youtube", "YouTube", "https://www.youtube.com/upload", true, false, N_("Drag the selected file into the page")},
    {"tiktok", "TikTok", "https://www.tiktok.com/upload", false, false, N_("Drag the selected file into the page")},
    {"instagram", "Instagram", "https://www.instagram.com/", false, true, N_("Press Create, then drag the selected file in")},
    {"x", "X", "https://x.com/compose/post", false, true, N_("Drag the selected file into the post")},
    {"facebook", "Facebook", "https://www.facebook.com/", false, true, N_("Press Photo/video, then drag the selected file in")},
    {"reddit", "Reddit", "https://www.reddit.com/submit?type=IMAGE", false, true, N_("Drag the selected file into the post")},
};

inline const ShareSite* share_site(const std::string& id) {
  for (const ShareSite& site : kShareSites) {
    if (id == site.id) return &site;
  }
  return nullptr;
}

}  // namespace bx
