// A normal engine launch can come from the launcher, Windows startup, or a link.
#pragma once

#include <string>

namespace bx {

// Starting as administrator is how Windows lets BuffrX reach a game that runs as one. Linux has no such rule, and a program that
// captures the desktop has no business being root: the setting does nothing there.
#ifdef _WIN32
inline constexpr bool kAdministratorStart = true;
#else
inline constexpr bool kAdministratorStart = false;
#endif

inline bool elevation_needed(bool requested, bool elevated, bool utility) {
  return requested && !elevated && !utility;
}

// H6: what Windows says about the process we would inject into. `access_denied` is as strong a signal as `elevated`:
// a non-elevated process cannot open the token of an elevated one, so a refused query means the target runs as admin.
// `unknown` (process gone, or any other failure) is never a reason to block: do not decide on a guess.
enum class TargetElevation { unknown, not_elevated, elevated, access_denied };

inline bool elevation_mismatch(bool engine_elevated, TargetElevation target) {
  return !engine_elevated && (target == TargetElevation::elevated || target == TargetElevation::access_denied);
}

// OBS parity: a game with an anti-cheat hint is not opened for its elevation at all. The probe is passed as a callable so it
// is never called for such a game; a value argument would have opened the process before the hint was read.
template <typename Probe>
inline TargetElevation target_elevation_for(bool anticheat_hint, Probe probe) {
  return anticheat_hint ? TargetElevation::unknown : probe();
}

// Keep the original argument text, including quoting, when Windows starts the elevated copy.
inline std::wstring elevation_arguments(const std::wstring& command) {
  size_t at = 0;
  if (at < command.size() && command[at] == L'"') {
    ++at;
    while (at < command.size() && command[at] != L'"') ++at;
    if (at < command.size()) ++at;
  } else {
    while (at < command.size() && command[at] != L' ' && command[at] != L'\t') ++at;
  }
  while (at < command.size() && (command[at] == L' ' || command[at] == L'\t')) ++at;
  return command.substr(at);
}

}  // namespace bx
