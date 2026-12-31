// The BuffrX engine: libobs linked in-process, owned by one class.
//
// This is the whole product's core. It knows about capture sources, encoders, the replay buffer and
// the recording output, and nothing about HTTP, Electron, Node or any web view. Everything the UI
// shows comes out of `stats()` or an event callback.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "audio_routing.h"
#include "audio_leak.h"
#include "audio_mixer.h"
#include "audio_meter.h"
#include "audio_watch.h"
#include "capture_enum.h"
#include "capture_recovery.h"
#include "compat_report.h"
#include "command_policy.h"
#include "config.h"
#include "speed_check.h"
#include "display_target.h"
#include "display_recovery.h"
#include "driver_fault.h"
#include "encoder_failover.h"
#include "encoder_ladder.h"
#include "launch_quiet.h"
#include "hook_memory.h"
#include "hook_crash.h"
#include "hook_files.h"
#include "game_hook.h"
#include "game_watch.h"
#include "encoder_controller.h"
#include "encoder_settings.h"
#include "encoder_watch.h"
#include "hdr_policy.h"
#include "idle_policy.h"
#include "memory_policy.h"
#include "performance.h"
#include "platform.h"
#include "recording_watch.h"
#include "screenshot.h"
#include "session_store.h"
#include "timeline_chunks.h"
#include "timeline_pins.h"
#include "timeline_retention.h"
#include "timeline_state.h"
#include "work_queue.h"

struct obs_source;
struct obs_output;
struct obs_encoder;
struct obs_scene;
struct obs_scene_item;
struct obs_data;
struct obs_volmeter;
struct calldata;

#include "audio_stall.h"

namespace bx {

struct DisplayWakeState {
  uint32_t woke_at = 0;
  bool pending = false;
  void on(uint32_t now) { woke_at = now; pending = true; }
  bool take_recheck(uint32_t now) {
    if (!pending || now - woke_at < 4000) return false;
    pending = false;
    return true;
  }
};

struct DisplayDeviceRestartRequest {
  std::string target;
  DisplayRecoveryChain chain;
  bool follow_display = false;
};

// DisplayInfo lives in display_target.h with the rules that choose one.

// WindowInfo lives in capture_enum.h (included above): the enumeration and its wire shape belong
// together now that no libobs source is involved in producing it.

struct AudioDeviceInfo {
  std::string id;
  std::string name;
  bool is_default = false;
};

struct OutputStats {
  bool buffer_active = false;
  std::string buffer_state = "off";  // off | starting | on | stopping (buffer_watch.h)
  bool recording = false;
  bool recording_pending = false;  // a record click is waiting for the capture source's first frame
  double recording_seconds = 0.0;
  double capture_fps = 0.0;
  uint64_t dropped_frames = 0;
};

struct EngineStats : OutputStats {
  bool capture_ready = false;
  double encoder_fps = 0.0;
  uint64_t total_frames = 0;
  uint64_t total_bytes = 0;  // everything the replay output has taken since it started (video and audio)
  // libobs's own view of the video thread and the encoder — what OBS's stats panel reports. The
  // output's counters say dropped=0 while the video thread is missing deadlines, so both are kept.
  uint64_t video_frames = 0;    // frames the video thread rendered
  uint64_t video_lagged = 0;    // frames it missed its deadline on
  uint64_t encoder_frames = 0;  // frames the video encoder actually encoded
  double render_time_ms = 0.0;  // average time to render a frame
  double active_fps = 0.0;      // the video thread's current rate
  uint64_t saved_clips = 0;
  double ring_seconds = 0.0;       // the length asked for, which the ring always keeps
  double ring_filled = 0.0;        // seconds of footage it holds now (0..ring_seconds)
  double bitrate_kbps = 0.0;       // the peak rate the encoder may reach
  // What the replay ring holds right now, read from the ring itself (ring_output.cpp): its bytes, the footage they span and the
  // average rate. `ring_measured` is false until the ring has been filling for a few seconds.
  bool ring_measured = false;
  uint64_t ring_used_bytes = 0;
  double ring_held_seconds = 0.0;
  double ring_avg_kbps = 0.0;
  // The ring's two tiers (ring_spill.h): footage in RAM, footage in the reserved file, bytes written to it since the buffer started,
  // "off" / "on" / "unavailable", and a disk that could not take what was due (the footage then waits in RAM).
  uint64_t ring_ram_bytes = 0;
  uint64_t ring_disk_bytes = 0;
  uint64_t ring_spilled_bytes = 0;
  uint64_t ring_received_bytes = 0;  // everything the encoder has handed the ring since the buffer started
  // The Timeline dedupe: footage that lives in chunk files instead of RAM or the ring file, bytes that left RAM that way since the buffer started, and the chunks
  // matched to the ring / probed and still waiting.
  uint64_t ring_chunk_bytes = 0;
  uint64_t ring_deduped_bytes = 0;
  int ring_chunks_linked = 0;
  int ring_chunks_waiting = 0;
  int ring_epoch = 0;
  int ring_swaps = 0;
  int ring_disk_state = 0;
  bool ring_stalled = false;
  double process_mb = 0.0;               // this process's working set: what Task Manager shows
  bool asleep = false;                   // idle long enough that the canvas ticks at the idle rate (idle_policy.h)
  // The video encoder is encoding fewer frames than the video thread renders (encoder_watch.h): the clips
  // stutter however smooth the game is. `encoder_ratio` is the share it manages.
  bool encoder_behind = false;
  double encoder_ratio = 1.0;
  int display_hz = 0;  // the capture's display refresh rate, 0 unknown
  float level_desktop = 0.0;       // peak level on a -60..0 dBFS scale, 0..1
  float level_mic = 0.0;           // RMS level on a -42..0 dBFS scale, 0..1
  bool audio_meters_active = false;
  std::string capture_mode;
  std::string capture_method = "display";  // hook | window | display — the source actually built (protocol item 8)
  std::string fallback_reason;             // why the hook is not in use, "" when it is
  std::string capture_target;  // the name a person reads; for a display fallback, the screen actually captured
  // The display actually captured (its GDI device name), the one the config asked for, and whether the chosen
  // screen is gone so the primary stands in. A stale saved index is never reported as the target.
  std::string capture_display;
  std::string capture_display_requested;
  bool capture_display_fallback = false;
  int width = 0;
  int height = 0;
  int fps = 0;
  std::string encoder_id;
  std::string last_error;
  uint64_t restarts = 0;
};

// What the video device and encoder actually built for dynamic range, for the protocol and UI to
// report later. It is filled from obs_get_video_info and obs_encoder_get_settings after success,
// never from the requested setting alone. Read under the engine lock.
struct HdrOutputState {
  std::string requested_mode = "sdr";  // config.dynamic_range: sdr | auto | hdr
  std::string effective_mode = "sdr";  // "hdr" only when the actual canvas and encoder are verified
  std::string policy_state = "allowed";  // allowed | deferred | refused (hdr_policy.h)
  std::string reason;                  // why deferred/refused, or empty
  bool pending = false;                // Auto waits for source classification and stays SDR for now
  std::string source = "unknown";      // Auto's reading of the captured screen: unknown | sdr | hdr (Windows HDR on that monitor)
  bool native_hdr = false;             // verified P010/PQ video and qualified HEVC Main10/AV1 encoder contract
  bool hdr_video_verified = false;      // obs_get_video_info matched P010/Rec.2100 PQ/partial at the planned size/rate
  bool hdr_encoder_verified = false;    // real encoder property list matched and settings hold the required profile
  bool display_supported = true;        // some connected display can do HDR (Windows advanced colour supported)
  std::string requested_codec;
  std::string actual_codec;
  std::string encoder_id;
  std::string encoder_profile;
  std::string pixel_format = "unknown";
  std::string colorspace = "unknown";
  std::string range = "unknown";
  int canvas_width = 0;
  int canvas_height = 0;
  int output_width = 0;
  int output_height = 0;
  int fps_num = 0;
  int fps_den = 0;
};

// A manual buffer stop ends the Timeline session; the internal pauses (a sleep, the lock, a rebuild, a
// settings change) keep it for kTimelineSessionPauseMs. The decision is here so the one manual-stop path
// and its checks agree, and so it can be checked without libobs.
enum class TimelineEndAction {
  none,        // nothing is open: a second stop is harmless
  stop_writer, // a segment is still writing: stop it, and close once it has let go
  close_now
};

// The lease a save holds on the session it is reading (commands.cpp: timeline_save). It is what keeps the
// footage it copies from being pruned; the stop does not wait for it, because the pin already protects the files.
constexpr const char* kTimelineSaveOwner = "timeline-save";

inline TimelineEndAction timeline_end_action(bool session_open, bool segment_open) {
  if (!session_open) return TimelineEndAction::none;
  if (segment_open) return TimelineEndAction::stop_writer;
  return TimelineEndAction::close_now;
}

struct CaptureRecoveryStatus {
  uint64_t generation = 0, target_revision = 0;
  int requested_method = -1, attempted_method = -1;
  std::string source_id, window_target;
  int retries = 0;
  bool pending = false, exhausted = false, current_ready = false;
  bool cursor_enabled = true;
  std::string message;
};

class ObsHost {
public:
  using PathCallback = std::function<void(const std::string& path)>;
  using ErrorCallback = std::function<void(const std::string& component, const std::string& message)>;

  PathCallback on_clip_saved;  // called with the finished clip; last_clip_seconds() says how much was asked for
  PathCallback on_screenshot_saved;
  PathCallback on_recording_saved;
  ErrorCallback on_error;
  // Something worth a calm notification that is not an error: the buffer recovered on its own.
  std::function<void(const std::string& title, const std::string& detail)> on_notice;
  // Fires when a chunk of a session is indexed and again when the session closes, so the protocol can
  // tell the interface what exists without it asking.
  std::function<void(const std::string& session_id, bool closed)> on_session_changed;
  // Fires after a marker has been written into the open session's index (never under the host's lock).
  std::function<void(const std::string& session_id, const SessionMarker& marker)> on_marker_added;

  ~ObsHost();

  // Starts libobs, loads the modules the product needs and creates the scene. `runtime_root` is the
  // package root that holds bin/64bit, obs-plugins/64bit and data/. A `config` that asks for one window on a desktop that shares
  // whole screens only is changed to the display: BuffrX has to start for anyone to choose something else.
  bool initialize(const std::string& runtime_root, const std::string& data_root, Config& config,
                  std::string& error);
  void shutdown();
  bool initialized() const { return initialized_; }
  void enable_init_test_injection() { init_test_injection_ = true; }
  void enable_speed_check_mode() { speed_check_mode_ = true; }
  bool run_speed_check(bx::SpeedCheckOutcome& outcome, std::string& error);
  // The last video start was refused because the machine's memory is nearly full (memory_policy.h); `error` then holds the words for the person.
  bool memory_full() const { return memory_full_; }
  // The length the clip just filed was asked for: the panel tells a quick clip from a buffer save by it.
  int last_clip_seconds() const { return last_clip_seconds_.load(); }

  // Applies capture, encoder and audio settings. Set `restart_outputs` when the change requires the
  // replay buffer to be recreated (encoder, resolution, frame rate, codec, capture source).
  bool apply(const Config& config, bool restart_outputs, std::string& error);

