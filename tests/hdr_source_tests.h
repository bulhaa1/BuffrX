// H2 source signal and selected-display facts (src/engine/hdr_source.h).
//
// Pure classification and selection cases with synthetic facts: no device, source, window or
// libobs call is made. Include after check() in tests/engine_tests.cpp and call test_hdr_source()
// from main().
#pragma once

#include "../src/engine/hdr_source.h"

#include <string>
#include <vector>

namespace hdr_source_test {

using bx::GpuLuid;

inline bx::HdrDisplayFacts display_facts(DXGI_COLOR_SPACE_TYPE space, bool supported = true,
                                         bool attached = true, uint32_t bits = 8,
                                         bool capability = false) {
  bx::HdrDisplayFacts facts;
  facts.attached = attached;
  facts.desc1_supported = supported;
  facts.active_color_space = space;
  facts.bits_per_color = bits;
  facts.hdr_capability = capability;
  return facts;
}

inline bx::HdrDisplayCandidate candidate(const char* device, GpuLuid adapter, bx::HdrDisplayFacts facts) {
  bx::HdrDisplayCandidate out;
  out.device = device;
  out.adapter_luid = adapter;
  out.facts = facts;
  return out;
}

inline bx::HdrCapturedSourceFacts captured(bx::HdrLibobsSpace space, bool present = true, bool ten_bit = false,
                                           bool hdr_monitor = false, bool p2020 = false) {
  bx::HdrCapturedSourceFacts facts;
  facts.present = present;
  facts.reported = space;
  facts.ten_bit = ten_bit;
  facts.hdr_monitor_active = hdr_monitor;
  facts.p2020_primaries = p2020;
  return facts;
}

}  // namespace hdr_source_test

