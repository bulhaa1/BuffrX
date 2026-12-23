// Lane B: the "any connected display supports HDR" pure rule (src/engine/hdr_display_support.h).
// Include after check(); call test_hdr_display_support() from main().
#pragma once

#include "../src/engine/hdr_display_support.h"

#include <vector>

inline void test_hdr_display_support() {
  using namespace bx;
  check(!hdr_display_supported_from(std::vector<bool>{}, true), "display support: no active displays known means none support HDR");
  check(hdr_display_supported_from(std::vector<bool>{false, true, false}, true), "display support: one supporting display means supported");
  check(!hdr_display_supported_from(std::vector<bool>{false, false}, true), "display support: no supporting display means unsupported");
  check(hdr_display_supported_from(std::vector<bool>{}, false), "display support: unknown query is treated as supported");
  check(hdr_display_supported_from(std::vector<bool>{false, false}, false), "display support: unknown query stays supported");
}
