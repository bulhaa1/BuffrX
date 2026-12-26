// H2 source signal classification and selected-display facts.
//
// Pure rules for bx::HdrSource live first: a captured source's signal and a selected display's
// active output are separate facts. Display state is only a pre-source fact for display capture;
// it is never evidence of a window's or game's signal. No helper polls or creates a source.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gpu.h"
#include "hdr_policy.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#else
// The colour spaces the rules ask about, by the names and numbers Windows gives them.
enum DXGI_COLOR_SPACE_TYPE : uint32_t {
  DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 = 0,
  DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 = 12,
  DXGI_COLOR_SPACE_CUSTOM = 0xFFFFFFFF,
};
#endif

// The engine build has libobs on its include path; buffrx-tests does not. The pure rules below
// stay usable there and the typed wrappers appear only where the headers are available.
#if defined(__has_include)
#if __has_include(<libobs/obs.h>)
#include <libobs/obs.h>
#define BUFFRX_HDR_SOURCE_HAS_LIBOBS 1
#endif
#endif
#ifndef BUFFRX_HDR_SOURCE_HAS_LIBOBS
#define BUFFRX_HDR_SOURCE_HAS_LIBOBS 0
#endif

namespace bx {

// Selected DXGI output lookup: a matched output can still be detached or lack IDXGIOutput6.
enum class HdrDisplayLookupStatus {
  ok,           // attached output matched and its active color space was read
  not_found,    // no exact device name (and optional adapter LUID) matched
  not_attached, // matched output is attached to the desktop = FALSE
  unsupported,  // matched output has no IDXGIOutput6::GetDesc1 color-space report
  failed,       // DXGI adapter/output enumeration or a descriptor read failed
};

// The active signal of a selected display, kept apart from capability/format facts.
// Active G22 P709 is SDR and active G2084 P2020 is PQ. A 10-bit output, HDR-capable monitor or
// P2020 primaries never turn another active color space into PQ; ambiguous spaces stay unknown.
struct HdrDisplayFacts {
  bool attached = true;
  bool desc1_supported = false;  // IDXGIOutput6::GetDesc1 returned an active color space
  DXGI_COLOR_SPACE_TYPE active_color_space = DXGI_COLOR_SPACE_CUSTOM;
  uint32_t bits_per_color = 8;   // DXGI_OUTPUT_DESC1.BitsPerColor; format only, never PQ proof
  bool hdr_capability = false;   // capability only, never active signal
};

inline HdrSource hdr_source_from_display_facts(const HdrDisplayFacts& facts) {
  if (!facts.attached || !facts.desc1_supported) return HdrSource::unknown;
  if (facts.active_color_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) return HdrSource::sdr;
  if (facts.active_color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) return HdrSource::pq;
  return HdrSource::unknown;
}

// Synthetic facts for one enumerated display output. `device` is the exact UTF-8 DeviceName
// (for example "\\.\DISPLAY1"); `adapter_luid` may be unknown.
struct HdrDisplayCandidate {
  std::string device;
  GpuLuid adapter_luid;
  HdrDisplayFacts facts;
};

struct HdrDisplayResult {
  HdrSource source = HdrSource::unknown;
  HdrDisplayLookupStatus status = HdrDisplayLookupStatus::not_found;
  bool matched = false;
  int index = -1;  // position in the synthetic candidate list; -1 outside pick_selected_display
  std::string device;
  GpuLuid adapter_luid;
  HdrDisplayFacts facts;
};

namespace hdr_source_detail {

inline HdrDisplayResult display_result_for(const HdrDisplayCandidate& candidate, int index) {
  HdrDisplayResult result;
  result.matched = true;
  result.index = index;
  result.device = candidate.device;
  result.adapter_luid = candidate.adapter_luid;
  result.facts = candidate.facts;
  if (!candidate.facts.attached) {
    result.status = HdrDisplayLookupStatus::not_attached;
    return result;
  }
  if (!candidate.facts.desc1_supported) {
    result.status = HdrDisplayLookupStatus::unsupported;
    return result;
  }
  result.status = HdrDisplayLookupStatus::ok;
  result.source = hdr_source_from_display_facts(candidate.facts);
  return result;
}

}  // namespace hdr_source_detail

// Exact selected-device lookup over synthetic facts. A known adapter LUID must match the output's
// adapter; an unknown one matches any adapter. An empty or non-matching name never falls back to a
// primary display. `scan_failed` models a failed DXGI enumeration/read before a match.
inline HdrDisplayResult pick_selected_display(const std::vector<HdrDisplayCandidate>& candidates,
                                              const std::string& selected_device,
                                              GpuLuid adapter_luid = {},
                                              bool scan_failed = false) {
  HdrDisplayResult result;
  if (scan_failed) {
    result.status = HdrDisplayLookupStatus::failed;
    return result;
  }
  if (selected_device.empty()) return result;
  for (size_t i = 0; i < candidates.size(); ++i) {
    const HdrDisplayCandidate& candidate = candidates[i];
    if (candidate.device != selected_device) continue;
    if (adapter_luid.known && !same_gpu_luid(candidate.adapter_luid, adapter_luid)) continue;
    return hdr_source_detail::display_result_for(candidate, static_cast<int>(i));
  }
  return result;
}

// The four enum gs_color_space values libobs 33.0.1 can return from obs_source_get_color_space().
enum class HdrLibobsSpace {
  unknown,
  srgb,         // GS_CS_SRGB
  srgb_16f,     // GS_CS_SRGB_16F: high-precision SDR
  extended_709, // GS_CS_709_EXTENDED: PQ, HLG, extended SDR or WGC/game buffers
  scrgb,        // GS_CS_709_SCRGB: linear scRGB HDR (1.0 = 80 nits)
};

// GS_CS return semantics: SDR and high-precision SDR are SDR. scRGB is scRGB linear HDR. Extended
// 709 is deliberately unknown because libobs uses that one value for PQ, HLG and generic extended
// 709; it cannot identify PQ. Anything unrecognized is unknown.
inline HdrSource hdr_source_from_libobs_space(HdrLibobsSpace space) {
  switch (space) {
    case HdrLibobsSpace::srgb:
    case HdrLibobsSpace::srgb_16f:
      return HdrSource::sdr;
    case HdrLibobsSpace::scrgb:
      return HdrSource::scrgb;
    case HdrLibobsSpace::extended_709:
    case HdrLibobsSpace::unknown:
    default:
      return HdrSource::unknown;
  }
}

// Actual captured source facts. `present` means the source exists, is enabled and has delivered a
// frame: libobs returns a default SDR space for missing, disabled or not-yet-delivering sources, so
// that default must not be read as an SDR signal. The context flags are not signal evidence for
// window/game sources and are never used to infer PQ.
struct HdrCapturedSourceFacts {
  bool present = false;
  HdrLibobsSpace reported = HdrLibobsSpace::unknown;
  bool ten_bit = false;
  bool hdr_monitor_active = false;
  bool p2020_primaries = false;
};

inline HdrSource hdr_source_from_captured_facts(const HdrCapturedSourceFacts& facts) {
  if (!facts.present) return HdrSource::unknown;
  return hdr_source_from_libobs_space(facts.reported);
}

#ifdef _WIN32
namespace hdr_source_detail {

template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;