  bool start_buffer(std::string& error);
  void stop_buffer();
  // A manual stop ends the Timeline session now, not after the pause grace: the segment is stopped here
  // and the tick closes the index once the writer has let go. It never waits. Called before stop_buffer by
  // the one manual-stop path; with nothing open a second call is harmless.
  void end_timeline();
  int save_clip(int seconds, std::string& error);  // returns 0 on success, else a Win32-ish code
  // Waits, `limit_ms` at most, for every accepted save to leave the ring. Caller holds the engine lock.
  void drain_saves(uint32_t limit_ms);
  // Caller holds the engine lock for the host fields.
  bool save_busy() const {
    return save_in_flight_ || replay_saved_.load() || !save_queue_.empty() || save_worker_.outstanding() > 0;
  }
  bool start_recording(std::string& error);
  // The recording body, wrapped by start_recording so an exception is named rather than fatal. `timeline`
  // is the Timeline writer's start: its own session, fragmented MP4, and never encoders of its own.
  bool start_recording_inner(std::string& error, bool timeline = false);
  // The Timeline writer (timeline_state.h): segments on the ring's shared encoders into a "timeline"
  // session, written only while the tick's state says so (Task 5). Starting opens the session and its
  // first segment; stopping lets the tick index the last one and close the session. Never pauses the
  // buffer, and a machine that cannot share the ring's encoders records nothing rather than taking them.
  bool start_timeline(std::string& error);
  void stop_timeline();
  // The tick's Timeline management: the protocol builds the facts it can see (the config, the buffer,
  // the captured game, the foreground, the preview) and asks here once per tick. Opening, pausing,
  // resuming and closing the session live together because they share the one recording output. A pause
  // closes the segment and keeps the session open for up to kTimelineSessionPauseMs; a stop closes both.
  // Engine lock held.
  void poll_timeline(uint32_t now, const TimelineFacts& facts);
  // The state the last poll decided; status.get reads it from the pipe threads.
  TimelineState timeline_state() const { return timeline_state_.load(); }
  // The buffer is asked to run: what Timeline writes beside.
  bool buffer_wanted() const { return buffer_intent_.load(); }
  // The game that names the folder of a save from a display capture (see folder_subject_). Engine lock held.
  void set_folder_subject(const std::string& title) { folder_subject_ = title; }
  const std::string& folder_subject() const { return folder_subject_; }
  // Asked to run and not yet delivering: the status says "starting" (buffer_state_name). Engine lock held.
  bool buffer_starting() const { return buffer_intent_.load() && !buffer_active_ && !buffer_stopping_; }
  // A Timeline session is open, including a pause between segments.
  bool timeline_writer_active() const { return timeline_writer_.load(); }
  // Ends an open Timeline session now, paused or writing. A segment still writing is stopped here and the
  // session is closed by the tick that sees the stop.
  void close_timeline(uint32_t now);
  // The leases a save, a preview or the ring's dedupe holds while it reads Timeline footage (timeline_pins.h). A lease
  // is granted only here, under the retention gate, and never over footage a sweep has reserved for deletion: empty
  // means the footage is going and the caller must not claim it (timeline_retention.h). `seen_generation` is the number
  // the caller read before it read the session's index (`timeline_removal_seen`), so a removal that ran in between
  // refuses a lease decided on a stale index.
  std::string take_timeline_lease(const TimelinePin& pin, int64_t now_wall_ms, uint64_t seen_generation);
  // Releases one lease by id, or every lease an owner holds on one session. Both under the same gate, and both a
  // read-modify-write: a sweep can never decide between the read and the write.
  bool release_timeline_lease(const std::string& id, int64_t now_wall_ms);
  size_t release_timeline_leases(const std::string& owner, const std::string& session_id, int64_t now_wall_ms);
  // The leases in force, as a copy, for a reader that only reports or decides. The caller holds the engine lock;
  // take_timeline_lease is how they are granted.
  std::vector<TimelinePin> timeline_pins() const { return bx::timeline_leases_snapshot(); }
  // Asks the open Timeline segment to end now: a save that needs the newest footage cannot read a file its
  // writer still holds. OBS's own split procedure asks the muxer for a boundary on its next keyframe; the
  // output is not stopped, so the ring keeps its encoders and the next file is written by the same process.
  // False when nothing is being written, or when the output cannot split (a clear line is logged).
  bool request_timeline_rotation();
  // One retention sweep over the Timeline's own store, on the wall clock the caller passes: the window
  // from the config, the pins above. The tick asks once a minute; prune_sessions asks at a session
  // boundary too.
  void prune_timeline_now(int64_t now_wall_ms);
  // The sweep with Timeline off: stopped footage by the keep-hours setting, recordings by their budget.
  void prune_idle_now() { prune_sessions(""); }
  // Starts a request that was waiting for the capture source's first frame. Called on the action
  // worker, never on the tick: creating an encoder is not a tick-sized job.
  bool start_pending_recording(std::string& error);
  // The tick asks for one start; main.cpp takes it and queues the action worker. A start queued from
  // the tick itself would create the encoder on the thread that draws the panel.
  bool take_recording_start_due();
  void stop_recording();
  // The screenshot's capture phase, engine lock held: picks the delivering source, reserves the
  // output path and copies the frame into owned memory. Encoding and filing the pixels is the
  // caller's next step, outside the lock (`write_captured_screenshot`); `screenshot_saved` then
  // fires the saved callback, again briefly under the lock, once the file is complete.
  bool capture_screenshot(const std::string& format, const std::string& game_title, CapturedScreenshot& shot,
                          std::string& error);
  void screenshot_saved(const std::string& path);

  void tick();  // every 250 ms: stats, output signals, watchdog, save queue
  bool mic_recovery_due();
  void recover_mic();
  // A closed chunk is indexed only once its file is final (file_final.h): the output has let go of it,
  // but the muxer's own handle can outlive the stop by a moment, and an index entry for a file that is
  // still being written is a chunk a cut or a playback would fail on. Called from the tick. A file still
  // held past kPendingPublishTimeoutMs is logged once and kept for a later tick; it is never deleted or
  // left out of the index.
  void pending_chunk_publish(uint32_t now);

  // The dynamic encoder controller (plan 008, encoder_controller.h). The tick reads the counters and, when a rule says so, raises this flag;
  // main.cpp takes it and queues the action worker, because a move swaps the encoder and must not run on the window thread.
  bool take_controller_move_due() { return controller_move_due_.exchange(false); }
  bool apply_controller_move(std::string& error);
  void controller_reset();  // "Start from full speed again": forget what this GPU settled at and go back to the person's own settings
  struct ControllerStatus {
    bool enabled = false;
    int level = 0;       // 0 = the person's settings
    int levels = 0;      // how many levels there are below that
    int effort = 0;      // the effort step in force (0-3)
    int divisor = 1;     // the frame-rate divisor in force
    int canvas_fps = 0;  // the rate the canvas ticks at
    int fps = 0;         // the rate the encoder keeps
    std::string label;   // "effort -2", "120 -> 60 fps"; empty at level 0
    int fallback = 0;    // the encoder ladder's rung (encoder_ladder.h): 0 = the encoder that was asked for
  };
  ControllerStatus controller_status() const;
  int governor_step() const { return governor_step_; }
  int frame_divisor() const { return frame_divisor_; }
  // An encoder swap (plan 008): the running buffer gets another video encoder built at effort `step`, and its footage stays (the ring's epochs,
  // ring_output.cpp). The tick raises the request (a test probe's BUFFRX_TEST_ENCODER_SWAP_MS, and later the controller); main.cpp takes it
  // and queues the action worker, because a swap stops and starts outputs. -1 when none is asked for.
  int take_encoder_swap_due() { return encoder_swap_due_.exchange(-1); }
  bool swap_encoder(int step, int divisor, std::string& error);
  bool encoder_swapping() const { return encoder_swapping_.load(); }
  // A deliberate press (buffer start, record) may try the graphics device once even inside the backoff after a failure.
  void allow_video_init_now() { buffrx::video_init_allow_now(video_backoff_); }
  // The encoder died twice in ten minutes on the same id (encoder_ladder.h): the tick raises the flag, main.cpp queues the
  // action worker, and the step down one rung rebuilds the encoder there. "Start from full speed again" clears the rung.
  bool take_ladder_step_due() { return ladder_due_.exchange(false); }
  bool apply_ladder_step(std::string& error);
  void clear_encoder_ladder();

  OutputStats output_stats() const;
  EngineStats stats() const;

  // Round 1 hook plan: the verified files and the reason a game is not hooked. Read under the engine lock.
  const buffrx::HookFilesResult& hook_files() const { return hook_files_; }
  buffrx::HookFileProblem hook_files_verdict() const { return hook_files_.overall; }
  // F2: a hook given up to the standing window is a hook miss too (the card and the notice read this).
  bool game_hook_fallback() const { return game_fallback_ || hook_standby_; }
  const std::string& hook_block_reason() const { return hook_block_reason_; }
  void set_hook_block_reason(const std::string& reason) { hook_block_reason_ = reason; }
  // H2: the explicit hook state, built from the values the capture source was built with. Read under the engine lock.
  buffrx::HookState hook_state() const;
  // F2: the standing window and the hook standby, as the protocol names them (stats.backdrop, stats.hook_standby).
  const char* backdrop_status() const;
  const char* hook_standby_status() const;
  // R2: a game that crashed under the hook is never injected again, unless an exclusive game has no window fallback.
  bool hook_crash_policy(const std::string& exe) const;
  // Part B's undo and list: clear one crash block (saving the file), or name the games still blocked.
  bool clear_hook_crash(const std::string& exe);
  std::vector<std::string> hook_crashed_games() const;
  std::vector<std::string> hook_skipped_games() const;
  // A runtime fact from Windows' presentation state, set by the poll/launch path and used for the fallback decision.
  // It is never read from a UI flag, so a pinned or remembered game cannot lose its exclusive status.
  void set_runtime_exclusive(bool exclusive) { runtime_exclusive_ = exclusive; }
  bool runtime_exclusive() const { return runtime_exclusive_; }
  // H6: the live process id of the target, set by the poll/launch path. Zero when only a stored id is known:
  // the elevation probe then reports unknown and the hook decision does not block on a guess.
  // A new target forgets what was read about the old one (target_elevation, target_stamp).
  void set_target_pid(uint32_t pid) {
    target_pid_ = pid;
    forget_target_reads();
  }
  uint32_t target_pid() const { return target_pid_; }
  // OBS parity: the anti-cheat hint for the current target (the same file-name hint the card uses). A hinted game is never
  // opened by us for its elevation, its build stamp or its crash watch. Set by the poll/launch path right after set_target_pid.
  void set_target_anticheat(bool hint) {
    target_anticheat_ = hint;
    forget_target_reads();
  }
  // The target's elevation and build stamp. Each is read at most once per target (set_target_pid and set_target_anticheat start
  // a new one), and every answer is kept, unknown and empty included, so a refused process is not opened again on every capture.
  // Neither reads the process for a game with an anti-cheat hint.
  bx::TargetElevation target_elevation();
  std::string target_stamp();
  // Did the last source configuration actually build a source? A denied or failed capture must not say "Capturing".
  bool capture_source_created() const { return capture_source_created_; }
  CaptureRecoveryStatus capture_recovery_status() const;
  void mark_capture_topology_dirty() { capture_topology_dirty_ = true; }
  bool take_capture_topology_dirty();
  void refresh_capture_topology();
  CaptureRecoveryTicket take_capture_recovery_due();
  void capture_recovery_queue_refused(CaptureRecoveryTicket ticket);
  bool recover_capture_source(CaptureRecoveryTicket ticket, std::string& error);
  bool can_try_game_window_capture() const;
  bool try_game_window_capture(std::string& error);
  // How long something has wanted a picture and got none; 0 while there is one.
  uint32_t capture_without_picture_ms() const;
  void set_capture_session_locked(bool value) { capture_session_locked_.store(value); }
  void set_capture_sleeping(bool value) { capture_sleeping_.store(value); }
  bool recovery_paused() const { return capture_session_locked_.load() || capture_sleeping_.load(); }

  // One selected audio slot as it really is (audio_routing.h): whether its source exists (allocated) and
  // whether Windows has it hooked to a running program (connected), which is what the page reports instead
  // of claiming a route records. A slot with no source because the program is not running is waiting, not
  // failed. Read under the engine lock (status_json does), never by sampling meters.
  struct AudioSlotHealth {
    bool game = false;
    bool covered = false;    // a game slot whose program is already a named slot: no source of its own
    std::string exe;         // the program the slot was chosen for; empty on a game slot with no game
    std::string title;
    int track = 0;
    bool allocated = false;
    bool connected = false;
    bool failed = false;     // the capture source could not be created at all
  };
  std::vector<AudioSlotHealth> audio_slot_health() const;

  // One entry per configured mixer source: {id, level_db, state, warning, track}. `track` is the
  // actual isolated track (2..6) or 0 when mix-only. Read under the engine lock.
  Json mixer_source_states() const;

