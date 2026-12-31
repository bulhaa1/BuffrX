// Dynamic range choices for Settings > Video > Picture, kept pure so the row, its hints and the live
// "what is really recorded" line can be checked without a window.
#pragma once

#include <string>

#include "../../shared/l10n.h"
#include "../../shared/system_words.h"

namespace bx::ui {

struct HdrRowLine {
  std::string text;
  bool warn = false;
};

// The live line under the Dynamic range row. Empty when the engine has no hdr status or the line is not needed.
inline HdrRowLine hdr_row_line(const std::string& requested, bool status_present, const std::string& effective,
                               const std::string& reason, const std::string& codec) {
  if (!status_present) return {"", false};
  if (effective == "hdr") {
    return {trf("Recording in HDR ({codec} 10-bit).", {{"codec", codec == "av1" ? "AV1" : "HEVC"}}), false};
  }
  if (requested == "sdr") return {"", false};
  if (requested == "auto") {
    if (reason.empty()) {
      return {tr(per_system(N_("Auto: recording in SDR. HDR starts when the captured screen has Windows HDR on."),
                            N_("Auto: recording in SDR. HDR starts when the captured screen has HDR on."))),
              false};
    }
    return {tr_message(reason), false};
  }
  if (requested == "hdr") {
    if (!reason.empty()) return {tr_message(reason), true};
    return {tr("HDR is starting."), false};
  }
  return {"", false};
}

inline int hdr_choice_index(const std::string& dynamic_range) {
  if (dynamic_range == "auto") return 1;
  if (dynamic_range == "hdr") return 2;
  return 0;
}

inline const char* hdr_choice_value(int index) {
  if (index == 1) return "auto";
  if (index == 2) return "hdr";
  return "sdr";
}

// H.264 cannot record HDR, so a choice that asks for it needs the codec note (and an H.264/empty codec reads as h264).
inline bool hdr_needs_codec_note(const std::string& dynamic_range, const std::string& codec) {
  if (dynamic_range != "auto" && dynamic_range != "hdr") return false;
  return codec.empty() || codec == "h264";
}

// No connected display supports HDR: the row keeps its label and explains why the choices are gone.
inline bool hdr_row_hidden(bool status_present, bool display_supported) {
  return status_present && !display_supported;
}

}  // namespace bx::ui
