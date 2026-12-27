// Graphics driver policy table, built only from OBS 33.0.1 source evidence.
//
// OBS 33.0.1 probes NVENC, AMF and QSV capabilities at runtime and carries no numeric marketing-version minimum for
// AMD or Intel drivers (texture-amf.cpp probes AMFInit/AMFQueryVersion and adapter caps; obs-qsv11 probes adapter
// caps). The only numeric rule in the OBS source is NVENC split encoding: plugins/obs-nvenc/nvenc-helpers.c:257-261
// has_broken_split_encoding() returns driver_version_major < 555, and nvenc-properties.c:236 exposes split_encode
// only when AV1 is supported, engines > 1, the driver is not broken and the codec is HEVC or AV1. BuffrX does not set
// split_encode, so the warning is non-blocking.
#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace bx {

struct GpuDriverVersion {
  int part[4] = {0, 0, 0, 0};
  bool parsed = false;
};

// "a.b.c.d": four dot-separated non-empty decimal integers, each 0..65535, nothing before or after them.
inline bool parse_gpu_driver_version(const std::string& text, GpuDriverVersion& out) {
  out = GpuDriverVersion{};
  GpuDriverVersion parsed;
  size_t position = 0;
  for (int index = 0; index < 4; ++index) {
    if (index > 0) {
      if (position >= text.size() || text[position] != '.') return false;
      ++position;
    }
    const size_t start = position;
    int value = 0;
    while (position < text.size() && std::isdigit(static_cast<unsigned char>(text[position]))) {
      value = value * 10 + (text[position] - '0');
      if (value > 65535) return false;
      ++position;
    }
    if (position == start) return false;
    parsed.part[index] = value;
  }
  if (position != text.size()) return false;
  parsed.parsed = true;
  out = parsed;
  return true;
}

struct NvidiaDriverVersion {
  int major = 0;
  int minor = 0;
  bool known = false;
};

// DXGI reports the Windows user-mode driver "a.b.c.d". NVIDIA's marketing version takes parts 2 and 3 as decimal
// strings, zero-pads part 3 to four digits, keeps the last five digits: 32.0.15.6094 -> 560.94, 32.0.16.2140 -> 621.40.
// On Linux, /sys/module/nvidia/version reports the native marketing version directly: "580.95.05" or "555.42".
inline NvidiaDriverVersion nvidia_driver_version(const std::string& driver) {
  NvidiaDriverVersion out;
  GpuDriverVersion parsed;
  if (parse_gpu_driver_version(driver, parsed)) {
    const std::string tail = std::to_string(parsed.part[3]);
    std::string digits = std::to_string(parsed.part[2]) + std::string(tail.size() < 4 ? 4 - tail.size() : 0, '0') + tail;
    if (digits.size() < 5) return out;
    digits = digits.substr(digits.size() - 5);
    out.major = (digits[0] - '0') * 100 + (digits[1] - '0') * 10 + (digits[2] - '0');
    out.minor = (digits[3] - '0') * 10 + (digits[4] - '0');
    out.known = true;
    return out;
  }
  // Linux native NVIDIA version: 2 or 3 dot-separated non-empty integers, major.minor[.patch].
  int parts[3] = {0, 0, 0};
  int count = 0;
  size_t position = 0;
  while (count < 3) {
    if (count > 0) {
      if (position >= driver.size()) break;
      if (driver[position] != '.') return out;
      ++position;
    }
    const size_t start = position;
    int value = 0;
    while (position < driver.size() && std::isdigit(static_cast<unsigned char>(driver[position]))) {
      value = value * 10 + (driver[position] - '0');
      if (value > 65535) return out;
      ++position;
    }
    if (position == start) return out;
    parts[count++] = value;
  }
  if (position != driver.size() || count < 2 || parts[0] < 100 || parts[0] > 9999) return out;
  out.major = parts[0];
  out.minor = parts[1];
  out.known = true;
  return out;
}

struct GpuDriverPolicyRow {
  std::string code;
  std::string vendor;
  std::vector<std::string> codecs;
  int min_nvidia_major = 0;
  std::string required;
  bool blocking = false;
  std::string message;
};