  // Automatic audio (audio_auto.h): the host owns the four fixed buses (tracks 3..5 and Other audio on
  // track 6). A session snapshot is applied live; an arrival or departure never rebuilds an encoder, never
  // clears the ring and never cuts a manual recording. Called under the engine lock from the tick, and
  // with an empty list whenever nothing is capturing, which releases every process capture.
  void set_auto_audio_sessions(const std::vector<AutoAudioSession>& sessions, uint64_t now_ms,
                               const std::string& captured_game_exe = std::string());
  void stop_auto_audio();
  struct AutoAudioView {
    bool on = false;        // automatic mode is configured (even while quiet)
    bool unsupported = false;
    std::string error;
    int sources = 0;        // allocated process captures, Other audio members included
    std::vector<AutoAudioLane> lanes;
    std::vector<AutoAudioUncaptured> uncaptured;
    bool group = false;
    std::vector<AutoAudioApp> removed;
    std::string spare_state = "off";
    std::string spare_error;
  };
  AutoAudioView auto_audio_view() const;
  std::vector<std::string> metered_session_keys() const;
  void note_audible_spans(const std::vector<AudibleSpan>& spans);
  bool spare_ready() const;
  const LeakJournal& leak_journal() const { return leak_journal_; }
  // The routing a recording that started at `start_ms` and ends at `end_ms` writes, with each lane's title
  // summarising who occupied it. `whole_output` uses the manual recording's own summary, which survives
  // the rolling journal's pruning. The bus ids never change.
  AudioRoutingPlan audio_plan_for_span(uint64_t start_ms, uint64_t end_ms, bool whole_output) const;
  // The game BuffrX is actually capturing, handed in by the protocol from its own capture target (never
  // from the detector's candidate list). A change updates the one game slot's source in place: no encoder
  // is rebuilt, so the replay ring is kept across a game change. Caller holds the engine lock.
  void set_game_audio_target(const GameAudioTarget& target);

  // The tick raises this once the engine has been idle past the grace and the sources are released; main.cpp takes
  // it and queues the action worker, because sleeping is a video reset and does not belong on the window thread.
  bool take_deep_idle_due() { return deep_idle_due_.exchange(false); }
  // Takes the pipeline down and drops the canvas to the idle rate (idle_policy.h). Refuses, harmlessly, if the
  // engine is no longer idle by the time it runs. The next start, recording or screenshot wakes it.
  bool enter_deep_idle();
  bool asleep() const { return deep_idle_; }

  // Performance mode (performance.h): always is on for the user's switch, games while a listed game is captured.
  // It is a layer over the user's settings (effective_config), never a rewrite of them.
  bool performance_active() const { return config_.performance_when == PerformanceWhen::always || performance_game_; }
  const char* performance_reason() const { return config_.performance_when == PerformanceWhen::always ? "always" : (performance_game_ ? "game" : "off"); }
  // The game being captured is on the user's list (or left it). A change of the mode rebuilds the pipeline, like any video
  // change. Returns false and fills `error` only if the rebuild failed.
  bool set_performance_game(bool listed, std::string& error);
  // A sleep takes the graphics device and every encoder session with it, and libobs never reports that as a fault.
  // Builds the running settings' pipeline again (the same full rebuild a Performance mode change makes live).
  // Caller holds the engine lock; it takes seconds, so never from the window thread.
  bool recover_after_sleep(std::string& error);
  bool device_reset_recovery_due();
  bool capture_device_needs_restart();
  void defer_capture_device_restart() { device_reset_recovery_.handled_report_ms = 0; }
  // The graphics device is lost or being checked: no new capture source is made on it.
  bool capture_device_blocked() const { return capture_device_recovering(); }
  // Recovery gave up on this device: the sources go, or the game hook keeps attaching to the game for frames nobody can open.
  // The launch pause (launch_quiet.h): the buffer, the capture, the sound and then the encoder are let go now, without the idle grace.
  void quiet_for_launch();
  // Asks the device itself, and starts the normal recovery when it is gone. The removal reason, or 0.
  uint32_t check_device_after_launch();
  bool renders_on_amd() const { return render_vendor() == "amd"; }
  // An encoder failure or frozen counter asks the action worker to inspect the D3D11 device once:
  // a driver can remove it without leaving a device-loss line in libobs's log.
  bool take_device_probe_due();
  void device_probe_queue_refused() { device_probe_queued_ = false; }
  void probe_capture_device();
  // Capture follows focus while the Timeline records: a captured game that is not in front hands the picture to the display.
  // A layer, like Performance mode: it lives in memory over the user's config (which is never rewritten or saved for it),
  // and every build of the capture source honours it. `reconfigure` swaps the source now (under the ring, as a detection
  // does); false only records the state, for the moments when no source is wanted or the caller is about to swap itself.
  bool set_capture_follow(bool display, bool reconfigure, std::string& error);
  // The tick raises this when the display it follows is not on the running video device's own outputs (another
  // card, or a screen attached since the device was made): the source alone cannot reach it, so main.cpp takes
  // the flag and queues the action worker, because moving the device is a video reset.
  bool take_display_replan_due() { return display_replan_due_.exchange(false); }
  void rearm_display_replan() { display_replan_due_ = true; }
  // The tick raises this when Auto's captured screen changed HDR state and no blocker holds it: main.cpp
  // takes it and queues the action worker, because switching range is a video reset.
  bool take_hdr_auto_replan_due() { return hdr_auto_replan_due_.exchange(false); }
  void rearm_hdr_auto_replan() { hdr_auto_replan_due_ = true; }
  // The tick raises this when the picture kept another shape than the output's (config.h: picture_shape_hold_ms).
  bool take_picture_replan_due() { return picture_replan_due_.exchange(false); }
  // Plans the canvas and the output again for the picture's own shape: a video reset and an emptied buffer.
  bool rebuild_for_picture(std::string& error);
  // Rebuilds the pipeline from the current config so Auto runs the captured screen's range (a video reset).
  // Refuses and rearms rather than waiting while a rebuild holds the gate.
  bool rebuild_for_auto_hdr(std::string& error);
  bool take_display_device_restart(DisplayDeviceRestartRequest& request);
  void set_display_recovery_chain(const bx::DisplayRecoveryChain& chain);
  void retry_display_device();
  // The desktop's dialog is wanted again: the next apply makes the capture anew though no setting changed.
  void make_capture_again() { make_capture_again_ = true; }
  bool capture_again(std::string& error) {
    make_capture_again_ = true;
    return apply(config_, false, error);
  }
  // The capture has nothing left to show: once the buffer has stopped (2 s) it is let go, and the next start makes it anew.
  void drop_idle_capture() {
    idle_since_ms_ = (tick_ms() - kIdleReleaseGraceMs + 2000) | 1;
    make_capture_again_ = true;  // a start that comes sooner
  }
  void note_display_restart_failure(const std::string& error);
  // Builds the video again so the selected display's card owns the device, keeping every other setting. Refuses
  // nothing and changes nothing while the engine sleeps: its next wake plans the canvas and the card from config_.
  // False when the reset landed on a card that cannot duplicate the display (a fallback adapter), because the
  // source then reaches the screen only through Windows Graphics Capture, which has delivered no frame here.
  bool rebuild_for_display(std::string& error);
  // The person chose a display (a card in the picker): whatever was refused before is a fresh ask, not one more
  // refusal of an old one. Called before apply, so the new choice is not suppressed by the retry cap.
  void reset_display_replan();
  // The capture mode in effect: the user's, except while the follow layer shows the display in place of a game.
  std::string capture_mode_now() const { return follow_display_ && config_.capture_mode == "game" ? std::string("display") : config_.capture_mode; }
  // What the mode records on this machine's capture target, at the user's own size and rate (what it would, when it is
  // off): for the page's one-line summary.
  bx::PerformancePlan performance_plan_now() const { return bx::performance_plan_for(config_, screen_width_, screen_height_); }
  // A manual recording runs or is about to: a game-caused change of the mode waits for it to end. Timeline's own segment is
  // not one (manual_recording_flag): with Timeline writing, a game on the list never switched the mode on.
  bool recording_busy() const { return manual_recording_active() || recording_pending_; }

  // Only the fallback manual writer occupies Timeline's output; the shared-encoder writer does not.
  bool recording_blocks_timeline() const {
    return (!timeline_writer_ && recording_ != nullptr) || (recording_pending_ && !shared_encoders_ok_);
  }

  // Something wants frames: the buffer (running or waiting for its first frame) or a recording. The game
  // detection asks this every tick, so it is a flag read and not a stats() build.
  bool capture_device_recovering() const;  // the graphics device is lost, or being checked
  void release_lost_capture();             // it is lost and no restart is coming
  bool capture_wanted() const { return buffer_intent_ || recording_active_ || manual_active_ || recording_pending_; }

  // True while a pipeline rebuild (ObsHost::apply) is running. The buffer is empty for that moment by
  // construction; the interface reports it instead of showing a ring that is about to be discarded.
  bool rebuilding() const { return rebuild_gate_.busy(); }

  // The session the recording output is writing into, empty when no session is open. A single-file
  // recording (chunking turned off) has no session.
  std::string current_session_id() const;
  // The chunk a Timeline session is writing right now: its file, the tick it began on (the same absolute
  // clock a chunk record keeps, so the caller turns it into session time), how many bytes its writer has
  // put on disk, and the nominal chunk length. Empty `file` when nothing is open. The size is read with a
  // fresh handle: while the writer holds the file, directory metadata still says zero.
  struct LiveChunk {
    std::string file;
    uint32_t start_ms = 0;
    int64_t bytes = 0;
    int chunk_seconds = 0;
  };
  LiveChunk live_chunk() const;
  // Appends a marker to the open session. The host is the index's only writer while a session is open:
  // a marker written to disk behind its back would be lost at the next chunk. False with
  // "no session open" when nothing is recording into a session.
  bool add_marker(const std::string& kind, const std::string& label, std::string& session_id,
                  SessionMarker& marker, std::string& error, uint32_t* session_start = nullptr);
  // The same, at `at_tick` (the index's tick clock) and only when `session_id` is the open session: the
  // Timeline marks the moment under its playhead or a saved range, not the moment the button was pressed.
  // False with "not the open session" otherwise, so the caller writes a closed session's index itself.
  bool add_marker_at(const std::string& session_id, const std::string& kind, const std::string& label,
                     uint32_t at_tick, SessionMarker& marker, std::string& error);
  bool remove_marker_at(const std::string& session_id, uint32_t at_tick, const std::string& kind,
                        const std::string& label, std::string& error);
  // The same by the marker's own id, so an identical duplicate in the open session is told apart. False
  // with "not the open session" otherwise, as remove_marker_at is.
  bool remove_marker_by_id(const std::string& session_id, const std::string& marker_id, std::string& error);

  // Meter attachment changes under the engine lock; sampling and reads use atomics on the window thread.
  void set_audio_metering(bool enabled);
  void sample_audio_levels(bool sample_mic);
  bool audio_meters_active() const { return audio_meters_active_.load(std::memory_order_relaxed); }
  float level_desktop() const { return level_desktop_.load(std::memory_order_relaxed); }
  float level_mic() const { return level_mic_.load(std::memory_order_relaxed); }

  std::vector<DisplayInfo> displays();
  std::vector<WindowInfo> windows();
  std::vector<WindowInfo> game_windows();
  std::vector<AudioDeviceInfo> audio_devices(bool inputs);
  // The endpoint id Windows has as the default output or input right now ("" when it cannot say).
  std::string default_audio_device_id(bool input) const;
  // Drops cached input and output device lists and their timestamps, so the next list re-enumerates.
  void invalidate_audio_device_cache();
  HdrOutputState hdr_output_state() const;
  bool hdr_output_active() const { return hdr_native_active_; }

