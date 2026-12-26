// Which graphics vendor is doing the work. The vendor comes from DXGI's VendorId, never from parsing
// a device name: names change with every driver release and every OEM rebrand, ids do not.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace bx {

struct GpuLuid {
  uint32_t low = 0;
  int32_t high = 0;
  bool known = false;
};
// Caller owns the graphics context and device lifetime.
GpuLuid gpu_device_luid(void* device);
// Why the driver took the device away, as the negative HRESULT it gives; 0 or more while the device works.
long gpu_device_removed_reason(void* device);
std::string gpu_luid_text(GpuLuid luid);
inline bool same_gpu_luid(GpuLuid a, GpuLuid b) {
  return a.known && b.known && a.low == b.low && a.high == b.high;
}

// 0x10DE NVIDIA, 0x1002 AMD/ATI, 0x8086 Intel; anything else is "other".
std::string gpu_vendor_from_id(uint32_t vendor_id);

// The adapter the engine captures and encodes on: adapter 0, which is what the engine asks libobs
// for. A hybrid laptop that drives its screen from an integrated GPU and encodes on a discrete one
// is reported as the integrated adapter; that is the honest answer for this call and is documented
// rather than guessed.
bool gpu_adapter(uint32_t& vendor_id, std::string& name);

// Adapter 0's user-mode driver version as "a.b.c.d", empty when DXGI will not say. A reset or a driver update changes
// what an encoder can do, so what BuffrX learned about it is keyed by this.
std::string gpu_driver_version();

// One DXGI adapter: its index, its own memory, whether it is the software renderer, and the displays
// (\\.\DISPLAY1) attached to it.
struct GpuAdapterInfo {
  int index = 0;
  uint64_t dedicated_bytes = 0;
  bool software = false;
  std::vector<std::string> outputs;
  // The output list was actually read to its end. An enumeration that failed is not an empty list: it says
  // nothing about which screens the adapter drives, and the display follow check must not read a missing name
  // as proof that a screen is gone. A card with genuinely no outputs still sets this (the list is complete).
  bool outputs_known = false;
  // For the compatibility report (plan 009): ids, name and user-mode driver version as DXGI gives them.
  uint32_t vendor_id = 0;
  uint32_t device_id = 0;
  std::string name;
  std::string driver;
  GpuLuid luid;
};
std::vector<GpuAdapterInfo> gpu_adapters();
inline int find_gpu_adapter(const std::vector<GpuAdapterInfo>& adapters, GpuLuid luid) {
  for (const auto& adapter : adapters) if (same_gpu_luid(adapter.luid, luid)) return adapter.index;
  return -1;
}

// The adapter libobs is given. A display capture needs the adapter its display hangs off; anything else
// (a game, a window) runs on the card with the most memory, which on a laptop is the discrete one and not
// the integrated GPU that adapter 0 usually is. The software renderer is only chosen when it is all there
// is, and equal cards keep the first, so a setup that worked does not move.
int pick_gpu_adapter(const std::vector<GpuAdapterInfo>& adapters, const std::string& monitor_device);

}  // namespace bx