inline const std::vector<GpuDriverPolicyRow>& gpu_driver_policy_table() {
  // OBS 33.0.1 plugins/obs-nvenc/nvenc-helpers.c:257-261 and nvenc-properties.c:236; BuffrX never sets split_encode.
  static const std::vector<GpuDriverPolicyRow> table = {
      {"nvenc_split_encoding",
       "nvidia",
       {"hevc", "av1"},
       555,
       "555.0",
       false,
       "NVIDIA driver before 555.0 can show CBR padding and tearing artifacts with NVENC split encoding."},
  };
  return table;
}

struct GpuDriverPolicyNote {
  std::string code;
  std::string vendor;
  std::vector<std::string> codecs;
  std::string current;
  std::string required;
  bool blocking = false;
  std::string message;
};

// Several distributions ship AMD's and Intel's drivers without H.264 and HEVC, for the patents, and put the full one elsewhere.
// NVIDIA's cards encode with NVIDIA's own driver and its libnvidia-encode only: nouveau has no encoder.
// What to install there, for a card whose driver encodes no H.264. `os` is ID and ID_LIKE of /etc/os-release, in small letters.
inline std::string encode_driver_advice(const std::string& os, const std::string& vendor) {
  const bool amd = vendor == "amd";
  if (!amd && vendor != "intel" && vendor != "nvidia") return std::string();
  const auto is = [&os](const char* name) { return (" " + os + " ").find(std::string(" ") + name + " ") != std::string::npos; };
  if (vendor == "nvidia") {
    const auto install = [](const std::string& what) { return "Install " + what + " to use the graphics card (nouveau cannot encode)."; };
    if (is("fedora")) return install("akmod-nvidia and xorg-x11-drv-nvidia-cuda-libs from RPM Fusion");
    if (is("suse") || is("opensuse")) return install("NVIDIA's driver with its video libraries from NVIDIA's openSUSE repository");
    // Ubuntu says it is like Debian, and names the packages its own way: asked first.
    if (is("ubuntu")) return install("NVIDIA's driver and its libnvidia-encode (\"sudo ubuntu-drivers install\")");
    if (is("debian")) return install("nvidia-driver and libnvidia-encode1 from non-free");
    if (is("arch")) return install("NVIDIA's driver and nvidia-utils");
    return install("NVIDIA's own driver with libnvidia-encode");
  }
  if (is("fedora")) return std::string("Install ") + (amd ? "mesa-va-drivers-freeworld" : "intel-media-driver") + " from RPM Fusion to use the graphics card.";
  if (is("suse") || is("opensuse")) return std::string("Install ") + (amd ? "Mesa-libva" : "intel-media-driver") + " from Packman to use the graphics card.";
  if (is("debian") || is("ubuntu")) return std::string("Install ") + (amd ? "mesa-va-drivers" : "intel-media-va-driver-non-free") + " to use the graphics card.";
  if (is("arch")) return std::string("Install ") + (amd ? "mesa" : "intel-media-driver") + " to use the graphics card.";
  return "Install your distribution's full VA-API driver to use the graphics card.";
}

// AMD and Intel have no numeric rows: OBS 33.0.1 probes their runtime capabilities and states no source minimum.
inline std::vector<GpuDriverPolicyNote> gpu_driver_policy_notes(const std::string& vendor, const std::string& driver) {
  std::vector<GpuDriverPolicyNote> notes;
  for (const GpuDriverPolicyRow& row : gpu_driver_policy_table()) {
    if (row.vendor != vendor) continue;
    if (row.vendor != "nvidia") continue;
    const NvidiaDriverVersion version = nvidia_driver_version(driver);
    if (!version.known) continue;
    if (version.major >= row.min_nvidia_major) continue;
    GpuDriverPolicyNote note;
    note.code = row.code;
    note.vendor = row.vendor;
    note.codecs = row.codecs;
    note.current = std::to_string(version.major) + "." + std::to_string(version.minor);
    note.required = row.required;
    note.blocking = row.blocking;
    note.message = row.message + " This driver is " + note.current + ".";
    notes.push_back(note);
  }
  return notes;
}

}  // namespace bx
