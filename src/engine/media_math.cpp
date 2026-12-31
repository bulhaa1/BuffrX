#include "media_math.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <numeric>

namespace bx {

bool luma_is_black(const uint8_t* plane, int stride, int width, int height, int depth, int shift) {
  if (!plane || depth < 8) return false;
  const int limit = 20 << (depth - 8);
  for (int y = 0; y < height; y += 16) {
    const uint8_t* row = plane + static_cast<ptrdiff_t>(y) * stride;
    for (int x = 0; x < width; x += 16) {
      const int value = depth == 8 ? row[x] : (row[x * 2] | row[x * 2 + 1] << 8) >> shift;
      if (value > limit) return false;
    }
  }
  return true;
}

void thumbnail_size(int source_width, int source_height, int target_width, int& out_width, int& out_height) {
  if (source_width <= 0 || source_height <= 0 || target_width <= 0) {
    out_width = 0;
    out_height = 0;
    return;
  }
  // Fit the source inside a square box whose side is the target width: a portrait clip is limited by
  // its height, not by its width, or a 1080x1920 source would come back 320x568 and overflow the box.
  // Never upscale: a small clip gets its own size back rather than a blurry enlargement.
  const int longest = std::max(source_width, source_height);
  const double scale = std::min(1.0, static_cast<double>(target_width) / static_cast<double>(longest));
  const int width = static_cast<int>(std::lround(static_cast<double>(source_width) * scale));
  const int height = static_cast<int>(std::lround(static_cast<double>(source_height) * scale));
  // Encoders want even dimensions; the thumbnail is small, so one pixel of rounding is invisible.
  out_width = std::max(2, width - (width % 2));
  out_height = std::max(2, height - (height % 2));
}

bool trim_range(double duration_seconds, double requested_start, double requested_length, double& start_seconds,
                double& length_seconds) {
  start_seconds = 0.0;
  length_seconds = 0.0;
  if (duration_seconds <= 0.0 || requested_length <= 0.0) return false;
  const double start = std::max(0.0, std::min(requested_start, duration_seconds));
  const double remaining = duration_seconds - start;
  const double length = std::min(requested_length, remaining);
  // A sliver shorter than a frame is not a clip.
  if (length < 0.05) return false;
  start_seconds = start;
  length_seconds = length;
  return true;
}

std::vector<std::pair<double, double>> export_segments(const ExportJob& job, double duration) {
  // A part shorter than this holds no frame at 60 fps worth keeping, and a gap shorter than it is a
  // slip of the mouse, not a cut.
  constexpr double kShortest = 0.05;
  std::vector<std::pair<double, double>> parts = job.segments;
  if (parts.empty()) parts.emplace_back(job.start, job.end > 0.0 ? job.end : (duration > 0.0 ? duration : 0.0));
  std::vector<std::pair<double, double>> clean;
  for (auto [from, to] : parts) {
    if (!std::isfinite(from) || !std::isfinite(to)) continue;
    from = std::max(0.0, from);
    if (duration > 0.0) to = std::min(to, duration);
    if (to - from >= kShortest) clean.emplace_back(from, to);
  }
  std::sort(clean.begin(), clean.end());
  std::vector<std::pair<double, double>> merged;
  for (const auto& part : clean) {
    if (!merged.empty() && part.first <= merged.back().second + kShortest) {
      merged.back().second = std::max(merged.back().second, part.second);
    } else {
      merged.push_back(part);
    }
  }
  return merged;
}

double segments_length(const std::vector<std::pair<double, double>>& segments) {
  double total = 0.0;
  for (const auto& part : segments) total += std::max(0.0, part.second - part.first);
  return total;
}

bool export_has_look(const ExportLook& look) {
  return !look.lut.empty() || look.sharpen > 0.0 || look.vignette > 0.0 || look.blur > 0.0 || look.fade_in > 0.0 ||
         look.fade_out > 0.0 || !look.zooms.empty() || !look.title.empty();
}

bool export_graded(const ExportJob& job) {
  return export_has_look(job.look);
}

std::string export_cube_text(const std::vector<uint8_t>& table) {
  int size = 2;
  while (size < 65 && static_cast<size_t>(size) * size * size * 3 < table.size()) ++size;
  if (static_cast<size_t>(size) * size * size * 3 != table.size()) return {};
  std::string text = "LUT_3D_SIZE " + std::to_string(size) + "\n";
  char line[64];
  for (size_t i = 0; i < table.size(); i += 3) {
    std::snprintf(line, sizeof(line), "%.6f %.6f %.6f\n", table[i] / 255.0, table[i + 1] / 255.0, table[i + 2] / 255.0);
    text += line;
  }
  return text;
}

std::string export_filter_path(const std::string& path) {
  const auto escape = [](const std::string& text, const char* special) {
    std::string out;
    for (char c : text) {
      if (std::strchr(special, c)) out += '\\';
      out += c;
    }
    return out;
  };
  std::string slashed = path;
  std::replace(slashed.begin(), slashed.end(), '\\', '/');
  return escape(escape(slashed, "\\':"), "\\'[],;");
}

const char* export_lut_matrix(ColorMatrix matrix, int height) {
  switch (matrix) {
    case ColorMatrix::bt709:
      return "bt709";
    case ColorMatrix::bt601_525:
    case ColorMatrix::bt601_625:
      return "bt601";
    case ColorMatrix::bt2020_ncl:
    case ColorMatrix::bt2020_cl:
      return "bt2020";
    case ColorMatrix::fcc:
      return "fcc";
    case ColorMatrix::smpte240m:
      return "smpte240m";
    default:
      return height >= 720 ? "bt709" : "bt601";
  }
}

std::string export_lut_filter(const std::string& cube_path, const std::string& in_matrix) {
  if (cube_path.empty()) return {};
  return "scale=in_color_matrix=" + in_matrix + ",format=gbrp,lut3d=file=" + export_filter_path(cube_path) +
         ":interp=trilinear,scale=out_color_matrix=" + in_matrix + ":out_range=tv,format=yuv420p,";
}

std::string export_fill_filter(int width, int height) {
  const std::string size = std::to_string(width) + ":" + std::to_string(height);
  return "split[fa][fb];[fa]scale=" + size + ":force_original_aspect_ratio=increase,crop=" + size +
         ",gblur=sigma=24[fbg];[fb]scale=" + size +
         ":force_original_aspect_ratio=decrease:force_divisible_by=2:flags=lanczos[ffg];"
         "[fbg][ffg]overlay=(W-w)/2:(H-h)/2:format=auto,";
}

std::string export_sharpen_filter(double sharpen) {
  if (sharpen <= 0.0) return {};
  char text[64];
  std::snprintf(text, sizeof(text), "unsharp=5:5:%.3f,", std::min(100.0, sharpen) / 100.0 * 1.5);
  return text;
}

namespace {

std::string fades(const ExportLook& look, double length, const char* filter, bool colour) {
  std::string chain;
  char text[96];
  if (look.fade_in > 0.0) {
    std::snprintf(text, sizeof(text), "%s=t=in:st=0:d=%.3f%s,", filter, std::min(look.fade_in, length),
                  colour ? (look.fade_in_white ? ":c=white" : ":c=black") : "");
    chain += text;
  }
  if (look.fade_out > 0.0) {
    const double span = std::min(look.fade_out, length);
    std::snprintf(text, sizeof(text), "%s=t=out:st=%.3f:d=%.3f%s,", filter, std::max(0.0, length - span), span,
                  colour ? (look.fade_out_white ? ":c=white" : ":c=black") : "");
    chain += text;
  }
  return chain;
}

}  // namespace

std::string export_finish_filters(const ExportLook& look, int width, int height, double length,
                                  const std::string& title_path) {
  std::string chain;
  char text[160];
  const std::string size = std::to_string(width) + ":" + std::to_string(height);
  std::string when;
  for (const auto& [from, to] : look.zooms) {
    if (!(to > from)) continue;
    std::snprintf(text, sizeof(text), "%sbetween(t,%.3f,%.3f)", when.empty() ? "" : "+", from, to);
    when += text;
  }
  if (!when.empty()) {
    // 1.35 is the editor's ZOOM_SCALE.
    const int wide = static_cast<int>(std::lround(width * 1.35)) & ~1;
    const int tall = static_cast<int>(std::lround(height * 1.35)) & ~1;
    chain += "split[za][zb];[zb]scale=" + std::to_string(wide) + ":" + std::to_string(tall) + ":flags=bicubic,crop=" +
             size + "[zz];[za][zz]overlay=format=auto:enable='" + when + "',";
  }
  if (look.vignette > 0.0) {
    std::snprintf(text, sizeof(text), "vignette=angle=%.4f,", std::min(100.0, look.vignette) / 100.0 * 3.14159265358979 / 3.0);
    chain += text;
  }
  if (!title_path.empty()) {
    chain += "null[tm];movie=filename=" + export_filter_path(title_path) + ",scale=" + size +
             ",format=rgba[tt];[tm][tt]overlay=format=auto";
    if (look.title_seconds > 0.0) {
      std::snprintf(text, sizeof(text), ":enable='lt(t,%.3f)'", look.title_seconds);
      chain += text;
    }
    chain += ",";
  }
  return chain + fades(look, length, "fade", true);
}

std::string export_audio_fades(const ExportLook& look, double length) {
  return fades(look, length, "afade", false);
}

bool export_retimed(const ExportJob& job) {
  return std::abs(job.speed - 1.0) > 0.001;
}

namespace {

// Best rational near `value` with a bounded denominator (the shape av_d2q gives explicit rates).
Rational approximate_frame_rate(double value, int64_t max_den) {
  if (!(value > 0.0) || !std::isfinite(value)) return {};
  const int64_t max_int = std::numeric_limits<int>::max();
  int64_t p0 = 0, p1 = 1, q0 = 1, q1 = 0;
  double x = value;
  for (int i = 0; i < 64; ++i) {
    const double floored = std::floor(x);
    if (floored < 0.0 || floored > static_cast<double>(max_int)) break;
    const int64_t whole = static_cast<int64_t>(floored);
    if ((q1 > 0 && whole > (max_den - q0) / q1) || (p1 > 0 && whole > (max_int - p0) / p1)) break;
    const int64_t p2 = whole * p1 + p0;
    const int64_t q2 = whole * q1 + q0;
    p0 = p1;
    p1 = p2;
    q0 = q1;
    q1 = q2;
    const double fraction = x - floored;
    if (fraction <= 1e-12) break;
    x = 1.0 / fraction;
  }
  if (p1 <= 0 || q1 <= 0) return {};
  const int64_t divisor = std::gcd(p1, q1);
  return {static_cast<int>(p1 / divisor), static_cast<int>(q1 / divisor)};
}

// The rate times a speed rounded to the six decimals the setpts filter prints, reduced to lowest terms.
Rational scale_frame_rate(Rational rate, double speed) {
  if (rate.num <= 0 || rate.den <= 0) return rate;
  constexpr int64_t kScale = 1000000;
  int64_t speed_num = static_cast<int64_t>(std::llround(speed * static_cast<double>(kScale)));
  if (speed_num <= 0) return rate;
  int64_t speed_den = kScale;
  int64_t divisor = std::gcd(speed_num, speed_den);
  speed_num /= divisor;
  speed_den /= divisor;
  int64_t num = rate.num;
  int64_t den = rate.den;
  divisor = std::gcd(num, speed_den);
  num /= divisor;
  speed_den /= divisor;
  divisor = std::gcd(speed_num, den);
  speed_num /= divisor;
  den /= divisor;
  const int64_t max_int = std::numeric_limits<int>::max();
  if (num <= max_int / speed_num && den <= max_int / speed_den) {
    int64_t out_num = num * speed_num;
    int64_t out_den = den * speed_den;
    divisor = std::gcd(out_num, out_den);
    return {static_cast<int>(out_num / divisor), static_cast<int>(out_den / divisor)};
  }
  const Rational approximate =
      approximate_frame_rate(static_cast<double>(rate.num) / rate.den * speed, 100000);
  return approximate.num > 0 && approximate.den > 0 ? approximate : rate;
}

}  // namespace

ExportVideoTiming export_video_timing(const ExportJob& job, Rational source_time_base, Rational frame_rate) {
  ExportVideoTiming timing;
  timing.explicit_fps = job.fps > 0.0;
  timing.retimed = export_retimed(job);
  timing.speed = timing.retimed
                     ? std::round(std::clamp(job.speed, 0.25, 4.0) * 1000000.0) / 1000000.0
                     : 1.0;
  timing.time_base = source_time_base;
  timing.frame_rate = frame_rate;
  if (timing.explicit_fps) {
    if (frame_rate.num > 0 && frame_rate.den > 0) timing.time_base = {frame_rate.den, frame_rate.num};
    return timing;
  }
  if (timing.retimed) {
    timing.time_base = {1, 90000};
    timing.frame_rate = scale_frame_rate(frame_rate, timing.speed);
    timing.scale_duration = true;
  }
  return timing;
}

int64_t export_frame_duration_ticks(int64_t sink_ticks, const ExportVideoTiming& timing) {
  if (!timing.scale_duration || sink_ticks <= 0 || !(timing.speed > 0.0)) return sink_ticks;
  return static_cast<int64_t>(std::llround(static_cast<double>(sink_ticks) / timing.speed));
}

std::string atempo_chain(double speed) {
  if (std::abs(speed - 1.0) <= 0.001) return std::string();
  double rate = std::min(4.0, std::max(0.25, speed));
  std::string chain;
  char stage[32];
  // One stage per factor of two, because a single atempo only reaches 2 (0.5 the other way) on the
  // oldest FFmpeg the runtime might hand over.
  while (rate > 2.0) {
    chain += "atempo=2.000,";
    rate /= 2.0;
  }
  while (rate < 0.5) {
    chain += "atempo=0.500,";
    rate /= 0.5;
  }
  std::snprintf(stage, sizeof(stage), "atempo=%.3f,", rate);
  chain += stage;
  return chain;
}

ExportPlan export_plan(const ExportJob& job) {
  // A fragmented preview must be written from decoded frames: a copied stream would not be
  // tone-mapped or carry the preview format, and its muxer path is the saved-clip one.
  if (job.fragmented_preview) return ExportPlan::reencode;
  const bool cropped = job.crop_width > 0 && job.crop_height > 0;
  const bool scaled = job.out_width > 0 && job.out_height > 0;
  if (cropped || scaled || job.quality > 0.0 || job.video_kbps > 0) return ExportPlan::reencode;
  if (job.fps > 0.0 || job.square_pixels || !job.video_codec.empty() || !job.video_encoder.empty()) return ExportPlan::reencode;
  if (export_graded(job)) return ExportPlan::reencode;
  if (export_retimed(job)) return ExportPlan::reencode;
  if (job.segments.size() > 1) return ExportPlan::reencode;
  // A mix-only save cannot use the all-copy path: that would carry every track. Its picture still
  // copies, so it re-encodes only the selected audio stream.
  if (job.mix_only || !job.music.empty()) return ExportPlan::audio_only;
  if (job.audio_rate > 0 || job.audio_channels > 0 || job.audio_kbps > 0) return ExportPlan::audio_only;
  for (double volume : job.volumes) {
    if (std::abs(volume - 1.0) > 0.005) return ExportPlan::audio_only;
  }

  return ExportPlan::copy;
}

std::vector<int> export_audio_streams(const std::vector<int>& audio_streams, bool mix_only) {
  if (!mix_only) return audio_streams;
  if (audio_streams.empty()) return {};
  return {audio_streams.front()};
}

std::vector<double> export_volumes(const ExportJob& job) {
  return job.mix_only ? std::vector<double>{} : job.volumes;
}

AudioLayout export_mix_only_layout(const AudioLayout& source, int audio_streams) {
  AudioLayout only;
  if (audio_streams <= 0) return only;
  AudioTrackLabel label;
  label.index = 1;
  label.role = "mix";
  const bool named_mix = !source.tracks.empty() && source.tracks.front().role == "mix" &&
                         !source.tracks.front().title.empty();
  label.title = named_mix ? source.tracks.front().title : std::string("BuffrX Mix");
  only.tracks.push_back(std::move(label));
  return only;
}

bool export_crop(int source_width, int source_height, int x, int y, int width, int height, int& out_x, int& out_y,
                 int& out_width, int& out_height) {
  out_x = 0;
  out_y = 0;
  out_width = source_width;
  out_height = source_height;
  if (width <= 0 || height <= 0 || source_width < 16 || source_height < 16) return false;
  if (x >= source_width || y >= source_height || x + width <= 0 || y + height <= 0) return false;
  int left = std::max(0, x) & ~1;
  int top = std::max(0, y) & ~1;
  int w = std::max(16, std::min(width, source_width - left)) & ~1;
  int h = std::max(16, std::min(height, source_height - top)) & ~1;
  if (left + w > source_width) left = (source_width - w) & ~1;
  if (top + h > source_height) top = (source_height - h) & ~1;
  out_x = left;
  out_y = top;
  out_width = w;
  out_height = h;
  return true;
}

std::pair<int, int> preview_copy_size(int width, int height, double sample_aspect_ratio, int longest) {
  double w = 1920.0;
  double h = 1080.0;
  if (width > 0 && height > 0) {
    const bool usable = std::isfinite(sample_aspect_ratio) && sample_aspect_ratio > 0.01 && sample_aspect_ratio < 100.0;
    w = std::max(2.0, std::round(width * (usable ? sample_aspect_ratio : 1.0)));
    h = height;
  }
  const double most = std::max(w, h);
  if (most > longest) {
    w = std::round(w * longest / most);
    h = std::round(h * longest / most);
  }
  return {std::max(2, static_cast<int>(w) & ~1), std::max(2, static_cast<int>(h) & ~1)};
}

std::string hardware_decoder_name(const std::string& codec_name) {
  // The CUVID decoders the runtime FFmpeg carries, keyed by the codec names `media_details` reports.
  if (codec_name == "av1") return "av1_cuvid";
  if (codec_name == "hevc") return "hevc_cuvid";
  if (codec_name == "h264") return "h264_cuvid";
  return {};
}

bool name_is_refused(const std::string& list, const std::string& name) {
  size_t from = 0;
  while (from <= list.size()) {
    const size_t comma = std::min(list.find(',', from), list.size());
    if (comma > from && name.find(list.substr(from, comma - from)) != std::string::npos) return true;
    from = comma + 1;
  }
  return false;
}

bool media_name_refused(const std::string& name) {
  const char* list = std::getenv("BUFFRX_TEST_REFUSE_ENCODER");
  return list && name_is_refused(list, name);
}

bool export_wants_faststart(const ExportJob& job) {
  // `video_kbps` is only set by a share fit, which sizes the file for Discord's cap: that file is played
  // before it has all arrived, so its index must be first. A mix-only remux leaves its index at the end.
  return job.video_kbps > 0;
}

std::string export_movflags(const ExportJob& job) {
  if (job.fragmented_preview) return "frag_keyframe+empty_moov+default_base_moof";
  return export_wants_faststart(job) ? "+faststart" : std::string();
}

int export_frag_duration_us(const ExportJob& job) { return job.fragmented_preview ? 500000 : 0; }

double edit_head_seconds(double start, double keyframe_seconds, double frame_seconds) {
  const double head = start - keyframe_seconds;
  if (!(head > frame_seconds * 0.5 + 0.001)) return 0.0;  // the cut is on the frame the copy starts at
  if (head > kMaxEditHeadSeconds) return std::numeric_limits<double>::quiet_NaN();
  return head;
}

bool copy_packet_past_end(bool is_video, double pts_seconds, double dts_seconds, double end_seconds) {
  const double stamp = is_video && !std::isnan(dts_seconds) ? dts_seconds : pts_seconds;
  return stamp >= end_seconds;
}

double join_cursor_advance(double video_end_seconds, double all_streams_end_seconds, bool video_aligned) {
  // 0 means no video end was seen in the file (or a one-frame file at its origin): the longest
  // stream end is the only advance there is, which is also the ordinary join's rule.
  return video_aligned && video_end_seconds > 0.0 ? video_end_seconds : all_streams_end_seconds;
}

bool join_audio_overlapped(int64_t pts, int64_t duration, int64_t written_end) {
  return written_end != INT64_MIN && pts + duration / 2 < written_end;
}

std::vector<std::string> video_encoder_candidates(const std::string& source_codec, bool held) {
#ifdef _WIN32
  constexpr const char* kVendors[] = {"_nvenc", "_amf", "_d3d12va", "_mf"};
#else
  constexpr const char* kVendors[] = {"_nvenc", "_vaapi"};
#endif
  std::vector<std::string> candidates;
  // A share fit is an H.264 file: that is what a Discord player takes without a thought.
  if (!held && (source_codec == "av1" || source_codec == "hevc")) {
    for (const char* vendor : kVendors) candidates.push_back(source_codec + vendor);
  }
  // The floor every machine can reach, in vendor order, so a codec with no encoder of its own still saves.
  for (const char* vendor : kVendors) candidates.push_back(std::string("h264") + vendor);
  candidates.emplace_back("libx264");
  return candidates;
}

std::pair<int, int> amf_av1_size(int width, int height) {
  if (width <= 0 || height <= 0) return {0, 0};
  const int across = std::max(64, (width + 32) / 64 * 64);
  // 1080 rows are coded as 1082, which every player crops.
  const int down = height == 1080 ? height : std::max(16, (height + 8) / 16 * 16);
  const double shape = (static_cast<double>(across) / down) / (static_cast<double>(width) / height);
  if (std::abs(shape - 1.0) > 0.01) return {0, 0};
  return {across, down};
}

int export_video_kbps(int source_kbps, int source_pixels, int output_pixels, double quality) {  // An unknown source rate is read as a generous 1080p60-class rate for its pixels.
  const double base = source_kbps > 0 ? source_kbps : 0.0055 * std::max(1, source_pixels);
  const double pixels = source_pixels > 0 ? static_cast<double>(output_pixels) / source_pixels : 1.0;
  const double kbps = base * pixels * (quality > 0.0 ? quality : 1.0);
  return static_cast<int>(std::clamp(kbps, 500.0, 150000.0));
}

int stitch_rate_kbps(const std::vector<std::pair<int, int>>& sources, int output_pixels, double quality) {
  int kbps = 0;
  for (const auto& [source_kbps, source_pixels] : sources) {
    kbps = std::max(kbps, export_video_kbps(source_kbps, source_pixels, output_pixels, quality));
  }
  return kbps;
}

bool save_tail_start(double duration_seconds, double requested_seconds, double slack_seconds, double& start) {
  start = 0.0;
  if (duration_seconds <= 0.0 || requested_seconds <= 0.0) return false;
  if (duration_seconds <= requested_seconds + slack_seconds) return false;
  start = duration_seconds - requested_seconds;
  return true;
}

double save_trim_slack(bool whole_buffer) { return whole_buffer ? 1.0e6 : 1.0; }

int chunk_seconds_clamped(int requested, int keyframe_seconds) {
  // Align up to the keyframe interval first, then clamp: at the bottom edge the floor wins, so a
  // 3-second request with a 2-second interval is 5 seconds, not 4.
  const int interval = std::max(1, keyframe_seconds);
  const int aligned = ((std::max(requested, 0) + interval - 1) / interval) * interval;
  return std::min(std::max(aligned, 5), 600);
}

bool concat_plan_for_range(const std::vector<SessionChunk>& chunks, uint32_t start_ms, uint32_t end_ms,
                           ConcatPlan& out) {
  out = ConcatPlan{};
  if (end_ms <= start_ms) return false;
  size_t first = 0;
  size_t last = 0;
  if (!chunk_range_for_window(chunks, start_ms, end_ms, first, last)) return false;
  for (size_t index = first; index <= last; ++index) out.files.push_back(chunks[index].file);
  const SessionChunk& head = chunks[first];
  const SessionChunk& tail = chunks[last];
  out.start_in_first = start_ms > head.start_ms ? (start_ms - head.start_ms) / 1000.0 : 0.0;
  const uint32_t tail_end = std::min(end_ms, tail.end_ms);
  out.end_in_last = tail_end > tail.start_ms ? (tail_end - tail.start_ms) / 1000.0 : 0.0;
  return true;
}

TimelineSavePlan timeline_save_plan(const SessionEntry& entry, int64_t start_ms, int64_t end_ms,
                                    int64_t available_end_ms, std::string& error) {
  TimelineSavePlan plan;
  error.clear();
  if (entry.chunks.empty()) {
    error = "the session has no saved footage";
    return plan;
  }
  if (start_ms < 0 || end_ms <= start_ms) {
    error = "the range is empty";
    return plan;
  }
  if (end_ms > available_end_ms) {
    error = "the newest moment is not saved yet";
    return plan;
  }
  if (end_ms > UINT32_MAX) {
    error = "the range is outside the session";
    return plan;
  }
  // Only a published chunk is footage: the writer still holds the newest one, and its file is not readable.
  std::vector<SessionChunk> published;
  published.reserve(entry.chunks.size());
  for (const SessionChunk& chunk : entry.chunks) {
    if (chunk.published) published.push_back(chunk);
  }
  size_t first = 0;
  size_t last = 0;
  if (!chunk_range_for_window(published, static_cast<uint32_t>(start_ms), static_cast<uint32_t>(end_ms), first,
                              last)) {
    error = "the range covers no recorded footage";
    return plan;
  }
  // A copy takes the first chunk's stream for the whole file, so every chunk must still be that stream: a
  // rebuild between them (a settings change, a governor step) made a second epoch, and joining across it
  // would write a clip that plays broken. Decided with the user (2026-11-01): the clip is the part in the layout that holds the
  // range's end, stream-copied (no re-encode, no loss), and it says how much of the start it left out.
  for (size_t index = last; index > first; --index) {
    if (published[index - 1].epoch != published[index].epoch) {
      first = index;
      break;
    }
  }
  plan.files.reserve(last - first + 1);
  for (size_t index = first; index <= last; ++index) {
    plan.files.push_back(published[index].file);
    const int64_t hole = index == first ? 0 : static_cast<int64_t>(published[index].start_ms) -
                                                  static_cast<int64_t>(published[index - 1].end_ms);
    plan.gap_before_ms.push_back(hole > kSaveGapMs ? hole : 0);
  }
  const SessionChunk& head = published[first];
  const SessionChunk& tail = published[last];
  plan.start_in_first_ms = start_ms > static_cast<int64_t>(head.start_ms) ? start_ms - head.start_ms : 0;
  plan.cut_head_ms = start_ms < static_cast<int64_t>(head.start_ms) ? static_cast<int64_t>(head.start_ms) - start_ms : 0;
  const int64_t tail_end = std::min(end_ms, static_cast<int64_t>(tail.end_ms));
  plan.end_in_last_ms = tail_end > static_cast<int64_t>(tail.start_ms) ? tail_end - tail.start_ms : 0;
  return plan;
}

namespace {

// Two rationals are the same rate when their values are: 60/1 and 120/2 are one frame rate. A zero
// denominator is "unknown", and only an unknown matches an unknown.
bool rationals_equal(const Rational& a, const Rational& b) {
  if (a.den == 0 || b.den == 0) return a.den == 0 && b.den == 0;
  return static_cast<int64_t>(a.num) * b.den == static_cast<int64_t>(b.num) * a.den;
}

// The same rate to within one percent, for a rate FFmpeg derived rather than was told. A chunk's average
// rate is its own frame count over its own duration, so two chunks one encoder wrote in one session report
// 60/1 and 933120/15593: the same stream, rounded differently, and an exact compare refused to join them -
// every Timeline save that spanned two chunks failed with "the chunks do not share one stream layout". A
// real settings change is 30 against 60, far outside the tolerance.
bool rationals_close(const Rational& a, const Rational& b) {
  if (a.num <= 0 || a.den <= 0 || b.num <= 0 || b.den <= 0) return rationals_equal(a, b);
  const double left = static_cast<double>(a.num) / a.den;
  const double right = static_cast<double>(b.num) / b.den;
  return std::fabs(left - right) <= std::max(left, right) * 0.01;
}

bool mastering_equal(const MasteringDisplayMetadata& a, const MasteringDisplayMetadata& b) {
  if (a.has_primaries != b.has_primaries || a.has_luminance != b.has_luminance) return false;
  if (a.has_primaries) {
    for (int component = 0; component < 3; ++component) {
      for (int axis = 0; axis < 2; ++axis) {
        if (!rationals_equal(a.primaries[component][axis], b.primaries[component][axis])) return false;
      }
    }
    if (!rationals_equal(a.white_point[0], b.white_point[0]) ||
        !rationals_equal(a.white_point[1], b.white_point[1]))
      return false;
  }
  if (a.has_luminance && (!rationals_equal(a.min_luminance, b.min_luminance) ||
                          !rationals_equal(a.max_luminance, b.max_luminance)))
    return false;
  return true;
}

bool content_light_present(const ContentLightMetadata& light) {
  return light.present && (light.max_cll != 0 || light.max_fall != 0);
}

bool streams_color_equal(const StreamSignature& a, const StreamSignature& b) {
  if (a.color.bit_depth != b.color.bit_depth || a.color.primaries != b.color.primaries ||
      a.color.transfer != b.color.transfer || a.color.matrix != b.color.matrix ||
      a.color.range != b.color.range || a.chroma_location != b.chroma_location)
    return false;
  if (!mastering_equal(a.mastering, b.mastering)) return false;
  const bool a_light = content_light_present(a.content_light);
  const bool b_light = content_light_present(b.content_light);
  return a_light == b_light && (!a_light || (a.content_light.max_cll == b.content_light.max_cll &&
                                             a.content_light.max_fall == b.content_light.max_fall));
}

// `rate_may_differ` also tolerates level and sequence-header bytes: an encoder's SPS/AV1 timing and
// level can change with the frame-rate divisor even though its picture layout did not change.
bool streams_compatible_impl(const StreamSignature& a, const StreamSignature& b, bool rate_may_differ) {
  if (a.codec_id != b.codec_id || a.width != b.width || a.height != b.height || a.pix_fmt != b.pix_fmt ||
      !rationals_close(a.frame_rate, b.frame_rate) || a.sample_rate != b.sample_rate ||
      a.channel_layout != b.channel_layout || !rationals_equal(a.time_base, b.time_base) ||
      a.audio_streams != b.audio_streams || !streams_color_equal(a, b) || a.profile != b.profile)
    return false;
  if (rate_may_differ) return true;
  return a.level == b.level && a.codec_extradata == b.codec_extradata;
}

}  // namespace

size_t trailing_compatible_run(std::vector<StreamSignature> signatures, bool rate_may_differ) {
  if (signatures.size() < 2) return 0;
  if (rate_may_differ) {
    for (StreamSignature& signature : signatures) {
      signature.frame_rate = signatures.back().frame_rate;
      signature.time_base = signatures.back().time_base;
    }
  }
  size_t from = signatures.size() - 1;
  while (from > 0 &&
         streams_compatible_impl(signatures[from - 1], signatures[signatures.size() - 1], rate_may_differ))
    --from;
  return from;
}

bool streams_compatible(const StreamSignature& a, const StreamSignature& b) {
  return streams_compatible_impl(a, b, false);
}

bool streams_color_compatible(const StreamSignature& a, const StreamSignature& b) {
  return streams_color_equal(a, b);
}

size_t first_stream_color_mismatch(const std::vector<StreamSignature>& signatures) {
  if (signatures.size() < 2) return signatures.size();
  const StreamSignature& expected = signatures.back();
  for (size_t index = 0; index + 1 < signatures.size(); ++index) {
    if (!streams_color_equal(signatures[index], expected)) return index;
  }
  return signatures.size();
}

ChunkClosedAction chunk_closed_action(bool has_session, bool rotating) {
  if (!has_session) return ChunkClosedAction::finish_single;
  return rotating ? ChunkClosedAction::rotate : ChunkClosedAction::close_session;
}

bool chunk_range_for_window(const std::vector<SessionChunk>& chunks, uint32_t start_ms, uint32_t end_ms,
                            size_t& first, size_t& last) {
  first = 0;
  last = 0;
  bool found = false;
  for (size_t index = 0; index < chunks.size(); ++index) {
    // Half-open overlap, so a chunk that ends exactly when the window starts is not part of it.
    if (chunks[index].end_ms <= start_ms || chunks[index].start_ms >= end_ms) continue;
    if (!found) {
      first = index;
      found = true;
    }
    last = index;
  }
  return found;
}

std::vector<size_t> retention_prune_order(const std::vector<SessionEntry>& entries, int64_t budget_bytes) {
  std::vector<size_t> order;
  if (budget_bytes <= 0) return order;  // zero means unlimited

  int64_t total = 0;
  for (const SessionEntry& entry : entries) total += entry.bytes();
  if (total <= budget_bytes) return order;

  // The newest closed session is the one a user is most likely to want, and a session still being
  // written is off limits. Both are excluded before anything is chosen to go.
  size_t newest = entries.size();
  for (size_t index = 0; index < entries.size(); ++index) {
    if (!entries[index].closed) continue;
    if (newest == entries.size() || session_older(entries[newest], entries[index])) newest = index;
  }
  std::vector<size_t> candidates;
  for (size_t index = 0; index < entries.size(); ++index) {
    if (entries[index].closed && index != newest) candidates.push_back(index);
  }
  std::sort(candidates.begin(), candidates.end(),
            [&entries](size_t a, size_t b) { return session_older(entries[a], entries[b]); });

  for (size_t index : candidates) {
    if (total <= budget_bytes) break;
    order.push_back(index);
    total -= entries[index].bytes();
  }
  return order;
}

namespace {

// One OBU of a packet: its type and where it ends. False when the bytes do not hold a whole OBU.
bool next_obu(const uint8_t* data, size_t size, size_t at, int& type, size_t& end) {
  if (at >= size) return false;
  const uint8_t header = data[at];
  if (header & 0x80) return false;  // the forbidden bit
  type = (header >> 3) & 15;
  const bool extension = (header >> 2) & 1;
  const bool has_size = (header >> 1) & 1;
  size_t pos = at + 1 + (extension ? 1 : 0);
  if (pos > size) return false;
  if (!has_size) {
    end = size;  // without a size field the OBU runs to the end of the packet
    return true;
  }
  uint64_t length = 0;
  for (int i = 0;; ++i) {
    if (i >= 8 || pos >= size) return false;  // leb128 is at most 8 bytes
    const uint8_t byte = data[pos++];
    length |= static_cast<uint64_t>(byte & 0x7F) << (7 * i);
    if (!(byte & 0x80)) break;
  }
  if (length > size - pos) return false;
  end = pos + static_cast<size_t>(length);
  return true;
}

constexpr int kObuSequenceHeader = 1;

// A big-endian bit reader over one OBU's payload that never reads past it.
struct Bits {
  const uint8_t* data;
  size_t size_bits;
  size_t at = 0;
  bool ok = true;
  uint64_t read(int count) {
    uint64_t value = 0;
    for (int i = 0; i < count; ++i) {
      if (at >= size_bits) {
        ok = false;
        return 0;
      }
      value = (value << 1) | ((data[at / 8] >> (7 - at % 8)) & 1);
      ++at;
    }
    return value;
  }
  void uvlc() {
    int zeros = 0;
    while (ok && read(1) == 0) {
      if (++zeros >= 32) {
        ok = false;
        return;
      }
    }
    read(zeros);
  }
};

// The bit offset (in the payload) and the value of every operating point's seq_level_idx. False when
// the header is malformed or ends early.
bool sequence_levels(const uint8_t* payload, size_t size, std::vector<std::pair<size_t, int>>& levels) {
  levels.clear();
  Bits bits{payload, size * 8};
  bits.read(3);  // seq_profile
  bits.read(1);  // still_picture
  if (bits.read(1)) {  // reduced_still_picture_header: one level and nothing else
    const size_t at = bits.at;  // before the read: argument order would be unspecified
    const int level = static_cast<int>(bits.read(5));
    levels.emplace_back(at, level);
    return bits.ok;
  }
  bool decoder_model = false;
  int delay_length = 0;
  if (bits.read(1)) {  // timing_info_present_flag
    bits.read(32);     // num_units_in_display_tick
    bits.read(32);     // time_scale
    if (bits.read(1)) bits.uvlc();  // equal_picture_interval, num_ticks_per_picture_minus_1
    decoder_model = bits.read(1) != 0;
    if (decoder_model) {
      delay_length = static_cast<int>(bits.read(5)) + 1;
      bits.read(32);  // num_units_in_decoding_tick
      bits.read(5);   // buffer_removal_time_length_minus_1
      bits.read(5);   // frame_presentation_time_length_minus_1
    }
  }
  const bool display_delay = bits.read(1) != 0;
  const int points = static_cast<int>(bits.read(5)) + 1;
  for (int i = 0; i < points && bits.ok; ++i) {
    bits.read(12);  // operating_point_idc
    const size_t at = bits.at;
    const int level = static_cast<int>(bits.read(5));
    levels.emplace_back(at, level);
    if (level > 7) bits.read(1);  // seq_tier
    if (decoder_model && bits.read(1)) {
      bits.read(delay_length);  // decoder_buffer_delay
      bits.read(delay_length);  // encoder_buffer_delay
      bits.read(1);             // low_delay_mode_flag
    }
    if (display_delay && bits.read(1)) bits.read(4);
  }
  return bits.ok;
}

// Calls `visit` with the payload of every sequence header OBU in the packet. False when the packet is
// malformed.
template <typename Visit>
bool each_sequence_header(const uint8_t* data, size_t size, Visit visit) {
  size_t at = 0;
  int type = 0;
  size_t end = 0;
  while (at < size) {
    if (!next_obu(data, size, at, type, end)) return false;
    if (type == kObuSequenceHeader) {
      // The payload starts after the header byte, the extension byte and the size field.
      const bool extension = (data[at] >> 2) & 1;
      size_t payload = at + 1 + (extension ? 1 : 0);
      if ((data[at] >> 1) & 1) {
        while (payload < end && (data[payload] & 0x80)) ++payload;
        ++payload;
      }
      if (payload > end || !visit(payload, end - payload)) return false;
    }
    at = end;
  }
  return true;
}

}  // namespace

int av1_level(const uint8_t* data, size_t size) {
  int found = -1;
  each_sequence_header(data, size, [&](size_t payload, size_t length) {
    std::vector<std::pair<size_t, int>> levels;
    if (found < 0 && sequence_levels(data + payload, length, levels) && !levels.empty()) found = levels.front().second;
    return true;
  });
  return found;
}

bool av1_unconstrain_level(uint8_t* data, size_t size) {
  // Every header is read before anything is written, so a malformed packet is never half rewritten.
  std::vector<size_t> writes;
  const bool parsed = each_sequence_header(data, size, [&](size_t payload, size_t length) {
    std::vector<std::pair<size_t, int>> levels;
    if (!sequence_levels(data + payload, length, levels)) return false;
    for (const auto& [bit, level] : levels) {
      if (level >= 20 && level <= 23) writes.push_back(payload * 8 + bit);
    }
    return true;
  });
  if (!parsed || writes.empty()) return false;
  for (size_t bit : writes) {
    for (size_t i = bit; i < bit + 5; ++i) data[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
  }
  return true;
}

float smooth_level(float previous, float next, double dt_seconds) {
  const float clamped = std::min(std::max(next, 0.0f), 1.0f);
  if (dt_seconds <= 0.0 || clamped >= previous) return clamped;
  // Decay: the display falls toward the fresh sample at 2.0/s of full scale, so a speech pause
  // glides instead of snapping shut.
  const float decayed = previous - static_cast<float>(2.0 * dt_seconds);
  return std::max(decayed, clamped);
}

}  // namespace bx

