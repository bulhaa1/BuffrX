// The few words a person reads that differ between the systems BuffrX runs on.
#pragma once

// Marks a text that is translated where it is shown (l10n.h).
#define N_(text) text

namespace bx {

#ifdef _WIN32
inline constexpr bool kOnWindows = true;
#else
inline constexpr bool kOnWindows = false;
#endif

constexpr const char* per_system(const char* windows, const char* linux_words) { return kOnWindows ? windows : linux_words; }

inline constexpr const char* kSystemDefaultDevice = per_system(N_("Windows default"), N_("System default"));

}  // namespace bx
