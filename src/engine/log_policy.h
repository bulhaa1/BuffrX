// What deserves a warn line in the engine log. The file keeps warn and above, and AGENTS.md's first next move is to read
// `slow command` and `window thread stalled` lines, so the routine ones must not bury them. Pure, so the rule is tested.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace bx {

// FFmpeg notes that every thumbnail, export and share fit produces and that explain nothing about a failure: they go to the
// console at info, not into the file. A line that is not one of these keeps its warn.
inline bool ffmpeg_warning_is_routine(const std::string& text) {
  static const char* const kRoutine[] = {"deprecated pixel format", "frames left in the queue", "Changing video frame properties on the fly",
                                         "filter context - "};
  for (const char* needle : kRoutine) {
    if (text.find(needle) != std::string::npos) return true;
  }
  return false;
}

// A window message that starts Windows' own modal loop (WM_NCLBUTTONDOWN: a caption drag; WM_SYSCOMMAND: move or size): the
// time spent inside it is the person's hand on the window, not the engine stuck.
inline bool is_modal_loop_message(uint32_t message) { return message == 0x00A1 || message == 0x0112; }

// A main-loop pass minus the time the window spent in a modal loop, during which the heartbeat kept the tick running.
inline uint32_t stall_without_modal(uint32_t loop_ms, uint32_t modal_ms) { return loop_ms > modal_ms ? loop_ms - modal_ms : 0; }

// The Windows message a stall names, in words: "0x00a1" tells nobody that a caption was clicked.
inline std::string window_message_name(uint32_t message) {
  struct Named {
    uint32_t id;
    const char* name;
  };
  static const Named kNames[] = {
      {0x0001, "WM_CREATE"},        {0x0002, "WM_DESTROY"},      {0x0003, "WM_MOVE"},           {0x0005, "WM_SIZE"},
      {0x0006, "WM_ACTIVATE"},      {0x0007, "WM_SETFOCUS"},     {0x0008, "WM_KILLFOCUS"},      {0x000F, "WM_PAINT"},
      {0x0010, "WM_CLOSE"},         {0x0014, "WM_ERASEBKGND"},   {0x0018, "WM_SHOWWINDOW"},     {0x001C, "WM_ACTIVATEAPP"},
      {0x0020, "WM_SETCURSOR"},     {0x0024, "WM_GETMINMAXINFO"}, {0x0046, "WM_WINDOWPOSCHANGING"}, {0x0047, "WM_WINDOWPOSCHANGED"},
      {0x007E, "WM_DISPLAYCHANGE"}, {0x0085, "WM_NCPAINT"},      {0x00A1, "WM_NCLBUTTONDOWN"},  {0x0100, "WM_KEYDOWN"},
      {0x0112, "WM_SYSCOMMAND"},    {0x0113, "WM_TIMER"},        {0x0200, "WM_MOUSEMOVE"},      {0x0201, "WM_LBUTTONDOWN"},
      {0x0219, "WM_DEVICECHANGE"},  {0x02E0, "WM_DPICHANGED"},   {0x0312, "WM_HOTKEY"},
  };
  if (message == 0) return "none";
  for (const Named& entry : kNames) {
    if (entry.id == message) return entry.name;
  }
  char text[16];
  std::snprintf(text, sizeof(text), "0x%04x", static_cast<unsigned>(message));
  return text;
}

// The part of a stall's report that says what it was doing. A pass with no slow frame part spent its time in message
// handling, and the old line ended in a colon with nothing after it (208 of 8550 lines in one log).
inline std::string stall_where(const std::string& frame_report) { return frame_report.empty() ? std::string("in message handling, not drawing") : frame_report; }

// 0 debug .. 4 error; -1 for a word that is no level.
inline int log_level_rank(const std::string& name) {
  static const char* const kLevels[] = {"debug", "info", "note", "warn", "error"};
  for (int i = 0; i < 5; ++i) {
    if (name == kLevels[i]) return i;
  }
  return -1;
}

// The level of one log line ("[2026-11-15 18:03:00.123 r7f3a] [warn] ..."), or -1 when the line is a continuation (a line
// of a multi-line message) or carries none.
inline int log_line_level(const std::string& line) {
  if (line.size() < 4 || line[0] != '[') return -1;
  const size_t close = line.find("] [");
  if (close == std::string::npos) return -1;
  const size_t end = line.find(']', close + 3);
  if (end == std::string::npos) return -1;
  return log_level_rank(line.substr(close + 3, end - close - 3));
}

// The lines of `text` at or above `min_level`, from `since` on ("2026-11-15 18:00" compared as text with the line's own
// date and time), the last `max_lines` of them. A continuation line goes with the line before it.
inline std::string log_filter(const std::string& text, int min_level, const std::string& since, size_t max_lines) {
  std::vector<std::string> kept;
  bool keeping = false;
  size_t from = 0;
  while (from < text.size()) {
    size_t to = text.find('\n', from);
    if (to == std::string::npos) to = text.size();
    const std::string line = text.substr(from, to - from);
    from = to + 1;
    if (line.empty()) continue;
    const int level = log_line_level(line);
    if (level >= 0) {
      keeping = level >= min_level && (since.empty() || line.compare(1, since.size(), since) >= 0);
    } else if (line[0] == '[' && line.size() > 5 && line[1] >= '0' && line[1] <= '9') {
      keeping = since.empty() || line.compare(1, since.size(), since) >= 0;  // an untagged but stamped line
    }
    if (keeping) kept.push_back(line);
  }
  std::string out;
  const size_t start = kept.size() > max_lines ? kept.size() - max_lines : 0;
  for (size_t i = start; i < kept.size(); ++i) {
    out += kept[i];
    out += '\n';
  }
  return out;
}

// The one-line health note for the log: what a long run looks like, so a slow leak shows before the failure.
inline std::string health_line(uint64_t working_set_mb, uint64_t ring_ram_mb, uint64_t ring_spill_mb, uint64_t rendered, uint64_t skipped,
                               uint64_t lagged) {
  char text[200];
  std::snprintf(text, sizeof(text), "working set %llu MB, ring %llu MB in RAM and %llu MB on disk; frames rendered %llu, skipped %llu, lagged %llu",
                static_cast<unsigned long long>(working_set_mb), static_cast<unsigned long long>(ring_ram_mb),
                static_cast<unsigned long long>(ring_spill_mb), static_cast<unsigned long long>(rendered),
                static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(lagged));
  return text;
}

// What the engine was doing when it last said so, kept in the running marker. The next start reads it back when the
// marker is still there, so "did not exit cleanly" says where.
inline std::string marker_phase_line(const std::string& run, const std::string& phase) { return "run " + run + "\nphase " + phase + "\n"; }
inline std::string marker_phase_read(const std::string& marker_text) {
  const size_t at = marker_text.find("phase ");
  if (at == std::string::npos) return "";
  size_t end = marker_text.find('\n', at);
  if (end == std::string::npos) end = marker_text.size();
  return marker_text.substr(at + 6, end - at - 6);
}
inline std::string marker_run_read(const std::string& marker_text) {
  const size_t at = marker_text.find("run ");
  if (at == std::string::npos) return "";
  size_t end = marker_text.find('\n', at);
  if (end == std::string::npos) end = marker_text.size();
  return marker_text.substr(at + 4, end - at - 4);
}

}  // namespace bx
