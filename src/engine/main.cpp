// BuffrX engine entry point.
//
// Owns the process lifetime: data root, config, libobs, tray, hotkeys, the protocol server and the
// 250 ms tick. It deliberately knows nothing about windows except the hidden message window it needs
// for tray and hotkey messages â€” the product keeps running with the UI closed.
#include <obs.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <future>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <string>
#include <vector>

#include "app_loop.h"
#include "timeline_loudness.h"
#include "update_feed.h"
#include "update_download.h"
#include "update_apply.h"
#include "update_pending.h"
#include "update_math.h"
#include "update_policy.h"
#include "../shared/json.h"
#include "../shared/log.h"
#include "crash_log.h"
#include "crash_ring.h"
#include "libobs_guard.h"
#include "driver_fault.h"
#include "encoder_choice.h"
#include "../shared/pipe.h"
#include "../shared/system_words.h"
#include "benchmark.h"
#include "audio_meter.h"
#include "clip_check.h"
#include "elevation_policy.h"
#include "export_job_json.h"
#include "gpu.h"
#include "hotkey_enable.h"
#include "hook_files.h"
#include "commands.h"
#include "compat_selftest.h"
#include "displays.h"
#include "clean_restart.h"
#include "import_clips.h"
#include "library.h"
#include "lock_watch.h"
#include "log_policy.h"
#include "loop_wait.h"
#include "media.h"
#include "media_export.h"
#include "media_preview.h"
#include "link.h"
#include "share.h"
#include "obs_host.h"
#include "saved_replay.h"
#include "platform.h"
#include "process_tuning.h"
#include "platform_window.h"
#ifndef _WIN32
namespace bx {
void restore_shutdown_signals();
}
#endif
#include "runtime_layout.h"
#include "recovery_policy.h"
#include "speed_check.h"
#include "screenshot.h"
#include "toast.h"
#include "capture_enum.h"
#include "game_watch.h"
#include "ui/ui_format.h"
#include "rec_mark.h"
#include "rec_mark_math.h"
#include "audio_sessions.h"
#include "audio_silence.h"
#include "profile_probe.h"
#include "ui/ui_host.h"
#include "work_queue.h"

namespace bx {
// Reports which graphics resource libobs cannot create on this machine (see video_probe.cpp).
int run_video_probe(const std::string& runtime_root, const std::string& data_root);
}  // namespace bx

namespace {

const char* kPipeName = "buffrx";

bool has_argument(int argc, char** argv, const char* name) {
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], name) == 0) return true;
  }
  return false;
}

std::string environment(const char* name) {
  char buffer[1024] = {0};
  const size_t length = bx::read_env(name, buffer, sizeof(buffer));
  return length > 0 && length < sizeof(buffer) ? std::string(buffer, length) : std::string();
}

// The pipe the engine listens on. A second engine can be given its own name, so that a test run
// never answers to - or writes into - the engine the person is actually using.
std::string pipe_name() {
  const std::string chosen = environment("BUFFRX_PIPE");
  return bx::pipe_address(chosen.empty() ? kPipeName : chosen);
}

// A display that powers off and back on without a sleep: its second capture check waits here.
bx::DisplayWakeState g_display_wake;

}  // namespace

int main(int argc, char** argv) {
  using namespace bx;
  prepare_main_thread();
#ifndef _WIN32
  if (argc == 6 && std::strcmp(argv[1], "--update-apply-helper") == 0) {
    return run_update_apply_helper(argv[2], argv[3], argv[4], std::strcmp(argv[5], "1") == 0);
  }
#endif

  // A click on a buffrx:// link starts the engine with exactly "--open-link <url>". The URL comes from a
  // web page, so nothing else on that command line is honoured: a link that smuggles in another flag
  // (a quote in the URL splitting it into two arguments, say) starts nothing at all. This runs before
  // every other flag, some of which write files.
  std::string open_link;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--open-link") != 0) continue;
    if (argc != 3 || i != 1 || std::strlen(argv[2]) > 1024) return 2;
    open_link = argv[2];
    // Windows starts a link handler in whatever folder the browser was in; the engine works from its own.
    std::error_code ignored;
    std::filesystem::current_path(std::filesystem::path(reinterpret_cast<const char8_t*>(executable_directory().c_str())), ignored);
  }
  // "buffrx --save" and the like press a hotkey of the engine that runs: for scripts, and for desktops that give apps no hotkeys.
  if (argc == 2) {
    const std::string action = switch_action(argv[1]);
    if (!action.empty()) {
      Json args = Json::object();
      args.set("action", Json(action));
      args.set("at", Json(static_cast<int64_t>(uptime_ms())));  // a desktop runs this again and again while a key is held
      Json request = Json::object();
      request.set("id", Json(1));
      request.set("cmd", Json("hotkeys.press"));
      request.set("args", args);
      PipeClient client;
      std::string reply, problem;
      Json answer;
      // What the action sets off is told to every client, and can arrive before this one's own answer.
      bool answered = client.connect(pipe_name(), 3000) && client.send(request.dump());
      for (int heard = 0; answered && heard < 100 && answer["id"].as_int(0) != 1; ++heard)
        answered = client.receive(reply) && Json::parse(reply, answer, problem);
      if (answered && answer["ok"].as_bool(false)) return 0;
      const std::string refused = answered ? answer["error"].as_string() : std::string();
      std::fprintf(stderr, "%s\n", refused.empty() ? "BuffrX is not running" : refused.c_str());
      return 1;
    }
  }
  CleanRestartArgs clean;
  const bool clean_restart = has_argument(argc, argv, "--clean-restart");
  if (clean_restart) {
    if (!parse_clean_restart_args(argc, argv, clean)) return 2;
    std::string error;
    if (!wait_clean_predecessor(clean, error)) {
      std::fprintf(stderr, "BuffrX clean restart: %s\n", error.c_str());
      return 1;
    }
  }
  // BuffrX started itself after libobs ended the engine (libobs_guard.cpp): the dying engine's single-instance mutex goes with its
  // process, so wait for that, then give the driver a moment. After the --open-link guard above, so a link can never reach it.
  bool relaunched = false;
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::strcmp(argv[i], "--relaunch-after") != 0) continue;
    wait_for_dying_engine(static_cast<unsigned long>(std::strtoul(argv[i + 1], nullptr, 10)));
    relaunched = true;
  }
  const bool package_smoke = has_argument(argc, argv, "--package-smoke-test");
  const bool capture_smoke = has_argument(argc, argv, "--capture-smoke-test");
  const bool speed_check_child = has_argument(argc, argv, "--speed-check");
  const bool print_version = has_argument(argc, argv, "--version");
  const bool autostart = has_argument(argc, argv, "--autostart");
  // Windows relaunched us after a crash (RegisterApplicationRestart): show what survived and do not start capturing
  // on a machine nobody is sitting at.
  const bool restarted = has_argument(argc, argv, "--restarted");

  if (print_version) {
    std::printf("BuffrX engine %s\n", kEngineVersion);
    return 0;
  }
  if (argc == 2 && (std::strcmp(argv[1], "--help") == 0 || std::strcmp(argv[1], "-h") == 0)) {
    std::printf("%s", switch_help().c_str());
    return 0;
  }

  // The words come first: even "BuffrX cannot save its settings here" is said in the person's language.
  std::string runtime_root = executable_directory();
  // Packaged layout keeps the engine beside the OBS binaries (bin/64bit on Windows, bin on Linux), so the runtime root is above
  // it; a development build sits in the repository root instead.
  if (const std::string packaged = packaged_runtime_root(runtime_root); !packaged.empty()) runtime_root = packaged;
  if (const std::string runtime_override = environment("BUFFRX_RUNTIME_ROOT"); !runtime_override.empty()) runtime_root = runtime_override;
  if (l10n::open(runtime_root + fs::kSep + "data" + fs::kSep + "buffrx" + fs::kSep + "locales")) l10n::use("auto");

  std::string data_root;
  bool portable = false;
  if (!resolve_data_root(data_root, portable)) {
    // Before the log exists, and started by a launcher that opens no console: a message box is the only
    // channel there is, and a launch that shows nothing at all is the worst failure this app can have.
    std::fprintf(stderr, "BuffrX: no writable data directory\n");
    fatal_notice("BuffrX cannot save its settings here.\n\n" + data_root +
                 "\n\nMove BuffrX to a folder you can save in, such as your Documents folder, then start it again.");
    return 2;
  }
  // Tests and development runs keep their state out of the user's real profile.
  const std::string override_root = environment("BUFFRX_DATA_ROOT");
  if (!override_root.empty()) {
    data_root = override_root;
    fs::make_dir(data_root);
  }
#ifndef _WIN32
  // Share links, logs and settings are the person's own: other accounts on the computer cannot look in.
  std::error_code kept;
  std::filesystem::permissions(data_root, std::filesystem::perms::owner_all, kept);