  // Diagnostics shown in the UI's About/diagnostics panel.
  std::string obs_version() const;
  // The codec this GPU can encode best: AV1 when a hardware AV1 encoder is registered (FFmpeg's software one does not
  // count), H.264 otherwise. Read once on the first start, then the stored choice is the person's.
  std::string preferred_codec() const;
  // The chosen encoder's own property list, as data: one entry per simple control (name, kind, range
  // or options, and the value in force). The advanced encoder page renders this, so a knob a vendor
  // adds appears with no engine change.
  Json encoder_properties(bool configured = false) const;
  // What the compatibility report reads from libobs (plan 009): adapters, registered encoders and their property lists, the running
  // encoder's settings and what it reported at init. Never creates an encoder or a source. Under the engine lock.
  void compat_fill(CompatFacts& facts) const;
  // The two counters the controller reads, for the report's 10 s speed sample. `active` is false while no buffer encodes.
  struct EncodeCounters {
    bool active = false;
    uint64_t rendered = 0;
    uint64_t encoded = 0;
  };
  EncodeCounters encode_counters() const;
  // What the Video page says about this card (plan 009 phase 2): the adapter libobs uses, its vendor and the codecs it can encode.
  Json hardware_json() const;
  // One line describing the replay output's own view of itself: last error, last file, frame counts.
  std::string replay_diagnostics() const;

private:
  bool start_obs(std::string& error);
  bool load_modules(std::string& error);
  bool configure_video(const Config& config, std::string& error);
  // window_fallback: a game target captured as a WGC window instead of through the game hook.
  // layered: the source being replaced is delivering frames, so it stays under the new one until the new one has
  // a frame of its own (settle_retiring_capture). A game capture takes a second or more to hook and a display
  // capture a few hundred ms; removing the old source first left the ring on nothing for that long, which was
  // the stutter when a game was detected.
  bool configure_capture(const Config& config, std::string& error, bool window_fallback = false, bool layered = false);
  // The tick's check: a game capture with no frame for kHookFallbackMs falls back to the game's window (WGC), once a swap
  // is allowed (game_hook.h). libobs keeps its own retry inside the source; this never rebuilds the source to retry. A
  // normal attach takes about 2.6 s, so a game still loading after the fallback time is captured through its window.
  void check_game_fallback();
  // F2: the standing window is a window_capture under the game source, built with it and removed with it (never by the tick). The
  // tick (update_backdrop) only shows and hides what exists.
  bool create_backdrop(const Config& config);
  void destroy_backdrop();
  bool backdrop_delivering() const;
  void update_backdrop();
  // R2: one cheap process query per tick while the watch is armed; judge at the sixty-second boundary, then let go.
  void check_hook_crash();
  void reset_hook_crash_watch();
  // The replaced capture source, kept under the new one until the new one delivers (or kRetireMaxMs passes).
  void settle_retiring_capture();
  void drop_retiring_capture();
  // The tick's check: the display the capture resolved to is not the one the settings mean now (unplugged,
  // rearranged, a docking station left), so the source follows without the config being rewritten.
  void check_display_present();
  void check_picture_shape();
  // The size whose shape the output should have now, and whether a game gives it; false while that cannot be told (alt-tabbed,
  // minimised, closed).
  bool picture_now(PictureSize& picture, bool& game) const;
  // The desktop the capture is on, whatever mode a fullscreen game has set there.
  PictureSize desk_size(const Config& user) const;
  bool output_fits(PictureSize picture) const;
  struct obs_scene_item* retiring_item_ = nullptr;
  uint32_t retiring_since_ms_ = 0;
  static constexpr uint32_t kRetireMaxMs = 4000;
  static constexpr uint32_t kRetireAskedMs = 120000;
  // The capture and audio sources are torn down while the engine has nothing to do (the buffer off
  // and no manual record) and made again when it has: a live source costs CPU and GPU for frames
  // nobody watches, and the audio one holds the sound card open.
  void release_idle_sources();
  bool ensure_capture_sources(std::string& error);
  // Builds the video, encoders and outputs again at the configured rate after enter_deep_idle. A no-op awake.
  bool wake_from_deep_idle(std::string& error);
  // The canvas the config asks for: sized from the capture target, stored in canvas_width_/height_.
  CanvasPlan plan_canvas_for(const Config& config);
  // `user` with the layers over it that decide what is really built: Performance mode's plan. (The codec fallback is
  // effective_config's.) The target size is the capture target's, from plan_canvas_for.
  Config layered(const Config& user, bool ignore_hdr_layer = false) const;
  // `layered` for a given screen: the output size follows its shape.
  Config layered_on(const Config& user, int screen_width, int screen_height, bool ignore_hdr_layer = false) const;
  bool hdr_fallback_to_sdr(bool ignore_startup_fallback = false) const {
    return (hdr_startup_sdr_layer_ && !ignore_startup_fallback) || hdr_auto_screen_ == HdrAutoScreen::sdr;
  }
  bool performance_game_ = false;
  bool force_video_rebuild_ = false;
  bool make_capture_again_ = false;
  int target_width_ = 0;
  int target_height_ = 0;
  // The screen the output size was worked out for (output_on_screen in config.h). Only a video build changes it, so a setting
  // is compared with what is running on the same terms and nothing rebuilds because a window has another shape.
  int screen_width_ = 0;
  int screen_height_ = 0;
  // The Native canvas is a 16:9 game's on a desktop of another shape. It stays until check_picture_shape says otherwise, so the
  // display's own size rules leave it alone: the end of a game must not empty the buffer.
  bool native_game_canvas_ = false;
  PictureSize picture_seen_, picture_tried_;  // the shape being waited for, and the last one a rebuild was made for
  uint32_t picture_seen_at_ = 0;
  uint32_t picture_check_at_ = 0;
  std::atomic<bool> picture_replan_due_{false};
  bool deep_idle_ = false;
  std::atomic<bool> deep_idle_due_{false};
  uint32_t deep_idle_failed_ms_ = 0;
  // The settings of the encoder that was running when the engine went to sleep: the Video page reads them while
  // there is no encoder (encoder_properties).
  struct obs_data* encoder_snapshot_ = nullptr;
  bool sources_released_ = false;
  // The sources are kept this long after the engine goes idle: a buffer stopped and started again (a settings
  // change, a pause, a restart from the panel) finds them where it left them instead of hooking the game
  // and opening the sound card all over again, which is most of why a restart felt slow.
  static constexpr uint32_t kIdleReleaseGraceMs = 15000;
  uint32_t idle_since_ms_ = 0;
  bool game_fallback_ = false;
  bool runtime_exclusive_ = false;
  uint32_t target_pid_ = 0;
  // OBS parity: the anti-cheat hint of the current target, and the process reads kept for it (see target_elevation).
  bool target_anticheat_ = false;
  bool target_elevation_read_ = false;
  bx::TargetElevation target_elevation_ = bx::TargetElevation::unknown;
  bool target_stamp_read_ = false;
  std::string target_stamp_;
  void forget_target_reads() {
    target_elevation_read_ = false;
    target_stamp_read_ = false;
    target_stamp_.clear();
  }
  // Explicit HDR preflight (hdr_encoder.h): the requested codec has a registered encoder whose real
  // property list offers the required Main10/Main profile. Never creates an encoder or changes output.
  bool hdr_output_preflight(const Config& config, std::string& error) const;
  // Auto dynamic range: reads Windows HDR state of the captured monitor at most every 2 s while mode is
  // auto; hdr_lane_active says this build uses the verified HDR video/encoder lane.
  void refresh_hdr_auto_screen(const Config& config, uint32_t now_ms, bool game_hook = false);
  std::string capture_monitor_device_for(const Config& config) const;
  bool hdr_lane_active(const Config& config) const;
  void sync_hdr_layer_state();
  bool enter_hdr_sdr_layer(const Config& source, const std::string& reason, std::string& error);
  // The window-fallback restore inside one capture: not a new capture for hook memory.
  bool hook_rearming_ = false;
  bool capture_source_created_ = false;
  buffrx::HookFilesResult hook_files_;
  // H10: read once from BUFFRX_TEST_HOOK at initialize, and only when BUFFRX_DATA_ROOT is set.
  buffrx::HookTestMode hook_test_mode_ = buffrx::HookTestMode::none;
  bool hook_evidence_logged_ = false;
  std::string capture_method_ = "display";
  std::string retiring_method_ = "display";
  std::string fallback_reason_;
  std::string hook_block_reason_;
  buffrx::HookBlock hook_block_ = buffrx::HookBlock::none;
  std::string capture_source_id_;
  CaptureRecoveryStatus capture_recovery_status_;
  CaptureRecovery capture_recovery_;
  std::atomic<bool> capture_topology_dirty_{false};
  std::string capture_topology_;
  uint64_t capture_topology_revision_ = 0;
  CaptureRecoveryTicket capture_recovery_ticket_{};
  bool capture_recovery_due_ = false, monitor_wgc_ = false, window_wgc_ = false;
  bool capture_recovery_noticed_ = false, capture_simulated_noticed_ = false;
  int capture_unready_test_ = 0;
  std::atomic<bool> capture_session_locked_{false}, capture_sleeping_{false};
  CaptureRecoveryFacts capture_recovery_facts() const;
  void initialize_capture_recovery();
  void observe_capture_recovery();
  std::string capture_target_key_;
  int capture_display_method_override_ = 0;
  uint32_t capture_created_ms_ = 0;
  uint32_t capture_seen_ms_ = 0;  // when it last had a picture
  uint32_t capture_wait_logged_ms_ = 0;
  // The start of the current attach: the fallback clock. libobs restarts its attach on an in-place update, so the clock does too.
  uint32_t hook_attempt_started_ms_ = 0;
  bool hook_attempt_away_ = false;  // the game was behind another window during this wait: no miss is recorded
  // F2: the standing window under the game source (null when there is none), its visibility clock, the hook standby (its reason is
  // fallback_reason_; hook_block_ stays none, so hook_state reads the standby), and the H10 drop test's latch.
  struct obs_scene_item* backdrop_item_ = nullptr;
  buffrx::BackdropState backdrop_state_;
  bool backdrop_shown_ = false;
  bool hook_standby_ = false;
  std::string window_fallback_game_;  // Retain the fallback across rebuilds and Timeline's temporary display follow.
  uint32_t hook_test_drop_seconds_ = 0;
  uint32_t drop_ready_since_ms_ = 0;
  bool drop_fired_ = false;
  // The title of the game_capture built last, for the in-place rule (can_update_capture_in_place). Not a retry state.
  std::string hook_retry_target_;
  // R2: armed at the first frame of the hook, judged once within kHookCrashWindowMs, then released. The exe stamp is
  // read while the game is still alive (it cannot be read after the crash); the notice is shown once per game per run.
  buffrx::HookWatch hook_watch_;
  bx::ProcessExitWatch hook_process_;
  std::string hook_watch_stamp_;
  std::vector<std::string> hook_crash_told_;
  // The GDI device name the live display source resolved to, and when it was last compared with the settings.
  std::string capture_display_device_;
  // The desk the stitched all-displays capture was built for (multi_monitor_layout.h: layout_signature); empty when the
  // capture is a single display. A different desk now means the scene is built again.
  std::string stitched_signature_;
  bool stitched_skipped_ = false;     // a screen could not be captured and was left out: it is tried again later
  uint32_t stitched_built_ms_ = 0;    // when the stitched scene was last built
  uint32_t display_check_at_ = 0;
  // The DXGI outputs the video device could duplicate when it was built: its own adapter's list, fixed at
  // that moment (display_target.h). Refreshed at every video reset. `known` is false when the enumeration
  // itself failed, which is no evidence that a screen is missing.
  std::vector<std::string> device_outputs_;
  bool device_outputs_known_ = false;
  std::atomic<bool> display_replan_due_{false};
  DisplayDeviceRestartRequest display_restart_request_;
  bx::DisplayRecoveryChain display_recovery_chain_;
  // A display the device could not be rebuilt for is not retried every two seconds: that would reset the
  // video, and stop a recording, over and over. After a few refusals it stops asking until the desk changes.
  std::string display_replan_failed_for_;
  int display_replan_attempts_ = 0;
  uint32_t display_replan_retry_at_ = 0;
  // What failure was already said in a card, so a retry every half minute is not a card every half minute
  // (display_target.h has the rule; the last attempt is said once, when it stops).
  std::string display_replan_told_for_;
  // The desk the refusal count belongs to (display_topology_signature), read again at most this often while a
  // refusal stands: a replug or a rearrange is a new episode, not the rest of the run. Nothing is read while no
  // refusal stands, so a healthy capture never pays for it.
  std::string display_replan_topology_;
  uint32_t display_replan_topology_at_ = 0;
  static constexpr uint32_t kDisplayReplanRetryMs = 30000;
  static constexpr int kDisplayReplanMaxAttempts = 3;
  static constexpr uint32_t kDisplayTopologyCheckMs = 10000;
  // What a build left the device able to see, recorded where the rebuild happened so the follow check does not
  // ask again on its next 2 s pass (display_target.h has the retry rule).
  void note_display_replan_failure(const std::string& wanted);
  // The desk as the retry rule reads it (display_target.h: display_topology_signature).
  std::string display_topology() const;
  // The one card a failed display rebuild is allowed to draw, and the last one when it stops retrying.
  void report_display_replan_failure(const std::string& wanted, const std::string& error);
  // Set only while rebuild_for_display runs apply: that path reports its own failure with the footage it cost,
  // so the generic settings error is not drawn a second time for the same attempt.
  bool display_replan_running_ = false;
  // The missing display already reported as fallen back to the primary, so the 2 s check says it once.
  std::string display_warned_name_;
  static constexpr uint32_t kDisplayCheckMs = 2000;
  bool configure_audio(const Config& config);
  // Lets go of the desktop, microphone and mixer device captures, their filters and meters.
  void release_device_audio();
#ifndef _WIN32
  // PipeWire and PulseAudio (obs_host.cpp): captures bound to "default" follow a new default, and every capture is
  // let go when their shared server connection died. The persistent watcher wakes this on the action worker.
  bool holds_device_audio() const;
  bool refresh_pulse_sources(bool force = false);
  std::string default_output_endpoint_;  // what "default" meant when last looked at
  std::string default_input_endpoint_;
  uint64_t pulse_watch_gen_ = ~uint64_t{0};
  uint64_t pulse_watch_restarts_ = ~uint64_t{0};
  uint32_t pulse_fallback_at_ms_ = 0;
#endif
  struct MixerDeviceChannel;
  // Independent WASAPI input/output channels for mixer entries beyond the first projected input and
  // output (config.h audio_sources), on canvas channels 3..14. `configure_mixer_audio` reconciles them
  // with the plan and the device bindings; the tick retries failed or missing ones and watches input
  // packet delivery for recovery. `release_mixer_audio` releases every one on sleep/shutdown.
  void configure_mixer_audio(const Config& config, const AudioRoutingPlan& plan);
  std::vector<MixerDeviceBinding> mixer_device_bindings_for(const Config& config,
                                                            const AudioRoutingPlan& plan);
  bool mixer_binding_failure() const;
  uint32_t mixer_refresh_delay_ms(bool failing) const;
  void release_mixer_audio();
  void release_mixer_device_channel(MixerDeviceChannel& channel);
  void release_mixer_mic_gate();
  void apply_gate_filter(obs_source* target, obs_source*& gate, const char* name, bool wanted, double open_db,
                         double close_db, double& applied_open, double& applied_close, bool& applied_valid);
  bool any_meter_attached() const;
  struct AppAudioChannel;
  void configure_app_audio(const AudioRoutingPlan& plan);
  void poll_audio_health();
  void update_game_audio_channel();
  bool create_app_channel(AppAudioChannel& channel, const AudioApp& app, uint32_t mixers,
                          uint32_t view_channel);
  void release_app_channel(AppAudioChannel& channel);
  static void on_app_hooked(void* data, struct calldata* call);
  static void on_app_unhooked(void* data, struct calldata* call);
  void release_app_audio();
  void apply_mic_filters(const Config& config);
  void attach_meter(obs_source* source, obs_volmeter** meter, std::atomic<float>* into);
  void detach_meter(obs_volmeter** meter);
  bool update_audio_channel(obs_source*& source, obs_volmeter** meter, std::atomic<float>* level_db,
                            std::string& bound_device, const char* source_id, const char* source_name,
                            const char* device_id, float volume, bool muted, uint32_t mixers, bool wanted,
                            uint32_t view_channel);
  bool configure_encoders(const Config& config, std::string& error);
  // The recording output gets its own encoder instances, copied from the ring's settings: libobs keeps
  // per-packet timing per encoder, and sharing one between two outputs corrupts it.
  bool create_recording_encoders(std::string& error);
  void destroy_recording_encoders();
  // One chunk: encoders + output + file. Called once per recording and again at every boundary.
  bool start_recording_output(std::string& error);
  // Disconnects, stops and releases the recording output and its encoders. Never called from inside a
  // libobs signal: the output's own "stop" runs on the output's thread, and releasing it there hangs.
  void release_recording_output();
  // The same for the open chunk's output alone, leaving a chunk that is already waiting to take over.
  void release_current_output();
  // The recording shares the ring's encoders (one NVENC session, so the buffer keeps running and clips keep
  // working). The old way - its own encoders, the buffer paused - is the fallback if libobs refuses the shared one.
  obs_output* create_chunk_output(const std::string& path, obs_encoder* video, const std::vector<obs_encoder*>& audio,
                                  void (*on_stop)(void*, calldata*), bool timeline, std::string& error);
  bool start_shared_manual_recording(std::string& error);
  bool manual_recording_active() const {
    return manual_active_ ||
           buffrx::manual_recording_flag(recording_ != nullptr, recording_active_, false, timeline_writer_.load());
  }
  // A manual recording cannot take the output slot while a Timeline writer or another recording holds
  // it: the start waits for the tick instead. True when it deferred, and `error` is cleared.
  bool defer_recording_start(std::string& error);
  void stop_primary_recording();
  void process_manual_recording();
  // A finished manual recording remuxed after its stop: its path, the routing it recorded with, and the
  // spare decision over the recording's whole span (audio_layout.h). The worker releases the held path.
  struct RecordingRemux {
    std::string path;
    AudioRoutingPlan plan;
    SpareDecision decision;
    bool blocked = false;  // a removed or muted program was heard while it ran
    bool silence_only = false;  // no remux: silence the backup copy, then write the labels
  };
  void finish_recording_remux(const RecordingRemux& job);
  void release_manual_recording();  // recording_mutex_ held
  // Releasing an output that never took a frame can wait on the encoder for seconds when the encoder is
  // behind, and the caller is the window thread. The release is handed to a thread of its own; the file it
  // leaves behind is deleted once the output has let go of it.
  struct ReapJob {
    obs_output* output = nullptr;
    std::string delete_path;
    // The abandoned output's own encoders (a recording that did not share the ring's): the output holds its own
    // references, so these are let go once it has, never before.
    obs_encoder* video_encoder = nullptr;
    std::vector<obs_encoder*> audio_encoders;
    bool stuck = false;  // still running when it was handed over: its encoder is inside a driver call
  };
  WorkQueue<ReapJob> reaper_{8};
  std::atomic<int> stuck_outputs_{0};       // nothing starts while there is one
  std::atomic<bool> silent_ended_{false};  // end_silent_encoder has told the outputs to end: no packet to wait for
  void release_output(obs_output* output);
  void reap_output(obs_output* output, const std::string& delete_path, obs_encoder* video_encoder = nullptr,
                   std::vector<obs_encoder*> audio_encoders = {});
  // The first frame an output writes is when its file really begins, and a file whose first frame joined an
  // encoder already running begins on the next keyframe instead of at the click.
  void stamp_chunk_start();
  // The nominal file length and the container a chunk is written in: a manual recording is one file in
  // the user's container; a Timeline segment is asked for in 5 s steps and is always fragmented MP4.
  int chunk_seconds_now() const;
  const char* chunk_container() const;
  // The tick's half of a file the muxer split: the path only queued by the signal is taken here, the span
  // that closed goes to the index queue and the open one follows the new file. Never blocks: an index entry
  // still waits for its writer (pending_chunk_publish).
  void poll_timeline_split(uint32_t now);  // Drops what the splitter reported but the tick has not taken (a new session, an abandoned output).
  void clear_split_queue();
  // Writes the track labels and roles beside a Timeline chunk, with the plan that segment was recorded
  // with. A single-track plan writes none (audio_layout.h). Called where a chunk is opened, never on a
  // close, so a chunk that outlives a settings change keeps its own labels.
  void note_chunk_audio_layout(const std::string& file);
  // One closed span into the index queue, with the session's wall clock. Caller holds recording_mutex_.
  void queue_session_chunk(const std::string& file, uint32_t start_ms, uint32_t end_ms);
  // The tick's half of a closed chunk: indexes it, releases the output, then opens the next chunk or
  // closes the session. The "stop" signal only raises chunk_closed_.
  void process_closed_chunk();
  // Both with recording_mutex_ held and the output already released: index the chunk that was being
  // written, and close the open session (prune, then on_session_changed).
  void index_open_chunk(uint32_t now);
  // pending_chunk_publish's body, for the shutdown path, which already holds recording_mutex_.
  void pending_chunk_publish_locked(uint32_t now, bool settle = false);
  static constexpr uint32_t kSpareSettleMs = 1500;
  void close_session(uint32_t now);
  // end_timeline's worker: one step of a manual stop, from the stop itself and from every tick that follows
  // (a segment has to be stopped and its last chunk indexed before the session can close). Never waits.
  void finish_timeline_close(uint32_t now);
  // Deletes the oldest sessions down to recordings_budget_gb (no-op when unlimited), sparing `open_id`.
  // The sweep walks the sessions directory and deletes from it, so it is queued to prune_worker_ instead
  // of running under the engine lock every command and the window thread share.
  void prune_sessions(const std::string& open_id);
  struct PruneJob {
    int64_t budget_bytes = 0;
    std::string open_id;
    int timeline_minutes = 0;
    int64_t now_wall_ms = 0;
    std::vector<DroppedChunk> delete_chunks;  // chunks the open Timeline session dropped from its own list: their files go here
  };
  // The Timeline session being written. Read by the retention worker when it runs (not when it was queued): the sweep leaves
  // that session to its writer, which trims its own list on the tick.
  std::mutex open_timeline_mutex_;
  std::string open_timeline_id_;
  void note_open_timeline(const std::string& id);
  // Dropped chunks Windows still held at the last sweep: tried again at the next.
  std::mutex held_mutex_;
  std::vector<DroppedChunk> held_chunks_;
  WorkQueue<PruneJob> prune_worker_{2};
  void run_prune(const PruneJob& job);
  bool create_outputs(std::string& error);
  void destroy_outputs(bool exiting = false);
  void process_save_queue();
  // The tick's half of a finished save: asks the output what its "saved" signal came to - the ring's
  // `save_result` verdict, or the file `get_last_replay` reports for an output without one - and hands
  // a produced clip to the post-save worker, which trims it to the requested length, verifies it and
  // reports it. A save the output says failed is kept on disk but never filed or announced.
  void process_saved_replay();
  struct SaveRequest;
  void finish_save(const std::string& path, const SaveRequest& request, int peak_kbps,
                   const AudioRoutingPlan& audio_plan);
  // Forces a replay stop that is still unwinding, never waits for it. True once it is down.
  // A start issued while the old stop is still unwinding would otherwise find the output "active" and
  // start nothing.
  bool force_replay_stopped();
  void watchdog();
  // One tick of the pending record request: waits, times out, or asks for a start.
  void poll_recording();