void test_hdr_source() {
  using namespace bx;
  using namespace hdr_source_test;

  const DXGI_COLOR_SPACE_TYPE sdr = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  const DXGI_COLOR_SPACE_TYPE pq = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

  // ------------------------------------------------ display active signal vs capability/primaries

  check(hdr_source_from_display_facts(display_facts(sdr)) == HdrSource::sdr,
        "active G22 P709 display output is SDR");
  check(hdr_source_from_display_facts(display_facts(pq)) == HdrSource::pq,
        "active G2084 P2020 display output is PQ");
  check(hdr_source_from_display_facts(display_facts(sdr, true, true, 10)) == HdrSource::sdr,
        "10-bit active G22 P709 stays SDR, not PQ");
  check(hdr_source_from_display_facts(display_facts(sdr, true, true, 8, true)) == HdrSource::sdr,
        "an HDR-capable monitor in SDR mode stays SDR");
  check(hdr_source_from_display_facts(display_facts(pq, true, true, 10, false)) == HdrSource::pq,
        "active G2084 P2020 is PQ without a separate capability flag");
  check(hdr_source_from_display_facts(display_facts(pq, false, true, 10, true)) == HdrSource::unknown,
        "HDR capability and 10-bit do not replace a missing active color-space descriptor");
  check(hdr_source_from_display_facts(display_facts(sdr, true, false, 10, true)) == HdrSource::unknown,
        "a detached display output has no active signal to classify");
  check(hdr_source_from_display_facts(display_facts(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)) ==
            HdrSource::unknown,
        "linear G10 P709 output is not guessed as PQ or SDR");
  check(hdr_source_from_display_facts(display_facts(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020)) ==
            HdrSource::unknown,
        "P2020 primaries with G22 are not PQ");
  check(hdr_source_from_display_facts(display_facts(DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020)) ==
            HdrSource::unknown,
        "HLG display enum is left unknown rather than labeled PQ");
  check(hdr_source_from_display_facts(display_facts(DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020)) ==
            HdrSource::unknown,
        "non-RGB G2084 output enum is left unknown");
  check(hdr_source_from_display_facts(display_facts(DXGI_COLOR_SPACE_CUSTOM)) == HdrSource::unknown,
        "custom display color space stays unknown");

  // ------------------------------------------------ selected display lookup and selection

  const GpuLuid adapter_a{1, 0, true};
  const GpuLuid adapter_b{2, 0, true};
  const GpuLuid adapter_c{3, 0, true};
  const GpuLuid unknown_luid{};

  const std::vector<HdrDisplayCandidate> outputs = {
      candidate("\\\\.\\DISPLAY1", adapter_a, display_facts(sdr)),
      candidate("\\\\.\\DISPLAY10", adapter_a, display_facts(pq)),
      candidate("\\\\.\\DISPLAY2", adapter_b, display_facts(pq)),
      candidate("\\\\.\\DISPLAY2", adapter_c, display_facts(sdr)),
      candidate("\\\\.\\DISPLAY3", unknown_luid, display_facts(pq)),
  };

  HdrDisplayResult pick = pick_selected_display(outputs, "\\\\.\\DISPLAY1");
  check(pick.matched && pick.status == HdrDisplayLookupStatus::ok && pick.index == 0 &&
            pick.source == HdrSource::sdr && pick.device == "\\\\.\\DISPLAY1",
        "exact display device name selects the SDR output");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY10");
  check(pick.matched && pick.status == HdrDisplayLookupStatus::ok && pick.index == 1 &&
            pick.source == HdrSource::pq,
        "device names match exactly, not by prefix");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY");
  check(!pick.matched && pick.status == HdrDisplayLookupStatus::not_found && pick.index == -1 &&
            pick.source == HdrSource::unknown,
        "a prefix of a display device name is not a match");
  pick = pick_selected_display(outputs, "\\\\.\\display1");
  check(!pick.matched && pick.status == HdrDisplayLookupStatus::not_found && pick.source == HdrSource::unknown,
        "device name matching is exact and case-sensitive");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY1 ");
  check(pick.status == HdrDisplayLookupStatus::not_found, "trailing text in a device name is not ignored");
  pick = pick_selected_display(outputs, "");
  check(!pick.matched && pick.status == HdrDisplayLookupStatus::not_found && pick.source == HdrSource::unknown,
        "an empty selected display is missing, not guessed");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY2", adapter_b);
  check(pick.matched && pick.status == HdrDisplayLookupStatus::ok && pick.index == 2 &&
            pick.source == HdrSource::pq && same_gpu_luid(pick.adapter_luid, adapter_b),
        "optional adapter LUID picks the matching adapter's output");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY2", adapter_c);
  check(pick.matched && pick.status == HdrDisplayLookupStatus::ok && pick.index == 3 &&
            pick.source == HdrSource::sdr && same_gpu_luid(pick.adapter_luid, adapter_c),
        "optional adapter LUID selects the other adapter with the same device name");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY2", adapter_a);
  check(!pick.matched && pick.status == HdrDisplayLookupStatus::not_found && pick.source == HdrSource::unknown,
        "a known adapter LUID rejects outputs on other adapters");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY3", adapter_a);
  check(!pick.matched && pick.status == HdrDisplayLookupStatus::not_found,
        "an unknown candidate adapter LUID does not match a known filter");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY1", unknown_luid);
  check(pick.matched && pick.status == HdrDisplayLookupStatus::ok && pick.source == HdrSource::sdr,
        "an unknown adapter LUID filter falls back to exact device name only");
  pick = pick_selected_display(outputs, "\\\\.\\DISPLAY1", unknown_luid, true);
  check(!pick.matched && pick.status == HdrDisplayLookupStatus::failed && pick.source == HdrSource::unknown,
        "a failed DXGI enumeration is reported as failure, not missing");

  const std::vector<HdrDisplayCandidate> edge_outputs = {
      candidate("\\\\.\\DISPLAY4", adapter_a, display_facts(DXGI_COLOR_SPACE_CUSTOM, false, true, 10, true)),
      candidate("\\\\.\\DISPLAY5", adapter_a, display_facts(pq, true, false, 10, true)),
  };
  pick = pick_selected_display(edge_outputs, "\\\\.\\DISPLAY4");
  check(pick.matched && pick.status == HdrDisplayLookupStatus::unsupported && pick.index == 0 &&
            pick.source == HdrSource::unknown,
        "a matched output without IDXGIOutput6 color-space support stays unknown");
  pick = pick_selected_display(edge_outputs, "\\\\.\\DISPLAY5");
  check(pick.matched && pick.status == HdrDisplayLookupStatus::not_attached && pick.index == 1 &&
            pick.source == HdrSource::unknown,
        "a detached matched output stays unknown even with an HDR color space");
  check(pick_selected_display({}, "\\\\.\\DISPLAY1").status == HdrDisplayLookupStatus::not_found,
        "no outputs at all reports not found");

  // The empty-name Windows query returns before asking DXGI, so this touches no device.
  HdrDisplayResult live = query_selected_display_hdr("", adapter_a);
  check(!live.matched && live.status == HdrDisplayLookupStatus::not_found && live.source == HdrSource::unknown,
        "the Windows selected-display query does not touch DXGI for an empty device name");

  // ------------------------------------------------ actual captured source (libobs GS_CS semantics)

  check(hdr_source_from_libobs_space(HdrLibobsSpace::srgb) == HdrSource::sdr,
        "libobs GS_CS_SRGB is SDR");
  check(hdr_source_from_libobs_space(HdrLibobsSpace::srgb_16f) == HdrSource::sdr,
        "libobs GS_CS_SRGB_16F is high-precision SDR");
  check(hdr_source_from_libobs_space(HdrLibobsSpace::scrgb) == HdrSource::scrgb,
        "libobs GS_CS_709_SCRGB is scRGB");
  check(hdr_source_from_libobs_space(HdrLibobsSpace::extended_709) == HdrSource::unknown,
        "libobs GS_CS_709_EXTENDED is ambiguous and stays unknown");
  check(hdr_source_from_libobs_space(HdrLibobsSpace::unknown) == HdrSource::unknown,
        "an unreported libobs color space is unknown");

  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::srgb)) == HdrSource::sdr,
        "a present SDR captured source is SDR");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::srgb_16f)) == HdrSource::sdr,
        "a present 16F SDR captured source is SDR");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::scrgb)) == HdrSource::scrgb,
        "a present scRGB captured source is scRGB");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::extended_709)) == HdrSource::unknown,
        "extended 709 captured source stays unknown: PQ, HLG and extended SDR share the enum");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::unknown)) == HdrSource::unknown,
        "an unknown captured source color space stays unknown");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::srgb, false)) == HdrSource::unknown,
        "before a source is present its default SRGB is not trusted");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::scrgb, false)) == HdrSource::unknown,
        "before a source is present it is unknown even if an old space was remembered");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::unknown, true, true, true, true)) ==
            HdrSource::unknown,
        "10-bit, HDR monitor and P2020 primaries alone never make a window/game PQ");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::srgb, true, true, true, true)) ==
            HdrSource::sdr,
        "10-bit SDR window/game stays SDR on an HDR monitor with P2020 primaries");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::extended_709, true, true, true, true)) ==
            HdrSource::unknown,
        "extended 709 with 10-bit, HDR monitor and P2020 is still ambiguous, never inferred PQ");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::scrgb, true, true, true, true)) ==
            HdrSource::scrgb,
        "scRGB source is not relabeled PQ from 10-bit, HDR monitor or primaries");
  check(hdr_source_from_captured_facts(captured(HdrLibobsSpace::scrgb, false, true, true, true)) ==
            HdrSource::unknown,
        "an absent source with HDR context facts stays unknown");
}
