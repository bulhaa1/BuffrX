// Reading the machine on Linux: /proc, os-release and the sound server.
#include "../../engine/machine_facts.h"

#include "../../engine/gpu_policy.h"

#include <sys/utsname.h>

#include <fstream>

#include "../../shared/fs.h"
#include "pulse.h"

namespace bx {
namespace {

// The value of the first line that starts with `key`, without its quotes.
std::string first_value(const char* path, const std::string& key) {
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    if (line.compare(0, key.size(), key) != 0) continue;
    size_t from = line.find_first_not_of("\"\t :", key.size());
    if (from == std::string::npos) return std::string();
    size_t to = line.find_last_not_of("\" ");
    return line.substr(from, to - from + 1);
  }
  return std::string();
}

struct SoundDevices {
  std::string default_sink, default_source, text;
};

std::string format_line(const char* kind, bool preferred, const pa_sample_spec& format) {
  return std::string(kind) + (preferred ? " (default)" : "") + ": " + std::to_string(format.channels) + " channels, " +
         std::to_string(format.rate) + " Hz\n";
}

}  // namespace

std::string system_name() {
  std::string name = first_value("/etc/os-release", "PRETTY_NAME=");
  if (name.empty()) name = "Linux";
  utsname kernel{};
  if (uname(&kernel) == 0) name += std::string(", kernel ") + kernel.release;
  for (const char* variable : {"XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE"}) {
    char value[64] = {0};
    if (read_env(variable, value, sizeof(value)) > 0) name += std::string(", ") + value;
  }
  return name;
}

int windows_build() { return 0; }
std::string encode_driver_advice_here(const std::string& vendor) {
  return encode_driver_advice(first_value("/etc/os-release", "ID=") + " " + first_value("/etc/os-release", "ID_LIKE="), vendor);
}
std::string hags_state() { return "unknown"; }
std::string processor_name() { return first_value("/proc/cpuinfo", "model name"); }

std::string sound_device_formats() {
  SoundDevices devices;
  // The defaults are asked first, and one connection answers in order.
  const bool answered = pulse_ask({
      [&](pa_context* context) {
        return pa_context_get_server_info(
            context,
            [](pa_context*, const pa_server_info* info, void* data) {
              auto& out = *static_cast<SoundDevices*>(data);
              if (info && info->default_sink_name) out.default_sink = info->default_sink_name;
              if (info && info->default_source_name) out.default_source = info->default_source_name;
            },
            &devices);
      },
      [&](pa_context* context) {
        return pa_context_get_sink_info_list(
            context,
            [](pa_context*, const pa_sink_info* sink, int, void* data) {
              auto& out = *static_cast<SoundDevices*>(data);
              if (sink) out.text += format_line("output", sink->name && out.default_sink == sink->name, sink->sample_spec);
            },
            &devices);
      },
      [&](pa_context* context) {
        return pa_context_get_source_info_list(
            context,
            [](pa_context*, const pa_source_info* source, int, void* data) {
              auto& out = *static_cast<SoundDevices*>(data);
              if (!source || source->monitor_of_sink != PA_INVALID_INDEX) return;  // an output heard back is not an input
              out.text += format_line("input", source->name && out.default_source == source->name, source->sample_spec);
            },
            &devices);
      },
  });
  return answered && !devices.text.empty() ? devices.text : std::string("sound devices could not be listed\n");
}

}  // namespace bx
