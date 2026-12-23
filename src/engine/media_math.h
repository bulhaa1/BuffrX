// The arithmetic behind media access, kept away from FFmpeg so it can be tested anywhere: the
// thumbnail box and the part of a file a trim will copy. No libobs, no FFmpeg, no file.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "audio_layout.h"
#include "media_color.h"
#include "session_store.h"

namespace bx {

// The thumbnail box: the source fitted inside a square box of the requested side, never upscaled,
// always even. A portrait source is limited by its height, not by its width.
void thumbnail_size(int source_width, int source_height, int target_width, int& out_width, int& out_height);

// The recording chunk length: clamped to 5..600 seconds, and rounded up to a whole number of the
// configured keyframe interval so a chunk boundary can land on a keyframe. The 5 second floor wins
// over alignment: a 3 second request with a 2 second interval gives 5, not 4.
int chunk_seconds_clamped(int requested, int keyframe_seconds);

// The chunks a requested window touches, as the range [first, last] of stored chunk indices. False
// when it touches none. Times are on the session's one clock (see session_store.h).
bool chunk_range_for_window(const std::vector<SessionChunk>& chunks, uint32_t start_ms, uint32_t end_ms,
                            size_t& first, size_t& last);

// A session time window as a stream copy: the chunk files in order, the cut inside the first and the
// end inside the last, in seconds local to those files. False when the window is empty or touches no
// chunk. A chunk's file time 0 is its indexed start_ms, so the cuts are good to about a keyframe.
struct ConcatPlan {
  std::vector<std::string> files;
  double start_in_first = 0.0;
  double end_in_last = 0.0;
};
bool concat_plan_for_range(const std::vector<SessionChunk>& chunks, uint32_t start_ms, uint32_t end_ms,
                           ConcatPlan& out);

// A Timeline range as a clip save: the published chunks that cover it, and where the copy starts inside
// the first and ends inside the last, in milliseconds from those files' own beginnings (a chunk's file
// time 0 is its indexed start_ms, so the cuts are good to about a keyframe).
struct TimelineSavePlan {
  std::vector<std::string> files;
  int64_t start_in_first_ms = 0;
  int64_t end_in_last_ms = 0;
  // Footage at the start of the asked range that the clip leaves out because a settings change (a rebuild of the encoders)
  // came after it: a stream copy cannot join two layouts, so the clip is the part in the layout that holds the range's end.
  int64_t cut_head_ms = 0;
  // Per file: the footage missing between it and the file before it (a pause: the game left, the disk guard, a
  // rebuild). 0 for the first file and for a join with no hole. The copy stitches across it, so the clip is shorter
  // than the range by the sum of these, and the save says so.
  std::vector<int64_t> gap_before_ms;
};
// Footage missing between two chunks for longer than this is a hole the clip skips over.
constexpr int64_t kSaveGapMs = 2000;

// Plans a save from a Timeline session. `available_end_ms` is where the newest published chunk ends, on
// the session's own clock: a range past it names "the newest moment is not saved yet" instead of being
// shortened, because those frames are still being written. A range that spans two epochs (the encoders were
// rebuilt) cannot be stream-copied whole: it plans the chunks of the last epoch in the range and reports the
// start it left out in `cut_head_ms`. An empty `files` carries `error`.
TimelineSavePlan timeline_save_plan(const SessionEntry& entry, int64_t start_ms, int64_t end_ms,
                                    int64_t available_end_ms, std::string& error);

// A frame rate or a time base, numerator over denominator. FFmpeg's AVRational has this shape; it is
// spelled here because this header is compiled by the tests, which link no FFmpeg at all.
struct Rational {
  int num = 0;
  int den = 0;
};

// Mastering display metadata available on a stream (SMPTE 2086:2014). Flags say which facts are
// present; rationals compare by value, never by their reduced spelling.
struct MasteringDisplayMetadata {
  Rational primaries[3][2];  // R, G, B chromaticity x and y
  Rational white_point[2];
  Rational min_luminance;
  Rational max_luminance;
  bool has_primaries = false;
  bool has_luminance = false;
};

// Content-light metadata available on a stream (CTA-861.3). All-zero values mean unspecified and
// compare the same as absent metadata.
struct ContentLightMetadata {
  unsigned max_cll = 0;
  unsigned max_fall = 0;
  bool present = false;
};

// What every chunk of one join must share for a stream copy: the video's codec, size, pixel format,
// frame rate and time base, the audio's sample rate and channel layout, the effective color tags and
// codec initialization. A settings change, a governor step or Performance mode rebuilding the
// encoders changes these, and two files that differ cannot be joined without re-encoding.
struct StreamSignature {
  int codec_id = 0;
  int width = 0;
  int height = 0;
  int pix_fmt = -1;
  Rational frame_rate;
  int sample_rate = 0;
  uint64_t channel_layout = 0;
  Rational time_base;
  int audio_streams = 0;  // a copy maps streams one to one, so a chunk with another track count cannot join
  // Effective color facts. Unknown stays a value of its own: two untagged SDR files remain
  // compatible, while a missing field never silently matches a known one.
  VideoColorInfo color;
  int chroma_location = 0;  // AVChromaLocation; 0 is AVCHROMA_LOC_UNSPECIFIED
  MasteringDisplayMetadata mastering;
  ContentLightMetadata content_light;
  // Codec initialization: profile/level and the copied sequence headers (SPS/PPS, AV1 sequence
  // header). Unknown profile/level keep FFmpeg's unknown sentinel so two untagged streams match.
  int profile = -99;  // AV_PROFILE_UNKNOWN
  int level = -99;    // AV_LEVEL_UNKNOWN
  std::vector<uint8_t> codec_extradata;
};
bool streams_compatible(const StreamSignature& a, const StreamSignature& b);
// Color layout only: bit depth, primaries, transfer, matrix, range, chroma location, mastering
// display metadata and content light metadata. Unknown matches only unknown.
bool streams_color_compatible(const StreamSignature& a, const StreamSignature& b);
// First file whose color facts differ from the last file's, or signatures.size() when they all
// share one color layout (also size when there are fewer than two). A mixed-color join may never
// be rescued by keeping the tail.
size_t first_stream_color_mismatch(const std::vector<StreamSignature>& signatures);
// Where the run of chunks that share the last chunk's stream begins, as an index (0 when they all do, or there are fewer than
// two). A save across a settings change copies from here.
// `rate_may_differ`: a join that rescales every packet into the first part's time base (an encoder controller frame-rate step, a
// Timeline save across one) does not compare the frame rate or the time base. Color, profile and geometry are still compared.
// Level and extradata bytes are skipped for rate-tolerant joins because an encoder can rewrite timing/level fields with its
// divisor (known gap: a non-timing header change under rate_may_differ is not distinguished).
size_t trailing_compatible_run(std::vector<StreamSignature> signatures, bool rate_may_differ = false);

// What the engine does once a recording chunk has closed. Decided on the engine's own thread, never
// inside libobs's "stop" signal: that signal runs on the output's own thread, and releasing the output
// or its encoders from there deadlocks the video pipeline or frees what the encode thread still uses.
enum class ChunkClosedAction { finish_single, rotate, close_session };
ChunkClosedAction chunk_closed_action(bool has_session, bool rotating);

// The sessions a byte budget must delete, oldest first, to bring the total to or under budget_bytes.
// A budget of zero means unlimited. Never returns the newest session or an unclosed one.
std::vector<size_t> retention_prune_order(const std::vector<SessionEntry>& entries, int64_t budget_bytes);

// The part of the file a trim will copy, clamped to what exists. False when nothing would be copied.
bool trim_range(double duration_seconds, double requested_start, double requested_length, double& start_seconds,
                double& length_seconds);

// The tail a clip save keeps. OBS's replay save always writes the whole ring; when that file runs
// longer than the request by more than `slack` seconds, the copy keeps the last `requested` seconds
// and starts at `start` (duration - requested). False when the file is already short enough to keep.
bool save_tail_start(double duration_seconds, double requested_seconds, double slack_seconds, double& start);
// How much longer than the request a saved file may be before it is cut. The ring always holds a little
// more than the length asked for (two seconds and a keyframe), so a request for the whole buffer is never
// cut: re-reading and rewriting every byte of a large file at the moment a game is running, to take two
// seconds off its front, was most of what a save cost. A shorter request is cut as before.
double save_trim_slack(bool whole_buffer);

// A clip's picture effects, chosen in the editor (ui/src/lib/look.ts). Nothing set leaves the file as it is.
struct ExportLook {
  std::string lut;    // base64url of n*n*n RGB bytes, red changing fastest: the editor's colour table
  double sharpen = 0.0, vignette = 0.0, blur = 0.0;  // 0..100
  double fade_in = 0.0, fade_out = 0.0;              // seconds of output
  bool fade_in_white = false, fade_out_white = false;
  std::vector<std::pair<double, double>> zooms;  // punch-ins, seconds of this clip's output
  std::string title;           // base64url PNG of the whole frame, drawn over the picture
  double title_seconds = 0.0;  // 0 keeps it up for the whole clip
};
bool export_has_look(const ExportLook& look);
// The colour table as a .cube file. Empty when the bytes are not a cube.
std::string export_cube_text(const std::vector<uint8_t>& table);
// A path as a filter option inside a filter chain: escaped once for the option, once for the graph.
std::string export_filter_path(const std::string& path);
// The matrix FFmpeg's scale filter takes for a source's YUV color matrix.
const char* export_lut_matrix(ColorMatrix matrix, int height);
// The pieces of the video chain, each ending in a comma or empty. `in_matrix` names the source's YUV matrix.
std::string export_lut_filter(const std::string& cube_path, const std::string& in_matrix);
std::string export_fill_filter(int width, int height);
// Sharpen, after the picture has its final size and before motion is blended.
std::string export_sharpen_filter(double sharpen);
// Punch-ins, vignette, title and fades, on the output's own clock; `length` is the clip's output seconds.
std::string export_finish_filters(const ExportLook& look, int width, int height, double length,
                                  const std::string& title_path);
// The same fades for the sound.
std::string export_audio_fades(const ExportLook& look, double length);

// One input of a join: a file, the parts of it to keep, and that clip's own edit. A job with more than
// one of these is a stitch; one is the same as the single-input fields above. Each input is re-encoded
// to the common target on its own, so its crop, colour, speed and volumes belong to it alone.
struct ExportInput {
  std::string input;
  double start = 0.0;
  double end = 0.0;
  std::vector<std::pair<double, double>> segments;
  int crop_x = 0, crop_y = 0, crop_width = 0, crop_height = 0;  // source pixels; width 0 means no crop
  ExportLook look;
  double speed = 1.0;
  std::vector<double> volumes;  // per audio track, 1.0 unchanged; 0 is silence, never a missing stream
};

// One editor export: a cut of one file, optionally cropped, scaled, compressed and re-mixed.
struct ExportJob {
  std::string input;
  std::string output;
  // Replace is ask-first in the editor: the new file is verified, the original is renamed aside, and
  // only then does the new file take its path. The aside file goes to the Recycle Bin.
  bool replace_original = false;
  // A saved copy must not overwrite a file created after the editor picked its name.
  bool fail_if_exists = false;
  double start = 0.0;       // seconds into the input
  double end = 0.0;         // seconds; 0 or past the end means "to the end"
  int crop_x = 0, crop_y = 0, crop_width = 0, crop_height = 0;  // source pixels; width 0 means no crop
  int out_width = 0, out_height = 0;  // 0 keeps the (cropped) size
  // Write square pixels: a preview copy of an anamorphic source (1440x1080 with SAR 4:3) must not
  // hand the browser a second stretch.
  bool square_pixels = false;
  // 0 keeps the source quality (a stream copy when nothing else changes); otherwise the share of the
  // source bitrate to aim for: Rewind's compress levels were 0.4, 0.65 and 0.9.
  double quality = 0.0;
  // Effects cannot be a stream copy, so any of them re-encodes the video.
  ExportLook look;
  // A picture that does not fill the frame sits on a blurred copy of itself instead of black bars.
  bool fill_blur = false;
  // A music file mixed under the whole video, at this share of its own level; "" adds none.
  std::string music;
  double music_volume = 1.0;
  // A share fit (share_math.h): the exact video rate to land under an upload limit, held to it rather
  // than allowed to peak above it. 0 leaves the rate to `quality`.
  int video_kbps = 0;
  // A sequence part's average rate, shared by every part; unlike video_kbps the peak is not held. 0 derives it.
  int rate_kbps = 0;
  int audio_kbps = 0;           // the AAC rate per track; 0 is 160 kbit/s
  // Playback speed: 2 plays twice as fast, so the clip is half as long. The bitrate is kept, so the
  // file is smaller by about the same factor. 1 leaves the timing alone.
  double speed = 1.0;
  std::vector<double> volumes;  // per audio track, 1.0 unchanged, 0 silences it; missing = 1.0
  // The parts of the input to keep, in seconds, joined in order. Empty means the one range
  // start..end. A cut in the editor is a split and a deleted part: what is left is this list.
  std::vector<std::pair<double, double>> segments;
  // A join. More than one entry means every part is re-encoded to a common target and then joined;
  // empty or one entry uses the single-input fields above.
  std::vector<ExportInput> inputs;
  // The common target of a join. 0 leaves it to the first input (size) or the source (rate).
  double fps = 0.0;
  int audio_rate = 0;
  int audio_channels = 0;
  // Force a codec ("h264"), and pin the encoder the first part chose, so every part carries the same
  // sequence headers and the join is a stream copy.
  std::string video_codec;
  std::string video_encoder;
  // Fit the picture inside the target and pad black, instead of stretching it.
  bool fit_pad = false;
  // Internal share-fit flag: write only the first audio stream (the recorded mix), never the stems.
  // It also ignores `volumes`, so the recorded mix is written untouched.
  bool mix_only = false;
  // "keep" preserves HDR with 10-bit output where possible; "sdr" converts HDR to SDR.
  std::string dynamic_range = "keep";
  // Internal Timeline preview job: fragmented MP4 for MediaSource, never a saved clip. Normal
  // exports leave this off and keep their own muxer settings.
  bool fragmented_preview = false;
  // A viewing copy for a page that cannot decode the original (media_preview.h). The engine picks its
  // size and codec and keeps HDR where it can; the other fields describe the SDR copy it falls back to.
  bool preview_copy = false;
};

// The input audio streams an export writes, in stream order. `audio_streams` holds every audio
// stream's index in the input; mix_only keeps the first one (the recorded mix) and drops the rest.
std::vector<int> export_audio_streams(const std::vector<int>& audio_streams, bool mix_only);

// The volume list an export applies: mix_only has no volume edits.
std::vector<double> export_volumes(const ExportJob& job);


// The audio layout a mix-only output carries: one track for the recorded mix when the source has
// any audio, none when it has no audio. A partial, imported or stale source layout never adds stems.
AudioLayout export_mix_only_layout(const AudioLayout& source, int audio_streams);

// The parts an export keeps, made usable: clamped to the file, in order, overlapping or touching parts
// merged, and parts too short to hold a frame dropped. An empty list in the job means start..end.
// `duration` 0 (unknown) leaves the ends unclamped. Empty when nothing is left to export.
std::vector<std::pair<double, double>> export_segments(const ExportJob& job, double duration);

// Whether the job draws on the picture at all (colour, effects or a title): such a save is SDR.
bool export_graded(const ExportJob& job);

// How long the export will be: the sum of its parts.
double segments_length(const std::vector<std::pair<double, double>>& segments);

// What an export has to do. A plain cut is a stream copy (no quality loss, seconds); a volume change
// keeps the video stream-copied and re-encodes only the audio; a crop, a scale or a compress
// re-encodes the video, and so does a cut that keeps more than one part: a copy can only start on a
// keyframe, and a join would show the frames before every cut. A single part whose start is not on a
// keyframe is re-encoded too, but that needs the file: media_export decides it.
enum class ExportPlan { copy, audio_only, reencode };
ExportPlan export_plan(const ExportJob& job);

// Whether the job plays the clip at another speed. A stream copy cannot retime, so it re-encodes the
// video; the audio's own rate is the only other thing that has to change.
bool export_retimed(const ExportJob& job);

// The clock a re-encoded video export runs on: `time_base` is shared by the encoder, the muxer's
// stream and the filter sink. A speed change without an explicit rate uses the 1/90000 clock the
// retime filter settles on, scales the nominal rate by the speed and asks for the filtered frame
// duration to be scaled too. An explicit `fps` keeps its existing fps filter and matching time base;
// a neutral job keeps the source's clock. `speed` is the speed the setpts filter prints (6 decimals),
// clamped to 0.25..4 when retimed, and 1 otherwise.
struct ExportVideoTiming {
  Rational time_base;
  Rational frame_rate;
  double speed = 1.0;
  bool retimed = false;
  bool explicit_fps = false;
  bool scale_duration = false;
};
ExportVideoTiming export_video_timing(const ExportJob& job, Rational source_time_base, Rational frame_rate);

// A filtered video frame's duration in encoder ticks after a retime: the filter scales PTS but not
// duration, and the sink and encoder already share the timing's time base, so this scales once.
int64_t export_frame_duration_ticks(int64_t sink_ticks, const ExportVideoTiming& timing);

// The audio half of a retime: `atempo` stages whose product is `speed`, each inside the 0.5..2 range
// every FFmpeg version accepts. Ends with a comma, and is empty at 1x. Clamped to 0.25..4.
std::string atempo_chain(double speed);

// The crop made legal for 4:2:0 video: inside the frame, even sizes and offsets, at least 16x16.
// False (and the full frame) when the requested rectangle is empty or outside the frame.
bool export_crop(int source_width, int source_height, int x, int y, int width, int height, int& out_x, int& out_y,
                 int& out_width, int& out_height);

// The video bitrate an export aims for: the source's bits per pixel kept for the output's pixels,
// times `quality` (1.0 when 0), clamped to 500 kbit/s .. 150 Mbit/s.
int export_video_kbps(int source_kbps, int source_pixels, int output_pixels, double quality);

// The one video bitrate every part of a sequence encodes at: the highest any of its clips would
// get alone ({kbps, pixels} per clip). Parts encoded at rates derived from their own sources carry
// different HRD bitrate values in their sequence headers, and a stream-copy join of unlike headers
// is refused (correctly) as unlike streams.
int stitch_rate_kbps(const std::vector<std::pair<int, int>>& sources, int output_pixels, double quality);

// True when the export's index goes first in the file. A share fit is played by Discord and by a browser
// before it has all arrived; a local save is read from the folder, so it writes the index once, at the end.
bool export_wants_faststart(const ExportJob& job);

// The muxer's movflags for an export, or empty for an ordinary local save. A fragmented preview
// job asks for MediaSource-compatible fragments (empty moov and moof-relative data offsets).
std::string export_movflags(const ExportJob& job);

// Maximum fragment duration in microseconds for a fragmented preview job; 0 for every other export.
int export_frag_duration_us(const ExportJob& job);

// The longest head an edit list may hide. Past this the keyframe is so far back that the copy is
// thrown away and the range re-encoded: a player that ignores edit lists would otherwise show it.
inline constexpr double kMaxEditHeadSeconds = 10.0;

// How much of a stream copy is footage the user cut away: the cut minus the keyframe the copy has to
// start on. 0 when the cut is within half a frame of that keyframe, NaN when it is further back than
// an edit list may hide.
double edit_head_seconds(double start, double keyframe_seconds, double frame_seconds);

// True when a stream-copy packet is past the out point. Video arrives in decode order and is cut on
// decode time: a reference frame past the out point can still be needed by an in-range B frame written
// after it, so cutting on presentation time loses that frame. `dts_seconds` is NaN when the packet has
// no decode time, then presentation time is used. Audio is cut on presentation time so it still ends
// exactly at the out point.
bool copy_packet_past_end(bool is_video, double pts_seconds, double dts_seconds, double end_seconds);

// How far a stream-copy join advances its output clock past one file, from that file's video
// presentation end and its longest stream end (seconds from the copy's origin in the file).
// Ordinary joins advance by the longest end. A video-aligned seam (a Timeline save's chunks)
// advances by the video end when one was seen: a chunk's audio tail, packetized past its last
// frame, would otherwise leave a hole before the next chunk's first frame. Both streams still
// shift by the same amount, so A/V sync inside a file is untouched.
double join_cursor_advance(double video_end_seconds, double all_streams_end_seconds, bool video_aligned);

// At a video-aligned seam the next file's first audio overlaps the tail just written. True when a
// packet lies mostly inside that written audio (all in one time base): it is left out, because
// writing it would squash it to no duration. INT64_MIN means nothing has been written yet.
bool join_audio_overlapped(int64_t pts, int64_t duration, int64_t written_end);

// The video encoders to try for an export of a clip that arrived as `source_codec` ("av1", "hevc",
// "h264", or anything else). An Original save keeps that codec; a share fit (`held`) is H.264 because
// that is what Discord takes. The H.264 chain is always the floor, so a machine with no encoder for
// the clip's own codec still saves.
std::vector<std::string> video_encoder_candidates(const std::string& source_codec, bool held);

// The nearest picture size AMD's first AV1 encoders (RX 7000) take without padding it: they code whole
// blocks of 64x16 and fill the rest with black. {0, 0} when that would change the picture's shape by more
// than one part in a hundred. A viewing copy may be this size; an export keeps the size that was asked for.
std::pair<int, int> amf_av1_size(int width, int height);

// AV1 levels in a packet's sequence header OBUs. OBS's NVENC AV1 declares level 7.3, which libaom (the
// runtime FFmpeg's one software AV1 decoder) treats as undefined: it refuses the whole stream.
// `av1_level` is the first operating point's seq_level_idx (23 is 7.3, 31 unconstrained), -1 when the
// packet has no sequence header or it is malformed. `av1_unconstrain_level` rewrites every 7.x level
// (20-23) to 31 in place - the same number of bits, so nothing else moves - and says whether it did.
// Every OBU and every bit is bounds checked; a malformed packet is left as it is.
int av1_level(const uint8_t* data, size_t size);
bool av1_unconstrain_level(uint8_t* data, size_t size);

// A live level meter's next displayed value: rises instantly to the fresh sample, falls smoothly
// toward it, and never leaves 0..1. `previous` is what is on screen, `next` the fresh sample.
float smooth_level(float previous, float next, double dt_seconds);

// The GPU's own decoder for a codec as `MediaDetails::video_codec` spells it, or "" when the runtime
// has none: a name it has no decoder for keeps the software path rather than a guess.
std::string hardware_decoder_name(const std::string& codec_name);

// A test switch, never a setting: BUFFRX_TEST_REFUSE_ENCODER="nvenc,cuvid,cuda" makes every codec or
// device whose name contains one of those words count as missing, which is how a PC without that card is
// imitated. The recorder reads the same variable (obs_host.cpp).
bool name_is_refused(const std::string& list, const std::string& name);
bool media_name_refused(const std::string& name);

// A viewing copy's frame (media_preview.h): the source's displayed shape with square pixels, no longer than `longest` on
// its long side, both sides even.
std::pair<int, int> preview_copy_size(int width, int height, double sample_aspect_ratio, int longest = 2560);

}  // namespace bx