#endif

  fs::make_dir(data_root + fs::kSep + "logs");
  Log::instance().open(data_root + fs::kSep + "logs" + fs::kSep + (speed_check_child ? "speed_check.log" : "engine.log"));
  // The profile folder holds the person's name: it never reaches the file, so a log can be attached to a public issue.
  Log::instance().set_redactions(private_words());
  if (has_argument(argc, argv, "--hook-report")) {
    // Round 1 item 6: one redacted JSON document for the AMD tester. No libobs, no writes, no network. The optional
    // argument is a game's exe; only the names of files beside it are read as an anti-cheat hint.
    std::string exe_path;
    for (int i = 1; i + 1 < argc; ++i) {
      if (std::strcmp(argv[i], "--hook-report") == 0) {
        exe_path = argv[i + 1];
        break;
      }
    }
    std::vector<std::pair<std::string, std::string>> redactions = private_words();
    redactions.emplace_back(data_root, "<data root>");
    redactions.emplace_back(runtime_root, "<runtime root>");
    const std::string programdata = environment("PROGRAMDATA");
    if (programdata.size() > 3) redactions.emplace_back(programdata, "<program data>");
    std::printf("%s\n", buffrx::hook_report_collect(runtime_root, exe_path, redactions).c_str());
    return 0;
  }
  const uint64_t engine_started_ms = uptime_ms();
  // A media job is not a run of BuffrX: a line for each one buried the runs.
  if (argc < 2 || !std::string_view(argv[1]).starts_with("--media-")) {
    // One line at the top of every log file the run writes: which build this is, on what.
    char header[320];
    std::snprintf(header, sizeof(header), "BuffrX %s started, portable=%s, %s, test data root=%s", kEngineVersion,
                  portable ? "yes" : "no", system_line().c_str(), override_root.empty() ? "no" : "yes");
    Log::instance().begin_run(header);
  }
  install_crash_handler();
  // Every normal return from here on is an intentional exit, including the short-lived media jobs and
  // probe modes; unwinding from an exception still lets the exit trace report the callers.
  struct CleanExitOnReturn {
    ~CleanExitOnReturn() {
      if (std::uncaught_exceptions() == 0) bx::crash_log_mark_clean_exit();
    }
  } clean_exit_on_return;
  BX_LOG_INFO("BuffrX engine starting (portable=%s, data=%s, runtime=%s)", portable ? "yes" : "no", data_root.c_str(),
              runtime_root.c_str());
  BX_LOG_INFO("the engine's main thread is %lu", current_thread_number());
  if (speed_check_child) return bx::run_speed_check_child(runtime_root, data_root);

  if (has_argument(argc, argv, "--obs-init-smoke-test")) {
    if (override_root.empty()) { std::fprintf(stderr, "BUFFRX_DATA_ROOT required\n"); return 2; }
    const std::string only = environment("BUFFRX_TEST_OBS_PHASE");
    if (!only.empty() && only != "success" && only != "startup" && only != "video" && only != "modules" && only != "scene" && only != "outputs") {
      std::fprintf(stderr, "BUFFRX_TEST_OBS_PHASE must name a test phase\n"); return 2;
    }
    Config config{};
    config.clips_dir = data_root + "/clips";
    config.screenshots_dir = data_root + "/screenshots";
    apply_path_defaults(config, data_root);
    ObsHost host;
    std::string error;
    const std::string phase = only.empty() ? "success" : only;
    if (phase != "success") {
      host.enable_init_test_injection();
      write_env("BUFFRX_TEST_OBS_INIT", phase.c_str());
      const bool failed = !host.initialize(runtime_root, data_root, config, error);
      write_env("BUFFRX_TEST_OBS_INIT", nullptr);
      const bool clean = !obs_initialized();
      std::printf("phase=%s failed=%d clean=%d error=%s\n", phase.c_str(), failed, clean, error.c_str());
      std::fflush(stdout);
      if (!failed || !clean) return 3;
    }
    if (phase == "success" || phase == "startup" || phase == "video") {
      error.clear();
      const bool started = host.initialize(runtime_root, data_root, config, error);
      host.shutdown();
      host.shutdown();
      const bool stopped = !obs_initialized();
      std::printf("phase=%s started=%d double_shutdown_clean=%d error=%s\n", phase.c_str(), started, stopped, error.c_str());
      if (!started || !stopped) return 4;
    }
    auto refused = [&](ObsHost& candidate, const char* label) {
      error.clear();
      const bool started = candidate.initialize(runtime_root, data_root, config, error);
      const bool clean = !obs_initialized();
      const bool restart = error.find("restart") != std::string::npos;
      std::printf("phase=%s %s refused=%d clean=%d restart_required=%d error=%s\n", phase.c_str(), label, !started, clean, restart, error.c_str());
      return !started && clean && restart;
    };
    if (!refused(host, "same_host")) return 5;
    ObsHost other;
    if (!refused(other, "new_host")) return 6;
    return 0;
  }

  if (has_argument(argc, argv, "--update-probe")) {
    // One fetch of the release feed, printed for a probe. Never part of the product's own path.
    const UpdateFeed feed = fetch_update_feed(update_feed_url(), 15000,
                                              std::string("BuffrX/") + kEngineVersion);
    std::printf("BUFFRX_UPDATE_PROBE ok=%d latest=%s error=%s url=%s digest=%s\n", feed.ok ? 1 : 0,
                feed.latest.c_str(), feed.error.c_str(), feed.url.c_str(), feed.digest.c_str());
    return feed.ok ? 0 : 4;
  }

  if (has_argument(argc, argv, "--update-download")) {
    // --update-download <url> <digest> <dest>: proves the verify path against a served file.
    std::string values[3];
    int found = 0;
    for (int i = 1; i + 1 < argc && found < 3; ++i) {
      if (std::string(argv[i]) == "--update-download") {
        for (int k = 1; k <= 3 && i + k < argc; ++k) values[found++] = argv[i + k];
        break;
      }
    }
    const DownloadOutcome out = download_verified(values[0], values[1], values[2], 15000);
    std::printf("BUFFRX_UPDATE_DOWNLOAD ok=%d path=%s error=%s\n", out.ok ? 1 : 0, out.path.c_str(),
                out.error.c_str());
    return out.ok ? 0 : 5;
  }

  if (has_argument(argc, argv, "--video-probe")) {
    return run_video_probe(runtime_root, data_root);
  }

  if (has_argument(argc, argv, "--audio-sessions")) {    // Who is on the sound card: the sessions EarTrumpet shows, and the process behind each.
    std::string session_error;
    const std::vector<std::string> sessions = list_audio_sessions(session_error);
    if (sessions.empty()) {
      std::printf("BUFFRX_AUDIO_SESSIONS_FAIL %s\n", session_error.c_str());
      return 3;
    }
    for (const std::string& line : sessions) std::printf("%s\n", line.c_str());
    std::printf("BUFFRX_AUDIO_SESSIONS_OK %zu sessions\n", sessions.size());
    return 0;
  }

  // The editor's media work (media_export.h). Each runs in its own short-lived process started by the
  // editor window and prints one machine-readable result; an export also prints "PROGRESS 0.42" lines.
  {
    const std::vector<std::string> args = program_arguments(argc, argv);
    auto argument_after = [&](const char* flag, size_t offset) -> std::string {
      for (size_t a = 0; a + offset < args.size(); ++a) {
        if (args[a] == flag) return args[a + offset];
      }
      return std::string();
    };
    auto has_flag = [&](const char* flag) { return std::find(args.begin(), args.end(), flag) != args.end(); };
    if (has_flag("--compat-selftest")) {
      std::string report_file;
      std::string selftest_error;
      const bool ok = bx::compat_selftest_run(data_root, report_file, selftest_error);
      if (ok) std::printf("BUFFRX_SELFTEST_OK\n");
      else std::printf("BUFFRX_SELFTEST_FAIL %s\n", selftest_error.c_str());
      return ok ? 0 : 6;
    }
    // Only short-lived media jobs should yield CPU and I/O bandwidth to the game.
    if (args.size() > 1 && args[1].starts_with("--media-")) yield_to_the_game();
    if (has_flag("--media-info")) {
      const MediaDetails details = media_details(argument_after("--media-info", 1));
      Json json = Json::object();
      json.set("ok", Json(details.ok));
      if (!details.ok) json.set("error", Json(details.reason));
      json.set("duration", Json(details.duration));
      json.set("width", Json(details.width));
      json.set("height", Json(details.height));
      json.set("sample_aspect_ratio", Json(details.sample_aspect_ratio));
      json.set("fps", Json(details.fps));
      json.set("video_codec", Json(details.video_codec));
      json.set("video_kbps", Json(details.video_kbps));
      Json color = Json::object();
      color.set("bit_depth", Json(details.video_color.bit_depth));
      color.set("primaries", Json(color_primaries_name(details.video_color.primaries)));
      color.set("transfer", Json(color_transfer_name(details.video_color.transfer)));
      color.set("matrix", Json(color_matrix_name(details.video_color.matrix)));
      color.set("range", Json(color_range_name(details.video_color.range)));
      color.set("classification", Json(video_color_class_name(details.video_color.classification)));
      color.set("conflict", Json(details.video_color.conflict));
      json.set("video_color", color);
      json.set("bytes", Json(details.bytes));
      json.set("modified", Json(details.modified));
      // The file's own audio layout (audio_layout.h): the editor labels and mixes from this, never from
      // the capture settings of the moment the file is opened.
      json.set("audio_buffrx", Json(details.layout.buffrx));
      json.set("audio_aggregate", Json(details.layout.aggregate));
      json.set("audio_complete", Json(details.layout.complete));
      Json tracks = Json::array();
      for (const MediaTrack& track : details.audio) {
        Json entry = Json::object();
        entry.set("index", Json(track.index));
        entry.set("channels", Json(track.channels));
        entry.set("sample_rate", Json(track.sample_rate));
        entry.set("title", Json(track.title));
        entry.set("role", Json(track.role));
        Json sources = Json::array();
        for (const std::string& source : track.sources) sources.push(Json(source));
        entry.set("sources", sources);
        tracks.push(entry);
      }
      json.set("audio", tracks);
      std::printf("%s\n", json.dump().c_str());
      return details.ok ? 0 : 3;
    }
    if (has_flag("--media-packets")) {
      // The Timeline dedupe spike's probe: every packet of a file as packet_hash.h hashes it, one line each, after one line of stream signature.
      const PacketReport report = media_packet_report(argument_after("--media-packets", 1));
      if (!report.ok) {
        std::printf("error %s\n", report.reason.c_str());
        return 3;
      }
      std::printf("sig %s\n", report.signature.c_str());
      for (const PacketLine& line : report.lines) {
        if (line.kind == 'v') std::printf("v %d %u %u %016llx\n", line.key ? 1 : 0, line.size, line.vcl_bytes, static_cast<unsigned long long>(line.hash));
        else std::printf("a %d %u %016llx\n", line.stream, line.size, static_cast<unsigned long long>(line.hash));
      }
      return 0;
    }
    if (has_flag("--media-concat")) {
      // The same probe: `--media-concat <out> <in> <in> ...` joins the files by stream copy exactly as a Timeline save joins its chunks.
      std::vector<std::string> inputs;
      std::string output;
      for (size_t a = 0; a < args.size(); ++a) {
        if (args[a] != "--media-concat") continue;
        if (a + 2 < args.size()) {
          output = args[a + 1];
          inputs.assign(args.begin() + static_cast<std::ptrdiff_t>(a) + 2, args.end());
        }
        break;
      }
      Json json = Json::object();
      std::string join_error;
      double first_keyframe = 0.0;
      bool joined = false;
      if (output.empty() || inputs.empty()) {
        join_error = "usage: --media-concat <out> <in> [<in> ...]";
      } else {
        const MediaDetails last = media_details(inputs.back());
        joined = last.ok && media_concat(inputs, output, 0.0, last.duration, join_error, &first_keyframe);
      }
      json.set("ok", Json(joined));
      if (!joined) json.set("error", Json(join_error));
      if (joined) json.set("duration", Json(media_details(output).duration));
      json.set("first_keyframe", Json(first_keyframe));
      std::printf("%s\n", json.dump().c_str());
      return joined ? 0 : 3;
    }
    if (has_flag("--media-join")) {
      // A Timeline save's join, run in a child of its own so the engine's media lock stays free: the spec
      // is a JSON file (MediaJoinRequest's fields), and run_media_join prints the result it writes beside
      // the clip. 0 when the join was written, 3 when it was not.
      const std::string join_spec = argument_after("--media-join", 1);
      if (join_spec.empty()) {
        std::printf("usage: --media-join <spec.json>\n");
        return 2;
      }
      return run_media_join(join_spec);
    }
    if (has_flag("--media-sequence")) {
      // Which frames of the probe window (present-loop --probe) a recording holds: exact skips and repeats.
      const std::string seconds_text = argument_after("--media-sequence", 2);
      const SequenceReport report = media_sequence_report(argument_after("--media-sequence", 1),
                                                          seconds_text.empty() ? 20.0 : std::atof(seconds_text.c_str()));
      Json json = Json::object();
      json.set("ok", Json(report.ok));
      if (!report.ok) json.set("error", Json(report.reason));
      json.set("decoded", Json(report.decoded));
      json.set("unreadable", Json(report.unreadable));
      json.set("recorded_fps", Json(std::round(report.recorded_fps * 10.0) / 10.0));
      json.set("source_per_second", Json(std::round(report.source_per_second * 10.0) / 10.0));
      json.set("repeats", Json(report.repeats));
      json.set("backwards", Json(report.backwards));
      json.set("worst_stall_frames", Json(report.worst_stall_frames));
      Json histogram = Json::array();
      for (int count : report.delta_histogram) histogram.push(Json(count));
      json.set("delta_histogram", histogram);
      std::printf("%s\n", json.dump().c_str());
      return report.ok ? 0 : 3;
    }
    if (has_flag("--media-frames")) {
      // The probe behind "the video is choppy": packet timing and repeated frames, measured from the file.
      const std::string seconds_text = argument_after("--media-frames", 2);
      const FrameReport report = media_frame_report(argument_after("--media-frames", 1),
                                                    seconds_text.empty() ? 8.0 : std::atof(seconds_text.c_str()));
      Json json = Json::object();
      json.set("ok", Json(report.ok));
      if (!report.ok) json.set("error", Json(report.reason));
      json.set("duration", Json(report.duration));
      json.set("nominal_fps", Json(std::round(report.nominal_fps * 10.0) / 10.0));
      json.set("average_fps", Json(std::round(report.average_fps * 10.0) / 10.0));
      json.set("packets", Json(report.packets));
      json.set("fps_min_second", Json(report.frames_per_second_min));
      json.set("gaps", Json(report.gaps));
      json.set("gap_seconds_total", Json(std::round(report.gap_seconds_total * 1000.0) / 1000.0));
      Json worst = Json::array();
      for (double gap : report.worst_gaps_ms) worst.push(Json(std::round(gap * 10.0) / 10.0));
      json.set("worst_gaps_ms", worst);
      json.set("decoded", Json(report.decoded));
      json.set("repeats", Json(report.repeats));
      json.set("repeat_percent", Json(report.decoded > 0 ? std::round(report.repeats * 1000.0 / report.decoded) / 10.0 : 0.0));
      Json runs = Json::array();
      for (int count : report.repeat_runs) runs.push(Json(count));
      json.set("repeat_runs", runs);
      std::printf("%s\n", json.dump().c_str());
      return report.ok ? 0 : 3;
    }
    if (has_flag("--media-peaks")) {
      std::vector<std::vector<float>> peaks;
      std::vector<bool> decoded;
      std::string peaks_error;
      const int buckets = std::atoi(argument_after("--media-peaks", 2).c_str());
      // `raw` is opt-in: an older caller gets the per-track normalisation it has always had, while the
      // editor asks for one absolute scale so its lanes compare honestly.
      const bool raw = argument_after("--media-peaks", 3) == "raw";
      const bool ok = media_peaks(argument_after("--media-peaks", 1), buckets > 0 ? buckets : 600, peaks,
                                  peaks_error, &decoded, !raw);
      Json json = Json::object();
      json.set("ok", Json(ok));
      if (!ok) json.set("error", Json(peaks_error));
      Json lanes = Json::array();
      // Four decimals only for `raw`: its lanes share one absolute scale, so two rounded a quiet track
      // (below -46 dBFS) to silence. A normalised lane still gets two, which is plenty and keeps the line short.
      const float scale = raw ? 10000.0f : 100.0f;
      for (const std::vector<float>& lane : peaks) {
        Json values = Json::array();
        for (float value : lane) values.push(Json(std::round(value * scale) / scale));
        lanes.push(values);
      }
      json.set("tracks", lanes);
      // A lane whose decoder did not open is all zeros in `tracks`; this says which, so the editor can
      // call it unreadable rather than silent. The ordinals match the file's audio streams.
      Json readable = Json::array();
      for (bool lane : decoded) readable.push(Json(lane));
      json.set("decoded", readable);
      json.set("raw", Json(raw));
      std::printf("%s\n", json.dump().c_str());
      return ok ? 0 : 3;
    }
    if (has_flag("--media-keyframes")) {
      std::vector<double> keyframes;
      std::string keyframe_error;
      const bool ok = media_keyframes(argument_after("--media-keyframes", 1), keyframes, keyframe_error);
      Json json = Json::object();
      json.set("ok", Json(ok));
      if (!ok) json.set("error", Json(keyframe_error));
      Json times = Json::array();
      for (double time : keyframes) times.push(Json(time));
      json.set("keyframes", times);
      std::printf("%s\n", json.dump().c_str());
      return ok ? 0 : 3;
    }
    if (has_flag("--media-audio")) {
      std::string audio_error;
      const bool ok = media_audio_track(argument_after("--media-audio", 1), std::atoi(argument_after("--media-audio", 2).c_str()),
                                        argument_after("--media-audio", 3), audio_error);
      Json json = Json::object();
      json.set("ok", Json(ok));
      if (!ok) json.set("error", Json(audio_error));
      std::printf("%s\n", json.dump().c_str());
      return ok ? 0 : 3;
    }
    if (has_flag("--media-loudness")) {
      // The Timeline bar's levels for one file, as the engine would cache them: a byte per second (0..255).
      std::vector<float> rms;
      std::string loudness_error;
      const bool ok = media_loudness(argument_after("--media-loudness", 1), rms, loudness_error);
      Json json = Json::object();
      json.set("ok", Json(ok));
      if (!ok) json.set("error", Json(loudness_error));
      Json values = Json::array();
      for (uint8_t level : timeline_loudness_bytes(rms)) values.push(Json(static_cast<int>(level)));
      json.set("levels", values);
      std::printf("%s\n", json.dump().c_str());
      return ok ? 0 : 3;
    }
    if (has_flag("--media-live")) return media_live_main();
    if (has_flag("--media-export")) {
      // The job is a JSON file (ExportJob's fields), so no path or number is ever split by a shell.
      const std::string job_path = argument_after("--media-export", 1);
      std::ifstream job_file(std::filesystem::path(reinterpret_cast<const char8_t*>(job_path.c_str())), std::ios::binary);
      std::string text((std::istreambuf_iterator<char>(job_file)), std::istreambuf_iterator<char>());
      if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);  // a UTF-8 BOM
      Json spec;
      std::string parse_error;
      if (text.empty() || !Json::parse(text, spec, parse_error)) {
        std::printf("EXPORT_FAIL the export job could not be read\n");
        return 2;
      }
      ExportJob job;
      if (!export_job_from_json(spec, job, parse_error)) {
        std::printf("EXPORT_FAIL %s\n", parse_error.c_str());
        return 2;
      }
      if (job.replace_original) {
        // The media process exits before the normal engine startup. Initialise the same library roots
        // here so the replacement can recycle the original while retaining the library's path checks.
        Config media_config;
        std::string config_error;
        if (load_config(data_root + fs::kSep + "config.json", media_config, config_error)) {
          apply_path_defaults(media_config, data_root);
          library_init(library_paths_from(media_config, data_root));
          session_store_init(sessions_dir(media_config));
          session_store_set_recovered_filter(silence_recovered_backup);
        } else {
          BX_LOG_WARN("replacement backup will stay beside the original: settings could not be read: %s", config_error.c_str());
        }
      }
      std::string used, export_error;
      const bool ok = media_export(job, [](double share) {
        std::printf("PROGRESS %.3f\n", share);
        std::fflush(stdout);
      }, used, export_error);
      if (!ok) {
        std::printf("EXPORT_FAIL %s\n", export_error.c_str());
        return 3;
      }
      std::printf("EXPORT_OK encoder=%s %s\n", used.c_str(), job.output.c_str());
      return 0;
    }
  }

  // Media probes: the same functions the library and the editor use, reachable without the interface.
  // They exist so clip handling can be verified on real files from a script.
  for (int i = 1; i < argc; ++i) {
    const std::string flag = argv[i];
    const bool is_probe = flag == "--media-probe";
    const bool is_thumb = flag == "--media-thumb";
    const bool is_trim = flag == "--media-trim";
    if (!is_probe && !is_thumb && !is_trim) continue;
    if (i + 1 >= argc) {
      std::fprintf(stderr, "usage: %s <file> [output] [number]\n", flag.c_str());
      return 2;
    }
    const std::string file = argv[i + 1];
    if (is_probe) {
      const MediaInfo info = media_probe(file);
      if (!info.ok) {
        std::printf("MEDIA_PROBE_FAIL %s\n", info.reason.c_str());
        return 3;
      }
      std::printf("MEDIA_PROBE_OK duration=%.3f width=%d height=%d video=%s audio=%s\n", info.duration_seconds,
                  info.width, info.height, info.video_codec.c_str(),
                  info.audio_codec.empty() ? "none" : info.audio_codec.c_str());
      return 0;
    }
    std::string error;
    if (is_thumb) {
      const std::string output = i + 2 < argc ? argv[i + 2] : file + ".thumb.jpg";
      const int width = i + 3 < argc ? std::atoi(argv[i + 3]) : 320;
      if (!media_thumbnail(file, output, width, 1.0, error)) {
        std::printf("MEDIA_THUMB_FAIL %s\n", error.c_str());
        return 3;
      }
      std::printf("MEDIA_THUMB_OK %s\n", output.c_str());
      return 0;
    }
    const double start = i + 2 < argc ? std::atof(argv[i + 2]) : 0.0;
    const double length = i + 3 < argc ? std::atof(argv[i + 3]) : 0.0;
    const std::string output = i + 4 < argc ? argv[i + 4] : file + ".trim.mkv";
    if (!media_trim(file, output, start, length, error)) {
      std::printf("MEDIA_TRIM_FAIL %s\n", error.c_str());
      return 3;
    }
    std::printf("MEDIA_TRIM_OK %s\n", output.c_str());
    return 0;
  }

  // An engine on its own data root (a test, a probe) is not the person's BuffrX: it must be able to run
  // beside the one they are using, as the acceptance harness and the benchmarks already assume.
  if (!speed_check_child && !package_smoke && !capture_smoke && environment("BUFFRX_DATA_ROOT").empty()) {
    if (!acquire_single_instance()) {
      BX_LOG_INFO("another engine instance is already running");
      // Started again from the launcher (BuffrX opened a second time): the running engine shows its
      // panel, the way any single-instance app comes to the front.
      if (has_argument(argc, argv, "--show")) {
        PipeClient client;
        std::string reply;
        if (client.connect(pipe_name(), 3000) &&
            client.send(R"({"id":1,"cmd":"ui.show","args":{"view":"compact"}})") && client.receive(reply)) {
          let_others_take_focus();
        }
      }
      // A link clicked while BuffrX runs: the running engine fetches it and shows its panel.
      if (!open_link.empty()) {
        PipeClient client;
        std::string reply;
        Json args = Json::object();
        args.set("url", Json(open_link));
        Json request = Json::object();
        request.set("id", Json(1));
        request.set("cmd", Json("link.open"));
        request.set("args", args);
        if (client.connect(pipe_name(), 3000)) {
          let_others_take_focus();
          client.send(R"({"id":2,"cmd":"ui.show","args":{"view":"main"}})");
          client.receive(reply);
          client.send(request.dump());
          client.receive(reply);
        }
      }
      return 0;
    }
  }

  // Apply only after single-instance arbitration: a second launch must show the running engine instead.
  const bool apply_probe = has_argument(argc, argv, "--apply-update");
  const bool normal_start = autostart || has_argument(argc, argv, "--show") || apply_probe;
  if (kAutoUpdate && normal_start && !clean_restart && !has_argument(argc, argv, "--update-resume") &&
      update_marker_exists(data_root) && run_update_apply(data_root, runtime_root, kEngineVersion, autostart) == 0) {
    release_single_instance();
    return 0;
  }
  if (apply_probe) {
    release_single_instance();
    return 1;
  }

  if (!speed_check_child && open_link.empty() && !package_smoke && !capture_smoke &&
      !has_argument(argc, argv, "--compat-report") && !has_argument(argc, argv, "--benchmark-seconds") &&
      !has_argument(argc, argv, "--apply-update") && !has_argument(argc, argv, "--update-resume") &&
      environment("BUFFRX_NO_GOVERNOR").empty() && environment("BUFFRX_NO_SPEED_CHECK").empty()) {
    Config startup_config;
    std::string startup_error;
    if (load_config(data_root + fs::kSep + "config.json", startup_config, startup_error)) {
      apply_path_defaults(startup_config, data_root);
      l10n::use(startup_config.language);
      if (startup_config.start_buffering && startup_config.codec_auto_picked && startup_config.codec_h264_default_migrated)
        bx::run_startup_speed_check(data_root, startup_config);
    }
  }

  ObsHost host;
  PlatformWindow window;
  Protocol protocol(host, window, data_root, portable, data_root + fs::kSep + "config.json");
  protocol.set_runtime_root(runtime_root);

  std::string error;
  // Problems found before the notification card exists are held here and said once it does, so a settings file
  // that was set aside and a capture target that is no longer there are not log-only.
  std::vector<std::pair<std::string, std::string>> startup_notes;
  if (!protocol.load_settings(error)) {
    BX_LOG_WARN("settings could not be read (%s); using defaults", error.c_str());
    startup_notes.emplace_back("Your settings were reset",
                               "BuffrX could not read its settings, so it started with the defaults. The old file is kept as config.json.unreadable.");
  }
  Config& config = protocol.config();
  BX_LOG_INFO("interface language: %s (setting %s)", l10n::use(config.language).c_str(), config.language.c_str());
  // Every entry point reaches this check, including Windows startup and buffrx:// links which start
  // the engine directly. A second launch was handed to the existing instance before this point.
  const bool utility = package_smoke || capture_smoke || has_argument(argc, argv, "--benchmark-seconds") || has_argument(argc, argv, "--compat-report");
  if (kAdministratorStart && elevation_needed(config.run_as_admin, process_is_elevated(), utility)) {
    // The elevated copy must be able to acquire the single-instance mutex as soon as UAC returns.
    release_single_instance();
    const unsigned long result = relaunch_as_administrator();
    if (result != kElevationStarted && result != kElevationDeclined) {
      BX_LOG_ERROR("administrator launch failed: Windows error %lu", result);
      fatal_notice("BuffrX could not start as administrator.\n\nWindows error " + std::to_string(result) +
                   ".\n\nTry launching BuffrX again.");
    }
    return result == kElevationStarted || result == kElevationDeclined ? 0 : 2;
  }
  if (!utility) join_desktop(environment("BUFFRX_DATA_ROOT").empty());
  // Validate the saved source and keep a temporarily missing pinned window selected.
  {
    std::string target_reason;
    if (!validate_capture_target(config, target_reason)) {
      if (config.capture_mode == "window") {
        BX_LOG_NOTE("waiting for the selected capture window: %s", target_reason.c_str());
      } else {
        BX_LOG_WARN("capture target falling back to display: %s", target_reason.c_str());
        startup_notes.emplace_back("Recording the whole screen",
                                   "The capture target is not available. Pick a source under Settings > Capture.");
      }
    }
  }

  // The chosen display is not there (unplugged, a docking station left, a remote session): the capture follows the
  // primary and keeps the saved device, so it returns on its own when the screen does. Say it at start once, because
  // the tick's notice only fires on a change and a start already fallen back has none.
  if (config.capture_mode == "display") {
    const DisplayPick pick = pick_display(host.displays(), config.display_id, config.display_name);
    if (!pick.found) {
      startup_notes.emplace_back("No display to record",
                                 "No display was found, so there is nothing to capture until one is connected.");
    } else if (pick.primary_fallback) {
      startup_notes.emplace_back("The display is not connected",
                                 "BuffrX records the primary display until it comes back. Pick another display on the Video page if you meant to.");
    }
  }

  // An older clips folder is tidied once into Layout A (library_layout.h) before the library and the session store open on it:
  // Display Capture becomes Desktop, Shared with me becomes Received, sessions becomes Timeline, and an edit joins its clip.
  // Renames only: nothing is deleted or overwritten, and a file that cannot be placed stays where it is.
  // An engine on an isolated data root (a test, a smoke run, a probe: BUFFRX_DATA_ROOT) never tidies unless BUFFRX_TIDY_LAYOUT is set:
  // with no clips folder in its own config it would be the person's real Videos\BuffrX, and a test run once tidied it.
  if (override_root.empty() || !environment("BUFFRX_TIDY_LAYOUT").empty()) {
    LayoutRoots roots;
    roots.clips_dir = config.clips_dir;
    roots.shots_dir = config.screenshots_dir;
    const LayoutReport tidied = layout_tidy(roots, recordings_base_dir(config), data_root);
    if (tidied.renamed + tidied.moved > 0) {
      startup_notes.emplace_back("Your clips folder was tidied",
                                 "BuffrX renamed or moved " + std::to_string(tidied.renamed + tidied.moved) +
                                     " folders and files into the new layout. Nothing was deleted.");
    }
  }
  library_init(library_paths_from(config, data_root));
  // Sessions live under the recordings folder: one directory per recording, holding its chunks and the
  // index that recovery, retention and range export all read. The clips directory itself is created
  // here so the store can refuse a root whose parent does not exist instead of inventing one.
  fs::make_dir(config.clips_dir);
  session_store_init(sessions_dir(config));
  // Set before anything reads a session: a read is what recovers a crashed one's chunks.
  session_store_set_recovered_filter(silence_recovered_backup);
  // Read once now: what a crash left is recovered (and its backup copy silenced) at this start, not at the next look.
  {
    std::string listing_error;
    session_store_load(listing_error);
  }
  // Retention runs once at start, before the buffer exists: nothing is being recorded yet.
  if (config.recordings_budget_gb > 0) {
    std::vector<std::string> pruned;
    int64_t freed = 0, remaining = 0;
    std::string prune_error;
    session_prune(static_cast<int64_t>(config.recordings_budget_gb) * 1024 * 1024 * 1024, "", pruned, freed,
                  remaining, prune_error);
  }

  if (!package_smoke) protocol.apply_hotkeys();

  host.set_display_recovery_chain(clean.chain);
  const bool wants_window = config.capture_mode == "window";
  if (restore_display_follow_after_restart(clean.chain, config.capture_mode, config.auto_game_capture, config.timeline_minutes) &&
      !protocol.restore_startup_display_follow(error)) {
    BX_LOG_WARN("could not restore display follow: %s", error.c_str());
  }
  if (!host.initialize(runtime_root, data_root, config, error)) {
    BX_LOG_ERROR("engine failed to start: %s", error.c_str());
    if (capture_smoke) {
      std::printf("BUFFRX_CAPTURE_SMOKE_FAIL %s\n", error.c_str());
      return 4;
    }
    // A full machine is not a broken package: the person is told the RAM looks full, in the words of memory_policy.h. The probe
    // variable that fakes the reading (BUFFRX_TEST_FREE_MB) skips the box so a test never waits on a click.
    if (host.memory_full()) {
      if (read_env("BUFFRX_TEST_FREE_MB", nullptr, 0) == 0) fatal_notice(error);
      return 4;
    }
    // A packaged build that cannot start libobs is a broken package; report it plainly.
    fatal_notice("BuffrX could not start its capture engine.\n\n" + error);
    return 4;
  }
  if (wants_window && config.capture_mode != "window") {
    startup_notes.emplace_back("Recording the whole screen", "This desktop cannot share a single window.");
  }
  // FFmpeg's messages become the engine's, under one prefix, and its per-file chatter is said once.
  // Installed after libobs starts: the runtime sets its own callback while it loads its modules.
  media_install_log_callback();
  // An older version's encoder step is ignored and cleared here; config.json does not carry it any more.
  config.encoder_speed_step = 0;

  // The first start picks the codec from the hardware (decided with the user, 2026-11-05): H.264 unless an AV1 encoder is
  // there, and the answer is remembered, so a codec the person chooses afterwards is never overridden again.
  if (!config.codec_auto_picked) {
    const std::string picked = host.preferred_codec();
    config.codec_auto_picked = true;
    if (picked != config.codec) {
      config.codec = picked;
      std::string pick_error;
      if (!host.apply(config, true, pick_error)) {
        BX_LOG_WARN("the codec chosen for this GPU did not start (%s); keeping it stored for the next attempt", pick_error.c_str());
      } else {
        BX_LOG_INFO("first start: %s is the codec this GPU encodes", picked.c_str());
      }
    }
    std::string pick_save_error;
    if (!save_config(data_root + fs::kSep + "config.json", config, pick_save_error)) {
      BX_LOG_WARN("the codec choice was not written: %s", pick_save_error.c_str());
    }
  }
  // Decided with the owner (2026-11-14): AV1 is the default only on NVENC. A config the first start auto-picked AV1 for on another
  // vendor (AMD's av1_texture_amf ended a user in driver resets) moves to H.264 once; AV1 stays a choice on the Video page.
  if (!config.codec_h264_default_migrated) {
    const bool moves = codec_default_migration_due(config.codec, config.codec_auto_picked, false, host.preferred_codec() == "av1");
    config.codec_h264_default_migrated = true;
    if (moves) {
      config.codec = "h264";
      // A step the governor took on AV1 says nothing about H.264, and on the AMD reports it was taken on a dead encoder.
      config.encoder_speed_step = 0;
      std::string move_error;
      if (!host.apply(config, true, move_error)) BX_LOG_WARN("the move to H.264 did not start (%s); keeping it stored for the next attempt", move_error.c_str());
      BX_LOG_NOTE("codec moved from the auto-picked AV1 to H.264: this GPU's AV1 encoder is not NVENC");
      startup_notes.emplace_back("Clips now use H.264", "H.264 is the most compatible choice on this graphics card. AV1 is still on the Video page.");
    }
    std::string move_save_error;
    if (!save_config(data_root + fs::kSep + "config.json", config, move_save_error)) {
      BX_LOG_WARN("the codec migration was not written: %s", move_save_error.c_str());
    }
  }

  PipeServer server;
  // The interface, drawn in this process (src/engine/ui): it sends the protocol's own commands through
  // Protocol::handle and receives every event the pipe clients do.
  ui::UiHost ui_host;
  auto emit = [&](const std::string& frame, bool status = false) {
    server.broadcast_async(frame, status);
    ui_host.push_event(frame);
  };
  // The engine's own notification card (toast.h): created with the message window below, safe to call
  // from any thread. Its colours follow the stored theme (themes.h).
  Toast toast;
  // The mark that says a manual recording is running (rec_mark.h): a window of the engine's own, over
  // the game, never in the clip.
  RecMark rec_mark;
  // The settings the window, status and notification threads read. `apply_patch` rewrites protocol.config()
  // under the engine lock, so a reference to it is not safe off that lock: a std::string in it (clips_dir)
  // can be freed under a reader. This copy is refreshed by the tick under the engine lock and read under its
  // own mutex, so a reader always sees a value that stays put while it is used.
  struct UiConfig {
    std::mutex mutex;
    Config value;
    Config get() {
      std::lock_guard<std::mutex> lock(mutex);
      return value;
    }
    void set(const Config& next) {
      std::lock_guard<std::mutex> lock(mutex);
      value = next;
    }
  };
  auto ui_config = std::make_shared<UiConfig>();
  ui_config->value = config;
  auto ui_settings = [ui_config] { return ui_config->get(); };
  // A notice makes a sound only when it asks for one (`chime`): a background notice is a card and nothing else.
  // Whether the asked-for chime plays (the sound setting, or a card skipped over a game) is the toast's call.
  // Save cards are anchored to a foreground panel. Other views can suppress a duplicate card with panel_in_front.
  // `capture_active`: the buffer, a recording or Timeline is writing, so the chime follows Sound while recording (the
  // card still draws when cards are enabled). The master switch stays the first gate: a legacy profile with
  // notifications off remains fully muted even when its stored sound preference is still true. With hidden cards on,
  // no card draws and requested chimes still follow the sound and recording flags; hiding never forces sound.
  auto notify = [&, ui_config](ToastKind kind, const std::string& title, const std::string& detail,
                               ToastChime chime = ToastChime::none, bool panel_in_front = false, NoticeData payload = {}) {
    const Config settings = ui_config->get();
    if (!settings.notifications) return;
    toast.show(kind, title, detail, chime, settings.notification_sound, toast_colors(settings.theme),
               settings.notify_over_fullscreen && !buffrx::kLaunchQuietBuild, panel_in_front, false,
               host.capture_wanted() || host.timeline_writer_active(),
               settings.notify_sound_while_recording, !settings.hide_notification_cards, settings.notification_seconds,
               std::move(payload));
  };
  // Session membership follows the game's lifetime. Losing focus (including to this card) is not an exit.
  struct GameRun {
    ProcessExitWatch watch;
    bool watching = false;
    uintptr_t hwnd = 0;
    uint64_t started = 0, ended = 0;
    NoticeData saves;
  };
  std::mutex runs_mutex;
  std::map<uint32_t, GameRun> runs;
  uint32_t recent_game = 0;
  uint32_t last_notice_poll = 0;
  auto poll_sessions = [&](uint32_t now) {
    if (now - last_notice_poll < 500) return;
    last_notice_poll = now;
    std::lock_guard<std::mutex> guard(runs_mutex);
    if (!config.notifications || config.hide_notification_cards || (!config.notify_game && !config.notify_session)) {
      runs.clear();
      recent_game = 0;
      return;
    }
    const auto time = uptime_ms();
    for (auto it = runs.begin(); it != runs.end();) {
      auto& run = it->second;
      uint32_t exit_code = 0;
      if (!config.notify_session) run.saves.files.clear();
      if (!run.ended && (run.watching ? run.watch.exited(exit_code) : !window_still_exists(run.hwnd))) run.ended = time;
      if (!run.ended || time - run.ended < 2000) { ++it; continue; }
      if (config.notify_session && run.saves.recap()) {
        const std::string detail = run.saves.game + " \xC2\xB7 " + recap_time(run.ended - run.started);
        notify(ToastKind::info, "Session complete", detail, ToastChime::none, false, std::move(run.saves));
      }
      if (it->first == recent_game) recent_game = 0;
      it = runs.erase(it);
    }
    ForegroundWindow front;
    if (!foreground_window(front) || front.exe.empty()) return;
    if (!notice_matches_capture(config.capture_mode, config.auto_game_capture, config.window_id, config.game_title, front.exe)) return;
    const bool included = (config.capture_mode == "game" && !config.auto_game_capture && !config.game_title.empty()) ||
                          game_process_included(front.exe, config.game_inclusions, config.game_exclusions) ||
                          ((config.timeline_windowed_games || (config.game_only && config.auto_game_capture)) &&
                           game_windowed_eligible(front.exe, config.game_inclusions, config.game_exclusions));
    auto label = screenshot_game_title(front.exe, front.title, front.fullscreen || included, config.game_exclusions);
    if (label.empty()) return;
    const uint32_t pid = window_pid(front.hwnd);
    if (!pid || pid == process_id()) return;
    recent_game = pid;
    auto [it, fresh] = runs.try_emplace(pid);
    auto& run = it->second;
    run.hwnd = front.hwnd;
    if (!run.watching) run.ended = 0;
    if (!fresh) return;
    run.watching = run.watch.open(pid);
    run.started = time;
    run.saves.game = label;
    if (config.notify_game && !buffrx::kLaunchQuietBuild) notify(ToastKind::info, "Game detected", label);
  };
  auto saved_notice = [&](SaveKind kind, const std::string& file, const std::string& title,
                          const std::string& detail, ToastChime chime, bool show = true) {
    const Config prefs = ui_settings();
    if (file.empty() || !prefs.notifications) return;
    if (prefs.notify_session && !prefs.hide_notification_cards) {
      std::lock_guard<std::mutex> guard(runs_mutex);
      const auto it = runs.find(recent_game);
      if (it != runs.end()) it->second.saves.add(file,kind);
    }
    if (!show || !prefs.notify_saves) return;
    NoticeData data;
    data.add(file,kind);
    notify(ToastKind::success, title, detail, chime, false, std::move(data));
  };
  auto folder_of = [](const std::string& path) {
    const size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos || slash == 0) return std::string();
    const size_t parent = path.find_last_of("\\/", slash - 1);
    return path.substr(parent == std::string::npos ? 0 : parent + 1, slash - (parent == std::string::npos ? 0 : parent + 1));
  };
  host.on_clip_saved = [&, ui_config](const std::string& path) {
    const double seconds = probe_duration(path);
    Json data = Json::object();
    data.set("file", Json(path));
    data.set("name", Json(path.substr(path.find_last_of("\\/") + 1)));
    data.set("folder", Json(folder_of(path)));
    data.set("seconds", Json(seconds));
    emit(Protocol::make_event("clip.saved", data));
    char length[32];
    std::snprintf(length, sizeof(length), "%d:%02d", static_cast<int>(seconds) / 60, static_cast<int>(seconds) % 60);
    // The same card follows the foreground panel or sits over the game.
    const Config settings = ui_config->get();
    const bool quick = host.last_clip_seconds() == settings.quick_clip_seconds;
    saved_notice(SaveKind::clip, path, quick ? "Quick clip saved" : "Clip saved",
                 ui::clip_saved_detail(folder_of(path), length), quick ? ToastChime::quick : ToastChime::saved);
    emit(Protocol::make_event("library.changed", Json::object()));
  };
  host.on_screenshot_saved = [&](const std::string& path) {
    Json data = Json::object();
    data.set("file", Json(path));
    emit(Protocol::make_event("screenshot.saved", data));
    saved_notice(SaveKind::shot, path, "Screenshot saved", folder_of(path), ToastChime::shot);
    emit(Protocol::make_event("library.changed", Json::object()));
  };
  host.on_recording_saved = [&](const std::string& path) {
    saved_notice(SaveKind::recording, path, "Recording saved", folder_of(path), ToastChime::stopped);
  };
  protocol.timeline_saved = [&](const std::string& file, bool show) {
    saved_notice(SaveKind::clip, file, "Clip saved", folder_of(file), ToastChime::saved, show);
  };
  host.on_error = [&](const std::string& component, const std::string& message) {
    Json data = Json::object();
    data.set("component", Json(component));
    data.set("message", Json(message));
    emit(Protocol::make_event("error", data));
    const char* title = component == "save" ? "Clip not saved"
                        : component == "recording" ? "Recording problem"
                        : component == "buffer" ? "Buffer problem"
                                                : "BuffrX";
    notify(ToastKind::warning, title, message, ToastChime::alert);
  };
  protocol.notifier = [&](const std::string& title, const std::string& detail) {
    // A Timeline clip saved or refused (the Record key, or a preview that went back to the game) asks for
    // its chime: over a fullscreen game the card is skipped and the sound is the only answer.
    if (title == "CLIP SAVED") notify(ToastKind::success, title, detail, ToastChime::saved);
    else if (title == "CLIP NOT SAVED") notify(ToastKind::warning, title, detail, ToastChime::alert);
    else if (title == "UPDATE READY") {
      const Config settings = ui_config->get();
      if (settings.notifications)
        toast.show(ToastKind::update, title, detail, ToastChime::none, false, toast_colors(settings.theme),
                   settings.notify_over_fullscreen && !buffrx::kLaunchQuietBuild, ui_host.foreground_is_ours(), false, false, false,
                   !settings.hide_notification_cards, settings.notification_seconds);
    }
    else notify(ToastKind::info, title, detail);
  };

  // Which connected pipe clients are an interface or an editor (named in their hello).
  std::map<int, std::string> client_roles;
  std::mutex roles_mutex;
  // Brings a view forward: "main" (the panel), "tray" (the quick panel by the tray), "compact" (the quick
  // panel, opened without the tray). The windows are this process's own, so the tray click's right to take
  // the foreground is already ours.
  auto show_ui = [&](const std::string& view) { ui_host.request(view); };
  // An editor started a moment ago that has not said hello yet: requests wait for it rather than starting
  // another, whose second-instance hand-off would come straight back here and start yet another.
  struct PendingEditor {
    std::vector<std::string> files;
    bool preview = false;
  };
  std::mutex editor_mutex;
  uint32_t editor_launched_at = 0;
  uint32_t editor_hello_at = 0;
  std::vector<PendingEditor> editor_pending;
  std::atomic<bool> clean_restart_quit{false};
  std::atomic<bool> quit_asked{false};  // "buffrx --quit": the window thread quits, because it may ask first
  protocol.editor_router = [&](const std::vector<std::string>& files, bool preview) {
    std::unique_lock roles_lock(roles_mutex, std::defer_lock);
    std::unique_lock editor_lock(editor_mutex, std::defer_lock);
    std::lock(roles_lock, editor_lock);
    if (protocol.restarting()) return true;
    if (!server.running()) return false;
    const bool editor_connected = std::any_of(client_roles.begin(), client_roles.end(),
        [](const auto& entry) { return entry.second == "editor"; });
    if (!editor_connected) {
      if (editor_launched_at && bx::tick_ms() - editor_launched_at < 15000) {
        editor_pending.push_back(PendingEditor{files, preview});
        return true;
      }
      editor_pending.clear();               // an earlier start never said hello: its requests are void
      editor_launched_at = bx::tick_ms();  // the caller starts one now
      if (!preview) {
        ui_host.request_editor(files);
        return true;
      }
      return false;
    }
    // Not under the locks: a client that does not read is dropped by the send, and the server says so to a handler that takes
    // roles_mutex on this same thread.
    editor_lock.unlock();
    roles_lock.unlock();
    let_others_take_focus();
    Json list = Json::array();
    for (const std::string& file : files) list.push(Json(file));
    Json data = Json::object();
    data.set("files", list);
    data.set("preview", Json(preview));
    server.broadcast_async(Protocol::make_event("editor.files", data));
    return true;
  };

  // A new chunk or a closed session is new footage in the library (and retention may have removed some).
  host.on_session_changed = [&](const std::string&, bool) {
    emit(Protocol::make_event("library.changed", Json::object()));
  };
  host.on_marker_added = [&](const std::string& session_id, const SessionMarker& marker) {
    Json data = Json::object();
    data.set("id", Json(session_id));
    data.set("at_ms", Json(static_cast<int64_t>(marker.at_ms)));
    data.set("kind", Json(marker.kind));
    data.set("label", Json(marker.label));
    emit(Protocol::make_event("markers.changed", data));
  };

  protocol.broadcaster = [&](const std::string& frame) {
    emit(frame);
  };

  // Sharing (share.h): its jobs publish through the same emit, and it is stopped after the pipe and the
  // interface, which are the only callers. Held by a shared_ptr: a job thread takes one of its own, so a
  // fit or a post still winding down at quit outlives `main`'s owner instead of writing into freed memory.
  auto share = std::make_shared<ShareService>(data_root, executable_path());
  share->emit = [&](const std::string& name, const Json& data) { emit(Protocol::make_event(name, data)); };
  protocol.set_share(share.get());
  auto import = std::make_shared<ImportService>(data_root, executable_path());
  import->emit = [&](const std::string& name, const Json& data) { emit(Protocol::make_event(name, data)); };
  protocol.set_import(import.get());
  // BuffrX links (link.h): app-to-app sharing through buffrx-share.exe, started only while needed.
  LinkService links(data_root, executable_directory() + fs::kSep + kShareHelperName);
  // The poster of a clip still arriving is decoded here, not in link.cpp: that file is linked into the
  // fuzz target too, and pulling FFmpeg into it for one frame would be a poor trade.
  links.make_poster = [](const std::string& part, const std::string& out, std::string& error) {
    return media_thumbnail(part, out, 320, 0.0, error);
  };
  links.keep_awake = keep_awake;
  links.emit = [&](const std::string& name, const Json& data) {
    emit(Protocol::make_event(name, data));
    // A clip that arrived while the panel was hidden or another app was in front still says so.
    if (name == "link.received" && !data["file"].as_string().empty() && !data["id"].as_string().empty()) {
      NoticeData received;
      received.add(data["file"].as_string(), SaveKind::clip);
      notify(ToastKind::success, "Clip from a friend", "Received", ToastChime::saved, false, std::move(received));
    }
    // A clip over 300 MB waits for a yes: if no window is on screen the question has nowhere to be asked.
    if (name == "link.changed" && !ui_host.any_visible()) {
      for (const Json& receive : data["receives"].items()) {
        if (receive["state"].as_string() == "asking") {
          ui_host.request("compact");
          break;
        }
      }
    }
  };
  protocol.set_links(&links);
  // buffrx:// opens this engine. Pointed at this exe on every start, so a moved install still works;
  // never from a test run, which must not take over the user's links.
  if (!utility && environment("BUFFRX_DATA_ROOT").empty() && !register_link_scheme(executable_path())) {
    BX_LOG_WARN("buffrx:// links could not be registered");
  }

  if (!server.start(pipe_name(),
                    [&](int client, const std::string& payload) {
                      // A client names its role in hello ("ui", "editor"), so the tray and editor.open
                      // can reach a window that is already open instead of starting a second one.
                      if (payload.find("\"hello\"") != std::string::npos) {
                        Json frame;
                        std::string parse_error;
                        if (Json::parse(payload, frame, parse_error) && frame["cmd"].as_string() == "hello") {
                          std::lock_guard<std::mutex> lock(roles_mutex);
                          client_roles[client] = frame["args"]["client"].as_string("");
                          if (client_roles[client] == "editor") {
                            std::lock_guard<std::mutex> editor_lock(editor_mutex);
                            editor_launched_at = 0;
                            editor_hello_at = bx::tick_ms();  // queued files follow once its page listens
                          }
                          ui_host.wake();  // the loop may be asleep to its next deadline: a new client gets its status now
                        }
                      }
                      std::string response = protocol.handle(payload);
                      if (response.size() > kMaxFrameBytes) {
                        // A reply the wire cannot carry would be refused by the writer and the client dropped
                        // with no answer at all: say so in a frame it can read, under its own id.
                        Json request;
                        std::string parse_error;
                        const int64_t id = Json::parse(payload, request, parse_error) ? request["id"].as_int(0) : 0;
                        Json refusal = Json::object();
                        refusal.set("id", Json(id));
                        refusal.set("ok", Json(false));
                        refusal.set("error", Json("the reply is too large; ask for less"));
                        response = refusal.dump();
                      }
                      server.send(client, response);
                    },
                    [&](int client) {
                      std::lock_guard<std::mutex> lock(roles_mutex);
                      client_roles.erase(client);
                    },
                    [&](int client, const std::string& payload) {
                      // The workers had no room for this command in time: answer it instead of leaving the
                      // client waiting on a slot it has taken.
                      Json request;
                      std::string parse_error;
                      const int64_t id = Json::parse(payload, request, parse_error) ? request["id"].as_int(0) : 0;
                      Json refusal = Json::object();
                      refusal.set("id", Json(id));
                      refusal.set("ok", Json(false));
                      refusal.set("error", Json("the engine is busy; try again"));
                      server.send(client, refusal.dump());
                    },
                    // A save waits for the open segment and copies for as long as the clip needs. A label that happens
                    // to name it only sends that command down the slower lane.
                    [](const std::string& payload) { return payload.find("\"timeline.save\"") != std::string::npos; })) {
    BX_LOG_ERROR("protocol server could not start");
    const std::string log_file = data_root + fs::kSep + "logs" + fs::kSep + "engine.log";
    fatal_notice(std::string("Another copy of BuffrX may already be running.\n\n") +
                 per_system("Look for it in the tray, next to the clock. To start this copy instead, right-click that icon, choose Quit, then open BuffrX again.",
                            "Quit it from the tray menu or end the buffrx-engine process, then open BuffrX again.") +
                 "\n\nDetails are in: " + log_file);
    return 5;
  }
  BX_LOG_INFO("protocol listening on %s", pipe_name().c_str());

  // Tray and hotkey commands route through the same code paths the protocol uses.
  HotkeyEnable hotkey_enable;
  std::atomic<int> swap_level{0};  // the effort step the next "encoder_swap" action builds (host.take_encoder_swap_due)
  enum class RestartOutcome { deferred, launch_failed, started };
  auto restart_successor = [&](bool automatic, const DisplayRecoveryChain& chain, std::string& restart_error,
                               bool driver_reset = false, bool record = false) {
    std::scoped_lock editor_lock(roles_mutex, editor_mutex);
    const bool editor_connected = std::any_of(client_roles.begin(), client_roles.end(),
        [](const auto& entry) { return entry.second == "editor"; });
    if (editor_connected || !editor_pending.empty() ||
        (editor_launched_at && bx::tick_ms() - editor_launched_at < 15000)) {
      restart_error = "close the editor before restarting";
      return RestartOutcome::deferred;
    }
    if (!protocol.begin_restart(restart_error, automatic)) return RestartOutcome::deferred;
    struct CancelGate { Protocol& p; bool armed = true; ~CancelGate() { if (armed) p.cancel_restart(); } } cancel{protocol};
    try {
      if (driver_reset && !reserve_driver_restart(restart_error)) return RestartOutcome::launch_failed;
      PendingSuccessor successor;
      const char* exe = !override_root.empty() && !environment("BUFFRX_TEST_RESTART_SPAWN_FAIL").empty()
                               ? "Z:/buffrx-nonexistent-restart-test.exe" : "";
      if (launch_clean_successor(host.buffer_wanted() || protocol.game_waiting() || protocol.launch_quiet_active(), ui_host.any_visible(),
                                 successor, restart_error, exe, 5000, chain, record)) {
        clean_restart_quit.store(true);
        successor.commit();
        cancel.armed = false;
        ui_host.wake();
        return RestartOutcome::started;
      }
    } catch (const std::exception& e) { restart_error = e.what(); }
    catch (...) { restart_error = "unexpected restart error"; }
    return RestartOutcome::launch_failed;
  };
  std::optional<uint32_t> recording_lost_ms;  // when a recording was closed because its graphics device was lost
  bool close_editor_told = false;
  bool lock_paused_buffer = false;
  auto run_action = [&](const QueuedAction& job) {
    const std::string& action = job.name;
    if (action == "quit") {
      quit_asked = true;
      return;
    }
    if (action == "screenshot") {
      // take_screenshot holds the engine lock only for its capture phase and its saved callback
      // and encodes outside it, so it cannot run under the lock this worker otherwise takes for
      // every action: it locks itself, briefly, twice. The format read and the session marker
      // take the same lock here, as they did when the whole press held it.
      if (protocol.update_shutting_down() || protocol.restarting()) return;
      std::string format;
      {
        std::lock_guard<std::mutex> lock(protocol.engine_mutex());
        format = config.screenshot_format;
      }
      std::string path;
      std::string action_error;
      if (protocol.take_screenshot(format, path, action_error)) {
        std::lock_guard<std::mutex> lock(protocol.engine_mutex());
        protocol.mark("screenshot.take", path.substr(path.find_last_of("\\/") + 1));
      } else {
        BX_LOG_WARN("screenshot failed: %s", action_error.c_str());
        notify(ToastKind::warning, "Screenshot not saved", action_error, ToastChime::alert, ui_host.foreground_is_ours());
      }
      return;
    }
    // The same engine lock a protocol command takes: a hotkey and a pipe command never race on libobs.
    const uint32_t asked = bx::tick_ms();
    std::lock_guard<std::mutex> engine_lock(protocol.engine_mutex());
    if (bx::tick_ms() - asked > 750) {
      BX_LOG_WARN("the %s action waited %u ms for the engine", action.c_str(), bx::tick_ms() - asked);
    }
    const LockWatch::Scope held(engine_lock_watch(), "the " + action + " action");
    if (protocol.update_shutting_down() || protocol.restarting()) return;
    std::string action_error;
    if (action == "capture_recover") {
      host.recover_capture_source(job.ticket, action_error);
      if (!action_error.empty()) BX_LOG_WARN("capture source recovery failed: %s", action_error.c_str());
      return;
    }
    if (action == "recover_capture_device") {
      if (!host.capture_device_needs_restart()) return;
      // The recording cannot go on without the device: its file is closed here and the next start carries on in a new one. A restart
      // that has to wait longer than two minutes does not begin a recording nobody expects any more.
      if (host.recording_busy()) {
        host.stop_recording();
        recording_lost_ms = bx::tick_ms();
      }
      const bool record = recording_lost_ms && bx::tick_ms() - *recording_lost_ms < 120000;
      const auto outcome = restart_successor(true, {}, action_error, true, record);
      if (outcome == RestartOutcome::deferred) {
        host.defer_capture_device_restart();
        if (!close_editor_told && action_error.find("editor") != std::string::npos) {
          close_editor_told = true;
          notify(ToastKind::warning, "Close the editor", "The graphics driver restarted. BuffrX must restart to record again.", ToastChime::alert);
        }
      }
      if (outcome == RestartOutcome::launch_failed) {
        BX_LOG_WARN("graphics device recovery stopped: %s", action_error.c_str());
        host.release_lost_capture();
        notify(ToastKind::warning, "Graphics device unavailable", action_error, ToastChime::none);
      }
      return;
    }
    if (action == "probe_capture_device") {
      host.probe_capture_device();
      return;
    }
    auto enable_off_feature = [&](bool timeline) {
      const bool start_buffer = !host.buffer_wanted();
      const char* feature = timeline ? "timeline" : "buffer";
      if (!hotkey_enable.press(action, feature, bx::tick_ms())) {
        const char* detail = timeline
            ? (start_buffer ? "Press the hotkey again to enable 30M Timeline and start Buffer."
                            : "Press the hotkey again to enable 30M Timeline.")
            : "Press the hotkey again to start the buffer.";
        notify(ToastKind::warning, timeline ? "Timeline is off" : "Buffer is off", detail, ToastChime::alert);
        return;
      }
      if (timeline) {
        Json patch = Json::object();
        patch.set("timeline_minutes", Json(30));
        protocol.apply_patch(patch, action_error);
      }
      if (action_error.empty() && start_buffer) protocol.toggle_buffer(action_error);
      if (!action_error.empty()) {
        notify(ToastKind::warning, "Could not start", action_error, ToastChime::alert);
      } else {
        notify(ToastKind::info, timeline ? "Timeline enabled" : "Buffer starting",
               timeline ? "30 minutes. Recording follows your Timeline settings." : "New footage will be buffered.");
      }
      action_error.clear();
    };
    // Each action leaves the same session marker its protocol command would.
    if (action == "save_replay" || action == "quick_clip") {
      // A quick clip is always a listed length no longer than the buffer. A buffer shorter than every length refuses
      // the press with the same words the panel uses: 0 would keep the whole buffer, which is Save clip's job.
      const ui::QuickClipPress press = action == "quick_clip"
                                           ? ui::quick_clip_press(config.quick_clip_seconds, config.buffer_seconds)
                                           : ui::QuickClipPress{config.buffer_seconds, {}};
      if (!press.refusal.empty()) {
        notify(ToastKind::warning, "Quick clip not saved", press.refusal, ToastChime::alert,
               ui_host.foreground_is_ours());
      } else if (host.save_clip(press.seconds, action_error) == 0) {
        protocol.mark("buffer.save", std::to_string(press.seconds) + " s");
      } else if (protocol.launch_quiet_active()) {
        action_error.clear();
        notify(ToastKind::warning, "Clip not saved", "The game is still loading. The buffer starts in a moment.", ToastChime::alert);
      } else if (job.hotkey && action_error == "the buffer is not running") {
        action_error.clear();
        enable_off_feature(false);
      } else {
        // A hotkey press the engine could not honour was only logged: nothing on screen, nothing to hear.
        notify(ToastKind::warning, "Clip not saved", action_error, ToastChime::alert, ui_host.foreground_is_ours());
      }
    } else if (action == "toggle_record") {
      // One press starts or stops a standalone recording, independent of Timeline.
      const bool was_pending = host.stats().recording_pending;
      const buffrx::RecordAction what = protocol.record_pressed(action_error);
      if (!action_error.empty()) {
        BX_LOG_WARN("the record key did nothing: %s", action_error.c_str());
        notify(ToastKind::warning, what == buffrx::RecordAction::ManualStart ? "Recording not started" : "Recording not stopped",
               action_error, ToastChime::alert);
        action_error.clear();  // already reported
      } else if (what == buffrx::RecordAction::ManualStop) {
        // The click had not produced a file yet: saying "saved" would promise a clip that never was.
        if (was_pending) notify(ToastKind::info, "Recording cancelled", "It had not started yet");
      } else if (host.stats().recording_pending) {
        notify(ToastKind::info, "Recording starting", "Waiting for the first frame");
      }
    } else if (action == "start_recording") {
      // The tick saw the first frame the click was waiting for. The encoder is created here, on the
      // action worker, never on the thread that draws the panel.
      if (!host.start_pending_recording(action_error)) {
        BX_LOG_WARN("recording did not start once the capture source was ready: %s", action_error.c_str());
        notify(ToastKind::warning, "Recording not started", action_error, ToastChime::alert);
        action_error.clear();
      } else if (host.stats().recording && !host.stats().recording_pending) {
        protocol.mark("recording.start", "start");
        emit(Protocol::make_event("recording.changed", Json(true)));
      }
    } else if (action == "encoder_move") {
      // plan 008: the controller moved a level. The swap keeps the buffer's footage; the host says a frame-rate change in a card.
      if (!host.apply_controller_move(action_error)) {
        BX_LOG_WARN("the encoder move did not happen: %s", action_error.c_str());
        action_error.clear();
      }
    } else if (action == "encoder_swap") {
      // plan 008: the buffer takes another encoder and keeps its footage. The level was left by the tick (host.take_encoder_swap_due).
      const int level = swap_level.load();
      if (!host.swap_encoder(level & 0xff, level >> 8, action_error)) {
        BX_LOG_WARN("the encoder swap did not happen: %s", action_error.c_str());
        action_error.clear();
      }
    } else if (action == "ladder_step") {
      // The encoder died twice in ten minutes: one rung down (encoder_ladder.h). The host says what it did in a card.
      if (!host.apply_ladder_step(action_error) && !action_error.empty()) {
        notify(ToastKind::warning, "Encoder", action_error);
        action_error.clear();
      }
    } else if (action == "deep_idle") {
      host.enter_deep_idle();
    } else if (action == "capture_topology") {
      host.refresh_capture_topology();
    } else if (action == "recover_mic") {
      host.recover_mic();
    } else if (action == "display_replan") {
      // Recheck the current display and route on the worker before deciding whether a successor is needed.
      if (!host.rebuild_for_display(action_error)) {
        BX_LOG_WARN("the display rebuild failed: %s", action_error.c_str());
        action_error.clear();
      }
      DisplayDeviceRestartRequest request;
      if (host.take_display_device_restart(request)) {
        const auto outcome = restart_successor(true, request.chain, action_error);
        if (outcome == RestartOutcome::started)
          BX_LOG_NOTE("display recovery handoff key=%s attempt=%u target=%s", request.chain.key.c_str(),
                      request.chain.attempts, request.target.c_str());
        if (outcome == RestartOutcome::launch_failed) host.note_display_restart_failure(action_error);
        action_error.clear();
      }
    } else if (action == "hdr_auto_replan") {
      // Auto's captured screen changed HDR state: the rebuild is a video reset, so it runs here on the
      // action worker. A held rebuild gate refuses and rearms; never wait on it.
      if (!host.rebuild_for_auto_hdr(action_error)) {
        BX_LOG_WARN("the auto dynamic range rebuild did not happen: %s", action_error.c_str());
        action_error.clear();
      }
    } else if (action == "picture_replan") {
      if (!host.rebuild_for_picture(action_error)) {
        BX_LOG_WARN("the output did not take the picture's shape: %s", action_error.c_str());
        action_error.clear();
      }
    } else if (action == "capture_again") {
      BX_LOG_NOTE("the desktop came back: the screen is captured again");
      if (!host.capture_again(action_error)) {
        BX_LOG_WARN("the capture did not come back: %s", action_error.c_str());
        action_error.clear();
      }
    } else if (action == "sharing_ended" || action == "sharing_refused") {
      if (host.recording_busy()) host.stop_recording();  // the rest of it would be black
      if (host.buffer_wanted()) protocol.toggle_buffer(action_error);
      action_error.clear();
      host.drop_idle_capture();
      if (action == "sharing_ended") notify(ToastKind::warning, "Screen sharing ended", "Turn the buffer on to record again", ToastChime::alert);
      else notify(ToastKind::warning, "Nothing was chosen to record", "Turn the buffer on to choose again", ToastChime::alert);
    } else if (action == "resume") {
      // The machine slept and woke. A sleep takes the graphics device and the encoder sessions with it, and nothing
      // reports that as a fault: the ring would sit there looking alive with a frozen picture. Nothing capturing means
      // nothing to rebuild - the sources are released while idle and the next start reads them fresh.
      if (!host.buffer_wanted() && !host.recording_busy() && !host.timeline_writer_active()) {
        BX_LOG_INFO("woke from sleep with nothing capturing: no rebuild needed");
      } else if (!host.recover_after_sleep(action_error)) {
        BX_LOG_WARN("the capture did not come back after sleep: %s", action_error.c_str());
        notify(ToastKind::warning, "Capture did not come back", action_error, ToastChime::alert);
        action_error.clear();
      } else {
        BX_LOG_INFO("woke from sleep: the capture was rebuilt");
      }
    } else if (action == "pause_for_lock") {
      // The session locked. Stopping the buffer takes the engine lock and libobs, so the window thread that
      // heard the notification only queued this.
      if (config.pause_on_lock) {
        if (host.buffer_wanted()) lock_paused_buffer = true;
        host.stop_buffer();
      }
    } else if (action == "remember_captured_game") {
      protocol.remember_captured_game(job.exe, job.title);
    } else if (action == "launch_quiet_begin") {
      protocol.begin_launch_quiet();
    } else if (action == "launch_quiet_end") {
      protocol.end_launch_quiet();
    } else if (action == "game_only_pause") {
      protocol.pause_for_game_wait();
    } else if (action == "game_only_resume") {
      std::string resume_error;
      if (!protocol.resume_for_game(resume_error)) {
        BX_LOG_WARN("games only: the buffer did not start on the game: %s", resume_error.c_str());
        notify(ToastKind::warning, "The buffer did not start", resume_error, ToastChime::alert);
      }
    } else if (action == "resume_after_lock") {
      // Only a buffer the lock stopped: one the person had turned off stays off.
      if (std::exchange(lock_paused_buffer, false)) {
        std::string buffer_error;
        if (!host.start_buffer(buffer_error)) BX_LOG_WARN("buffer did not come back after the session unlocked: %s", buffer_error.c_str());
      }
    } else if (action == "quit_now") {
      // The person chose Quit, or Windows is ending the session: the outputs are stopped here, under the engine
      // lock. The main loop ends at once and its shutdown waits for this action before libobs is torn down.
      if (host.timeline_writer_active()) host.stop_timeline();
      if (host.recording_busy()) host.stop_recording();
    } else if (action == "install_update") {
      // The supervisor waits for this engine to exit before running the verified installer.
      if (!update_apply_allowed(host.recording_busy())) {
        protocol.report_update_error("Stop the recording first. The update will wait until it ends.");
        notify(ToastKind::warning, "Stop the recording first", "The update will wait until the recording ends.");
        emit(Protocol::make_event("status", protocol.status_json()), true);
        return;
      }
      std::string install_error;
      if (!protocol.spawn_pending_installer(install_error)) {
        protocol.report_update_error(install_error);
        BX_LOG_WARN("the update did not start: %s", install_error.c_str());
        notify(ToastKind::warning, "The update did not start", install_error, ToastChime::alert);
      } else {
        protocol.request_update_quit();
        if (host.timeline_writer_active()) host.stop_timeline();
        if (host.buffer_wanted()) host.stop_buffer();
        ui_host.wake();
      }
    } else if (action == "view_clip") {
      if (job.hotkey && config.timeline_minutes <= 0 && !protocol.timeline_preview_open()) enable_off_feature(true);
      else protocol.timeline_pressed();
    } else if (action == "toggle_buffer") {
      // The tray menu's Buffer switch.
      if (host.buffer_wanted() && config.timeline_minutes > 0) {
        ui_host.request("confirm_buffer_stop");
      } else if (!protocol.toggle_buffer(action_error)) {
        notify(ToastKind::warning, "Buffer not started", action_error, ToastChime::alert);
      }
      action_error.clear();
    } else if (action == "add_marker") {
      std::string session_id;
      SessionMarker marker;
      uint32_t session_start = 0;
      if (job.hotkey && config.timeline_minutes <= 0) {
        enable_off_feature(true);
      } else if (job.hotkey && !host.buffer_wanted()) {
        enable_off_feature(false);
      } else if (host.timeline_state() == TimelineState::Writing &&
                 host.add_marker("marker", "", session_id, marker, action_error, &session_start)) {
        if (config.notifications && config.notify_marker) {
          NoticeData data;
          data.session = session_id;
          data.marker = marker.id;
          const auto elapsed = marker_elapsed_ms(marker.at_ms, session_start);
          notify(ToastKind::info, "Marker added", ui::format_duration(elapsed / 1000.0), ToastChime::none, false, std::move(data));
        }
      } else {
        if (action_error.empty()) action_error = "Timeline is not recording";
        notify(ToastKind::warning, "Marker not added", action_error);
      }
    } else if (action == "restart_engine") {
      restart_successor(false, {}, action_error);
      if (!action_error.empty()) notify(ToastKind::warning, "Restart unavailable", action_error, ToastChime::alert);
    } else if (action == "stop_output_test") {
      // The probe's stop (BUFFRX_TEST_STOP_OUTPUT_MS): the same call the Stop key makes (Protocol::record_pressed),
      // on this worker and under the engine lock, so a stop libobs does not answer stalls exactly what it stalls
      // for someone pressing Stop.
      BX_LOG_INFO("BUFFRX_TEST_STOP_OUTPUT_MS: calling the stop path on the live output");
      host.stop_recording();
      BX_LOG_NOTE("BUFFRX_TEST_STOP_OUTPUT_MS: the stop path returned");
    } else if (action == "toggle_ui") {
      // The hotkey hides the panel when it is up and brings it back when it is not.
      ui_host.request("toggle");
    }
    if (!action_error.empty()) BX_LOG_WARN("action %s failed: %s", action.c_str(), action_error.c_str());
    emit(Protocol::make_event("status", protocol.status_json()), true);
  };

  // Hotkeys and tray actions run here, one at a time and in order, never on the window thread. They
  // take the engine lock, and a hotkey pressed while a settings change rebuilds the pipeline used to
  // hold the panel, the tray and every other hotkey for the whole rebuild. `engine.restart` is queued here
  // too, so its shutdown/initialize is not run inside the command that asked for it.
  WorkQueue<QueuedAction> actions(16);
  actions.start([&](const QueuedAction& action) { guarded("a hotkey action", [&] { run_action(action); }); });
  auto queue_action = [&](const std::string& action) {
    if (!actions.push(QueuedAction{action})) BX_LOG_WARN("the %s action was dropped: too many waiting", action.c_str());
  };
  std::atomic<bool> last_hotkey_pad{false};
  auto queue_hotkey_key = [&](const std::string& action) {
    last_hotkey_pad.store(false, std::memory_order_relaxed);
    if (action == "expand_notification") { toast.toggle(); return; }
    if (!actions.push(QueuedAction{action, false, true})) BX_LOG_WARN("the %s hotkey was dropped: too many waiting", action.c_str());
  };
  auto queue_hotkey_pad = [&](const std::string& action) {
    last_hotkey_pad.store(true, std::memory_order_relaxed);
    if (action == "expand_notification") { toast.toggle(true); return; }
    if (!actions.push(QueuedAction{action, false, true})) BX_LOG_WARN("the %s hotkey was dropped: too many waiting", action.c_str());
  };
  // The command side of the same queue (engine.restart): it answers the client as soon as the job is here.
  protocol.action_queue = [&](QueuedAction action) {
    if (action.name == "expand_notification") {
      toast.toggle();
      return true;
    }
    return actions.push(std::move(action));
  };
  // A controller press runs the same action the window's hotkey does, on the same queue. The recorder's
  // live chord rides the event stream the panel already listens to.
  protocol.set_pad_sinks(queue_hotkey_pad, [&](const std::string& chord) {
    Json data = Json::object();
    data.set("chord", Json(chord));
    emit(Protocol::make_event("hotkeys.captured", data));
  });
  // The interface's own navigation: expanded notification cards take priority over the game,
  // otherwise the panel turns a button edge into the key/intent it stands for.
  protocol.set_nav_sink([&](uint32_t pressed, uint32_t released) {
    if (toast.expanded()) {
      if (const uint32_t buttons = pressed & ~kPadChordUsed) toast.pad_input(buttons);
      pressed = 0;  // the panel still hears what is let go, or it goes on moving
    }
    if (pressed || released) ui_host.pad_event(pressed, released);
  });
  protocol.set_frame_sink([&](const PadFrame64& frame) {
    Json data = Json::object();
    data.set("pads", Json(static_cast<int64_t>(frame.pads)));
    data.set("buttons", Json(static_cast<int64_t>(frame.buttons)));
    const std::pair<const char*, int> axes[] = {{"lt", frame.lt}, {"rt", frame.rt}, {"lx", frame.lx},
                                                {"ly", frame.ly}, {"rx", frame.rx}, {"ry", frame.ry}};
    for (const auto& [name, value] : axes) data.set(name, Json(value / 64.0));
    server.broadcast_async(Protocol::make_event("pad.frame", data), false);  // a page's: the panel has its own reading
  });
  protocol.set_scroll_sink([&](float delta_x, float delta_y) {
    if (!toast.expanded()) ui_host.pad_scroll(delta_x, delta_y);
  });

  auto quit_now = [&] {
    queue_action("quit_now");
    // Quit means all of BuffrX: the interface and the editor are told first, so none of them
    // starts the engine again.
    emit(Protocol::make_event("app.quit", Json::object()));
    quit_app();
  };
  auto run_command = [&](int command) {
    switch (command) {
      case PlatformWindow::kDisplayChanged: host.mark_capture_topology_dirty(); break;
      case PlatformWindow::kMenuOpenUi: show_ui("main"); break;
      case PlatformWindow::kMenuTrayPanel: show_ui("tray"); break;
      case PlatformWindow::kMenuOpenEditor: {
        if (protocol.restarting()) break;
        unsigned long editor_pid = 0;
        if (!protocol.editor_router || !protocol.editor_router({}, false)) launch_editor({}, data_root, editor_pid);
        break;
      }
      case PlatformWindow::kMenuSaveClip: queue_action("save_replay"); break;
      case PlatformWindow::kMenuQuickClip: queue_action("quick_clip"); break;
      case PlatformWindow::kMenuScreenshot: queue_action("screenshot"); break;
      case PlatformWindow::kMenuToggleRecording: queue_action("toggle_record"); break;
      case PlatformWindow::kMenuToggleBuffer: queue_action("toggle_buffer"); break;
      case PlatformWindow::kMenuTimeline: queue_action("view_clip"); break;
      case PlatformWindow::kMenuOpenClipsFolder: open_folder(ui_settings().clips_dir); break;
      case PlatformWindow::kMenuQuit:
        // A recording or a Timeline session is being written, and quitting ends it (recovery_policy.h). The default
        // button is Cancel and Esc cancels, so a stray Enter never cuts someone's recording. A Task Manager kill
        // cannot be intercepted: the fragmented containers and the recovery tail make that survivable, not prevented.
        // The box stays here on the window thread; the stops it agrees to take the engine lock and libobs, so they
        // are queued for the action worker, which the shutdown below waits for.
        if (buffrx::quit_needs_confirm(host.recording_busy(), host.timeline_writer_active())) ask_before_quit(quit_now);
        else quit_now();
        break;
      case PlatformWindow::kMenuQuitNow:
        // Windows is ending the session (WM_ENDSESSION), with no box. It may end this process as soon as the message
        // is answered, so accepted saves get the few seconds it allows to be written and filed first.
        for (const uint32_t began = bx::tick_ms(); bx::tick_ms() - began < bx::kSessionEndDrainMs; sleep_ms(20)) {
          std::unique_lock<std::mutex> engine_lock(protocol.engine_mutex(), std::try_to_lock);
          if (!engine_lock) continue;
          const uint32_t waited = bx::tick_ms() - began;
          if (waited >= bx::kSessionEndDrainMs) break;
          host.drain_saves(bx::kSessionEndDrainMs - waited);
          if (!host.save_busy() && actions.outstanding() == 0) break;
        }
        // The stops are queued and the loop ends at once, so a logoff is never held up by a recording.
        queue_action("quit_now");
        emit(Protocol::make_event("app.quit", Json::object()));
        quit_app();
        break;
      case 100:  // session locked
        host.set_capture_session_locked(true);
        // The controller poller has its own lock, so this is safe here; stopping the buffer is not, and is queued.
        protocol.pause_controller_hotkeys(true);
        queue_action("pause_for_lock");
        break;
      case 101:  // session unlocked
        host.set_capture_session_locked(false);
        host.set_capture_sleeping(false);  // someone is here, whatever became of the resume message
        protocol.pause_controller_hotkeys(false);
        queue_action("resume_after_lock");
        break;
      default: break;
    }
  };

  // "BuffrX Engine", not "BuffrX": the interface window carries that title, and a window search must
  // never find this hidden one.
  if (!window.create("BuffrX Engine", queue_hotkey_key, run_command)) {
    BX_LOG_ERROR("message window could not be created");
    // Without this window the tray icon and every hotkey are gone: say so instead of leaving a process
    // with no interface and no capture.
    const std::string log_file = data_root + fs::kSep + "logs" + fs::kSep + "engine.log";
    fatal_notice("BuffrX could not finish starting.\n\nRestart BuffrX. If it happens again, restart your PC.\n\nDetails are in: " + log_file);
    return 3;
  }
  window.set_menu_font_dir(runtime_root + fs::kSep + "data" + fs::kSep + "buffrx" + fs::kSep + "fonts");
  // Sleep and wake reach the engine as a queued action, never on the window thread: the wake rebuild takes seconds
  // and the engine lock. A sleep itself needs nothing done - everything is thrown away by the time it wakes.
  window.set_power_handler([&](bool resumed) {
    host.set_capture_sleeping(!resumed);
    if (resumed) queue_action("resume");
  });
  // A monitor that powers off without a sleep never reaches the handler above. The second window watches
  // the display power GUIDs and queues the same capture recheck, once now and once four seconds later.
  if (!watch_display_power([queue_action] {
        g_display_wake.on(bx::tick_ms());
        BX_LOG_NOTE("the displays woke without a sleep; rechecking the capture");
        queue_action("display_replan");
      }))
    BX_LOG_WARN("display power notifications are unavailable: a monitor power-off will not recheck the capture");
  window.add_tray_icon("BuffrX - buffering");
  const auto tray_added = bx::uptime_ms();
  bool tray_checked = false;
  if (!toast.create(runtime_root + fs::kSep + "data" + fs::kSep + "buffrx" + fs::kSep + "fonts")) {
    BX_LOG_WARN("notification window could not be created");
  }
  toast.on_expanded_change = [&](bool open) { protocol.set_notice_navigating(open); };
  toast.expand_key = [&] {
    const std::string pad_key = protocol.controllers_connected() > 0 ? ui_settings().hotkey_expand_pad : std::string();
    if (last_hotkey_pad.load(std::memory_order_relaxed) && !pad_key.empty()) return pad_key;
    for (const auto& binding : window.hotkeys())
      if (binding.action == "expand_notification" && binding.registered) return binding.chord;
    return pad_key;
  };
  toast.set_sound_resolver([ui_config, data_root](ToastChime chime) -> bx::SoundBytes {
    bx::SoundEvent event = bx::SoundEvent::saved;
    if (!bx::sound_event_of(chime, event)) return nullptr;
    const Config settings = ui_config->get();
    if (settings.sound_volume <= 0) return nullptr;
    const bx::SoundBytes wav =
        bx::notice_sound(event, bx::sound_set_for(event, settings.sound_set, settings.sound_event_set),
                         bx::sound_file_for(event, settings.sound_set, settings.sound_custom), data_root);
    if (!wav || settings.sound_volume == 100) return wav;
    return std::make_shared<const std::vector<uint8_t>>(bx::wav_at_volume(*wav, settings.sound_volume));
  });
  // What the start found wrong, now that a card can draw it.
  for (const auto& note : startup_notes) notify(ToastKind::warning, note.first, note.second);
  // The mark that says a manual recording is running. It is a window of the engine's own, so it is
  // never burned into the recording it marks.
  if (!rec_mark.create()) BX_LOG_WARN("the recording mark window could not be created");

  // Crash recovery (recovery_policy.h). Nothing is written to disk while the capture works, so an end nobody executed
  // - a crash, a Task Manager kill, a power cut - takes the ring with it. What it cannot take is the library, and the
  // first question a person has after a crash is whether their clips survived: one card answers it, and it is drawn by
  // the engine, so a start straight to the tray still says it.
  // libobs ended the engine (a graphics driver reset it could not rebuild from: libobs_guard.cpp) and left its reason here.
  // The one card that start draws is this one, and it answers the same question the recovery card does.
  const std::string crash_marker_path = data_root + fs::kSep + "driver_crash.json";
  buffrx::CrashMarker driver_crash;
  const bool driver_crash_card = buffrx::crash_marker_read(crash_marker_path, driver_crash) && !driver_crash.card.empty();
  std::string driver_crash_detail;
  const std::string running_marker = data_root + fs::kSep + "engine.running";
  const std::string ring_path = data_root + fs::kSep + "logs" + fs::kSep + "last-run.ring";
  if (fs::exists(running_marker)) {
    buffrx::RecoveryFacts facts;
    // The container check is the engine's own (clip_check.h) and reads the file, so it is bounded to the newest
    // handful: the card is about what the person just lost, not an audit of the library.
    std::vector<MediaItem> clips = list_clips();
    std::sort(clips.begin(), clips.end(), [](const MediaItem& a, const MediaItem& b) { return a.modified > b.modified; });
    for (size_t index = 0; index < clips.size() && index < 8; ++index) {
      if (check_clip_file(clips[index].file).ok) ++facts.clips_ok;
      else ++facts.damaged;
    }
    // A screenshot is a PNG, not a container: its check is that it is there and not empty.
    std::vector<MediaItem> shots = list_screenshots();
    std::sort(shots.begin(), shots.end(), [](const MediaItem& a, const MediaItem& b) { return a.modified > b.modified; });
    for (size_t index = 0; index < shots.size() && index < 8; ++index) {
      if (shots[index].size > 0) ++facts.screenshots_ok;
      else ++facts.damaged;
    }
    if (buffrx::recovery_notice_wanted(facts)) {
      // A file that looks damaged is the one thing the driver card must not paper over with "your clips are safe".
      if (driver_crash_card) driver_crash_detail = buffrx::recovery_notice_text(facts);
      else notify(ToastKind::info, "Welcome back", buffrx::recovery_notice_text(facts), ToastChime::saved);
    }
    // What the marker says the last run was doing (and its run id, to find that run's lines in the older log files).
    std::string last_run_text;
    {
      std::ifstream marker(running_marker, std::ios::binary);
      const std::string marker_text((std::istreambuf_iterator<char>(marker)), std::istreambuf_iterator<char>());
      const std::string phase = marker_phase_read(marker_text);
      const std::string run = marker_run_read(marker_text);
      if (!phase.empty()) last_run_text = " (run " + run + " was last " + phase + ")";
    }
    BX_LOG_WARN("the last run did not exit cleanly%s: %d clips and %d screenshots checked, %d damaged", last_run_text.c_str(),
                facts.clips_ok + facts.damaged, facts.screenshots_ok + facts.damaged, facts.damaged);
    // What that run said last, kept by the system in a mapped file: the log of a run that was killed ends before the cause.
    {
      std::string ring_run;
      const std::string ring_text = CrashRing::load(ring_path, &ring_run);
      std::vector<std::string> ring_lines;
      for (size_t from = 0; from < ring_text.size();) {
        size_t to = ring_text.find('\n', from);
        if (to == std::string::npos) to = ring_text.size();
        if (to > from) ring_lines.push_back(ring_text.substr(from, to - from));
        from = to + 1;
      }
      if (!ring_lines.empty()) {
        const size_t first = ring_lines.size() > 60 ? ring_lines.size() - 60 : 0;
        BX_LOGT_NOTE("last-run", "the last %zu lines run %s kept before it ended:", ring_lines.size() - first,
                     ring_run.empty() ? "(unknown)" : ring_run.c_str());
        for (size_t i = first; i < ring_lines.size(); ++i) BX_LOGT_NOTE("last-run", "%s", ring_lines[i].c_str());
      }
    }
  }
  if (driver_crash_card) {
    const buffrx::CrashCard card = buffrx::crash_card_text(driver_crash.card, driver_crash.message);
    notify(driver_crash.card == "restarted" ? ToastKind::info : ToastKind::warning, card.title,
           driver_crash_detail.empty() ? card.detail : driver_crash_detail, ToastChime::none);
    BX_LOG_WARN("the last run ended in a libobs crash (%s): %s", driver_crash.message.c_str(), driver_crash.card.c_str());
    // Said once; the history stays, because the next crash decides from it whether BuffrX may start itself again.
    driver_crash.card.clear();
    write_file_atomic(crash_marker_path, buffrx::crash_marker_to_json(driver_crash).dump(2));
  }
  // Windows brings BuffrX back after a crash (RegisterApplicationRestart). The relaunched copy shows the notice above
  // and does not start capturing by itself; Windows limits how often it tries, so a crash loop cannot be built here.
  restart_after_crash();

  if (package_smoke) {
    std::printf("BUFFRX_PACKAGE_SMOKE_OK version=%s obs=%s\n", kEngineVersion, host.obs_version().c_str());
    window.remove_tray_icon();
    server.stop();
    host.shutdown();
    return 0;
  }

  // The ring starts unless the user asked it not to. Starting it is not the same as wanting it: the
  // capture source may not have a frame yet, in which case the watchdog starts it when one arrives,
  // and that is what buffer_state "starting" means.
  // A relaunch after a libobs crash only happens when something was capturing, and its card says the buffer runs again:
  // it starts even when the person's own start setting is off.
  if (clean_restart ? clean.buffer : ((config.start_buffering || relaunched) && !restarted)) {
    std::string buffer_error;
    {
      // Already in a game when BuffrX starts (started at sign-in with the game running, or launched after it):
      // the buffer starts on the game, not on the display with a switch half a second later. The lock stays
      // open across the start: the pipe server is already answering clients, and one of them could change the
      // settings under the start.
      std::lock_guard<std::mutex> engine_lock(protocol.engine_mutex());
      // Games only with no game on screen: nothing is started, and the buffer begins on the first game.
      if (!protocol.wait_for_game_instead(protocol.start_on_running_game()) && !host.start_buffer(buffer_error)) {
        BX_LOG_WARN("buffer did not start yet: %s", buffer_error.c_str());
      }
    }
  } else {
    BX_LOG_INFO("started with the buffer off (start_buffering is false)");
  }
  if (clean.record) {
    std::string record_error;
    std::lock_guard<std::mutex> engine_lock(protocol.engine_mutex());
    if (host.start_recording(record_error)) {
      BX_LOG_NOTE("the recording carries on in a new file after the graphics device was lost");
    } else {
      BX_LOG_WARN("the recording did not carry on after the graphics device was lost: %s", record_error.c_str());
      notify(ToastKind::warning, "Recording stopped", "The graphics driver restarted and the recording could not go on.", ToastChime::alert);
    }
  }

  // A command-line run has no message loop, and on Wayland the desktop's answer about the screen comes through one.
  auto rest_and_tick = [&] {
    sleep_ms(250);
#ifndef _WIN32
    run_messages();
#endif
    host.tick();
  };

  if (has_argument(argc, argv, "--compat-report")) {
    // Plan 009: the same report as the Settings button, for a tester who cannot open the panel. Starts the buffer first when the
    // settings say so (the 10 s speed sample needs it) and exits with 0 once both files are written.
    Json report = Json::object();
    std::string report_error;
#ifdef _WIN32
    const bool ok = protocol.diagnostics_report(report, report_error);
#else
    std::future<bool> written = std::async(std::launch::async, [&] { return protocol.diagnostics_report(report, report_error); });
    while (written.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) run_messages();
    const bool ok = written.get();
#endif
    if (ok) std::printf("BUFFRX_COMPAT_REPORT_OK\n");
    else std::printf("BUFFRX_COMPAT_REPORT_FAIL %s\n", report_error.c_str());
    server.stop();
    host.shutdown();
    return ok ? 0 : 6;
  }

  if (has_argument(argc, argv, "--benchmark-seconds")) {
    // Measures what buffering costs on this machine: engine CPU, working set, capture and encode
    // rates, dropped frames. The "light on resources" claim has to answer to these numbers.
    //
    // The first seconds of a run contain libobs initialisation and the capture source warming up, so
    // they are discarded: the figure is only comparable to another tool's published cost when both
    // describe the settled pipeline. --benchmark-settle sets the discard, five seconds by default.
    std::vector<std::string> arguments;
    for (int i = 0; i < argc; ++i) arguments.push_back(argv[i]);
    const BenchmarkOptions options = parse_benchmark_options(arguments);

    auto sample = [&](BenchmarkSample& out) {
      out.cpu_seconds = process_cpu_seconds();
      out.wall_seconds = bx::tick_ms() / 1000.0;
      const EngineStats stats = host.stats();
      out.frames = stats.total_frames;
      out.dropped = stats.dropped_frames;
    };
    const int window = options.seconds - options.settle_seconds;
    BX_LOG_INFO("benchmark: discarding %d s, measuring %d s", options.settle_seconds, window);
    for (int i = 0; i < options.settle_seconds * 4; ++i) {
      rest_and_tick();
    }
    BenchmarkSample start;
    sample(start);
    // A long run is a soak: a line a minute is what shows a leak, a creeping lag or a restart that
    // happened while nobody was looking.
    for (int second = 0; second < window; ++second) {
      for (int slice = 0; slice < 4; ++slice) {
        rest_and_tick();
        if (host.device_reset_recovery_due()) actions.push(QueuedAction{"recover_capture_device"});
      }
      if ((second + 1) % 60 == 0) {
        const EngineStats progress = host.stats();
        BX_LOG_INFO("soak t=%ds working_set_mb=%.1f frames=%llu dropped=%llu video_lagged=%llu restarts=%llu",
                    second + 1, process_memory_mb(),
                    static_cast<unsigned long long>(progress.total_frames),
                    static_cast<unsigned long long>(progress.dropped_frames),
                    static_cast<unsigned long long>(progress.video_lagged),
                    static_cast<unsigned long long>(progress.restarts));
      }
    }
    BenchmarkSample end;
    sample(end);

    const BenchmarkResult result = summarize_benchmark(start, end);
    const double memory_mb = process_memory_mb();
    const EngineStats stats = host.stats();
    const int logical_cores = static_cast<int>(std::thread::hardware_concurrency());
    VideoStats video;
    video.video_frames = stats.video_frames;
    video.video_lagged = stats.video_lagged;
    video.encoder_frames = stats.encoder_frames;
    video.render_time_ms = stats.render_time_ms;
    std::printf("%s\n", format_benchmark_line(result, memory_mb, stats.encoder_id,
                                              options.settle_seconds, logical_cores, video)
                            .c_str());
    BX_LOG_INFO("benchmark | %s", host.replay_diagnostics().c_str());
    server.stop();
    host.shutdown();
    return 0;
  }

  if (capture_smoke) {
    // Hardware acceptance: capture for six seconds, save one clip, confirm the file exists.
    // A copy: a pipe client may patch the settings while this runs.
    const std::string clips_dir = ui_settings().clips_dir;
    // Snapshot the library first: a clip left over from an earlier run must never satisfy the check,
    // or a broken save path passes forever.
    std::set<std::string> existing;
    for (const auto& clip : list_clips()) existing.insert(clip.file);
    for (int i = 0; i < 24; ++i) {
      rest_and_tick();
      if (i % 4 == 3) {
        const EngineStats stats = host.stats();
        BX_LOG_INFO("smoke t=%ds ready=%d %dx%d fps=%.1f frames=%llu dropped=%llu | %s", (i + 1) / 4,
                    stats.capture_ready ? 1 : 0, stats.width, stats.height, stats.capture_fps,
                    static_cast<unsigned long long>(stats.total_frames),
                    static_cast<unsigned long long>(stats.dropped_frames), host.replay_diagnostics().c_str());
      }
    }
    std::string save_error;
    host.save_clip(5, save_error);
    std::string saved_path;
    // Two conditions before the clip can be judged: the trim worker must have let it go, and the
    // muxer must have finished. libobs writes the file on its own thread and the "saved" signal
    // arrives as soon as the ring is written, so a file can still be growing when it first appears â€”
    // checking it then reports "no video track" for a clip that is fine. Waiting for the size to
    // hold steady across two polls is the honest signal that the writer is done.
    int64_t last_size = -1;
    int stable_polls = 0;
    for (int i = 0; i < 120 && saved_path.empty(); ++i) {
      rest_and_tick();
      for (const auto& clip : list_clips()) {
        if (clip.size <= 0 || existing.find(clip.file) != existing.end()) continue;
        std::string held = clip.file;
        std::replace(held.begin(), held.end(), '/', fs::kSep);
        if (library_is_held(held)) continue;
        if (clip.size == last_size) {
          if (++stable_polls >= 2) {
            saved_path = clip.file;
            break;
          }
        } else {
          stable_polls = 0;
          last_size = clip.size;
        }
      }
      if (i % 8 == 7) BX_LOG_INFO("smoke waiting for the file | %s", host.replay_diagnostics().c_str());
    }
    std::string result = saved_path.empty() ? "BUFFRX_CAPTURE_SMOKE_FAIL no clip appeared" : "BUFFRX_CAPTURE_SMOKE_OK " + saved_path;
    if (!saved_path.empty()) {
      // The same check the save path runs before it announces a clip.
      const ClipCheck check = check_clip_file(saved_path);
      result += " verified=" + std::string(check.ok ? "yes" : "no") + " bytes=" + std::to_string(check.bytes);
      if (!check.ok) result += " reason=" + check.reason;
    }
    std::printf("%s\n", result.c_str());
    BX_LOG_INFO("final diagnostics | %s", host.replay_diagnostics().c_str());
    server.stop();
    host.shutdown();
    return saved_path.empty() ? 6 : 0;
  }

  BX_LOG_INFO("engine running");
  // The marker an unclean end leaves behind. It is written once the engine is really running (every probe and smoke
  // test has returned by now) and deleted by the clean exit at the end of this function, so its presence at the next
  // start means the last run was killed, crashed or lost power.
  // The marker also says what the engine was doing when it last changed state, so the next start can say where a run died.
  std::string last_phase;
  auto set_phase = [&](const std::string& phase) {
    last_phase = phase;
    std::ofstream marker(running_marker, std::ios::binary | std::ios::trunc);
    marker << static_cast<unsigned long>(process_id()) << "\n" << marker_phase_line(Log::instance().run_id(), phase);
  };
  set_phase("starting up");
  // From here on the last lines are kept in a mapped file (crash_ring.h), read by the next start if this run is cut short.
  if (CrashRing::instance().start(ring_path, Log::instance().run_id())) Log::instance().set_recent_sink(&crash_ring_sink);
  {
    // Where the machine stands, once: the graphics card the run will use.
    for (const GpuAdapterInfo& adapter : gpu_adapters()) {
      if (adapter.software) continue;
      BX_LOGT_NOTE("run", "GPU %d: %s, driver %s, %llu MB", adapter.index, adapter.name.c_str(), adapter.driver.c_str(),
                   static_cast<unsigned long long>(adapter.dedicated_bytes / (1024 * 1024)));
    }
  }
  // Started by Windows at sign-in: the panel opens unless the user asked to start in the tray. The
  // Run entry is rewritten when it is on (a moved package fixes its own path); it is never removed
  // here, so a test engine with an isolated config cannot take away the real one.
  if (config.launch_on_startup && override_root.empty()) set_launch_on_startup(true, fs::launch_path());
  // The interface: started now, drawn only when a window is asked for. The launcher passes --show; Windows
  // starting BuffrX at sign-in opens the panel unless the user chose to start in the tray.
  ui_host.start([&](const std::string& payload) { return protocol.handle(payload); }, data_root,
                runtime_root + fs::kSep + "data" + fs::kSep + "buffrx" + fs::kSep + "fonts", config.ui_scale_percent);
  ui_host.bind_notifications(toast);
  protocol.ui_capturer = [&](const std::string& view, const std::string& path, std::string& capture_error) {
    return ui_host.capture(view, path, capture_error);
  };
  protocol.ui_inputter = [&](const Json& args, std::string& input_error) { return ui_host.input(args, input_error); };
  protocol.ui_frame_stats = [&](bool reset) { return ui_host.frame_stats(reset); };
  // BuffrX starts as the compact mode; the expanded panel is one press away (decided with the user, 2026-10-31).
  if (has_argument(argc, argv, "--show") || (autostart && !config.start_minimized)) ui_host.request("compact");
  // Started by a click on a link: the panel shows the clip arriving. The fetch can wait for the
  // network for a while, so it runs off the window thread; it is joined at shutdown.
  std::thread open_link_thread;
  if (!open_link.empty()) {
    ui_host.request("main");
    open_link_thread = std::thread([&protocol, open_link] {
      Json args = Json::object();
      args.set("url", Json(open_link));
      Json request = Json::object();
      request.set("id", Json(0));
      request.set("cmd", Json("link.open"));
      request.set("args", args);
      protocol.handle(request.dump());
    });
  }
  host.on_notice = [&](const std::string& title, const std::string& detail) {
    // A buffer saved after a fault is a save, and over a fullscreen game the card is skipped: the chime is then
    // the only thing that says the footage is safe.
    // Nothing records until the person knows: those two draw over a fullscreen game as well.
    const bool nothing_records = title == "Recording can't start" || title == "Restart BuffrX";
    notify(nothing_records ? ToastKind::warning : ToastKind::info, title, detail,
           title == "Buffer saved" ? ToastChime::saved : ToastChime::none);
  };
  bool paused_for_battery = false;
  bool low_disk_warned = false;
  // Low disk: one warning when the drive holding the clips drops below the minimum, again only after
  // it has recovered by a gigabyte. The check and the sleep deadline read the same interval.
  constexpr uint32_t kDiskCheckMs = 30000;
  uint32_t last_disk_check = 0;

  // The hang detector. The window thread is the engine's heartbeat: it draws the panel, pumps the tray
  // and the hotkeys, and ticks the ring. When it stops coming round, this thread says so while it is
  // still stuck, and names who holds the engine lock - a deadlock leaves no other trace, because
  // nothing that is stuck ever gets to write its own line.
  std::atomic<uint32_t> heartbeat{bx::tick_ms()};
  std::atomic<bool> detector_running{true};
  std::thread detector([&] {
    uint32_t reported_at = 0;
    while (detector_running) {
      sleep_ms(1000);
      const uint32_t beat = heartbeat.load();
      const uint32_t silent = bx::tick_ms() - beat;
      if (silent > 4000 && reported_at != beat) {
        reported_at = beat;
        BX_LOG_ERROR("the engine's window thread has not come round for %u ms; the engine lock is %s", silent,
                     engine_lock_watch().describe().c_str());
      } else if (silent <= 4000 && reported_at != 0 && reported_at != beat) {
        BX_LOG_WARN("the engine's window thread is back");
        reported_at = 0;
      }
    }
  });

  uint32_t last_tick = bx::tick_ms();
  // The heartbeat: the tick every 250 ms and the status every 500 ms. The main loop calls these, and so
  // does the interface while Windows runs its own loop for a dragged or resized panel - the engine's
  // loop does not come round then, and the watchdog, the levels and the status must not stop with it.
  auto beat_tick = [&](uint32_t now, uint32_t& lock_wait_ms, uint32_t& tick_ms) {
    // Any caller marks the window thread alive: the main loop, and the modal heartbeat a drag or the tray menu
    // runs while Windows holds the thread in its own loop. Without this a 4 s drag logged a false hang.
    heartbeat = now;
    if (now - last_tick >= 250) {
      last_tick = now;
      // Releasing the preview may call Windows. Always do that outside the engine lock.
      bool hide_cards;
      {
        std::lock_guard<std::mutex> guard(ui_config->mutex);
        hide_cards = !ui_config->value.notifications || ui_config->value.hide_notification_cards;
      }
      if (hide_cards) toast.disable();
      // A worker can hold the engine lock through a rebuild. Keep pumping the window in the meantime.
      std::unique_lock<std::mutex> engine_lock(protocol.engine_mutex(), std::try_to_lock);
      if (!engine_lock.owns_lock()) return;
      const uint32_t tick_started = bx::tick_ms();
      lock_wait_ms = tick_started - now;
      const LockWatch::Scope held(engine_lock_watch(), "the tick");
      if (protocol.restarting()) { window.retry_pending(); return; }
      // The tick is the engine's heartbeat. If something in it throws, the engine says so and keeps
      // beating: a thrown exception here would otherwise end the process, and the capture with it.
      guarded("the engine tick", [&] {
        host.tick();
        // Both stay due until the worker has run them: a few slots at most, so a save key is never crowded out.
        if (const PickedScreens screens = picked_screens_now(host.recovery_paused()); screens != PickedScreens::fine)
          queue_action(screens == PickedScreens::lost ? "capture_again" : screens == PickedScreens::ended ? "sharing_ended" : "sharing_refused");
        if (host.mic_recovery_due()) actions.push_if_below(QueuedAction{"recover_mic"}, 4);
        if (host.device_reset_recovery_due()) actions.push_if_below(QueuedAction{"recover_capture_device"}, 5);
        if (host.take_device_probe_due() && !actions.push(QueuedAction{"probe_capture_device"}))
          host.device_probe_queue_refused();
        const auto recovery_ticket = host.take_capture_recovery_due();
        if (host.take_capture_topology_dirty() && !actions.push(QueuedAction{"capture_topology"}))
          host.mark_capture_topology_dirty();
        if (recovery_ticket.valid && !actions.push(QueuedAction{"capture_recover", false, false, recovery_ticket}))
          host.capture_recovery_queue_refused(recovery_ticket);
        // The settings the window and notification threads read, taken under the lock they are written under.
        ui_config->set(config);
        // The encoder cannot keep up and the next step down is due: it rebuilds the encoder, so it is not done here.
        if (host.take_controller_move_due()) queue_action("encoder_move");
        if (host.take_ladder_step_due()) queue_action("ladder_step");
        {
          const int level = host.take_encoder_swap_due();
          if (level >= 0) {
            swap_level = level;
            queue_action("encoder_swap");
          }
        }
        // Idle long enough: the canvas drops to the idle rate (a video reset, so not on this thread either).
        if (host.take_deep_idle_due()) queue_action("deep_idle");
        // The followed display is not on the running device's own card: moving the device is a video reset.
        if (host.take_display_replan_due() && !actions.push(QueuedAction{"display_replan"})) host.rearm_display_replan();
        if (host.take_hdr_auto_replan_due() && !actions.push(QueuedAction{"hdr_auto_replan"})) host.rearm_hdr_auto_replan();
        if (host.take_picture_replan_due()) queue_action("picture_replan");
        // The second check after a display woke without a sleep, four seconds after the first.
        if (g_display_wake.take_recheck(bx::tick_ms())) {
          BX_LOG_NOTE("the display wake's second capture check is due");
          queue_action("display_replan");
        }
        // Probe for the wake path: nobody can power a monitor off from a test engine, so BUFFRX_TEST_DISPLAY_WAKE_MS
        // runs the same queued recheck and its four-second follow-up once, that long into the run.
        {
          static const uint32_t wake_after_ms = [] {
            char text[32];
            if (read_env("BUFFRX_TEST_DISPLAY_WAKE_MS", text, sizeof(text)) == 0) return 0u;
            return static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
          }();
          static const uint32_t wake_started = bx::tick_ms();
          static bool wake_fired = false;
          if (wake_after_ms && !wake_fired && bx::tick_ms() - wake_started > wake_after_ms) {
            wake_fired = true;
            BX_LOG_NOTE("BUFFRX_TEST_DISPLAY_WAKE_MS: rechecking the capture as a display wake does");
            g_display_wake.on(bx::tick_ms());
            queue_action("display_replan");
          }
        }
        // A probe, not a setting: a real sleep cannot be produced on demand, so BUFFRX_TEST_RESUME_MS queues the
        // action the power broadcast queues, once, that many milliseconds into the run.
        {
          static const uint32_t resume_after_ms = [] {
            char text[32];
            if (read_env("BUFFRX_TEST_RESUME_MS", text, sizeof(text)) == 0) return 0u;
            return static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
          }();
          static const uint32_t run_started = bx::tick_ms();
          static bool resume_fired = false;
          if (resume_after_ms && !resume_fired && bx::tick_ms() - run_started > resume_after_ms) {
            resume_fired = true;
            BX_LOG_NOTE("BUFFRX_TEST_RESUME_MS: asking for the rebuild a wake runs");
            queue_action("resume");
          }
        }
        // The same for the lock screen: BUFFRX_TEST_LOCK_MS=4000-15000 locks and unlocks at those times, as the session events do.
        {
          static uint32_t lock_at = 0, unlock_at = 0;
          static const bool lock_test = [] {
            char text[32];
            return read_env("BUFFRX_TEST_LOCK_MS", text, sizeof(text)) != 0 && std::sscanf(text, "%u-%u", &lock_at, &unlock_at) == 2;
          }();
          static const uint32_t lock_started = bx::tick_ms();
          if (lock_test) {
            const uint32_t ran = bx::tick_ms() - lock_started;
            if (lock_at && ran > lock_at) { lock_at = 0; BX_LOG_NOTE("BUFFRX_TEST_LOCK_MS: locked"); run_command(100); }
            if (!lock_at && unlock_at && ran > unlock_at) { unlock_at = 0; BX_LOG_NOTE("BUFFRX_TEST_LOCK_MS: unlocked"); run_command(101); }
          }
        }
        // The same probe for the display rebuild: a second monitor on another card cannot be produced on
        // demand here, so BUFFRX_TEST_DISPLAY_REPLAN_MS queues the action the follow check queues, once.
        {
          static const uint32_t replan_after_ms = [] {
            char text[32];
            if (read_env("BUFFRX_TEST_DISPLAY_REPLAN_MS", text, sizeof(text)) == 0) return 0u;
            return static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
          }();
          static const uint32_t replan_started = bx::tick_ms();
          static bool replan_fired = false;
          if (replan_after_ms && !replan_fired && bx::tick_ms() - replan_started > replan_after_ms) {
            replan_fired = true;
            BX_LOG_NOTE("BUFFRX_TEST_DISPLAY_REPLAN_MS: asking for the display rebuild the follow check queues");
            queue_action("display_replan");
          }
        }
        // A probe, not a setting: a stop libobs never answers cannot be produced on demand either, so
        // BUFFRX_TEST_STOP_OUTPUT_MS asks the real stop path to stop the live output that many milliseconds into
        // the run (tools/output-death-probe.ps1). It goes through the action worker, where the Stop key's own stop
        // runs, so what a client's stop would meet is met here.
        {
          static const uint32_t stop_after_ms = [] {
            char text[32];
            if (read_env("BUFFRX_TEST_STOP_OUTPUT_MS", text, sizeof(text)) == 0) return 0u;
            return static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
          }();
          static const uint32_t run_started = bx::tick_ms();
          static bool stop_fired = false;
          if (stop_after_ms && !stop_fired && bx::tick_ms() - run_started > stop_after_ms) {
            stop_fired = true;
            BX_LOG_NOTE("BUFFRX_TEST_STOP_OUTPUT_MS: asking for the stop of the live output");
            queue_action("stop_output_test");
          }
        }
        // A record click that waited for its first frame starts here, on the action worker, so the
        // encoder creation never runs on the window thread.
        if (host.take_recording_start_due()) queue_action("start_recording");
        const uint32_t poll_started = bx::tick_ms();
        protocol.poll_game(now);
        poll_sessions(now);
        {
          std::string remember_exe, remember_title;
          if (protocol.take_remembered_game(remember_exe, remember_title)) {
            QueuedAction job{"remember_captured_game"};
            job.exe = std::move(remember_exe);
            job.title = std::move(remember_title);
            if (!actions.push(job)) {
              BX_LOG_WARN("the remember game action was dropped: too many waiting");
              protocol.restore_remembered_game(job.exe, job.title);
            }
          }
        }
        // Games only: the buffer pauses when the game is gone and starts on the next one. The decision is a few reads
        // here; the stop and the start are libobs work, so the action worker carries them out.
        switch (protocol.game_only_tick(now)) {
          case buffrx::GameOnlyAction::pause: queue_action("game_only_pause"); break;
          case buffrx::GameOnlyAction::resume: queue_action("game_only_resume"); break;
          case buffrx::GameOnlyAction::none: break;
        }
        switch (protocol.launch_quiet_tick(now)) {
          case buffrx::LaunchQuietStep::begin: queue_action("launch_quiet_begin"); break;
          case buffrx::LaunchQuietStep::end: queue_action("launch_quiet_end"); break;
          case buffrx::LaunchQuietStep::none: break;
        }
        // The Timeline preview is its own process: its id goes when its window does.
        protocol.poll_timeline_preview(now);
        protocol.retry_unsaved();
        // Timeline's own tick, beside the game's: it writes while the buffer runs, whatever is in front.
        protocol.poll_timeline(now);
        // The game BuffrX is capturing, for the Current game audio slot, and the one card an unresolved
        // audio problem earns. Both are a handful of reads; nothing is enumerated or sampled.
        protocol.poll_audio(now);
        // A link being downloaded while a game has focus uploads slower, so the game keeps its connection.
        links.set_gaming(protocol.game_in_focus());
        const uint32_t poll_ms = bx::tick_ms() - poll_started;
        if (poll_ms > 100) {
          BX_LOG_WARN("the game detection took %u ms", poll_ms);
        }
        window.retry_pending();
        // The mark follows what was asked to be kept: a manual recording, or a Timeline clip that is still
        // open. Timeline writing by itself marks nothing. A request still waiting for its first frame is
        // not a recording yet: no dot until it runs.
        const OutputStats output = host.output_stats();
        // The dot is a topmost window over the game: not over a game that ships with an anti-cheat (the tray icon says it instead).
        rec_mark.set_recording(recording_dot_visible(output.recording && !output.recording_pending) &&
                               protocol.anticheat_in_front().empty());
        // Anything the graphics backend raised while it worked is written down here, where the C
        // runtime is safe to use - the handler itself may not touch it.
        report_fault();
        // What the engine is doing, said when it changes (so a log reads as a story) and kept in the running marker (so a
        // death says where). A comparison of two small strings; nothing is written while the state holds.
        {
          std::string phase = "buffer " + output.buffer_state;
          if (output.recording) phase += ", recording";
          if (paused_for_battery) phase += ", paused for battery";
          if (phase != last_phase) {
            BX_LOGT_NOTE("state", "%s -> %s", last_phase.c_str(), phase.c_str());
            set_phase(phase);
          }
          // One line every ten minutes while the buffer runs: a slow leak or a creeping backlog shows before the failure.
          static uint32_t last_health = bx::tick_ms();
          const uint32_t health_now = bx::tick_ms();
          if (output.buffer_active && health_now - last_health >= 10u * 60u * 1000u) {
            last_health = health_now;
            const EngineStats health = host.stats();
            BX_LOGT_NOTE("health", "%s",
                         health_line(static_cast<uint64_t>(health.process_mb), health.ring_ram_bytes / (1024 * 1024),
                                     health.ring_disk_bytes / (1024 * 1024), health.video_frames, health.dropped_frames,
                                     health.video_lagged)
                             .c_str());
          }
        }
      });
      tick_ms = bx::tick_ms() - tick_started;
      // Pause on battery, and come back on mains power (it used to stay paused for good).
      const bool battery = config.pause_on_battery && on_battery_power();
      if (battery && !paused_for_battery && host.output_stats().buffer_active) {
        host.stop_buffer();
        paused_for_battery = true;
        notify(ToastKind::info, "Buffer paused", "Running on battery");
      } else if (!battery && paused_for_battery) {
        paused_for_battery = false;
        std::string resume_error;
        host.start_buffer(resume_error);
      }
    }
  };
  // The full status is for whoever listens: an interface window that is visible, or a pipe client (the editor, the Timeline
  // preview). With neither, nothing would read it, so it is not built, dumped or parsed; the tray needs only the engine's
  // numbers. The moment a listener appears the next pass sends a fresh status at once, so nothing opens on stale state.
  bool was_listening = false;
  bool last_recording = false;  // the record state last seen: the card and its sound follow the real thing, whoever asked
  // The status is built on a worker (phase 1.5): the build takes the engine lock, and a pipe command holding it
  // must not hold the thread that draws the panel, pumps the tray and runs the hotkeys. The window thread takes
  // the newest result and sends what changed; the worker wakes the window thread with the interface's wake().
  struct BeatShared {
    std::mutex mutex;
    std::condition_variable cv;
    bool wanted = false;   // a listener appeared: build now, not at the next beat
    bool stop = false;
    bool listening = false;
    uint64_t seq = 0;      // counts builds; the window thread takes each once
    bool emit = false;     // the status text changed since the window thread last sent one
    Json status;
    OutputStats output;
    std::string recording_target;
    bool game_wait = false;  // games only holds the buffer for the next game: the tray says so instead of "off"
  } beat;
  std::thread status_worker([&] {
    std::string last_text;
    bool was_recording = false;
    std::string recording_target;
    for (;;) {
      {
        std::unique_lock<std::mutex> lock(beat.mutex);
        beat.cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return beat.stop || beat.wanted; });
        if (beat.stop) return;
        beat.wanted = false;
      }
      bool listening = false;
      {
        std::lock_guard<std::mutex> lock(beat.mutex);
        listening = beat.listening;
      }
      Json status;
      OutputStats output;
      bool game_wait = false;
      {
        std::lock_guard<std::mutex> engine_lock(protocol.engine_mutex());
        if (listening) status = protocol.status_json();
        output = host.output_stats();
        if (output.recording != was_recording) {
          recording_target = host.stats().capture_target;
          was_recording = output.recording;
        }
        game_wait = protocol.game_waiting();
      }
      bool changed = false;
      if (listening) {
        const std::string text = status.dump();
        changed = text != last_text;
        last_text = text;
      } else {
        last_text.clear();
      }
      {
        std::lock_guard<std::mutex> lock(beat.mutex);
        beat.seq++;
        beat.emit = beat.emit || changed;  // kept until the window thread has sent it
        beat.status = std::move(status);
        beat.output = output;
        beat.recording_target = recording_target;
        beat.game_wait = game_wait;
      }
      ui_host.wake();
    }
  });
  uint64_t beat_seen = 0;
  auto beat_status = [&](uint32_t) {
    const bool listening = ui_host.any_visible() || server.client_count() > 0;
    const bool newly_listening = listening && !was_listening;
    was_listening = listening;
    {
      std::lock_guard<std::mutex> lock(beat.mutex);
      beat.listening = listening;
      if (newly_listening) {
        beat.wanted = true;
        beat.cv.notify_one();
      }
    }
    // Everything below is on the window thread and uses only what the worker built.
    Json status;
    bool send = false;
    OutputStats stats;
    std::string recording_target;
    bool game_wait = false;
    {
      std::lock_guard<std::mutex> lock(beat.mutex);
      if (beat.seq == beat_seen) return;
      beat_seen = beat.seq;
      stats = beat.output;
      game_wait = beat.game_wait;
      if (stats.recording != last_recording) recording_target = beat.recording_target;
      if (listening && beat.emit) {
        status = beat.status;
        send = true;
      }
      beat.emit = false;
    }
    ui_host.set_buffer_active(stats.buffer_active);
    if (send) emit(Protocol::make_event("status", status), true);
    std::string tooltip = stats.buffer_active ? tr("BuffrX - buffering") : game_wait ? tr("BuffrX - waiting for a game") : tr("BuffrX - buffer stopped");
    if (stats.recording) tooltip += std::string(" + ") + tr("recording");
    tooltip += " | " + trf("{n} fps", {{"n", std::to_string(static_cast<int>(stats.capture_fps))}});
    if (stats.dropped_frames > 0) tooltip += " | " + trf("{n} dropped", {{"n", std::to_string(stats.dropped_frames)}});
    window.update_tray_tooltip(tooltip);
    window.set_tray_activity(stats.recording ? 2 : stats.buffer_active ? 1 : 0);
    // What the tray menu shows next time it opens: it is drawn from this, never from the engine.
    const Config settings = ui_settings();
    TrayMenuState tray;
    tray.theme = settings.theme;
    tray.buffer_state = game_wait && stats.buffer_state == "off" ? "waiting" : stats.buffer_state;
    tray.recording = stats.recording;
    tray.running_seconds = stats.recording_seconds;
    // A quick clip is a save from the ring and never longer than the buffer: the menu says the listed length it will
    // keep, or no Quick clip row at all when the buffer is shorter than every length.
    tray.quick_seconds = quick_clip_for_buffer(settings.quick_clip_seconds, settings.buffer_seconds);
    window.set_tray_state(tray);
    // One place says it: the key, the panel button and a share receiver all end in the same state change.
    if (stats.recording && !last_recording) {
      notify(ToastKind::success, "Recording started", recording_target, ToastChime::started);
    }
    last_recording = stats.recording;
  };
  bool meter_requested = false;
  bool meters_were_active = false;
  uint32_t last_meter_sample = bx::tick_ms();
  uint32_t last_mic_meter_sample = last_meter_sample;
  auto audio_beat = [&](uint32_t now) {
    const bool wanted = ui_host.audio_meter_visible();
    if (!wanted && !meter_requested) return;
    std::unique_lock<std::mutex> engine_lock(protocol.engine_mutex(), std::try_to_lock);
    if (!engine_lock.owns_lock()) return;
    if (wanted != meter_requested) {
      host.set_audio_metering(wanted);
      meter_requested = wanted;
      meters_were_active = false;
      if (!wanted) ui_host.set_audio_levels(0.0f, 0.0f);
    }
    if (!wanted) return;
    if (!host.audio_meters_active()) {
      if (meters_were_active) ui_host.set_audio_levels(0.0f, 0.0f);
      meters_were_active = false;
      return;
    }
    if (!meters_were_active) {
      last_meter_sample = now - kAudioMeterSampleMs;
      last_mic_meter_sample = now - kMicrophoneMeterSampleMs;
      meters_were_active = true;
    }
    if (now - last_meter_sample < kAudioMeterSampleMs) return;
    last_meter_sample = now;
    const bool sample_mic = now - last_mic_meter_sample >= kMicrophoneMeterSampleMs;
    if (sample_mic) last_mic_meter_sample = now;
    host.sample_audio_levels(sample_mic);
    ui_host.set_audio_levels(host.level_desktop(), host.level_mic());
  };

  // The same beat while Windows holds the thread in its own loop: a panel drag or resize (the interface's own
  // timer) and the tray menu (the message window's). The tick and the status keep going, and beat_tick marks the
  // heartbeat, so a long drag or a menu left open is not reported as a hang.
  auto modal_beat = [&] {
    const uint32_t now = bx::tick_ms();
    uint32_t lock_wait_ms = 0, tick_ms = 0;
    beat_tick(now, lock_wait_ms, tick_ms);
    audio_beat(now);
    beat_status(now);
  };
  ui_host.set_modal_heartbeat(modal_beat);
  window.set_modal_heartbeat(modal_beat);
  bool quit = false;
  // The profile probe: libobs's own profiler, so the idle cost can be named instead of guessed.
  const int profile_seconds = [&] {
    for (int a = 1; a + 1 < argc; ++a) {
      if (std::string(argv[a]) == "--profile") return std::atoi(argv[a + 1]);
    }
    return 0;
  }();
  const uint32_t profile_started = bx::tick_ms();
  if (profile_seconds > 0) profile_begin();
  while (!quit) {
    // An update was told to restart the app (`update.install`): the same clean stop and quit as the tray's
    // Quit, plus the installer behind it. Checked here, on the window thread, where quit_app belongs.
    if (quit_asked.exchange(false)) run_command(PlatformWindow::kMenuQuit);
    if (clean_restart_quit.exchange(false) || protocol.take_update_quit()) {
      emit(Protocol::make_event("app.quit", Json::object()));
      quit_app();
    }

    // The whole loop is inside a guard. A C++ exception on the main thread ends the process, and
    // the main thread runs the interface, the tray, the tick and the message pump - so this is the
    // last place an exception can still be turned into a message instead of a dead engine.
    try {
    // Each part of the loop is timed: the window, the tray and every hotkey wait for this thread, so a
    // part that takes long is "the app stopped responding", and the log says which part it was.
    const uint32_t loop_started = bx::tick_ms();
    uint32_t window_ms = 0, lock_wait_ms = 0, tick_ms = 0, pump_ms = 0, frame_ms = 0;
    // Phase 0.3: how long this pass held the window thread, and the last message it dispatched (ui.frame_stats hitches).
    const auto pass_started = std::chrono::steady_clock::now();
    const LoopPass pumped = run_messages();
    if (pumped.quit) quit = true;
    const uint32_t messages = pumped.messages;  // a stall line says whether the pump or the frame held it
    const uint32_t frame_started = bx::tick_ms();
    if (window.take_hotkey_update()) ui_host.refresh_hotkeys();
    ui_host.frame();
    if (bx::tick_ms() - frame_started > 100) {
      BX_LOG_WARN("the interface took %u ms to draw: %s", bx::tick_ms() - frame_started, ui_host.last_frame_report().c_str());
    }
    pump_ms = frame_started - loop_started;
    frame_ms = bx::tick_ms() - frame_started;
    window_ms = bx::tick_ms() - loop_started;
    ui_host.note_pass(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pass_started).count(), pumped.last_message);
    // Files asked for while the editor was starting reach it a moment after its hello, when its page is
    // listening (a preview plays the last one asked for; files for editing are all added).
    {
      std::vector<PendingEditor> deliver;
      {
        std::lock_guard<std::mutex> lock(editor_mutex);
        if (editor_hello_at && bx::tick_ms() - editor_hello_at > 1500) {
          deliver.swap(editor_pending);
          editor_hello_at = 0;
        }
      }
      for (const PendingEditor& request : deliver) protocol.editor_router(request.files, request.preview);
    }
    const uint32_t now = bx::tick_ms();
    beat_tick(now, lock_wait_ms, tick_ms);
    audio_beat(now);
    // Low disk: one warning when the drive holding the clips drops below the minimum, again only after
    // it has recovered by a gigabyte.
    if (now - last_disk_check >= kDiskCheckMs) {
      last_disk_check = now;
      // Pipe threads change the config under the engine lock; copy what the check needs.
      // The last tick already copied these settings under the engine lock.
      const auto settings = ui_settings();
      const std::string& clips_dir = settings.clips_dir;
      const int min_free_gb = settings.min_free_gb;
      const int64_t free_bytes = volume_free_bytes(clips_dir);
      const int64_t floor = static_cast<int64_t>(std::max(1, min_free_gb)) * 1024 * 1024 * 1024;
      if (free_bytes > 0 && free_bytes < floor && !low_disk_warned) {
        low_disk_warned = true;
        char gb[32];
        std::snprintf(gb, sizeof(gb), "%.1f", free_bytes / 1073741824.0);
        notify(ToastKind::warning, "Low disk space", std::string(gb) + " GB left on the drive with your clips", ToastChime::alert);
      } else if (free_bytes > floor + 1073741824LL) {
        low_disk_warned = false;
      }
    }
    beat_status(now);
    // Said once: without an icon a running BuffrX looks like one that did not start. The desktop gets a while to put its tray up.
    if (!tray_checked && bx::uptime_ms() - tray_added > 20000) {
      tray_checked = true;
      const std::string told = data_root + fs::kSep + "no-tray.txt";
      if (window.tray_missing() && !fs::exists(told)) {
        const std::string key = ui_settings().hotkey_toggle_ui;
        notify(ToastKind::info, "BuffrX is running", key.empty() ? std::string("This desktop shows no tray icons. Open BuffrX again to see it.") : "This desktop shows no tray icons. Open BuffrX again or press " + key + " to see it.");
        write_file_atomic(told, "This desktop shows no tray icons.");
      }
    }
    if (profile_seconds > 0 && now - profile_started >= static_cast<uint32_t>(profile_seconds) * 1000) {
      const std::string csv = data_root + fs::kSep + "logs" + fs::kSep + "profile.csv";
      std::string profile_error;
      if (profile_end(csv, profile_error)) {
        std::printf("BUFFRX_PROFILE_OK %s\n", csv.c_str());
      } else {
        std::printf("BUFFRX_PROFILE_FAIL %s\n", profile_error.c_str());
      }
      quit = true;
    }
    // A drag or resize inside this pass ran its own loop with the heartbeat going: its time is not a stall.
    const uint32_t loop_ms = stall_without_modal(bx::tick_ms() - loop_started, ui_host.take_modal_ms());
    if (loop_ms > 750) {
      BX_LOG_WARN("the engine's window thread stalled for %u ms (window %u ms, waiting for the engine lock %u ms, "
                  "tick %u ms; %u messages in %u ms, the frame %u ms)",
                  loop_ms, window_ms, lock_wait_ms, tick_ms, messages, pump_ms, frame_ms);
      if (loop_ms > 3000) Log::instance().dump_recent("a main-loop stall");
    }
    // Not a fixed sleep: a window with frames to draw waits for the display's next frame, an idle one for the next
    // message or request (at most 20 ms), so a click does not wait for the end of a sleep.
    // Sleeps to the earliest deadline the loop owns; a message, a request, a reply or an event wakes it sooner.
    {
      const uint32_t after = bx::tick_ms();
      // The status beat wakes the loop itself (the worker calls wake()), so it needs no deadline here.
      uint32_t next_ms = ms_until(after, last_tick, 250);
      if (meter_requested && host.audio_meters_active())
        next_ms = std::min(next_ms, ms_until(after, last_meter_sample, kAudioMeterSampleMs));
      next_ms = std::min(next_ms, ms_until(after, last_disk_check, kDiskCheckMs));
      if (profile_seconds > 0) next_ms = std::min(next_ms, 250u);
      {
        std::lock_guard<std::mutex> lock(editor_mutex);
        if (editor_hello_at) next_ms = std::min(next_ms, ms_until(after, editor_hello_at, 1500));
      }
      ui_host.wait(loop_sleep_ms(1000, next_ms));
    }
    } catch (const std::exception& failure) {
      BX_LOG_ERROR("the engine's main loop failed: %s", failure.what());
    } catch (...) {
      BX_LOG_ERROR("the engine's main loop failed with an unknown error");
    }
  }

  watch_display_power({});
