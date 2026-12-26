// The offline GPU self-test: a short-lived child process guesses nothing about the machine from a
// single OBS encoder. It opens each FFmpeg encoder the export and preview paths use, encodes ten
// seconds of a moving test picture, decodes it back and writes one privacy-safe report.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "compat_report.h"

namespace bx {

struct SelfTestTarget {
  int width = 0;
  int height = 0;
  int fps = 0;
  int seconds = 10;
};

// Configured output size wins when positive; otherwise the display size. Both sides are made even and at least 2;
// a missing size falls back to 1920x1080. fps stays in 1..240, otherwise 60. seconds is always 10.
inline int selftest_even_size(int value) {
  if (value <= 0) return 0;
  const int even = value - (value % 2);
  return even < 2 ? 2 : even;
}

inline SelfTestTarget selftest_target(int configured_width, int configured_height, int capture_fps, int display_width,
                                      int display_height) {
  SelfTestTarget target;
  int width = 0;
  int height = 0;
  if (configured_width > 0 && configured_height > 0) {
    width = configured_width;
    height = configured_height;
  } else if (display_width > 0 && display_height > 0) {
    width = display_width;
    height = display_height;
  }
  if (width <= 0 || height <= 0) {
    width = 1920;
    height = 1080;
  }
  target.width = selftest_even_size(width);
  target.height = selftest_even_size(height);
  target.fps = capture_fps >= 1 && capture_fps <= 240 ? capture_fps : 60;
  target.seconds = 10;
  return target;
}

struct SelfTestSpec {
  std::string id;
  std::string codec;  // h264 | hevc | av1
  bool hdr = false;
};

// The encoders the self-test opens, in report order. Ordered by codec and SDR before HDR. Exact list (20 entries):
// h264: h264_nvenc, h264_amf, h264_d3d12va, h264_mf, libx264 (hdr false)
// hevc SDR: hevc_nvenc, hevc_amf, hevc_d3d12va, hevc_mf (hdr false)
// av1 SDR: av1_nvenc, av1_amf, av1_d3d12va, av1_mf (hdr false)
// hevc HDR: hevc_nvenc, hevc_amf, hevc_d3d12va (hdr true)
// av1 HDR: av1_nvenc, av1_amf, av1_d3d12va, libsvtav1 (hdr true)
// Linux has one card path beside NVENC, VA-API, in the places of the other three: 12 entries.
inline std::vector<SelfTestSpec> selftest_specs() {
#ifdef __linux__
  return {
      {"h264_nvenc", "h264", false},
      {"h264_vaapi", "h264", false},
      {"libx264", "h264", false},
      {"hevc_nvenc", "hevc", false},
      {"hevc_vaapi", "hevc", false},
      {"av1_nvenc", "av1", false},
      {"av1_vaapi", "av1", false},
      {"hevc_nvenc", "hevc", true},
      {"hevc_vaapi", "hevc", true},
      {"av1_nvenc", "av1", true},
      {"av1_vaapi", "av1", true},
      {"libsvtav1", "av1", true},
  };
#else
  return {
      {"h264_nvenc", "h264", false},
      {"h264_amf", "h264", false},
      {"h264_d3d12va", "h264", false},
      {"h264_mf", "h264", false},
      {"libx264", "h264", false},
      {"hevc_nvenc", "hevc", false},
      {"hevc_amf", "hevc", false},
      {"hevc_d3d12va", "hevc", false},
      {"hevc_mf", "hevc", false},
      {"av1_nvenc", "av1", false},
      {"av1_amf", "av1", false},
      {"av1_d3d12va", "av1", false},
      {"av1_mf", "av1", false},
      {"hevc_nvenc", "hevc", true},
      {"hevc_amf", "hevc", true},
      {"hevc_d3d12va", "hevc", true},
      {"av1_nvenc", "av1", true},
      {"av1_amf", "av1", true},
      {"av1_d3d12va", "av1", true},
      {"libsvtav1", "av1", true},
  };
#endif
}

struct SelfTestGpu {
  std::string name;
  std::string driver;
  uint32_t vendor_id = 0;
  bool software = false;
};

struct SelfTestDisplay {
  int width = 0;
  int height = 0;
  bool primary = false;
  std::string hdr = "unknown";  // "on" (active PQ), "off" (SDR) or "unknown"
};

struct SelfTestDecode {
  bool ok = false;
  std::string decoder;  // cuda | d3d11va (vaapi on Linux) | software | empty
  std::string name;     // actual FFmpeg decoder name, e.g. hevc_cuvid, hevc, libaom-av1
  int frames = 0;
  std::string error;
};

struct SelfTestTrial {
  std::string id;
  std::string codec;
  bool hdr = false;
  bool opened = false;
  int encoded_frames = 0;
  int64_t wall_ms = 0;
  SelfTestDecode decode;  // decode-back with cuda -> d3d11va (vaapi) -> software
  std::string error;
};

struct SelfTestDecoder {
  std::string codec;
  std::string decoder;  // cuda | d3d11va (vaapi on Linux) | software
  std::string name;
  bool ok = false;
  int frames = 0;
  std::string error;
};

struct SelfTestPreview {
  bool ok = false;
  std::string input_codec;
  bool input_hdr = false;
  std::string encoder;
  std::string output_codec;
  int bit_depth = 0;
  std::string transfer;
  std::string classification;
  int decoded_frames = 0;
  std::string error;
};

struct SelfTestResult {
  std::string buffrx_version;
  int width = 0;
  int height = 0;
  int fps = 0;
  int seconds = 0;
  std::vector<SelfTestGpu> gpus;
  std::vector<SelfTestDisplay> displays;
  std::vector<SelfTestTrial> encoders;
  std::vector<SelfTestDecoder> decoders;
  SelfTestPreview preview;
};

inline Json selftest_report_json(const SelfTestResult& result) {
  Json out = Json::object();
  out.set("version", Json(1));
  out.set("buffrx", Json(compat_text(result.buffrx_version)));
  out.set("width", Json(result.width));
  out.set("height", Json(result.height));
  out.set("fps", Json(result.fps));
  out.set("seconds", Json(result.seconds));

  Json gpus = Json::array();
  for (const SelfTestGpu& gpu : result.gpus) {
    Json item = Json::object();
    item.set("vendor", Json(compat_vendor(gpu.vendor_id)));
    item.set("vendor_id", Json(compat_hex(gpu.vendor_id, 4)));
    item.set("name", Json(compat_text(gpu.name)));
    item.set("driver", Json(compat_text(gpu.driver)));
    item.set("software", Json(gpu.software));
    gpus.push(item);
  }
  out.set("gpus", gpus);

  Json displays = Json::array();
  for (const SelfTestDisplay& display : result.displays) {
    Json item = Json::object();
    item.set("width", Json(display.width));
    item.set("height", Json(display.height));
    item.set("primary", Json(display.primary));
    item.set("hdr", Json(compat_text(display.hdr)));
    displays.push(item);
  }
  out.set("displays", displays);

  Json encoders = Json::array();
  for (const SelfTestTrial& trial : result.encoders) {
    Json item = Json::object();
    item.set("id", Json(compat_text(trial.id)));
    item.set("codec", Json(compat_text(trial.codec)));
    item.set("hdr", Json(trial.hdr));
    item.set("opened", Json(trial.opened));
    item.set("encoded_frames", Json(trial.encoded_frames));
    item.set("wall_ms", Json(trial.wall_ms));
    item.set("error", Json(compat_text(trial.error)));
    Json decode = Json::object();
    decode.set("ok", Json(trial.decode.ok));
    decode.set("decoder", Json(compat_text(trial.decode.decoder)));
    decode.set("name", Json(compat_text(trial.decode.name)));
    decode.set("frames", Json(trial.decode.frames));
    decode.set("error", Json(compat_text(trial.decode.error)));
    item.set("decode", decode);
    encoders.push(item);
  }
  out.set("encoders", encoders);

  Json decoders = Json::array();
  for (const SelfTestDecoder& decoder : result.decoders) {
    Json item = Json::object();
    item.set("codec", Json(compat_text(decoder.codec)));
    item.set("decoder", Json(compat_text(decoder.decoder)));
    item.set("name", Json(compat_text(decoder.name)));
    item.set("ok", Json(decoder.ok));
    item.set("frames", Json(decoder.frames));
    item.set("error", Json(compat_text(decoder.error)));
    decoders.push(item);
  }
  out.set("decoders", decoders);

  Json preview = Json::object();
  preview.set("ok", Json(result.preview.ok));
  preview.set("input_codec", Json(compat_text(result.preview.input_codec)));
  preview.set("input_hdr", Json(result.preview.input_hdr));
  preview.set("encoder", Json(compat_text(result.preview.encoder)));
  preview.set("output_codec", Json(compat_text(result.preview.output_codec)));
  preview.set("bit_depth", Json(result.preview.bit_depth));
  preview.set("transfer", Json(compat_text(result.preview.transfer)));
  preview.set("classification", Json(compat_text(result.preview.classification)));
  preview.set("decoded_frames", Json(result.preview.decoded_frames));
  preview.set("error", Json(compat_text(result.preview.error)));
  out.set("preview", preview);
  return out;
}

inline std::string selftest_report_text(const SelfTestResult& result) {
  std::string text = "BuffrX self-test report\n";
  text += "BuffrX " + compat_text(result.buffrx_version) + "\n";
  text += std::to_string(result.width) + "x" + std::to_string(result.height) + " at " + std::to_string(result.fps) +
          " fps, " + std::to_string(result.seconds) + " s per encoder\n";
  for (size_t i = 0; i < result.gpus.size(); ++i) {
    const SelfTestGpu& gpu = result.gpus[i];
    text += "GPU " + std::to_string(i + 1) + ": " + compat_text(gpu.name) + " (" + compat_vendor(gpu.vendor_id) +
            "), driver " + compat_text(gpu.driver) + "\n";
  }
  for (size_t i = 0; i < result.displays.size(); ++i) {
    const SelfTestDisplay& display = result.displays[i];
    text += "Display " + std::to_string(i + 1) + ": " + std::to_string(display.width) + "x" +
            std::to_string(display.height) + (display.primary ? " primary, " : ", ") + "HDR " +
            compat_text(display.hdr) + "\n";
  }
  text += "Encoders:\n";
  for (const SelfTestTrial& trial : result.encoders) {
    const bool ok = trial.opened && trial.error.empty() && trial.decode.ok && trial.decode.error.empty();
    std::string detail;
    if (trial.decode.ok) {
      detail = compat_text(trial.decode.decoder) + " (" + compat_text(trial.decode.name) + ")";
    } else if (!trial.decode.error.empty()) {
      detail = compat_text(trial.decode.error);
    } else if (!trial.error.empty()) {
      detail = compat_text(trial.error);
    } else {
      detail = "no decoder";
    }
    if (!trial.error.empty() && trial.decode.ok) detail += ", " + compat_text(trial.error);
    text += "  " + compat_text(trial.id) + " " + compat_text(trial.codec) + " " + (trial.hdr ? "HDR" : "SDR") + " " +
            (ok ? "OK" : "FAIL") + ": encoded " + std::to_string(trial.encoded_frames) + ", decoded " +
            std::to_string(trial.decode.frames) + ", " + detail + "\n";
  }
  text += "Decoders:\n";
  for (const SelfTestDecoder& decoder : result.decoders) {
    text += "  " + compat_text(decoder.codec) + " " + compat_text(decoder.decoder) + " " + compat_text(decoder.name) +
            ": " + (decoder.ok ? "OK" : "FAIL") + ", " + std::to_string(decoder.frames) + " frames";
    if (!decoder.error.empty()) text += ", " + compat_text(decoder.error);
    text += "\n";
  }
  text += "Preview copy: " + std::string(result.preview.ok ? "OK" : "FAIL");
  if (!result.preview.input_codec.empty()) {
    text += ", " + compat_text(result.preview.input_codec) + (result.preview.input_hdr ? " HDR" : " SDR");
  }
  if (!result.preview.encoder.empty() || !result.preview.output_codec.empty()) {
    text += " ->";
    if (!result.preview.encoder.empty()) text += " " + compat_text(result.preview.encoder);
    if (!result.preview.output_codec.empty()) {
      text += " (" + compat_text(result.preview.output_codec) + ", " + std::to_string(result.preview.bit_depth) +
              "-bit";
      if (!result.preview.transfer.empty()) text += ", " + compat_text(result.preview.transfer);
      if (!result.preview.classification.empty()) text += ", " + compat_text(result.preview.classification);
      text += ")";
    }
  }
  text += ", " + std::to_string(result.preview.decoded_frames) + " frames decoded";
  if (!result.preview.error.empty()) text += ", " + compat_text(result.preview.error);
  text += "\nNothing was sent anywhere: this file goes only where you paste it.\n";
  return text;
}

// The one line a person reads when the test ends, from the report's `selftest` object. An encoder of another maker's card
// failing is expected, so only the encoders of the cards in this PC count as a problem.
struct SelfTestVerdict {
  bool ok = true;
  std::string line;
};
inline SelfTestVerdict selftest_verdict(const Json& report) {
  int passed = 0;
  std::string failed;
  for (const Json& encoder : report["encoders"].items()) {
    const bool good = encoder["opened"].as_bool(false) && encoder["error"].as_string().empty() && encoder["decode"]["ok"].as_bool(false);
    if (good) {
      ++passed;
      continue;
    }
    const std::string id = encoder["id"].as_string();
    for (const Json& gpu : report["gpus"].items()) {
      const std::string vendor = gpu["vendor"].as_string();
      const std::string suffix = vendor == "nvidia" ? "_nvenc" : vendor == "amd" ? "_amf" : "";
      if (suffix.empty() || id.size() <= suffix.size() || id.compare(id.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
      // A card without AV1 (or without HDR) encoding refuses to open it; H.264 failing to open is a fault.
      if (!encoder["opened"].as_bool(false) && encoder["codec"].as_string() != "h264") continue;
      const std::string name = id + (encoder["hdr"].as_bool(false) ? " HDR" : "");
      if (failed.find(name) == std::string::npos) failed += (failed.empty() ? "" : ", ") + name;
      break;
    }
  }
  SelfTestVerdict verdict;
  const bool preview = report["preview"]["ok"].as_bool(false);
  verdict.ok = passed > 0 && failed.empty() && preview;
  if (passed == 0) verdict.line = "No video encoder worked.";
  else if (!failed.empty()) verdict.line = "Failed: " + failed + ".";
  else if (!preview) verdict.line = "Encoders work, but the preview copy failed.";
  else verdict.line = "Passed: " + std::to_string(passed) + " encoders work on this PC.";
  return verdict;
}

bool compat_selftest_run(const std::string& data_root, std::string& file, std::string& error);
// `progress` is called with 0..99 as the child finishes each step.
bool compat_selftest_child(const std::string& data_root, std::string& file, std::string& error,
                           const std::function<void(int)>& progress = {});
void compat_selftest_cancel();

}  // namespace bx