  // --- Salvage on a fault (recovery_policy.h) ---
  // Nothing is written while the capture works. When a fault is detected, the ring is saved once through the
  // ordinary clip path, before the restart that would empty it: the footage is a normal clip in the library, so it
  // needs no recovery surface, no session of its own and no second encoder. A fault nobody saw coming leaves
  // nothing, which is the price of writing nothing in normal use.
  // `wait_for_file`: the caller is about to restart the ring, so the file is waited for (5 s at most).
  // `at_once`: the ring starts the save at once instead of on its next packet, and nothing here waits - for a
  // capture that froze under a game hook, where the buffer is stopped and the ring writes itself out behind it.
  // Nothing is announced here: the save is only asked for, and its card is drawn when it has really ended - a
  // clip verified and filed (finish_save), or the bytes kept in the clips folder when filing was refused.
  void salvage_buffer(const char* reason, bool wait_for_file = false, bool at_once = false);
  // Every encoder that fits the config's codec and vendor, best first (NVENC, AMF, QSV, then software).
  std::vector<std::string> registered_encoders() const;
  std::vector<std::string> choose_encoder_ids(const Config& config) const;
  // What the registered encoders say about this machine (older NVENC, AMD extras): read from libobs, never from a card's name.
  EncoderTraits encoder_traits() const;
  bool build_video_encoder(const std::string& encoder_id, const Config& config, std::string& error);
  // The config with the codec the engine is really encoding: H.264 when this machine could not start the one asked for.
  Config effective_config() const;
  // The same layer over any config, without the pipeline's own state: what `user` would run as.
  Config effective_for(const Config& user, bool ignore_codec_override = false, bool ignore_hdr_layer = false) const;
  // `user` with the codec and encoder the engine would really run (the codec fallback and the ladder's rung). The stitched
  // all-displays picture is capped by the encoder that has to take it, so its size is read through this.
  Config sized_for_target(const Config& user) const;
  // What the pipeline was last built with. A setting only rebuilds when it changes this, so a switch that leaves
  // the effective settings alone (Auto to On while the listed game already runs) does not reset the video.
  Config built_config_;
  bool built_config_valid_ = false;
  std::string codec_override_;
  std::string pending_notice_title_, pending_notice_detail_;
  buffrx::StartNotice start_notice_;
  bool start_notice_due(const Config& asked, const std::string& used);  // encoder_ladder.h: StartNotice
  // Some source is delivering frames: the current one, or the one it is replacing.
  bool capture_source_ready() const;
  bool recording_capture_ready() const;
  // The current capture source alone has a frame (what the hook fallback and the retiring swap ask).
  bool capture_item_ready() const;
  // The source whose frames the ring is getting right now: the current one once it has a frame, else the one
  // it is replacing. Sizes and screenshots read this one.
  obs_source* delivering_source() const;
  // Stretch or fit the capture item to the canvas (capture_fills_canvas), whenever the decision
  // changes: a game's size is only known once it hooks, and it can change mid-session.
  void update_capture_fit();
  bool capture_stretched_ = false;
  bool capture_fit_applied_ = false;
  // The scale filter the scene item was last given (obs_scale_type). When the canvas already has the output's
  // shape, the item's own bounds scaling is the only scale left, so the Advanced filter has to reach it too.
  int capture_scale_filter_ = -1;
  int capture_item_filter_ = -1;  // what the game source's item got: the above, or "disable" (config.h)
  // The capture source lives in the scene; this is the only accessor for it.
  obs_source* capture_source() const;