  T* get() const { return pointer_; }
  T** put() {
    reset();
    return &pointer_;
  }
  void reset() {
    if (pointer_) {
      pointer_->Release();
      pointer_ = nullptr;
    }
  }

 private:
  T* pointer_ = nullptr;
};

inline bool wide_to_utf8_exact(const WCHAR* name, std::string& out) {
  out.clear();
  if (!name || !*name) return false;
  const int needed = WideCharToMultiByte(CP_UTF8, 0, name, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) return false;
  out.resize(static_cast<size_t>(needed));
  if (WideCharToMultiByte(CP_UTF8, 0, name, -1, &out[0], needed, nullptr, nullptr) <= 0) {
    out.clear();
    return false;
  }
  out.resize(static_cast<size_t>(needed - 1));
  return true;
}

}  // namespace hdr_source_detail

// One synchronous DXGI lookup of the selected display's active output state. It matches the exact
// DXGI_OUTPUT_DESC.DeviceName and, when known, the adapter LUID. Missing outputs, detached outputs,
// missing IDXGIOutput6 and descriptor failures all return unknown. DXGI_OUTPUT_DESC1 reports the
// active ColorSpace and format fields; it does not report HDR capability, so hdr_capability is
// left false here and never inferred from bits or primaries.
inline HdrDisplayResult query_selected_display_hdr(const std::string& selected_device,
                                                   GpuLuid adapter_luid = {}) {
  HdrDisplayResult result;
  if (selected_device.empty()) return result;

  hdr_source_detail::ComPtr<IDXGIFactory1> factory;
  const HRESULT factory_hr =
      CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.put()));
  if (FAILED(factory_hr) || !factory.get()) {
    result.status = HdrDisplayLookupStatus::failed;
    return result;
  }

  bool scan_failed = false;
  for (UINT adapter_index = 0;; ++adapter_index) {
    hdr_source_detail::ComPtr<IDXGIAdapter1> adapter;
    const HRESULT adapter_hr = factory.get()->EnumAdapters1(adapter_index, adapter.put());
    if (adapter_hr == DXGI_ERROR_NOT_FOUND) break;
    if (FAILED(adapter_hr) || !adapter.get()) {
      scan_failed = true;
      break;
    }

    GpuLuid luid;
    DXGI_ADAPTER_DESC adapter_desc{};
    const bool luid_known = SUCCEEDED(adapter.get()->GetDesc(&adapter_desc));
    if (luid_known) luid = {adapter_desc.AdapterLuid.LowPart, adapter_desc.AdapterLuid.HighPart, true};
    if (adapter_luid.known) {
      if (!luid_known) {
        scan_failed = true;
        break;
      }
      if (!same_gpu_luid(luid, adapter_luid)) continue;
    }

    for (UINT output_index = 0;; ++output_index) {
      hdr_source_detail::ComPtr<IDXGIOutput> output;
      const HRESULT output_hr = adapter.get()->EnumOutputs(output_index, output.put());
      if (output_hr == DXGI_ERROR_NOT_FOUND) break;
      if (FAILED(output_hr) || !output.get()) {
        scan_failed = true;
        break;
      }

      DXGI_OUTPUT_DESC desc{};
      if (FAILED(output.get()->GetDesc(&desc))) {
        scan_failed = true;
        break;
      }
      std::string device;
      if (!hdr_source_detail::wide_to_utf8_exact(desc.DeviceName, device)) {
        scan_failed = true;
        break;
      }
      if (device != selected_device) continue;

      HdrDisplayCandidate candidate;
      candidate.device = device;
      candidate.adapter_luid = luid;
      candidate.facts.attached = desc.AttachedToDesktop != FALSE;
      if (!candidate.facts.attached) {
        return hdr_source_detail::display_result_for(candidate, -1);
      }

      hdr_source_detail::ComPtr<IDXGIOutput6> output6;
      const HRESULT qi_hr =
          output.get()->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(output6.put()));
      if (FAILED(qi_hr) || !output6.get()) {
        // IDXGIOutput6 is unavailable: matched, but active color space cannot be read.
        return hdr_source_detail::display_result_for(candidate, -1);
      }

      DXGI_OUTPUT_DESC1 desc1{};
      if (FAILED(output6.get()->GetDesc1(&desc1))) {
        result.matched = true;
        result.device = candidate.device;
        result.adapter_luid = candidate.adapter_luid;
        result.facts = candidate.facts;
        result.status = HdrDisplayLookupStatus::failed;
        return result;
      }

      candidate.facts.attached = candidate.facts.attached && desc1.AttachedToDesktop != FALSE;
      candidate.facts.desc1_supported = true;
      candidate.facts.active_color_space = desc1.ColorSpace;
      candidate.facts.bits_per_color = desc1.BitsPerColor;
      candidate.facts.hdr_capability = false;
      return hdr_source_detail::display_result_for(candidate, -1);
    }
    if (scan_failed) break;
  }

  if (scan_failed) {
    result.status = HdrDisplayLookupStatus::failed;
    return result;
  }
  return result;
}
#else
// shortcut: a Wayland desktop says it over the color-management protocol; ask it when HDR capture is built (milestone M3).
inline HdrDisplayResult query_selected_display_hdr(const std::string&, GpuLuid = {}) { return {}; }
#endif

