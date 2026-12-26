#include "../../engine/screenshot.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

#include <memory>

#include "../../shared/files.h"
#include "../../shared/fs.h"

namespace bx {

bool encode_image(const uint8_t* bgra, int width, int height, const std::string& path, bool jpeg, std::string& error) {
  error = "no image data";
  if (!bgra || width <= 0 || height <= 0) return false;
  error = "the image could not be encoded";
  const AVCodec* codec = avcodec_find_encoder(jpeg ? AV_CODEC_ID_MJPEG : AV_CODEC_ID_PNG);
  const auto free_context = [](AVCodecContext* p) { avcodec_free_context(&p); };
  const auto free_frame = [](AVFrame* p) { av_frame_free(&p); };
  const auto free_packet = [](AVPacket* p) { av_packet_free(&p); };
  const std::unique_ptr<AVCodecContext, decltype(free_context)> encoder(codec ? avcodec_alloc_context3(codec) : nullptr);
  const std::unique_ptr<AVFrame, decltype(free_frame)> frame(av_frame_alloc());
  const std::unique_ptr<AVPacket, decltype(free_packet)> packet(av_packet_alloc());
  if (!encoder || !frame || !packet) return false;
  const AVPixelFormat format = jpeg ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_RGB24;
  encoder->width = frame->width = width;
  encoder->height = frame->height = height;
  encoder->pix_fmt = format;
  frame->format = format;
  encoder->time_base = {1, 1};
  if (jpeg) {
    // Full range and the BT.601 matrix are what a JPEG means; quantiser 2 is FFmpeg's best, about quality 95.
    encoder->color_range = frame->color_range = AVCOL_RANGE_JPEG;
    encoder->colorspace = AVCOL_SPC_BT470BG;
    encoder->flags |= AV_CODEC_FLAG_QSCALE;
    encoder->global_quality = frame->quality = 2 * FF_QP2LAMBDA;
  }
  if (avcodec_open2(encoder.get(), codec, nullptr) < 0 || av_frame_get_buffer(frame.get(), 0) < 0) return false;
  SwsContext* scale = sws_getContext(width, height, AV_PIX_FMT_BGRA, width, height, format, SWS_POINT | SWS_ACCURATE_RND, nullptr,
                                     nullptr, nullptr);
  if (!scale) return false;
  const int* matrix = sws_getCoefficients(SWS_CS_ITU601);
  sws_setColorspaceDetails(scale, matrix, 1, matrix, 1, 0, 1 << 16, 1 << 16);
  const uint8_t* const from[] = {bgra};
  const int stride[] = {width * 4};
  const bool scaled = sws_scale(scale, from, stride, 0, height, frame->data, frame->linesize) == height;
  sws_freeContext(scale);
  if (!scaled || avcodec_send_frame(encoder.get(), frame.get()) < 0 || avcodec_receive_packet(encoder.get(), packet.get()) < 0) return false;
  if (write_file_atomic(path, std::string(reinterpret_cast<const char*>(packet->data), static_cast<size_t>(packet->size)))) return true;
  error = "could not open the output file";
  return false;
}

}  // namespace bx