  // Static trampolines so libobs can call back into this instance.
  static void on_replay_saved(void* data, calldata* call);
  static void on_replay_stopped(void* data, calldata* call);
  static void on_recording_stopped(void* data, calldata* call);
  static void on_manual_recording_stopped(void* data, calldata* call);
  static void on_recording_file_changed(void* data, calldata* call);

  bool initialized_ = false;
  bool init_test_injection_ = false;
  bool owns_obs_ = false;
  bool obs_data_path_added_ = false;
  bool memory_full_ = false;
  std::atomic<int> last_clip_seconds_{0};
  std::string capacity_path_;
  MemoryWatch memory_watch_;
  bool spill_wanted_ = false;    // the ring was given a disk part to make; false when the footage fits in RAM or the kill switch is set
  bool spill_noticed_ = false;   // the person was told once that it could not be made
  // Timeline dedupe (obs_host_dedupe.cpp): chunk files stand in for the ring's spill. Off unless BUFFRX_DEDUPE=1 while it is being proved.
  struct DedupeState;
  std::shared_ptr<DedupeState> dedupe_;
  // States dropped at a buffer start, kept alive so their workers can be joined at shutdown: one may still be in
  // media_chunk_probe, which waits on the media lock for up to 8 s.
  std::vector<std::shared_ptr<DedupeState>> retiring_dedupe_;
  bool dedupe_wanted() const;
  void dedupe_ring_started();
  void dedupe_note_chunk(const std::string& session_id, const SessionChunk& chunk);
  void dedupe_tick(uint32_t now);
  // Joins the dedupe workers and lets the state go. Shutdown only: a buffer start retires its state without waiting.
  void dedupe_shutdown();
  std::string spill_problem_;    // why no place was found for the file (create_outputs); empty when one was
  bool audio_ready_ = false;  // obs_reset_audio ran: it runs once, never under live audio sources
  std::string runtime_root_;
  std::string data_root_;
  Config config_;

  obs_source* capture_ = nullptr;
  struct obs_scene_item* capture_item_ = nullptr;
  bool capture_create_fail_injected_ = false;
  obs_source* desktop_ = nullptr;
  obs_source* mic_ = nullptr;
  // One per application slot, in plan order; the channel is kAppAudioViewChannelBase + index. Held by
  // pointer so win-wasapi's hooked/unhooked callbacks keep a stable address when a slot is replaced.
  struct AppAudioChannel {
    std::string key;     // the executable (lowercase) or "game"
    std::string window;  // win-capture id the source is bound to
    std::string exe;
    bool game = false;
    bool covered = false;  // the game already has a named slot: this lane makes no source
    bool failed = false;  // obs_source_create returned null: no source exists at all
    obs_source* source = nullptr;
    bool said_missing = false;
    // Written by win-wasapi's capture thread and read by the tick and the status. The strings are behind
    // their own lock so a signal can never race a status snapshot into a dangling pointer.
    std::atomic<bool> connected{false};
    mutable std::mutex health_mutex;
    std::string hooked_exe;
    std::string hooked_title;
    obs_volmeter* meter = nullptr;
    std::atomic<float> pending_db{kAudioMeterSilenceDb};
    std::atomic<float> level_db{kAudioMeterSilenceDb};
  };
  std::vector<std::unique_ptr<AppAudioChannel>> app_channels_;
  // Extra mixer input/output sources beyond the first projected input and output. Each keeps its own
  // source, device binding, input packet clock/recovery, gate filter and optional meter.
  struct MixerDeviceChannel {
    size_t source_index = 0;
    std::string key;
    std::string id;
    bool input = false;
    int view_channel = 0;
    std::string requested_device;
    std::string bound_device;
    obs_source* source = nullptr;
    bool failed = false;
    bool said_failed = false;
    std::string error;
    bool missing = false;
    std::string warning;
    obs_source* gate = nullptr;
    double gate_open_applied = 0.0;
    double gate_close_applied = 0.0;
    bool gate_applied_valid = false;
    obs_volmeter* meter = nullptr;
    std::atomic<float> pending_db{kAudioMeterSilenceDb};
    std::atomic<float> level_db{kAudioMeterSilenceDb};
    std::atomic<uint32_t> packets{0};
    uint32_t seen_packets = 0;
    StallClock clock;
    bool retry = false;
    uint32_t retry_started_ms = 0;
    bool reopen = false;
  };
  std::vector<std::unique_ptr<MixerDeviceChannel>> mixer_devices_;
  std::vector<MixerDeviceBinding> mixer_device_bindings_;
  uint32_t mixer_check_at_ms_ = 0;
  bool mixer_refresh_pending_ = false;
  uint32_t mixer_refresh_failures_ = 0;
  bool mixer_desktop_failed_ = false;
  bool mixer_mic_failed_ = false;
  // The first input device's source is microphone (mic_), so its threshold_db gate is kept here beside
  // the legacy noise-gate filter rather than on an independent MixerDeviceChannel.
  obs_source* mixer_mic_gate_ = nullptr;
  double mixer_mic_gate_open_applied_ = 0.0;
  double mixer_mic_gate_close_applied_ = 0.0;
  bool mixer_mic_gate_applied_valid_ = false;
  static constexpr uint32_t kMixerDeviceRetryMs = 5000;
  static constexpr uint32_t kMixerDeviceRetryMaxMs = 30000;
  // Automatic mode's four buses. Tracks 3..5 hold one program each; track 6 is the remaining programs
  // together. A bus can mix several process trees of one program (two browser profiles) or of many
  // programs, so each tree is its own process capture inside one persistent private scene: one output
  // channel, one encoder, and no tree captured twice (audio_auto.h).
  struct AutoAudioChannel {
    int track = 0;
    std::string key;   // the isolated program's lower-case executable, or "other"
    std::string exe;
    uint32_t pid = 0;  // the first process tree the current source captures
    obs_source* source = nullptr;   // the bus's scene source
    obs_scene* scene = nullptr;     // the persistent bus mixer
    std::map<uint32_t, obs_source*> roots;       // root pid -> its process capture
    std::map<uint32_t, uint64_t> root_created;   // root pid -> the creation time it was made for
    std::map<uint32_t, struct obs_scene_item*> root_items;
    // How often a root's failed capture was made again since it last worked, and when (audio_auto.h).
    struct RootRetry {
      int tries = 0;
      uint64_t last_ms = 0;
    };
    std::map<uint32_t, RootRetry> root_retry;
    bool failed = false;
    std::string error;
    obs_volmeter* meter = nullptr;
    std::atomic<float> pending_db{kAudioMeterSilenceDb};
    std::atomic<float> level_db{kAudioMeterSilenceDb};
  };
  struct AutoBusRoot {
    AutoAudioRoot root;
    double volume = 1.0;
    bool muted = false;
  };
  std::vector<std::unique_ptr<AutoAudioChannel>> auto_channels_;  // tracks 3..6, index track-3
  AutoAudioPlan auto_plan_;
  AutoLaneMemory auto_lane_memory_;
  AutoJournal auto_journal_;
  std::vector<AutoAudioSession> auto_sessions_;
  std::vector<std::string> auto_device_endpoints_;
  std::string auto_game_exe_;   // the game whose picture is being captured, for a freed lane
  uint64_t auto_journal_at_ = 0;
  obs_source* spare_ = nullptr;
  int spare_tries_ = 0;
  uint64_t spare_last_try_ms_ = 0;
  uint64_t spare_last_ready_ms_ = 0;
  LeakJournal leak_journal_;
  SpareMute spare_mute_;
  uint64_t spare_muted_at_ms_ = 0;    // the last pass that left the copy muted; 0: it was left open
  StaleHeard stale_heard_;
  uint32_t spare_left_out_ = 0;       // the root the backup copy leaves out instead of BuffrX; 0: BuffrX
  uint64_t chime_journaled_ms_ = 0;   // the end of the last engine sound already kept out of the copy
  // The process table is walked only when the sessions that grouping reads have changed (audio_auto.h
  // auto_snapshot_due): a program arriving, leaving or relaunching, or a just-started one not in the
  // table yet. Grace expiry and a fader are answered from the snapshot already held.
  std::vector<AutoProcessNode> auto_processes_;
  std::vector<std::string> auto_snapshot_for_;
  bool auto_snapshot_valid_ = false;
  uint64_t auto_snapshot_at_ = 0;
  void configure_auto_audio(const std::vector<AutoAudioSession>& sessions, uint64_t now_ms);
  void reconcile_auto_channels(const AutoAudioPlan& plan);
  void sync_auto_bus(AutoAudioChannel& channel, const std::string& key, const std::string& exe,
                     const std::string& name, const std::vector<AutoBusRoot>& roots, double bus_volume,
                     bool bus_muted, uint32_t mixers);
  void sync_spare_audio();
  void release_spare_audio();
  void release_auto_channel(AutoAudioChannel& channel);
  void release_auto_audio();
  AudibleFacts audible_facts(const AutoAudioSession& session,
                             const std::map<uint32_t, AutoProcessNode>& nodes) const;

  static constexpr uint32_t kAudioAppCheckMs = 5000;   // a source that could not be made is retried this slowly
  static constexpr uint32_t kAudioHealthPollMs = 2000;  // get_hooked is read this often for the page's state
  uint32_t audio_app_check_at_ = 0;
  uint32_t audio_health_poll_at_ = 0;
  // The game the protocol says is being captured, for the Current game slot. Not part of the config: a
  // game change is a live update, not a settings change.
  GameAudioTarget game_target_;
  // The routing the running encoders were built with: encoder titles and the sidecar beside a saved file
  // describe recording time, never the config as it is when the file finishes.
  AudioRoutingPlan audio_plan_;
  // The routing a manual recording started with: its sidecar is written when the file closes, after the
  // encoders may have been rebuilt for a different config.
  AudioRoutingPlan manual_audio_plan_;
  obs_source* mic_noise_suppress_ = nullptr;
  obs_source* mic_noise_gate_ = nullptr;
  obs_source* mic_limiter_ = nullptr;
  double mic_gate_open_applied_ = 0.0;
  double mic_gate_close_applied_ = 0.0;
  bool mic_gate_applied_valid_ = false;
  obs_scene* scene_ = nullptr;
  // Canvas size chosen before the first obs_reset_video; the scene fits the source to it.
  int canvas_width_ = 0;
  int canvas_height_ = 0;
  // Actual video/encoder facts for H3 HDR reporting. These are read back from libobs after success,
  // never inferred from the requested mode. `hdr_native_active_` needs both halves verified.
  bool hdr_video_verified_ = false;
  bool hdr_encoder_verified_ = false;
  bool hdr_native_active_ = false;
  bool hdr_pending_ = false;
  // Startup-only SDR layer when explicit HDR cannot start: config.dynamic_range stays "hdr";
  // every internal rebuild uses SDR while this is true, until a later explicit apply clears it.
  bool hdr_startup_sdr_layer_ = false;
  std::string hdr_startup_sdr_reason_;
  bool hdr_layer_internal_apply_ = false;
  std::string hdr_policy_state_ = "allowed";
  std::string hdr_policy_reason_;
  // Auto's reading of the captured monitor's HDR state and when it last changed. Read only while mode is
  // auto (tick and build), never on the window thread's other work.
  bx::HdrAutoScreen hdr_auto_screen_ = bx::HdrAutoScreen::unknown;
  // Last RGB10A2 interpretation committed to the live hook, independent of the output encoder.
  bx::HdrAutoScreen hook_screen_ = bx::HdrAutoScreen::unknown;
  uint64_t hdr_auto_screen_since_ms_ = 0;
  uint64_t hdr_auto_screen_read_ms_ = 0;
  bool hdr_auto_screen_read_ = false;
  std::string hdr_auto_device_;
  // Auto HDR could not start on this screen/config: it stays SDR with this reason until the reading or
  // settings change, so the tick does not ask to switch again.
  bool hdr_auto_failed_ = false;
  std::string hdr_auto_failure_reason_;
  std::atomic<bool> hdr_auto_replan_due_{false};
  // Cached display-HDR capability, refreshed at most every 10 s from status queries only.
  mutable bool hdr_display_supported_ = true;
  mutable uint32_t hdr_display_checked_ms_ = 0;
  std::string encoder_profile_;
  bool actual_video_info_valid_ = false;
  int actual_video_format_ = -1;
  int actual_colorspace_ = -1;
  int actual_range_ = -1;
  int actual_canvas_width_ = 0;
  int actual_canvas_height_ = 0;
  int actual_output_width_ = 0;
  int actual_output_height_ = 0;
  int actual_fps_num_ = 0;
  int actual_fps_den_ = 0;

