// What this machine is, in words, for the compatibility report and a support file. The engine only.
#pragma once

#include <string>

namespace bx {

// "Fedora Linux 43 (Workstation Edition), kernel 6.17.1, GNOME, Wayland". Empty on Windows, which is known by its build number.
std::string system_name();
int windows_build();              // 0 on any other system
// Hardware-accelerated GPU scheduling: "on" or "off". Unreadable is "unknown", never a guess; so is a system without it.
std::string hags_state();
std::string processor_name();
// What to install so that this vendor's card encodes H.264 (gpu_policy.h). Empty on Windows, where the driver always does.
std::string encode_driver_advice_here(const std::string& vendor);
// Channels and rate of each active sound device, one line each, as the system mixes it: a mic on one channel of an interface shows here.
std::string sound_device_formats();

}  // namespace bx
