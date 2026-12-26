#include "encoder_choice.h"

#include <algorithm>

namespace bx {

std::string encoder_codec(const std::string& identifier) {
  if (identifier.find("av1") != std::string::npos) return "av1";
  if (identifier.find("hevc") != std::string::npos || identifier.find("h265") != std::string::npos) return "hevc";
  return "h264";
}

std::vector<std::string> encoder_candidates(const std::vector<std::string>& available, const std::string& codec,
                                            const std::string& encoder, const std::string& preferred_vendor) {
  // An id the codec does not name is H.264, as before: the same rule the host uses to read the running encoder.
  const std::string wanted = codec == "av1" || codec == "hevc" ? codec : std::string("h264");
  struct Candidate {
    std::string id;
    int preferred = 1;
    int rank = 100;
    int variant = 0;
  };
  std::vector<Candidate> candidates;
  for (const std::string& identifier : available) {
    // The FFmpeg-built encoders (software AV1 from SVT and libaom, the old ffmpeg NVENC wrapper) are not
    // candidates: a software AV1 encoder cannot keep up with a screen at 1440p120 on any CPU, and choosing one
    // for a card without AV1 hardware would make every clip stutter. Such a machine gets H.264 instead.
    // ffmpeg_vaapi and its kin are the graphics card on Linux, and the only way to an AMD one there.
    const bool vaapi = identifier.find("vaapi") != std::string::npos;
    if (!vaapi && identifier.rfind("ffmpeg_", 0) == 0) continue;
    if (!vaapi && identifier.find("nvenc") == std::string::npos && identifier.find("amf") == std::string::npos &&
        identifier.find("qsv") == std::string::npos && identifier != "obs_x264" &&
        identifier.find("av1") == std::string::npos) {
      continue;
    }
    if (encoder_codec(identifier) != wanted) continue;
    std::string vendor = "software";
    if (identifier.find("nvenc") != std::string::npos) vendor = "nvenc";
    else if (identifier.find("amf") != std::string::npos) vendor = "amf";
    else if (identifier.find("qsv") != std::string::npos) vendor = "qsv";
    else if (vaapi) vendor = "vaapi";
    if (encoder != "auto" && encoder != vendor) continue;
    const int rank = vendor == "nvenc" ? 0 : vendor == "amf" ? 1 : vendor == "qsv" ? 2 : vendor == "vaapi" ? 3 : 4;
    const bool texture = identifier.find("_tex") != std::string::npos;
    const bool is_preferred = (preferred_vendor == "nvidia" && vendor == "nvenc") ||
                              (preferred_vendor == "amd" && (vendor == "amf" || vaapi)) ||
                              (preferred_vendor == "intel" && (vendor == "qsv" || vaapi));
    const int preferred = is_preferred ? 0 : 1;
    // A texture encoder on another vendor's card cannot take the render device's textures: its
    // system-memory twin goes first. The render card's own texture encoder stays first.
    const int variant = vendor == "software" ? 0
                        : !preferred_vendor.empty() && !is_preferred ? (texture ? 1 : 0)
                                                                    : (texture ? 0 : 1);
    candidates.push_back({identifier, preferred, rank, variant});
  }
  // Best first: every one of them is tried in turn, so an encoder the driver refuses to create does not
  // leave the machine with none.
  std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
    if (a.preferred != b.preferred) return a.preferred < b.preferred;
    if (a.rank != b.rank) return a.rank < b.rank;
    return a.variant < b.variant;
  });
  std::vector<std::string> ids;
  for (const Candidate& candidate : candidates) ids.push_back(candidate.id);
  return ids;
}

}  // namespace bx