  obs_encoder* video_encoder_ = nullptr;
  // The encoder libobs actually created, not the configured preference: "auto" is not an encoder.
  std::string encoder_id_;
  std::vector<obs_encoder*> audio_encoders_;  // one per track
  obs_output* replay_ = nullptr;
  obs_output* recording_ = nullptr;
  // A manual recording uses a separate output fed by the same encoders as the ring and Timeline.
  obs_output* manual_recording_ = nullptr;
  std::atomic<bool> manual_active_{false};
  std::atomic<bool> manual_closed_{false};
  std::atomic<uint32_t> manual_stop_requested_ms_{0};
  std::atomic<long long> manual_stop_code_{0};
  std::string manual_file_;
  uint32_t manual_opened_ms_ = 0;
  uint32_t manual_started_ms_ = 0;
  bool manual_start_unconfirmed_ = false;
  buffrx::ResumeBudget manual_resume_budget_;
  // The recording's own encoders: created when a recording starts, released when it stops.
  obs_encoder* recording_video_encoder_ = nullptr;
  std::vector<obs_encoder*> recording_audio_encoders_;
  // True while the open recording runs on the ring's own encoders (no copies above), and whether sharing is
  // still allowed: one refusal from libobs turns it off for the rest of the process.
  bool recording_shared_ = false;
  bool shared_encoders_ok_ = true;
  // A Timeline session is open (start_timeline .. close_session). Read by the output's own settings, by the
  // length of a segment and by start_recording, so it is an atomic: the tick, the action worker and the
  // pipe threads all look at it.
  std::atomic<bool> timeline_writer_{false};
  // What the last tick decided (status.get reads it) and what a pause has to remember. The rest is the tick's,
  // under the engine lock: whether the open session is paused rather than stopped, when it was paused, the last
  // tick a segment was written (the gap marker) and the game the session belongs to (a change closes it).
  std::atomic<TimelineState> timeline_state_{TimelineState::Off};
  bool timeline_paused_ = false;
  // Why the writer paused, kept only to label the hole it leaves when it resumes.
  TimelineState timeline_pause_state_ = TimelineState::Off;
  uint32_t timeline_paused_at_ms_ = 0;
  uint32_t timeline_last_write_ms_ = 0;
  bool timeline_wake_gap_pending_ = false;
  std::string timeline_game_exe_;
  std::string timeline_last_error_;  // the last refusal, so a start retried every tick is logged once
  // The stream layout a Timeline segment is written in (encoder, picture, audio tracks) and the epoch it belongs
  // to: a segment opened in another layout starts a new epoch, so the strip draws the line and a save never plans across it.
  // An effort-only swap keeps the layout (NVENC's header is byte for byte the same), so a save still joins across it.
  std::string timeline_layout_;
  uint32_t timeline_epoch_ = 0;
  // A manual stop asked for the session to end: the tick closes it as soon as its own segment has let go, and
  // never keeps it for a pause or opens a new one meanwhile. Cleared by close_session.
  bool timeline_closing_ = false;
  // The stop this close asked of Timeline's own segment, whose output is still flushing: timeline_writer_ is
  // already false by then, and any other output in the slot belongs to a manual recording that the close does
  // not wait for. Cleared by close_session.
  bool timeline_segment_stopping_ = false;
  // The spans of the segment being written, one per file the muxer split itself (timeline_chunks.h). The
  // signal below only queues a path; the tick takes it, so every session-time decision stays on the tick.
  TimelineFileIndex timeline_chunks_;
  struct SplitChange {
    std::string file;   // the file the splitter just opened, in Windows form
    uint32_t at_ms = 0;  // the tick the signal fired on: where one span ends and the next begins
  };
  std::mutex split_mutex_;
  std::vector<SplitChange> split_changes_;
  bool resume_timeline(std::string& error);
  static constexpr uint32_t kTimelineGapMs = 2000;  // a pause longer than this leaves a gap marker
  // The length the splitter is asked for. It cuts on a keyframe, so with 4 s keyframes the files land near 8 s.
  static constexpr int kTimelineSplitSeconds = 5;
  // The open chunk started on an encoder that was already running, so its first frame is a keyframe away
  // (up to keyframe_seconds): its start time in the index is taken when that frame arrives, not at the
  // call, or a range cut from it would be that much early.
  bool chunk_start_unconfirmed_ = false;
  // Frames the recording output wrote before it was released, and the chunk that output was writing. Zero
  // means it wrote none, and the file it left is a container header with no footage in it: that chunk is
  // dropped instead of indexed. The path is what pairs the count with its file - the tick may index a
  // different chunk than the one that was just released. UINT64_MAX is "not known", which keeps the file.
  uint64_t closed_chunk_frames_ = UINT64_MAX;
  std::string closed_chunk_path_;

  // The session the recording output writes into, and the chunk it is writing right now. The index is
  // rewritten by the tick each time a chunk closes. recording_mutex_ guards the output, its encoders and
  // the session: commands arrive on pipe threads while the tick rotates. libobs's signal threads never
  // take it; they only touch the atomics below.
  mutable std::mutex recording_mutex_;
  SessionEntry session_;
  std::string current_chunk_;
  uint32_t current_chunk_start_ms_ = 0;
  // Chunks that are closed but whose files are not final yet, with the session each belongs to, when
  // it was queued (for the deadline) and whether its timeout or publish failure was logged. The tick
  // publishes a chunk after its session may already have closed, so the record names the session
  // rather than trusting session_. recording_mutex_ guards them.
  struct PendingChunk {
    std::string session_id;
    SessionChunk chunk;
    uint32_t since_ms = 0;
    bool timeout_logged = false;
    bool failure_logged = false;
  };
  std::vector<PendingChunk> pending_chunks_;
  static constexpr uint32_t kPendingPublishTimeoutMs = 5000;
  // How long shutdown waits for the last chunk's file before indexing without it (see destroy_outputs).
  static constexpr uint32_t kShutdownFinalWaitMs = 1000;

  // When the ring was last dumped on a fault, so one fault episode cannot fill the library (kSalvageCooldownMs).
  uint32_t last_salvage_ms_ = 0;

  bool buffer_active_ = false;
  // A stop was issued and the output has not reported itself down yet, and when it was issued: the
  // watchdog forces a stop libobs has not finished after kBufferStopGraceMs.
  bool buffer_stopping_ = false;
  // A stall restart whose stop has not landed (the frozen ring lets go on its next packet): said once, and the
  // start that follows it is reported as the restart it is.
  bool stall_reported_ = false;
  uint32_t buffer_stop_issued_ms_ = 0;
  static constexpr uint32_t kBufferStopGraceMs = 5000;
  // A stall restart throws the ring away, so they are spaced at least this far apart.
  static constexpr uint32_t kStallRestartCooldownMs = 10000;
  // What the user (or the engine's own startup) asked for, as opposed to what is running: the watchdog
  // retries the start while this is true, and a user-requested stop clears it.
  std::atomic<bool> buffer_intent_{false};
  std::atomic<bool> recording_active_{false};
  // A manual recording paused the replay buffer so it could use the encoder; restore it when the
  // recording ends. Atomic because the tick and the action worker both touch it.
  std::atomic<bool> restore_buffer_after_recording_{false};
  // A record request that found no frame yet: kept alive so the idle release does not tear the source
  // down again, and retried by the tick until a frame arrives or the wait times out.
  std::atomic<bool> recording_pending_{false};
  std::atomic<uint32_t> recording_request_ms_{0};
  std::atomic<bool> recording_start_due_{false};
  uint32_t recording_started_ms_ = 0;  // for the elapsed time the interface shows
  // Raised by the recording output's "stop" signal, consumed by the tick.
  std::atomic<bool> chunk_closed_{false};
  // When a stop or a rotation was asked for; a stop libobs has not answered after kStopGraceMs is
  // finished by the tick anyway.
  std::atomic<uint32_t> stop_requested_ms_{0};
  // What libobs said when a recording output stopped (0 = success), and how many unexpected stops the
  // recording has already been resumed after (recording_watch.h).
  std::atomic<long long> recording_stop_code_{0};
  buffrx::ResumeBudget recording_resume_budget_;
  // (recording_watch.h: recording_stop_grace_ms - a stop the person asked for waits far less than a boundary.)
  // Recording outputs whose stop libobs never finished, left alive rather than waited on.
  uint64_t abandoned_outputs_ = 0;