#ifndef _WIN32
  bx::restore_shutdown_signals();
#endif
  BX_LOG_INFO("engine shutting down");
  crash_log_mark_clean_exit();
  BX_LOGT_NOTE("run", "clean exit after %llu s", static_cast<unsigned long long>((uptime_ms() - engine_started_ms) / 1000));
  protocol.stop_update_download();  // The worker's notifier refers to UI objects that are about to be stopped.
  Log::instance().set_recent_sink(nullptr);
  CrashRing::instance().finish(ring_path);
  actions.stop();  // what was pressed is finished first: a save the user asked for is still filed
  {
    std::lock_guard<std::mutex> lock(beat.mutex);
    beat.stop = true;
  }
  beat.cv.notify_all();
  status_worker.join();
  detector_running = false;
  detector.join();
  compat_selftest_cancel();
  {
    // A save accepted just before Quit is still in the ring: it is written while the buffer runs and the
    // callbacks have somewhere to go. host.shutdown() stops the buffer, which drops what is still pending.
    std::lock_guard<std::mutex> engine_lock(protocol.engine_mutex());
    host.drain_saves(bx::kQuitDrainMs);
  }
  toast.disable();
  ui_host.stop();
  server.stop();
  protocol.stop_controllers();
  protocol.set_share(nullptr);
  share->shutdown();
  protocol.set_import(nullptr);
  import->shutdown();
  if (open_link_thread.joinable()) open_link_thread.join();
  protocol.set_links(nullptr);
  links.shutdown();
  window.remove_tray_icon();
  host.shutdown();
  // A clean exit says so: the next start has nothing to warn about and shows no card. Kept until every drain is done so a
  // kill during shutdown still leaves the marker behind.
  fs::remove_file(running_marker);
  release_single_instance();
  Log::instance().flush_repeats();
  return 0;
}

