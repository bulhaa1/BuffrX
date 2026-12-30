// The arithmetic and the text behind sharing a clip, kept away from the network and from FFmpeg so it
// can be tested anywhere: how a clip is made to fit a chat's upload limit, which addresses a clip may
// be posted to, and the parts of a webhook post that are not the file itself.
//
// Sharing is a user-pressed outbound request (AGENTS.md, Private): the destination is one the user
// pasted, checked here before anything is sent, and nothing listens for a connection.
#pragma once

#include <cstdint>
#include <string>

namespace bx {

// A limit in MiB as Discord counts it, in bytes. Zero or less means Discord's free default (20 MiB);
// anything above 500 MiB (Nitro's) is capped there.
int64_t share_limit_bytes(int limit_mib);

// One AAC track at 128 kbit/s: the mix, which is the track Discord's player plays.
inline constexpr int kShareAudioKbps = 128;

// How a clip is sent so it fits under `limit_bytes`.
struct ShareFit {
  bool fits = false;     // false: even the smallest picture would be under the floor rate
  bool copy = false;     // the file already fits and is sent as it is
  int width = 0;         // the picture sent, even, never larger than the source
  int height = 0;
  int video_kbps = 0;    // the rate to encode at; 0 for a copy
  int audio_kbps = 0;    // one track (the mix, track 1: the one Discord's player plays)
};

// The largest picture whose floor rate the budget still covers: 1440p, 1080p, 720p, 540p, 480p, 360p,
// on the clip's short side so a portrait clip stays portrait, never scaled up. The budget keeps 8%
// headroom for the container and the encoder's overshoot.
ShareFit share_fit(double duration_seconds, int64_t source_bytes, int source_width, int source_height,
                   int64_t limit_bytes);

// The next smaller picture in the same ladder, for a second attempt after an encoder refused the rate it
// was asked for: a rate below what the picture costs is ignored rather than honoured, so stepping the
// picture down is the only thing that makes a clip smaller. Same rates, same aspect, never larger than
// `fit`; width and height stay 0 when the ladder has no step left.
ShareFit share_fit_smaller(const ShareFit& fit);

// A fit that must re-encode even when the file's own bytes already fit the cap: the same arithmetic
// as share_fit, never its copy shortcut.
ShareFit share_fit_reencode(double duration_seconds, int source_width, int source_height, int64_t limit_bytes);

// A copy for a social site (share_sites.h). They take an H.264 MP4 of up to 1080p and 60 frames a second; newer codecs,
// HDR and larger pictures are refused by some of them. 480 MiB stays under X's 512 MB for a free account.
inline constexpr int kShareSiteLimitMib = 480;
inline constexpr int kShareSiteShortSide = 1080;
inline constexpr int kShareSiteLongSide = 1920;  // an ultrawide or upright picture counts by its long side too
inline constexpr double kShareSiteFps = 60.0;
// True when the clip's own picture can go to such a site without a new encode. `fps` 0 means it is not known.
bool share_site_ready(const std::string& video_codec, int width, int height, double fps, bool hdr);
// The re-encode for a clip that is not ready: share_fit's, never above 1080p nor a rate a 1080p60 game needs.
ShareFit share_site_fit(double duration_seconds, int source_width, int source_height, int64_t limit_bytes);

// An explicit Discord fit separates the three decisions: whether the bytes fit, whether the file
// carries stems to drop, and whether its video can be copied into an MP4 without re-encoding.
// Original bytes are sent unchanged only when the file fits and has at most one audio stream.
bool share_has_stems(int audio_streams);
bool share_video_copyable(const std::string& video_codec);
enum class ShareFitAction { copy, remux, reencode };
ShareFitAction share_fit_action(bool fits_limit, int audio_streams, bool video_copyable);

// True only for a screenshot path the share sheet recognises as an image. An explicit fit may send
// a recognised screenshot as it is when it fits; an unreadable clip is never assumed to be one.
bool share_is_image_path(const std::string& path);

// An explicit fit trusts the media probe only when it succeeded and counted every audio stream.
// An unknown count (-1) never becomes "no audio" and never passes the file through untouched.
bool share_probe_trusted(bool probe_ok, int audio_stream_count);

// True only for Discord's own webhook address: https, discord.com / ptb / canary / discordapp.com on the
// default port, /api[/vN]/webhooks/<digits>/<token>, and nothing else around it - no credentials, no
// query, no path walk, no spaces.
bool discord_webhook_valid(const std::string& url);
// Full webhook id, without its token; empty for an invalid address.
std::string discord_webhook_id(const std::string& url);
// "webhook …5678": enough to recognise which one is set, never the token. "" for an invalid address.
std::string discord_webhook_hint(const std::string& url);

// The webhook's payload_json part: the message, with every mention disabled so a clip named after
// @everyone pings nobody.
std::string discord_payload_json(const std::string& content);
// The multipart body around the streamed file: the payload part and the file part's header, then the
// closing boundary. A quote or a line break in the file name is replaced, so it cannot end the header.
std::string multipart_head(const std::string& boundary, const std::string& payload_json, const std::string& filename);
std::string multipart_tail(const std::string& boundary);

}  // namespace bx
