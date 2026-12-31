// What a notice says and offers in the desktop's own notification. Pure, so every system's tests check it.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "../../engine/notice.h"
#include "../../engine/notice_policy.h"

namespace bx {

// The action of the card itself ("default") and its buttons: GNOME draws three at the most.
inline std::vector<std::pair<std::string, std::string>> notice_actions(const NoticeData& data) {
  if (!data.files.empty()) {
    if (data.recap()) return {{"default", tr("Review saves")}, {"open", tr("Review saves")}};
    return {{"default", tr("Open")}, {"share", tr("Share")}, {"copy", tr("Copy")}, {"star", tr("Star")}};
  }
  if (data.expandable()) return {{"default", tr("Open BuffrX")}, {"undo", tr("Undo marker")}};
  return {{"default", tr("Open BuffrX")}};
}

// What the notification key does with the card on screen.
inline std::string notice_key_action(const NoticeData& data) { return data.files.empty() && data.expandable() ? "undo" : "default"; }

// A close signal for the old card while its replacement is on its way does not close the new one.
inline bool notice_close_is_replacement(uint32_t closed_id, uint32_t replacing_id, bool reply_pending) {
  return reply_pending && closed_id != 0 && closed_id == replacing_id;
}

inline std::string notice_body(const std::string& detail, const NoticeData& data, const std::string& key) {
  std::string body = tr_message(detail);
  const auto line = [&body](const std::string& text) { body += (body.empty() ? "" : " \xC2\xB7 ") + text; };
  if (data.recap()) line(recap_counts(data));
  if (!key.empty() && !data.files.empty()) line(data.recap() ? trf("{key} to review", {{"key", key}}) : trf("{key} to open", {{"key", key}}));
  else if (!key.empty() && data.expandable()) line(trf("{key} to undo", {{"key", key}}));
  return body;
}

// A warning, a recap and an update are whole sentences, so they stay at least as long as that takes to read.
inline int notice_hold_ms(ToastKind kind, bool compact, int seconds, bool recap = false) {
  if (compact) return 2500;
  const int least = kind == ToastKind::warning || recap ? 10 : kind == ToastKind::update ? 8 : 1;
  const int chosen = notice_seconds(seconds);
  return (chosen > least ? chosen : least) * 1000;
}

// The body of a notification is markup on most desktops.
inline std::string notice_markup(const std::string& text) {
  std::string out;
  for (const char c : text) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else out += c;
  }
  return out;
}

}  // namespace bx
