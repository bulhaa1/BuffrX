// The graphics card's video hardware as FFmpeg reaches it through the system's own interface, whatever the vendor: Direct3D on
// Windows, VA-API on Linux. NVIDIA's own interface (CUDA, NVENC) is the same on both systems and is not here.
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/pixfmt.h>
}

#include <string>

namespace bx {

const char* card_decode_name();      // "d3d11va", "vaapi": for the log, and for BUFFRX_TEST_REFUSE names
AVPixelFormat card_decode_format();  // what its frames are
// A card whose driver decodes `codec`, in ten bits when `deep`; null when there is none. Kept for the process: not the
// caller's to release.
AVBufferRef* card_decode_device(AVCodecID codec, bool deep);

const char* card_encoder_suffix();   // "_d3d12va", "_vaapi": how FFmpeg's encoder names end
AVPixelFormat card_encode_format();  // what those encoders take
// A card that encodes `codec`, in ten bits when `deep`; the same rules as card_decode_device.
AVBufferRef* card_encode_device(AVCodecID codec, bool deep);
void card_encoder_options(AVCodecContext* encoder);  // what this card's driver needs set before the encoder opens

#ifndef _WIN32
// Whether a VA-API card is to encode with its fixed-function block: the other way, which FFmpeg and OBS take by themselves, runs on the
// shader units the game needs. `card` is the render node's path. Asked of each card once.
bool card_low_power_encoder(const std::string& card, const std::string& codec, bool deep);
#endif

}  // namespace bx
