#pragma once
// The clip the panel plays: the preview page (ui/dist, the same player the preview window used) running in WebView2, as a
// child of the panel's own window. It exists only while a clip is open. The browser starts with the first clip and is
// gone when the last one closes, so an idle panel runs nothing, and a covered picture (a sheet is up) is suspended and
// asked to keep little memory. Everything runs on the window thread: WebView2 needs that thread's message loop.

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "clip_picture.h"

namespace bx::ui {

class WebClip {
public:
  WebClip();
  ~WebClip();
  WebClip(const WebClip&) = delete;
  WebClip& operator=(const WebClip&) = delete;

  // Where the page's files are (the folder that holds index.html), where the browser keeps its profile, and the data
  // root whose `preview` folder holds the H.264 copies of clips the browser cannot decode (shared with the editor).
  void configure(std::string web_root, std::string profile_dir, std::string data_root);
  // The page asked for the clip to close (Escape in the page). Runs on the window thread; the caller releases later.
  void on_close(std::function<void()> close) { close_ = std::move(close); }
  // The page asked to toggle preview fullscreen (F or a double click on the clip). Runs on the window thread.
  void on_fullscreen(std::function<void()> toggle) { fullscreen_ = std::move(toggle); }
  // The picture changed state with no frame of its own (ready, failed): the window should draw.
  void on_change(std::function<void()> change) { change_ = std::move(change); }

  // The window thread, every frame a clip is open: `file` plays in `rect` (client pixels of `parent`), hidden while
  // `covered` is set (a sheet is over it). `roots` are the folders the page may read media from.
  ClipPicture show(HWND parent, const std::string& file, const RECT& rect, bool covered, const std::vector<std::string>& roots,
                   const std::string& theme, bool fullscreen);
  // Closes the page and its browser, so the memory goes back. Safe to call with nothing open.
  void release();
  // Sends a transport command ("toggle", "seek-back", "seek-forward", "mute") to the active clip player.
  void send_control(const std::string& command);
  bool failed() const;

private:
  struct Session;
  std::unique_ptr<Session> session_;
  std::string web_root_, profile_dir_, data_root_;
  unsigned generations_ = 0;
  bool revived_ = false;  // one restart of a dead browser for each time a clip is opened
  std::function<void()> close_, change_, fullscreen_;
};

}  // namespace bx::ui
