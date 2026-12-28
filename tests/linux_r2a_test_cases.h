// The pure rules behind round 2A: the kernel controller map for Switch, Sony and Xbox pads, and numeric DRM card order.
// Included by engine_tests.cpp after check(), like the other *_cases.h headers; call test_linux_r2a() from main().
#pragma once

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "../src/platform/linux/pad_events.h"
#include "../src/platform/linux/platform_math.h"

inline void test_linux_r2a() {
  using namespace bx;
  std::printf("linux round 2a controls and DRM order\n");

  const auto mapped = [](uint16_t vendor, uint16_t code) {
    PadEvents pad(vendor);
    pad.button(code, true);
    return pad.reading().buttons;
  };

  check(mapped(0x057e, 0x131) == 0x1000 && mapped(0x057e, 0x130) == 0x2000 &&
            mapped(0x057e, 0x133) == 0x4000 && mapped(0x057e, 0x134) == 0x8000,
        "Nintendo Switch BTN_EAST/SOUTH/NORTH/WEST map to A/B/X/Y");
  check(mapped(0x045e, 0x130) == 0x1000 && mapped(0x045e, 0x131) == 0x2000 &&
            mapped(0x045e, 0x133) == 0x4000 && mapped(0x045e, 0x134) == 0x8000,
        "Xbox buttons keep their A/B/X/Y letters");
  check(mapped(0x054c, 0x130) == 0x1000 && mapped(0x054c, 0x131) == 0x2000 &&
            mapped(0x054c, 0x133) == 0x8000 && mapped(0x054c, 0x134) == 0x4000,
        "Sony keeps cross/circle as A/B and puts triangle/square at Y/X");

  check(drm_card_name_less("card2", "card10") && !drm_card_name_less("card10", "card2"),
        "card2 sorts before card10");
  check(drm_card_name_less("card2-DP-1", "card10") && drm_card_name_less("card10", "renderD128") &&
            !drm_card_name_less("card2", "card2"),
        "card connectors stay with their card and other DRM names follow cards");
  std::vector<std::string> cards = {"card10", "card2", "card1"};
  std::sort(cards.begin(), cards.end(), drm_card_name_less);
  check(cards[0] == "card1" && cards[1] == "card2" && cards[2] == "card10",
        "DRM cards sort numerically");
}
