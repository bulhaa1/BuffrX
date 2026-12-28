// The graphics cards as the kernel lists them under /sys/class/drm. `outputs` are connector names ("DP-1"), the names the
// desktops use too.
#include "../../engine/gpu.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dlfcn.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <fstream>
#include <sstream>

#include "../../shared/fs.h"
#include "platform_math.h"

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

// NVIDIA keeps a card's memory size out of /sys, and the window above is 256 MB on a machine without Resizable BAR, whatever
// the card has. Its management library knows. Asked once for each card: the size does not change, and asking wakes the card.
uint64_t nvidia_memory(const std::string& slot) {
  static std::mutex mutex;
  static std::map<std::string, uint64_t> known;
  std::lock_guard<std::mutex> lock(mutex);
  if (const auto found = known.find(slot); found != known.end()) return found->second;
  uint64_t total = 0;
  void* library = dlopen("libnvidia-ml.so.1", RTLD_LAZY);
  if (!library) return 0;
  struct Memory {
    unsigned long long total, free, used;
  } memory{};
  void* card = nullptr;
  const auto begin = reinterpret_cast<int (*)()>(dlsym(library, "nvmlInit_v2"));
  const auto end = reinterpret_cast<int (*)()>(dlsym(library, "nvmlShutdown"));
  const auto find = reinterpret_cast<int (*)(const char*, void**)>(dlsym(library, "nvmlDeviceGetHandleByPciBusId_v2"));
  const auto ask = reinterpret_cast<int (*)(void*, Memory*)>(dlsym(library, "nvmlDeviceGetMemoryInfo"));
  if (begin && end && find && ask && begin() == 0) {
    if (find(slot.c_str(), &card) == 0 && ask(card, &memory) == 0) total = memory.total;
    end();
  }
  dlclose(library);
  if (total > 0) known[slot] = total;
  return total;
}

// Where the card sits on the PCI bus stands in for the LUID Windows gives it.
GpuLuid pci_luid(const std::string& uevent) {
  unsigned domain = 0, bus = 0, slot = 0, function = 0;
  if (std::sscanf(key_value(uevent, "PCI_SLOT_NAME=").c_str(), "%x:%x:%x.%x", &domain, &bus, &slot, &function) != 4) return {};
  return {(bus << 8) | (slot << 3) | function, static_cast<int32_t>(domain), true};
}

std::mutex g_opengl_mutex;
std::string g_opengl;  // what the driver calls itself, "4.6 (Core Profile) Mesa 26.1.0": Mesa's version is nowhere else
GpuLuid g_drawing;     // the card it was asked about

}  // namespace

// The card behind the OpenGL context that is current on this thread, asked from EGL, which both Mesa and NVIDIA answer.
GpuLuid gpu_device_luid(void*) {
  void* egl = dlopen("libEGL.so.1", RTLD_LAZY);  // kept: libobs holds it for as long as there is a context
  if (!egl) return {};
  const auto address = reinterpret_cast<decltype(&eglGetProcAddress)>(dlsym(egl, "eglGetProcAddress"));
  const auto current = reinterpret_cast<decltype(&eglGetCurrentDisplay)>(dlsym(egl, "eglGetCurrentDisplay"));
  const EGLDisplay display = address && current ? current() : EGL_NO_DISPLAY;
  if (display == EGL_NO_DISPLAY) return {};
  const auto of_display = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(address("eglQueryDisplayAttribEXT"));
  const auto text_of = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(address("eglQueryDeviceStringEXT"));
  EGLAttrib device = 0;
  if (!of_display || !text_of || !of_display(display, EGL_DEVICE_EXT, &device) || !device) return {};
  const char* node = text_of(reinterpret_cast<EGLDeviceEXT>(device), EGL_DRM_DEVICE_FILE_EXT);  // "/dev/dri/card1"
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
  constexpr EGLint EGL_DRM_RENDER_NODE_FILE_EXT = 0x3377;
#endif
  if (!node) node = text_of(reinterpret_cast<EGLDeviceEXT>(device), EGL_DRM_RENDER_NODE_FILE_EXT);  // "/dev/dri/renderD128"
  if (!node) return {};
  const std::string path = node;
  const GpuLuid card = pci_luid("/sys/class/drm/" + path.substr(path.find_last_of('/') + 1) + "/device/uevent");
  auto get_string = reinterpret_cast<const unsigned char* (*)(unsigned)>(address ? address("glGetString") : nullptr);
  if (!get_string) get_string = reinterpret_cast<const unsigned char* (*)(unsigned)>(dlsym(RTLD_DEFAULT, "glGetString"));
  if (const unsigned char* version = get_string ? get_string(0x1F02) : nullptr) {  // GL_VERSION
    std::lock_guard<std::mutex> lock(g_opengl_mutex);
    g_opengl = reinterpret_cast<const char*>(version);
    g_drawing = card;
  }
  return card;
}
long gpu_device_removed_reason(void*) { return 0; }  // OpenGL has no such state to ask for

