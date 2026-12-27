// Lane B: the Settings dynamic-range row text and choices (src/engine/ui/ui_hdr_math.h).
// Include after check(); call test_hdr_settings_ui() from main().
#pragma once

#include "../src/engine/ui/ui_hdr_math.h"

inline void test_hdr_settings_ui() {
  using namespace bx::ui;
  {
    const HdrRowLine line = hdr_row_line("hdr", false, "sdr", "", "");
    check(line.text.empty() && !line.warn, "hdr row: no status shows no live line");
  }
  {
    const HdrRowLine line = hdr_row_line("sdr", true, "hdr", "why", "av1");
    check(line.text == "Recording in HDR (AV1 10-bit)." && !line.warn, "hdr row: effective hdr with av1 names AV1 10-bit");
    const HdrRowLine hevc = hdr_row_line("auto", true, "hdr", "", "hevc");
    check(hevc.text == "Recording in HDR (HEVC 10-bit)." && !hevc.warn, "hdr row: effective hdr with hevc names HEVC 10-bit");
  }
  {
    const HdrRowLine line = hdr_row_line("sdr", true, "sdr", "some reason", "h264");
    check(line.text.empty() && !line.warn, "hdr row: requested sdr shows no live line");
  }
  {
    const HdrRowLine line = hdr_row_line("auto", true, "sdr", "", "h264");
    check(line.text == std::string("Auto: recording in SDR. HDR starts when the captured screen has ") +
                           bx::per_system("Windows HDR", "HDR") + " on." &&
              !line.warn,
          "hdr row: auto with no reason explains SDR");
  }
  {
    const HdrRowLine line = hdr_row_line("auto", true, "sdr", "Deferred until the buffer restarts.", "hevc");
    check(line.text == "Deferred until the buffer restarts." && !line.warn, "hdr row: auto with a reason shows it calmly");
  }
  {
    const HdrRowLine line = hdr_row_line("hdr", true, "sdr", "This display is SDR.", "hevc");
    check(line.text == "This display is SDR." && line.warn, "hdr row: hdr with a reason warns");
  }
  {
    const HdrRowLine line = hdr_row_line("hdr", true, "sdr", "", "hevc");
    check(line.text == "HDR is starting." && !line.warn, "hdr row: hdr with no reason says it is starting");
  }
  check(hdr_choice_index("") == 0 && hdr_choice_index("bogus") == 0, "hdr choice: missing or unknown is SDR");
  check(hdr_choice_index("sdr") == 0, "hdr choice: sdr is index 0");
  check(hdr_choice_index("auto") == 1, "hdr choice: auto is index 1");
  check(hdr_choice_index("hdr") == 2, "hdr choice: hdr is index 2");
  check(std::string(hdr_choice_value(0)) == "sdr" && std::string(hdr_choice_value(1)) == "auto" &&
            std::string(hdr_choice_value(2)) == "hdr",
        "hdr choice: values round trip");
  check(std::string(hdr_choice_value(-1)) == "sdr" && std::string(hdr_choice_value(3)) == "sdr",
        "hdr choice: out-of-range value falls back to sdr");
  check(hdr_needs_codec_note("auto", "h264") && hdr_needs_codec_note("hdr", "h264"),
        "hdr codec note: auto and hdr need it with h264");
  check(hdr_needs_codec_note("auto", "") && hdr_needs_codec_note("hdr", ""),
        "hdr codec note: empty codec reads as h264");
  check(!hdr_needs_codec_note("sdr", "h264") && !hdr_needs_codec_note("auto", "hevc") && !hdr_needs_codec_note("hdr", "av1"),
        "hdr codec note: sdr, hevc and av1 do not need it");
  check(!hdr_row_hidden(false, false), "hdr row hidden: absent status never hides the row");
  check(!hdr_row_hidden(true, true), "hdr row hidden: a supported display shows the row");
  check(hdr_row_hidden(true, false), "hdr row hidden: an unsupported display hides the row");
}
