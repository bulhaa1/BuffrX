// What travels on the pipe, the same on every system: a four-byte little-endian length, then that many bytes of JSON.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace bx {

// A frame is at most this big on either side; a longer length is a corrupt stream, not a message. A
// reply that lists a large library stays well under it, and the parser has its own budget for values.
constexpr uint32_t kMaxFrameBytes = 8u * 1024u * 1024u;

// The length a frame's four-byte header asks for, and whether the stream may carry it. One rule for both readers, so the
// mutation harness drives exactly what a lying length prefix meets.
inline bool frame_length(const unsigned char* header, uint32_t& length) {
  length = static_cast<uint32_t>(header[0]) | (static_cast<uint32_t>(header[1]) << 8) |
           (static_cast<uint32_t>(header[2]) << 16) | (static_cast<uint32_t>(header[3]) << 24);
  return length <= kMaxFrameBytes;
}
// One frame as it goes on the wire, header and body in one buffer: sent as two transfers they could be interleaved with a
// broadcast, and a reader would then see a length that belongs to the other message.
inline std::string frame_bytes(const std::string& payload) {
  const uint32_t length = static_cast<uint32_t>(payload.size());
  std::string frame(4 + payload.size(), '\0');
  for (int i = 0; i < 4; ++i) frame[i] = static_cast<char>((length >> (8 * i)) & 0xFF);
  if (!payload.empty()) std::memcpy(&frame[4], payload.data(), payload.size());
  return frame;
}

}  // namespace bx