#if BUFFRX_HDR_SOURCE_HAS_LIBOBS
inline HdrLibobsSpace hdr_libobs_space_from_gs(enum gs_color_space space) {
  switch (space) {
    case GS_CS_SRGB:
      return HdrLibobsSpace::srgb;
    case GS_CS_SRGB_16F:
      return HdrLibobsSpace::srgb_16f;
    case GS_CS_709_EXTENDED:
      return HdrLibobsSpace::extended_709;
    case GS_CS_709_SCRGB:
      return HdrLibobsSpace::scrgb;
    default:
      return HdrLibobsSpace::unknown;
  }
}

inline HdrSource hdr_source_from_obs_color_space(enum gs_color_space space) {
  return hdr_source_from_libobs_space(hdr_libobs_space_from_gs(space));
}

// Query an existing, live capture source. Never creates or polls a source: the caller passes
// `delivering = true` only when this source is attached, enabled and has delivered a frame.
//
// obs_source_get_color_space() chooses among preferred spaces, not only a raw signal. Passing all
// four spaces lets plugin sources return their reported space; game capture may negotiate scRGB
// for its HDR-capable 10-bit or half-float texture, which is reported as scRGB, not PQ. The default
// SRGB for a source with no frame/texture is why `delivering` is required. WGC half-float and
// async PQ/HLG report GS_CS_709_EXTENDED, which this rule deliberately leaves unknown.
inline HdrSource hdr_source_from_obs_source(obs_source_t* source, bool delivering) {
  if (!source || !delivering) return HdrSource::unknown;
  const enum gs_color_space preferred[] = {
      GS_CS_709_SCRGB,
      GS_CS_709_EXTENDED,
      GS_CS_SRGB_16F,
      GS_CS_SRGB,
  };
  const enum gs_color_space reported =
      obs_source_get_color_space(source, sizeof(preferred) / sizeof(preferred[0]), preferred);
  HdrCapturedSourceFacts facts;
  facts.present = true;
  facts.reported = hdr_libobs_space_from_gs(reported);
  return hdr_source_from_captured_facts(facts);
}
#endif

}  // namespace bx
