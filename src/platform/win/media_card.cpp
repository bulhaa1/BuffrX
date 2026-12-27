#include "../../engine/media_card.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <string>
#include <vector>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

namespace bx {
namespace {

// The decode profiles of the codecs BuffrX records, as Microsoft's headers define them. Written out here
// because the pinned SDK headers do not all carry AV1's.
constexpr GUID kDecodeH264 = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr GUID kDecodeHevcMain = {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
constexpr GUID kDecodeHevcMain10 = {0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};
constexpr GUID kDecodeAv1Profile0 = {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};

// The first card whose driver says it decodes `profile`. A laptop's first card may be too old for AV1 when
// its second is not. Cards are opened as they are needed and kept: opening one is most of a decoder's cost.
// shortcut: a card that is reset stays dead here until the process ends, and its files decode in software.
// Media work runs in short processes; open it again here if a long-lived one ever decodes.
AVBufferRef* decode_device(const GUID& profile, DXGI_FORMAT format) {
  static std::vector<AVBufferRef*> cards;
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return nullptr;
  AVBufferRef* found = nullptr;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT index = 0; !found && factory->EnumAdapters1(index, &adapter) == S_OK; ++index) {
    DXGI_ADAPTER_DESC1 description{};
    const bool real = SUCCEEDED(adapter->GetDesc1(&description)) && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
    adapter->Release();
    if (index == cards.size()) {
      AVBufferRef* made = nullptr;
      if (real) av_hwdevice_ctx_create(&made, AV_HWDEVICE_TYPE_D3D11VA, std::to_string(index).c_str(), nullptr, 0);
      cards.push_back(made);
    }
    if (!cards[index]) continue;
    const auto* context = reinterpret_cast<const AVHWDeviceContext*>(cards[index]->data);
    ID3D11VideoDevice* video = static_cast<const AVD3D11VADeviceContext*>(context->hwctx)->video_device;
    BOOL taken = FALSE;
    if (video && SUCCEEDED(video->CheckVideoDecoderFormat(&profile, format, &taken)) && taken) found = cards[index];
  }
  factory->Release();
  return found;
}

}  // namespace

const char* card_decode_name() { return "d3d11va"; }
AVPixelFormat card_decode_format() { return AV_PIX_FMT_D3D11; }

AVBufferRef* card_decode_device(AVCodecID codec, bool deep) {
  const GUID* profile = nullptr;
  if (codec == AV_CODEC_ID_H264 && !deep) profile = &kDecodeH264;
  if (codec == AV_CODEC_ID_HEVC) profile = deep ? &kDecodeHevcMain10 : &kDecodeHevcMain;
  if (codec == AV_CODEC_ID_AV1) profile = &kDecodeAv1Profile0;
  return profile ? decode_device(*profile, deep ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12) : nullptr;
}

const char* card_encoder_suffix() { return "_d3d12va"; }
AVPixelFormat card_encode_format() { return AV_PIX_FMT_D3D12; }

// One Direct3D device for all: the encoder says itself what it cannot do.
AVBufferRef* card_encode_device(AVCodecID, bool) {
  static AVBufferRef* const device = [] {
    AVBufferRef* made = nullptr;
    return av_hwdevice_ctx_create(&made, AV_HWDEVICE_TYPE_D3D12VA, nullptr, nullptr, 0) >= 0 ? made : nullptr;
  }();
  return device;
}

void card_encoder_options(AVCodecContext*) {}

}  // namespace bx
