// The engine's own clip player for the panel on Linux: FFmpeg decodes ahead on one worker thread, SDL3 plays the
// sound and feeds the clock, and the panel asks for a picture only while something is due. The picture is kept in
// CPU memory as NV12 or IYUV; the host turns it into the renderer's own texture.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace bx::ui {

enum class ClipPixelFormat { nv12, iyuv };
enum class ClipPlayerState { loading, ready, failed };

struct ClipFrameView {
  int width = 0;
  int height = 0;
  ClipPixelFormat format = ClipPixelFormat::nv12;
  bool full_range = false;
  int rotation_deg = 0;
  const uint8_t* y = nullptr;
  int y_pitch = 0;
  const uint8_t* u = nullptr;
  int u_pitch = 0;
  const uint8_t* v = nullptr;
  int v_pitch = 0;
  double pts_ms = 0.0;
  double duration_ms = 0.0;
};

class ClipPlayer {
 public:
  ClipPlayer();
  ~ClipPlayer();
  ClipPlayer(const ClipPlayer&) = delete;
  ClipPlayer& operator=(const ClipPlayer&) = delete;

  // Starts a clip at its beginning. The worker opens and decodes off the window thread; the first picture arrives later.
  void open(const std::string& path);
  void close();
  // Covered by a sheet: the thread, decoder and audio device go, keeping the position and whether it was playing.
  void suspend();
  void resume();
  bool suspended() const;
  bool active() const;

  // Main-thread pass: advances the clock, takes the newest due picture and feeds audio. True when the picture changed.
  bool tick(int64_t now_us);
  uint32_t wait_ms(int64_t now_us) const;
  bool frame(ClipFrameView& out) const;
  uint64_t frame_version() const;
  ClipPlayerState picture_state() const;

  bool playing() const;
  void toggle_play();
  void set_playing(bool playing);
  void seek_keyframe(double target_ms);
  void seek_exact(double target_ms, bool resume_after);
  void seek_relative(double delta_ms);
  void seek_edge(bool end);
  void step_frame(int delta);
  void set_volume(float volume);
  void set_muted(bool muted);
  void toggle_mute();

  double position_ms() const;
  double duration_ms() const;
  float volume() const;
  bool muted() const;
  bool hdr() const;
  double aspect() const;
  const std::string& path() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace bx::ui
