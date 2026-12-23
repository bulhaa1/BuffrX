#pragma once
#include "display_target.h"
#include <algorithm>
#include <cstdint>

namespace bx {
struct DisplayRecoveryChain { std::string key; unsigned attempts = 0; };
inline constexpr unsigned kDisplayRecoveryMaxAttempts = 2;
inline bool restore_display_follow_after_restart(const DisplayRecoveryChain& chain, const std::string& mode,
                                                 bool auto_game, int timeline_minutes) {
  return !chain.key.empty() && mode == "game" && auto_game && timeline_minutes > 0;
}
inline bool valid_display_recovery_key(const std::string& key) {
  if (key.size() != 16) return false;
  for (char c : key) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  return true;
}
inline bool valid_display_recovery_chain(const DisplayRecoveryChain& chain) {
  return (chain.key.empty() && chain.attempts == 0) ||
         (valid_display_recovery_key(chain.key) && chain.attempts >= 1 && chain.attempts <= kDisplayRecoveryMaxAttempts);
}
inline bool advance_display_recovery(DisplayRecoveryChain& chain, const std::string& key) {
  if (!valid_display_recovery_key(key)) return false;
  if (chain.key != key) { chain = {key, 1}; return true; }
  if (chain.attempts >= kDisplayRecoveryMaxAttempts) return false;
  ++chain.attempts; return true;
}
// Length-prefix every field so distinct sets of facts cannot share an encoding.
inline std::string display_recovery_key(const DisplayPick& display, const std::vector<GpuAdapterInfo>& adapters) {
  auto field = [](std::string& s, const std::string& v) { s += std::to_string(v.size()) + ":" + v; };
  std::string facts;
  field(facts, display.device); field(facts, display.requested_device);
  field(facts, std::to_string(display.width)); field(facts, std::to_string(display.height));
  field(facts, display.found ? "1" : "0"); field(facts, display.primary_fallback ? "1" : "0");
  std::vector<std::string> cards;
  for (const auto& adapter : adapters) {
    std::string card;
    field(card, adapter.luid.known ? "known" : "unknown");
    if (adapter.luid.known) { field(card, std::to_string(adapter.luid.high)); field(card, std::to_string(adapter.luid.low)); }
    field(card, adapter.outputs_known ? "known" : "unknown");
    auto outputs = adapter.outputs; std::sort(outputs.begin(), outputs.end());
    for (const auto& output : outputs) field(card, output);
    cards.push_back(card);
  }
  std::sort(cards.begin(), cards.end());
  for (const auto& card : cards) field(facts, card);
  uint64_t hash = 14695981039346656037ull;
  for (unsigned char c : facts) { hash ^= c; hash *= 1099511628211ull; }
  const char* hex = "0123456789abcdef"; std::string result(16, '0');
  for (int i = 15; i >= 0; --i) { result[i] = hex[hash & 15]; hash >>= 4; }
  return result;
}
}