std::vector<GpuAdapterInfo> gpu_adapters() {
  std::vector<GpuAdapterInfo> list;
  const std::string root = "/sys/class/drm";
  std::vector<fs::Entry> entries;
  if (!fs::list(root, entries)) return list;
  std::sort(entries.begin(), entries.end(), [](const fs::Entry& a, const fs::Entry& b) { return drm_card_name_less(a.name, b.name); });
  for (const fs::Entry& entry : entries) {
    if (entry.name.compare(0, 4, "card") != 0 || entry.name.find('-') != std::string::npos) continue;
    const std::string device = root + "/" + entry.name + "/device";
    GpuAdapterInfo info;
    info.vendor_id = read_hex(device + "/vendor");
    if (info.vendor_id == 0) continue;  // a virtual display without hardware behind it
    info.device_id = read_hex(device + "/device");
    info.index = static_cast<int>(list.size());
    info.luid = pci_luid(device + "/uevent");
    const std::string driver = key_value(device + "/uevent", "DRIVER=");
    if (driver == "nvidia") {
      info.name = key_value("/proc/driver/nvidia/gpus/" + key_value(device + "/uevent", "PCI_SLOT_NAME=") + "/information", "Model:");
      info.driver = read_line("/sys/module/nvidia/version");
      info.dedicated_bytes = nvidia_memory(key_value(device + "/uevent", "PCI_SLOT_NAME="));
    }
    if (info.driver.empty()) {
      std::lock_guard<std::mutex> lock(g_opengl_mutex);
      if (same_gpu_luid(info.luid, g_drawing)) info.driver = g_opengl;
    }
    if (info.name.empty()) info.name = pci_name(info.vendor_id, info.device_id);
    const std::string memory = read_line(device + "/mem_info_vram_total");  // amdgpu
    if (!memory.empty()) info.dedicated_bytes = std::strtoull(memory.c_str(), nullptr, 10);
    else if (info.dedicated_bytes == 0 && (info.vendor_id != 0x8086 || (info.luid.low >> 8) != 0)) info.dedicated_bytes = largest_window(device);  // an Intel card on bus 0 is in the processor
    for (const fs::Entry& output : entries) {
      const std::string prefix = entry.name + "-";
      if (output.name.compare(0, prefix.size(), prefix) != 0) continue;
      if (read_line(root + "/" + output.name + "/status") == "connected") info.outputs.push_back(output.name.substr(prefix.size()));
    }
    info.outputs_known = true;
    list.push_back(info);
  }
  // Also discover render-only DRM nodes (e.g., NVIDIA with NVreg_EnableDRM=0 or compute-only secondary GPUs).
  for (const fs::Entry& entry : entries) {
    if (entry.name.compare(0, 7, "renderD") != 0) continue;
    const std::string device = root + "/" + entry.name + "/device";
    const uint32_t vendor_id = read_hex(device + "/vendor");
    if (vendor_id == 0) continue;
    const GpuLuid luid = pci_luid(device + "/uevent");
    if (luid.known && std::any_of(list.begin(), list.end(), [&](const GpuAdapterInfo& existing) { return same_gpu_luid(existing.luid, luid); })) {
      continue;
    }
    GpuAdapterInfo info;
    info.vendor_id = vendor_id;
    info.device_id = read_hex(device + "/device");
    info.index = static_cast<int>(list.size());
    info.luid = luid;
    const std::string driver = key_value(device + "/uevent", "DRIVER=");
    if (driver == "nvidia") {
      const std::string slot = key_value(device + "/uevent", "PCI_SLOT_NAME=");
      info.name = key_value("/proc/driver/nvidia/gpus/" + slot + "/information", "Model:");
      info.driver = read_line("/sys/module/nvidia/version");
      info.dedicated_bytes = nvidia_memory(slot);
    }
    if (info.driver.empty()) {
      std::lock_guard<std::mutex> lock(g_opengl_mutex);
      if (same_gpu_luid(info.luid, g_drawing)) info.driver = g_opengl;
    }
    if (info.name.empty()) info.name = pci_name(info.vendor_id, info.device_id);
    const std::string memory = read_line(device + "/mem_info_vram_total");
    if (!memory.empty()) info.dedicated_bytes = std::strtoull(memory.c_str(), nullptr, 10);
    else if (info.dedicated_bytes == 0 && (info.vendor_id != 0x8086 || (info.luid.low >> 8) != 0)) info.dedicated_bytes = largest_window(device);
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

// NVIDIA's own module version, else what OpenGL says, else the kernel's version until OpenGL is up to ask.
std::string gpu_driver_version() {
  const std::vector<GpuAdapterInfo> list = gpu_adapters();
  if (list.empty()) return std::string();
  GpuLuid drawing;
  {
    std::lock_guard<std::mutex> lock(g_opengl_mutex);
    drawing = g_drawing;
  }
  if (drawing.known) {
    for (const GpuAdapterInfo& adapter : list) {
      if (same_gpu_luid(adapter.luid, drawing) && !adapter.driver.empty()) return adapter.driver;
    }
  }
  return list.front().driver.empty() ? "kernel " + read_line("/proc/sys/kernel/osrelease") : list.front().driver;
}

}  // namespace bx
