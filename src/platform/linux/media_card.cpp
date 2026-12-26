#include "../../engine/media_card.h"

#include <va/va.h>

#include <algorithm>
#include <initializer_list>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
}

#include "../../shared/fs.h"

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

bool has_entry(const AVBufferRef* card, VAProfile profile, std::initializer_list<VAEntrypoint> wanted) {
  const auto* context = reinterpret_cast<const AVHWDeviceContext*>(card->data);
  VADisplay display = static_cast<const AVVAAPIDeviceContext*>(context->hwctx)->display;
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

// Any card that encodes H.264: one that cannot also encode the codec asked for refuses it when the encoder opens, and the
// next name on the list is tried.
AVBufferRef* card_encode_device() {
  static AVBufferRef* const device = card_with(VAProfileH264High, {VAEntrypointEncSlice, VAEntrypointEncSliceLP});
  return device;
}

// Newer Intel cards have only the fixed-function ("low power") encoder, and FFmpeg looks for the other one unless told.
void card_encoder_options(AVCodecContext* encoder) {
  AVBufferRef* device = card_encode_device();
  if (!device || !encoder->codec) return;
  const VAProfile profile = encoder->codec->id == AV_CODEC_ID_AV1    ? VAProfileAV1Profile0
                            : encoder->codec->id == AV_CODEC_ID_HEVC ? VAProfileHEVCMain
                                                                     : VAProfileH264High;
  if (!has_entry(device, profile, {VAEntrypointEncSlice}) && has_entry(device, profile, {VAEntrypointEncSliceLP})) {
    av_opt_set_int(encoder->priv_data, "low_power", 1, 0);
  }
}

}  // namespace bx
