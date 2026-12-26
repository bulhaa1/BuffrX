// The graphics cards as the kernel lists them under /sys/class/drm. `outputs` are connector names ("DP-1"), the names the
// desktops use too.
#include "../../engine/gpu.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#include "../../shared/fs.h"

namespace bx {
namespace {

std::string read_line(const std::string& path) {
  std::ifstream file(path);
  std::string line;
  std::getline(file, line);
  return line;
}

uint32_t read_hex(const std::string& path) { return static_cast<uint32_t>(std::strtoul(read_line(path).c_str(), nullptr, 16)); }

std::string key_value(const std::string& path, const std::string& key) {
  std::ifstream file(path);
  for (std::string line; std::getline(file, line);) {
    if (line.compare(0, key.size(), key) != 0) continue;
    const size_t at = line.find_first_not_of(" \t", key.size());
    return at == std::string::npos ? std::string() : line.substr(at);
  }
  return std::string();
}

// "Vendor  name" lines, with "\tdevice  name" under each: the list every distribution ships.
std::string pci_name(uint32_t vendor, uint32_t device) {
  char wanted[2][8];
  std::snprintf(wanted[0], sizeof(wanted[0]), "%04x  ", vendor);
  std::snprintf(wanted[1], sizeof(wanted[1]), "\t%04x  ", device);
  for (const char* path : {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids"}) {
    std::ifstream file(path);
    bool inside = false;
    for (std::string line; std::getline(file, line);) {
      if (line.empty() || line[0] == '#') continue;
      if (line[0] != '\t') {
        if (inside) break;
        inside = line.compare(0, 6, wanted[0]) == 0;
      } else if (inside && line.compare(0, 7, wanted[1]) == 0) {
        return line.substr(7);
      }
    }
  }
  return std::string();
}

// The largest memory window the card opens to the CPU: the only size every driver shows without a call into it.
uint64_t largest_window(const std::string& device) {
  std::ifstream file(device + "/resource");
  uint64_t largest = 0;
  for (std::string line; std::getline(file, line);) {
    unsigned long long first = 0, last = 0;
    if (std::sscanf(line.c_str(), "%llx %llx", &first, &last) == 2 && last > first) largest = std::max<uint64_t>(largest, last - first + 1);
  }
  return largest;
}

}  // namespace

// The card behind the engine's OpenGL context is not a Direct3D device to ask: the engine knows it by its adapter entry.
GpuLuid gpu_device_luid(void*) { return {}; }
long gpu_device_removed_reason(void*) { return 0; }  // OpenGL has no such state to ask for

std::vector<GpuAdapterInfo> gpu_adapters() {
  std::vector<GpuAdapterInfo> list;
  const std::string root = "/sys/class/drm";
  std::vector<fs::Entry> entries;
  if (!fs::list(root, entries)) return list;
  std::sort(entries.begin(), entries.end(), [](const fs::Entry& a, const fs::Entry& b) { return a.name < b.name; });
  for (const fs::Entry& entry : entries) {
    if (entry.name.compare(0, 4, "card") != 0 || entry.name.find('-') != std::string::npos) continue;
    const std::string device = root + "/" + entry.name + "/device";
    GpuAdapterInfo info;
    info.vendor_id = read_hex(device + "/vendor");
    if (info.vendor_id == 0) continue;  // a virtual display without hardware behind it
    info.device_id = read_hex(device + "/device");
    info.index = static_cast<int>(list.size());
    const std::string address = key_value(device + "/uevent", "PCI_SLOT_NAME=");
    unsigned domain = 0, bus = 0, slot = 0, function = 0;
    if (std::sscanf(address.c_str(), "%x:%x:%x.%x", &domain, &bus, &slot, &function) == 4) {
      info.luid = {(bus << 8) | (slot << 3) | function, static_cast<int32_t>(domain), true};
    }
    const std::string driver = key_value(device + "/uevent", "DRIVER=");
    if (driver == "nvidia") {
      info.name = key_value("/proc/driver/nvidia/gpus/" + address + "/information", "Model:");
      info.driver = read_line("/sys/module/nvidia/version");
    }
    if (info.name.empty()) info.name = pci_name(info.vendor_id, info.device_id);
    const std::string memory = read_line(device + "/mem_info_vram_total");  // amdgpu
    if (!memory.empty()) info.dedicated_bytes = std::strtoull(memory.c_str(), nullptr, 10);
    else if (info.vendor_id != 0x8086 || bus != 0) info.dedicated_bytes = largest_window(device);  // an Intel card on bus 0 is in the processor
    for (const fs::Entry& output : entries) {
      const std::string prefix = entry.name + "-";
      if (output.name.compare(0, prefix.size(), prefix) != 0) continue;
      if (read_line(root + "/" + output.name + "/status") == "connected") info.outputs.push_back(output.name.substr(prefix.size()));
    }
    info.outputs_known = true;
    list.push_back(info);
  }
  return list;
}

bool gpu_adapter(uint32_t& vendor_id, std::string& name) {
  const std::vector<GpuAdapterInfo> list = gpu_adapters();
  if (list.empty()) return false;
  vendor_id = list.front().vendor_id;
  name = list.front().name;
  return true;
}

// NVIDIA's own module version. Mesa's is not on disk anywhere fixed: the kernel's version stands in until OpenGL is up to ask.
std::string gpu_driver_version() {
  const std::vector<GpuAdapterInfo> list = gpu_adapters();
  if (list.empty()) return std::string();
  return list.front().driver.empty() ? "kernel " + read_line("/proc/sys/kernel/osrelease") : list.front().driver;
}

}  // namespace bx
