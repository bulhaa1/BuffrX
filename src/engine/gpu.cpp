#include "gpu.h"

#include <cstdio>

namespace bx {

std::string gpu_luid_text(GpuLuid luid) {
  if (!luid.known) return "unknown";
  char text[18];
  std::snprintf(text, sizeof(text), "%08x:%08x", static_cast<unsigned>(static_cast<uint32_t>(luid.high)), static_cast<unsigned>(luid.low));
  return text;
}

std::string gpu_vendor_from_id(uint32_t vendor_id) {
  switch (vendor_id) {
    case 0x10DE: return "nvidia";
    case 0x1002: return "amd";
    case 0x8086: return "intel";
    default: return "other";
  }
}

int pick_gpu_adapter(const std::vector<GpuAdapterInfo>& adapters, const std::string& monitor_device) {
  if (adapters.empty()) return 0;
  if (!monitor_device.empty()) {
    for (const GpuAdapterInfo& adapter : adapters) {
      for (const std::string& output : adapter.outputs) {
        if (output == monitor_device && !adapter.software) return adapter.index;
      }
    }
  }
  const GpuAdapterInfo* best = nullptr;
  for (const GpuAdapterInfo& adapter : adapters) {
    if (adapter.software) continue;
    if (!best || adapter.dedicated_bytes > best->dedicated_bytes) best = &adapter;
  }
  return best ? best->index : adapters.front().index;
}

}  // namespace bx
