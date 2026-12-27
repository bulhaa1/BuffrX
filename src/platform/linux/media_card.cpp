#include "../../engine/media_card.h"

#include <drm/drm.h>
#include <drm/i915_drm.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <va/va.h>

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
}

#include "../../shared/fs.h"
#include "platform_math.h"

namespace bx {
namespace {

// Every card's render node, opened once: opening one is most of a decoder's cost. A card without a VA-API driver (NVIDIA's own
// has none) is left out.
const std::vector<AVBufferRef*>& cards() {
  static const std::vector<AVBufferRef*> found = [] {
    std::vector<AVBufferRef*> opened;
    for (int node = 128; node < 136; ++node) {
      const std::string path = "/dev/dri/renderD" + std::to_string(node);
      AVBufferRef* made = nullptr;
      if (fs::exists(path) && av_hwdevice_ctx_create(&made, AV_HWDEVICE_TYPE_VAAPI, path.c_str(), nullptr, 0) >= 0) opened.push_back(made);
    }
    return opened;
  }();
  return found;
}

VADisplay display_of(const AVBufferRef* card) {
  return static_cast<const AVVAAPIDeviceContext*>(reinterpret_cast<const AVHWDeviceContext*>(card->data)->hwctx)->display;
}

// Intel's fixed-function encoder keeps to a bit rate with the help of firmware (HuC), which the kernel does not load on every card.
// Only i915 reports this via I915_PARAM_HUC_STATUS; newer Intel drivers (xe) and AMD (amdgpu) do not require that ioctl.
bool rate_firmware_runs(const std::string& card) {
  const int node = ::open(card.c_str(), O_RDWR | O_CLOEXEC);
  if (node < 0) return false;
  char name[16] = "";
  drm_version version{};
  version.name = name;
  version.name_len = sizeof(name) - 1;
  int huc_status = 0;
  bool ok = false;
  if (::ioctl(node, DRM_IOCTL_VERSION, &version) == 0) {
    if (std::strcmp(name, "i915") == 0) {
      drm_i915_getparam_t ask{};
      ask.param = I915_PARAM_HUC_STATUS;
      ask.value = &huc_status;
      if (::ioctl(node, DRM_IOCTL_I915_GETPARAM, &ask) != 0) huc_status = 0;
    }
    ok = vaapi_rate_firmware_ok(name, huc_status);
  }
  ::close(node);
  return ok;  // i915: >= 1 (2: for pictures without copy protection, which these are)
}

bool has_entry(const AVBufferRef* card, VAProfile profile, std::initializer_list<VAEntrypoint> wanted) {
  VADisplay display = display_of(card);
  std::vector<VAEntrypoint> entries(static_cast<size_t>(std::max(1, vaMaxNumEntrypoints(display))));
  int count = 0;
  if (vaQueryConfigEntrypoints(display, profile, entries.data(), &count) != VA_STATUS_SUCCESS) return false;
  entries.resize(static_cast<size_t>(std::max(0, count)));
  return std::find_first_of(entries.begin(), entries.end(), wanted.begin(), wanted.end()) != entries.end();
}

// The first card that can: a laptop's first card may be too old for AV1 when its second is not.
AVBufferRef* card_with(VAProfile profile, std::initializer_list<VAEntrypoint> wanted) {
  for (AVBufferRef* card : cards()) {
    if (has_entry(card, profile, wanted)) return card;
  }
  return nullptr;
}

}  // namespace

const char* card_decode_name() { return "vaapi"; }
AVPixelFormat card_decode_format() { return AV_PIX_FMT_VAAPI; }

AVBufferRef* card_decode_device(AVCodecID codec, bool deep) {
  if (codec == AV_CODEC_ID_H264 && !deep) return card_with(VAProfileH264High, {VAEntrypointVLD});
  if (codec == AV_CODEC_ID_HEVC) return card_with(deep ? VAProfileHEVCMain10 : VAProfileHEVCMain, {VAEntrypointVLD});
  if (codec == AV_CODEC_ID_AV1) return card_with(VAProfileAV1Profile0, {VAEntrypointVLD});
  return nullptr;
}

const char* card_encoder_suffix() { return "_vaapi"; }
AVPixelFormat card_encode_format() { return AV_PIX_FMT_VAAPI; }

// Asked for each codec by itself: a driver may encode AV1 and no H.264 (stock Mesa on Fedora and openSUSE).
AVBufferRef* card_encode_device(AVCodecID codec, bool deep) {
  const auto with = [](VAProfile profile) { return card_with(profile, {VAEntrypointEncSlice, VAEntrypointEncSliceLP}); };
  if (codec == AV_CODEC_ID_H264 && !deep) return with(VAProfileH264High);
  if (codec == AV_CODEC_ID_HEVC) return with(deep ? VAProfileHEVCMain10 : VAProfileHEVCMain);
  if (codec == AV_CODEC_ID_AV1) return with(VAProfileAV1Profile0);
  return nullptr;
}

bool card_low_power_encoder(const std::string& card, const std::string& codec, bool deep) {
  static std::mutex one_at_a_time;
  static std::map<std::string, bool> known;
  std::lock_guard<std::mutex> lock(one_at_a_time);
  const VAProfile profile = codec == "av1"    ? VAProfileAV1Profile0
                            : codec == "hevc" ? (deep ? VAProfileHEVCMain10 : VAProfileHEVCMain)
                                              : VAProfileH264High;
  const std::string key = card + "|" + std::to_string(static_cast<int>(profile));
  if (const auto found = known.find(key); found != known.end()) return found->second;
  bool& use = known[key];
  AVBufferRef* device = nullptr;
  if (av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, card.c_str(), nullptr, 0) < 0) return use;
  if (has_entry(device, profile, {VAEntrypointEncSliceLP})) {
    VAConfigAttrib rates{VAConfigAttribRateControl, 0};
    constexpr unsigned needed = VA_RC_CBR | VA_RC_VBR | VA_RC_CQP;
    use = !has_entry(device, profile, {VAEntrypointEncSlice}) ||
          (vaGetConfigAttributes(display_of(device), profile, VAEntrypointEncSliceLP, &rates, 1) == VA_STATUS_SUCCESS &&
           rates.value != VA_ATTRIB_NOT_SUPPORTED && (rates.value & needed) == needed && rate_firmware_runs(card));
  }
  av_buffer_unref(&device);
  return use;
}

// Newer Intel cards have only the fixed-function ("low power") encoder, and FFmpeg looks for the other one unless told.
void card_encoder_options(AVCodecContext* encoder) {
  if (!encoder->hw_frames_ctx || !encoder->codec) return;
  // The card the frames are on, which need not be the first one.
  const auto* frames = reinterpret_cast<const AVHWFramesContext*>(encoder->hw_frames_ctx->data);
  const AVBufferRef* device = frames->device_ref;
  const bool deep_hevc = encoder->profile == AV_PROFILE_HEVC_MAIN_10 || frames->sw_format == AV_PIX_FMT_P010;
  const VAProfile profile = encoder->codec->id == AV_CODEC_ID_AV1    ? VAProfileAV1Profile0
                            : encoder->codec->id == AV_CODEC_ID_HEVC ? (deep_hevc ? VAProfileHEVCMain10 : VAProfileHEVCMain)
                                                                     : VAProfileH264High;
  if (!has_entry(device, profile, {VAEntrypointEncSlice}) && has_entry(device, profile, {VAEntrypointEncSliceLP})) {
    av_opt_set_int(encoder->priv_data, "low_power", 1, 0);
  }
}

}  // namespace bx