  // The encoder as it was created: the bitrate and the peak (0 for a rate control with no peak, i.e.
  // CQP/CRF). The ring's disk tier sizes itself from the peak.
  int created_kbps_ = 0;
  int created_max_kbps_ = 0;
  int reserve_peak_kbps_ = 0;  // the peak at no divisor: what the ring's disk file is sized from
  // One pipeline rebuild at a time (see command_policy.h). Taken for the whole of apply().
  RebuildGate rebuild_gate_;
  bool replay_faulted_ = false;
  // Whether the encoder keeps up, sampled by the tick, and when the person was last told it does not.
  buffrx::EncoderWatch encoder_watch_;
  std::atomic<int> display_hz_{0};
  uint32_t display_hz_at_ = 0;
  bool governor_disabled_ = false;
  bool speed_check_mode_ = false;
  int governor_step_ = 0;
  // The controller's state: the level table of the encoder that runs, where it is, and the one move waiting for the action worker.
  buffrx::ControllerState controller_;
  std::vector<buffrx::EncoderLevel> controller_levels_;
  int controller_fps_ = 60;
  std::string controller_key_;
  int controller_remembered_ = 0;
  int controller_pending_move_ = -1;
  uint32_t controller_pending_since_ = 0;
  std::string controller_pending_reason_;
  std::atomic<bool> controller_move_due_{false};
  bool controller_was_active_ = false;
  double controller_ratio_ = 1.0;
  std::set<std::string> divisor_refused_;     // encoders that would not take a frame-rate divisor: no frame-rate levels for them
  void controller_prepare();
  void controller_build_levels();
  void controller_tick(uint32_t now_ms);
  void controller_grace(uint32_t now_ms, uint32_t ms = 0);
  std::string controller_memory_key() const;
  // A dead encoder is not a slow one (encoder_watch.h): it earns a line, never a governor step. The tick samples the last
  // fault (device lost, stall restart, game stall stop, an output stopped on an encode error) so the governor holds off.
  bool encoder_frozen_told_ = false;
  std::atomic<uint32_t> fault_tick_{0};
  std::atomic<bool> encoder_death_pending_{false};
  buffrx::DeviceResetRecovery device_reset_recovery_;
  bool capture_device_invalid_ = false;
  bool save_waits_for_picture() const;
  void begin_save_now();
  void finish_saves_without_device();
  std::atomic<bool> device_probe_pending_{false};
  std::atomic<bool> device_probe_queued_{false};
  bool lost_in_launch_pause_ = false;
  long capture_device_removed_reason();  // gpu_device_removed_reason
  void note_output_stop_code(long long code);
  uint32_t last_fault_ms() const;
  // Video that will not start is retried with a backoff (driver_fault.h), and the person is told once each way.
  buffrx::VideoInitBackoff video_backoff_;
  bool video_trouble_told_ = false;
  // The encoder ladder: a rung per GPU, driver and configured encoder, a layer over the config.
  buffrx::EncoderDeaths encoder_deaths_;
  int ladder_rung_ = 0;
  std::string ladder_key_;
  std::string ladder_vendor_;
  std::string ladder_path_;
  std::atomic<bool> ladder_due_{false};
  std::atomic<bool> ladder_pending_{false};  // a second death was seen; the step waits for the driver and for a recording
  std::string gpu_identity_;  // GPU name and driver version of the card libobs draws on
  int video_adapter_index_ = -1;         // actual device's index at the last video reset, or unknown
  uint32_t video_adapter_luid_low_ = 0;
  int32_t video_adapter_luid_high_ = 0;
  bool video_adapter_luid_known_ = false;
  std::string video_adapter_reason_;     // why that one, in words, for the compatibility report
  std::string ladder_key_now() const { return buffrx::ladder_key(gpu_identity_, "", config_.codec, config_.encoder); }
  int ladder_rung_now() const { return !ladder_key_.empty() && ladder_key_ == ladder_key_now() ? ladder_rung_ : 0; }
  // Games whose hook delivered nothing (hook_memory.h).
  std::vector<buffrx::HookEntry> hook_memory_;
  std::string hook_memory_path_;
  bool force_encoder_rebuild_ = false;  // a governor step rebuilds the encoder with nothing else changed
  // An encoder swap is running: the ring is stopped for a moment with its footage kept. New saves wait, and the stop is not a fault.
  std::atomic<bool> encoder_swapping_{false};
  // Only while a swap that failed twice writes the ring out before the rebuild: the ring holds footage though its output is down.
  bool ring_kept_for_salvage_ = false;
  bool no_picture_logged_ = false;  // the running buffer has a source that delivers nothing (watchdog)
  uint32_t ring_fault_since_ = 0;    // when a dead encoder's footage was found kept (poll_ring_fault)
  bool restart_after_fault_ = false;  // the next start by the watchdog is a restart the person is told about
  bool ring_call(const char* name, const char* flag = nullptr, bool* value = nullptr) const;
  void stop_replay(bool force);
  void poll_ring_fault(uint32_t now);
  // Encoder failover (encoder_failover.h, plan 011 A3).
  buffrx::StartFailures start_failures_;
  std::vector<buffrx::RefusedEncoder> refused_encoders_;  // would not start, this session, at this size, rate and range
  bool refuse_step_ = false;            // the pending step is for an encoder that will not start, not for one that died
  bool every_encoder_failed_ = false;   // the CPU encoder failed too: retried once a minute, said once
  bool every_encoder_told_ = false;
  bool reask_encoders_ = false;         // "try again" was pressed under a recording or a save: the next step asks every encoder again
  std::string encoder_crash_reason_;    // this card's encoder closed BuffrX twice as it started
  std::atomic<bool> encoder_spent_{false};  // it died in use: libobs cannot start that object again (renew_video_encoder)
  std::atomic<uint64_t> encoder_start_number_{0};
  bool death_waiting_ = false;          // a death seen while the driver was coming back, counted once it has
  std::string death_id_;
  uint64_t death_start_ = 0;
  uint32_t record_retry_ms_ = 0;
  uint64_t run_frames_ = 0;             // the watchdog's view of the current run
  buffrx::SilenceWatch silence_watch_, recording_silence_watch_;
  bool end_silent_encoder(obs_encoder* encoder, buffrx::SilenceWatch& watch, bool rendering, uint32_t now);
  uint64_t run_rendered_ = 0;
  uint32_t run_render_ms_ = 0;
  bool encoder_stuck_told_ = false;
  // Pictures wider than hardware H.264 takes (plan 011 A4): another codec, or a scale to 4096, as a layer.
  std::string render_vendor() const;
  mutable GpuLuid render_vendor_for_{};
  mutable std::string render_vendor_;
  std::vector<std::string> hardware_ids(const Config& config, const std::string& codec) const;
  buffrx::WidePlan wide_plan(const Config& config) const;
  Config with_wide_plan(Config config) const;
  bool h264_too_wide() const;  // Settings shows H.264 locked: hardware records, and the picture asked for is wider than it takes
  std::string wide_told_;     // what the last notice about it said, so it is said once
  bool wide_notice_ = false;  // the waiting notice is about the width: it explains more than "the encoder changed"
  buffrx::RefusedEncoder refusal_key(const std::string& id, const Config& config) const;
  bool renew_video_encoder(std::string& error);
  void count_encoder_start();
  void watch_encoder_start(uint32_t now);
  void read_ladder(const std::string& gpu);
  void read_encoder_crashes();
  void note_processor_recording();
  uint32_t encoder_started_ms_ = 0;     // a hardware encoder started a moment ago (watch_encoder_start)
  bool processor_checked_ = false;      // this run has looked whether to say that the processor records
  void note_encoder_start_failed();
  bool encoder_step_waiting() const { return (ladder_pending_ || ladder_due_) && !manual_recording_active(); }
 public:
  // The person asks again (a stop and a start), or the PC woke: every encoder gets another chance.
  void retry_refused_encoders(bool rebuild = false);
 private:
  // The next swap's request: effort step in the low 8 bits, frame-rate divisor above them; -1 when none.
  std::atomic<int> encoder_swap_due_{-1};
  // The frame-rate lever (plan 008): the encoder keeps every n-th picture (obs_encoder_set_frame_rate_divisor). 1 is the canvas's own rate.
  int frame_divisor_ = 1;
  int swap_test_fail_ = 0;  // BUFFRX_TEST_SWAP_FAIL: 1 refuses the new encoder's start, 2 refuses the old one's too
  uint32_t encoder_behind_told_ms_ = 0;
  void watch_encoder(uint32_t now_ms);
  // What the ring holds, asked of the ring itself (the `ring_info` proc of the buffrx_ring output); `ok` is false when no ring runs.
  struct RingInfo {
    bool ok = false;
    int64_t bytes = 0, packets = 0, span_ms = 0, total_bytes = 0;
    // The disk part (ring_spill.h): what RAM holds, what the file holds, what was written, 0 off / 1 on / 2 unavailable, a disk that could not
    // take what was due, times the disk part was given up at the ceiling, and packets the last save left out (an unreadable disk part).
    int64_t ram_bytes = 0, disk_bytes = 0, spilled_bytes = 0, state = 0, stalled = 0, backstop = 0, skipped = 0;
    int64_t chunk_bytes = 0, deduped_bytes = 0, chunks_linked = 0, chunks_waiting = 0, epoch = 0, swaps = 0;
    bool save_waiting = false;  // a save was asked for and its first packet has not come
  };
  RingInfo ring_info() const;
  uint32_t last_restart_tick_ = 0;
  uint64_t restarts_ = 0;

  // Save queue: bounded, reserved filenames, drained on the tick.
  struct SaveRequest {
    int seconds = 0;
    bool whole_buffer = false;  // the request is the whole ring: the file is never cut (save_trim_slack)
    uint32_t queued_at = 0;
    bool now = false;  // start at once, without waiting for the ring's next packet (a capture that froze sends none)
    // Decided when the save is asked for, not when OBS finishes: the game being played at the press.
    std::string folder;  // "Counter-Strike 2", "Display Capture", ...
    std::string stem;    // "Replay 2026-10-19 00-19-04"
    // Asked for by salvage_buffer after a fault, not by the person. The fault travels with the request so the
    // card is drawn where the save really ended (saved_replay.h, salvage_notice), never when it was only queued.
    bool salvage = false;
    std::string salvage_reason;       // "the capture froze", for the log and the record
    int salvage_ring_seconds = 0;     // what the ring held when the fault was seen
    SpareDecision spare;              // the spare decision for the span this save covers
    uint32_t late_ms = 0;             // these three are what the ring was asked with, for begin_save_now
    std::string spare_spans, audio_map;
  };
  // The library folder the current capture files into (see library.h for the layout).
  std::string capture_folder() const;
  // The game on screen (or seen within the buffer's span) while the picture is a display capture: it names the folder of what is
  // saved, so every game does not land in one "Desktop" folder. Set by the tick under the engine lock; empty means Desktop.
  std::string folder_subject_;
  bool follow_display_ = buffrx::kLaunchQuietBuild;  // the follow layer (set_capture_follow); always on in the tester build of launch_quiet.h
  std::vector<SaveRequest> save_queue_;
  uint32_t last_save_tick_ = 0;
  // The save OBS is writing now. One at a time, so the file OBS reports belongs to this request.
  bool save_in_flight_ = false;
  SaveRequest in_flight_;
  uint32_t in_flight_since_ = 0;
  // The timeout is a report, not a give-up: the request stays in flight (so a slow save still reports
  // its own file to its own length) and this keeps the tick from saying so every pass.
  bool save_timeout_reported_ = false;
  static constexpr uint32_t kSaveTimeoutMs = 60000;
  // Raised by the output's "saved" signal (its thread), consumed by the tick.
  std::atomic<bool> replay_saved_{false};
  // Queued by on_replay_stopped (libobs thread) so the signal callback never blocks on log I/O while libobs unwinds.
  // 0 = none, 1 = encoder swap, 2 = stopped on its own, 3 = stopped as asked.
  std::atomic<int> replay_stop_log_{0};
  // One clip waiting for the trim worker: the path libobs reported, the request that asked for it,
  // and the held path the library must not list until the trim and the move are done.
  struct PendingSave {
    std::string path;
    SaveRequest request;
    std::string held;
    // The peak the encoder was allowed, read on the tick: the black-clip guard compares the file's rate with it.
    int peak_kbps = 0;
    // The routing the encoders were built with: the sidecar describes recording time, not a later config.
    AudioRoutingPlan audio_plan;
  };
  // Trims, verifies and files saved clips off the tick, one at a time. The tick enqueues and walks
  // away; it never joins. Two clips deep is the ceiling; past it the clip stays in the clips root,
  // untrimmed and listed, and the person is told — a remux never runs on the tick.
  WorkQueue<PendingSave> save_worker_{2};
  // A manual recording's spare decision remuxes the finished file off the tick, one at a time.
  WorkQueue<RecordingRemux> remux_worker_{4};

  // Stats sampling.
  uint64_t last_tick_frames_ = 0;
  uint32_t last_tick_time_ = 0;
  int stall_ticks_ = 0;
  double capture_fps_ = 0.0;
  std::atomic<uint64_t> saved_clips_{0};
  std::string last_error_;

  // Live audio levels: desktop peaks and microphone RMS from the audio thread, consumed by the visible interface.
  obs_volmeter* desktop_volmeter_ = nullptr;
  obs_volmeter* mic_volmeter_ = nullptr;
  bool audio_metering_ = false;  // desired by the window thread, changed under the engine lock
  std::atomic<bool> audio_meters_active_{false};
  std::atomic<float> desktop_level_db_{-100.0f};
  std::atomic<float> mic_level_db_{-100.0f};
  std::atomic<float> desktop_last_db_{kAudioMeterSilenceDb};
  std::atomic<float> mic_last_db_{kAudioMeterSilenceDb};
  // Written by the window thread, read by pipe threads: atomics like their raw inputs above.
  std::atomic<float> level_desktop_{0.0f};
  std::atomic<float> level_mic_{0.0f};
  // The device each live source is bound to: a fader move must not recreate it.
  std::string desktop_device_;
  std::string mic_device_;
  void detach_mic_watch();
  std::atomic<uint32_t> mic_packets_{0};
  uint32_t seen_mic_packets_ = 0;
  StallClock mic_clock_;
  bool mic_retry_ = false;
  uint32_t mic_retry_started_ = 0;

  // Cached enumeration results: the Win32 walk over every top-level window is not free, and the
  // pickers poll while open, so results are cached and refreshed on demand instead.
  struct EnumCache {
    std::vector<WindowInfo> windows;
    std::vector<WindowInfo> games;
    std::vector<AudioDeviceInfo> audio_inputs;
    std::vector<AudioDeviceInfo> audio_outputs;
    uint32_t windows_at = 0;
    uint32_t games_at = 0;
    uint32_t audio_inputs_at = 0;
    uint32_t audio_outputs_at = 0;
  } enum_cache_;
  static constexpr uint32_t kEnumCacheTtlMs = 1000;
};

// Utility used by the engine and the editor: converts the capture source's current NV12 frame into a
// PNG or JPEG on disk. Returns false with a reason when it cannot.
bool write_screenshot(obs_source* source, const std::string& path, bool jpeg, std::string& error);

// The two files of the compatibility report (plan 009) in `data_root`, overwritten. `file` is the JSON's path, `summary` the text.
bool write_compat_report(const std::string& data_root, const CompatFacts& facts, std::string& file, std::string& summary,
                         std::string& error);

// The bug report's machine section: processor, memory, free space, screens and the format of every sound device (no names,
// no paths). `clips_dir` is only asked for its free space.
std::string support_machine_text(const std::string& data_root, const std::string& clips_dir);

}  // namespace bx
