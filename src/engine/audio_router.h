// Targets a process-loopback capture must not bind: the Windows audio host, virtual mixers that replay
// other applications, and BuffrX's own playback. The same rule is used by automatic grouping, manual
// routing and worker creation; this header stays free of Windows, COM and libobs dependencies.
#pragma once

#include <string>
#include <vector>

namespace bx {
namespace audio_router_detail {

// Names are compared without case or spaces, so "NVIDIA Broadcast", "NVIDIABroadcast" and "nvidiabroadcast"
// are one word. UTF-8 bytes are left as they are; only ASCII case is folded.
inline std::string compact_lower(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
    out.push_back(static_cast<char>(c));
  }
  return out;
}

inline std::string ascii_lower(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return text;
}

inline std::string file_name_of(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

struct Router {
  const char* prefix;  // compact, lower case
  const char* name;    // display name
};

inline const Router kRouters[] = {
    {"voicemeeter", "Voicemeeter"},       {"steelseriessonar", "SteelSeries Sonar"},
    {"wavelink", "Wave Link"},            {"mixline", "Logitech MIXLINE"},
    {"nvidiabroadcast", "NVIDIA Broadcast"}, {"fxsound", "FxSound"},
    // Linux: both take what every program plays and play it again themselves.
    {"easyeffects", "EasyEffects"},       {"jamesdsp", "JamesDSP"},
};
// Deliberately absent: GoXLR and RODECaster mix in hardware, so their utilities do not replay other apps.
// Nahimic (NahimicSvc64.exe / Nahimic3.exe) and Dolby Access are APO enhancers on the output device, not
// processes that play every app again. An enhancer changes the sound; it does not double it.

}  // namespace audio_router_detail

// The lower-case file name a program is keyed by ("C:\\Games\\Discord.EXE" -> "discord.exe").
inline std::string audio_exe_key(const std::string& exe) {
  return audio_router_detail::ascii_lower(audio_router_detail::file_name_of(exe));
}

// Case-insensitive prefix match on the executable's file name, with spaces removed from both sides. The
// extension is irrelevant: "VoicemeeterPro.exe", "voicemeeter8x64.exe" and "C:\\Program Files\\Voicemeeter\\x.exe"
// all name a router. A program whose name merely contains a router word ("notwavelink.exe") does not.
inline bool audio_router_exe(const std::string& exe) {
  const std::string name =
      audio_router_detail::compact_lower(audio_router_detail::file_name_of(exe));
  for (const audio_router_detail::Router& router : audio_router_detail::kRouters) {
    if (name.rfind(router.prefix, 0) == 0) return true;
  }
  return false;
}

// The display name of a known router executable, empty when it is not one.
inline std::string audio_router_name(const std::string& exe) {
  const std::string name =
      audio_router_detail::compact_lower(audio_router_detail::file_name_of(exe));
  for (const audio_router_detail::Router& router : audio_router_detail::kRouters) {
    if (name.rfind(router.prefix, 0) == 0) return router.name;
  }
  return std::string();
}

// audiodg.exe is the Windows audio graph host, not an application. Only its exact basename matches;
// a path is ignored and lookalike names stay ordinary targets.
inline bool audio_windows_audio_host_exe(const std::string& exe) {
  return audio_exe_key(exe) == "audiodg.exe";
}

// BuffrX's own players and helpers: a clip must never record the result playing back in this product.
inline bool audio_own_exe(const std::string& exe) {
  std::string name = audio_exe_key(exe);
  if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0) name.resize(name.size() - 4);  // Linux has none
  return (name.rfind("buffrx-", 0) == 0 && name.size() > 7) || name == "obs-ffmpeg-mux" || name == "ffmpeg-mux";
}

enum class AudioTargetKind { allowed, own, windows_audio_host, virtual_mixer };

// The one target eligibility rule. A blocked target is never grouped, routed, selected for capture,
// retained as a root or handed to a worker.
inline AudioTargetKind audio_target_kind(const std::string& exe) {
  if (audio_own_exe(exe)) return AudioTargetKind::own;
  if (audio_windows_audio_host_exe(exe)) return AudioTargetKind::windows_audio_host;
  if (audio_router_exe(exe)) return AudioTargetKind::virtual_mixer;
  return AudioTargetKind::allowed;
}

inline bool audio_target_allowed(const std::string& exe) {
  return audio_target_kind(exe) == AudioTargetKind::allowed;
}

// The display name used when explaining a skipped target.
inline std::string audio_target_name(const std::string& exe) {
  switch (audio_target_kind(exe)) {
    case AudioTargetKind::own:
      return "BuffrX";
    case AudioTargetKind::windows_audio_host:
      return "Windows audio host";
    case AudioTargetKind::virtual_mixer:
      return audio_router_name(exe);
    case AudioTargetKind::allowed:
      break;
  }
  return std::string();
}

// Why a saved manual route is inactive, for the page and status to show until it is replaced. Empty for
// an allowed target.
inline std::string audio_target_inactive_reason(const std::string& exe) {
  switch (audio_target_kind(exe)) {
    case AudioTargetKind::own:
      return "This is BuffrX's own playback and cannot be captured as an app. Choose an output device instead.";
    case AudioTargetKind::windows_audio_host:
      return "This source is the Windows audio component, not an app. Choose an output device instead.";
    case AudioTargetKind::virtual_mixer:
      return "This source is " + audio_router_name(exe) +
             ", a virtual mixer that replays every app. Choose an output device instead.";
    case AudioTargetKind::allowed:
      break;
  }
  return std::string();
}

}  // namespace bx
