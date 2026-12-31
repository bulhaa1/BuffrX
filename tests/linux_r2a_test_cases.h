// The pure rules behind round 2A: the kernel controller map for Switch, Sony and Xbox pads, and numeric DRM card order.
// Included by engine_tests.cpp after check(), like the other *_cases.h headers; call test_linux_r2a() from main().
#pragma once

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "../src/platform/linux/gnome_keys_math.h"
#include "../src/platform/linux/notice_card.h"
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

  PadEvents sticks;
  for (const uint16_t axis : {0x00, 0x01, 0x03, 0x04}) sticks.set_range(axis, -32768, 32767);
  sticks.axis(0x00, 32767);
  sticks.axis(0x01, -32768);
  sticks.axis(0x03, 0);
  sticks.axis(0x04, 32767);
  check(sticks.reading().thumb_lx == 32767 && sticks.reading().thumb_ly == 32767 && sticks.reading().thumb_rx == 0 &&
            sticks.reading().thumb_ry == -32768,
        "a stick pushed up is positive, as XInput has it");
  PadEvents gas;
  gas.has_gas_and_brake();
  gas.set_range(0x02, 0, 255);
  gas.set_range(0x05, 0, 255);
  gas.axis(0x02, 255);
  gas.axis(0x05, 0);
  check(gas.reading().thumb_rx == 32767 && gas.reading().thumb_ry == 32767 && gas.reading().left_trigger == 0,
        "a pad with gas and brake has its right stick on the Z axes");

  check(gnome_accelerator(mod::control | mod::alt | mod::no_repeat, '1') == "<Control><Alt>1" && gnome_accelerator(0, key::f8) == "F8" &&
            gnome_accelerator(mod::shift, key::multiply) == "<Shift>KP_Multiply" && gnome_accelerator(mod::alt, 0xFE).empty(),
        "a hotkey is written the way GNOME reads it");
  check(gnome_accelerator_key("<Primary><Alt>T") == gnome_accelerator_key("<Alt><Control>t") &&
            gnome_accelerator_key("<Alt>1") != gnome_accelerator_key("<Shift><Alt>1") && gnome_accelerator_key("").empty() &&
            gnome_accelerator_key("disabled").empty(),
        "and a key GNOME already uses is found however it is spelled");
  check(gnome_command_ours("'/home/u/.local/bin/BuffrX.AppImage' --save", "--save") &&
            !gnome_command_ours("firefox --save", "--save") && !gnome_command_ours("buffrx --quick", "--save"),
        "a hand-made GNOME shortcut for the AppImage is recognized whatever its path case");

  NoticeData saved;
  saved.add("/clips/a.mp4", SaveKind::clip);
  const auto offers = notice_actions(saved);
  check(offers.size() == 4 && offers[0].first == "default" && offers[1].first == "share" && offers[2].first == "copy" && offers[3].first == "star",
        "a saved clip opens with a click and has three buttons, all GNOME shows");
  check(notice_body("Celeste / 0:20", saved, "Alt+C") == "Celeste / 0:20 \xC2\xB7 Alt+C to open" && notice_body("Celeste", saved, "") == "Celeste" &&
            notice_key_action(saved) == "default",
        "the key is named only when it works");
  NoticeData marker;
  marker.session = "s", marker.marker = "m";
  check(notice_key_action(marker) == "undo" && notice_actions(marker).back().first == "undo" && notice_body("", marker, "Alt+C") == "Alt+C to undo",
        "a marker can be taken back");
  saved.game = "Celeste";
  saved.add("/clips/b.mp4", SaveKind::clip);
  saved.add("/shots/c.png", SaveKind::shot);
  check(notice_body("Celeste / 42 min", saved, "") == "Celeste / 42 min \xC2\xB7 2 clips, 1 screenshot" && notice_actions(saved).size() == 2,
        "a recap counts what was saved and offers to review it");
  check(notice_actions(NoticeData()).size() == 1 && notice_body("text", NoticeData(), "Alt+C") == "text", "a plain card only opens BuffrX");
  check(notice_hold_ms(ToastKind::success, false, 5) == 5000 && notice_hold_ms(ToastKind::warning, false, 3) == 10000 &&
            notice_hold_ms(ToastKind::warning, false, 20) == 20000 && notice_hold_ms(ToastKind::info, true, 30) == 2500,
        "the chosen time holds, and a warning stays long enough to read");
  check(notice_markup("Tom & <b>Jerry</b>") == "Tom &amp; &lt;b&gt;Jerry&lt;/b&gt;", "a game's name is text, not markup");
  check(notice_close_is_replacement(7, 7, true) && !notice_close_is_replacement(7, 7, false) &&
            !notice_close_is_replacement(0, 0, true) && !notice_close_is_replacement(6, 7, true),
        "the close of a card being replaced does not put away its replacement");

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
