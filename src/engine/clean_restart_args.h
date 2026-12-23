#pragma once
#include "display_recovery.h"
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace bx {
struct CleanRestartArgs {
  uint32_t pid = 0;
  std::string readiness;
  bool buffer = false;
  bool show = false;
  bool record = false;  // a recording ran when the graphics device was lost: it carries on in a new file
  DisplayRecoveryChain chain;
};

inline bool parse_clean_restart_args(int argc, const char* const* argv, CleanRestartArgs& out) {
  if (argc < 5 || std::string_view(argv[1]) != "--clean-restart") return false;
  uint64_t pid = 0;
  const std::string_view digits(argv[2]);
  if (digits.empty()) return false;
  for (char c : digits) {
    if (c < '0' || c > '9') return false;
    const unsigned digit = static_cast<unsigned>(c - '0');
    if (pid > (std::numeric_limits<uint32_t>::max() - digit) / 10) return false;
    pid = pid * 10 + digit;
  }
  if (!pid || !*argv[3]) return false;
  const std::string_view buffer(argv[4]);
  if (buffer != "0" && buffer != "1") return false;
  CleanRestartArgs parsed{static_cast<uint32_t>(pid), argv[3], buffer == "1", false, false, {}};
  bool seen_chain = false;
  for (int i = 5; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (flag == "--show" && !parsed.show) parsed.show = true;
    else if (flag == "--record" && !parsed.record) parsed.record = true;
    else if (flag == "--display-recovery" && !seen_chain && i + 2 < argc) {
      seen_chain = true;
      parsed.chain.key = argv[++i];
      const std::string_view count(argv[++i]);
      if (count != "1" && count != "2") return false;
      parsed.chain.attempts = static_cast<unsigned>(count[0] - '0');
      if (!valid_display_recovery_chain(parsed.chain)) return false;
    } else return false;
  }
  out = parsed;
  return true;
}
}
