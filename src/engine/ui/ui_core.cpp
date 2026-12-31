#include "ui_core.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <utility>

#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "../hotkey_chord.h"
#include "../library.h"
#include "../link_math.h"
#include "../media.h"
#include "../platform.h"
#include "../toast.h"
#include "../update_math.h"
#include "../update_policy.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "ui_anim.h"
#include "ui_library_math.h"
#include "ui_pad_nav.h"
#include "ui_parts.h"
#include "ui_script.h"
#include "ui_widgets.h"

namespace bx::ui {

int64_t now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void collect_glyphs(const std::string& words, std::set<ImWchar>& glyphs, bool& grew) {
  std::string text = words;
  if (has_rtl(words)) for (uint32_t c : shape_arabic(codepoints(words))) append_utf8(text, c);  // the joined letters that are drawn
  for (size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    unsigned codepoint = c;
    size_t length = 1;
    if (c >= 0xF0 && i + 3 < text.size()) {
      codepoint = ((c & 0x07) << 18) | ((text[i + 1] & 0x3F) << 12) | ((text[i + 2] & 0x3F) << 6) | (text[i + 3] & 0x3F);
      length = 4;
    } else if (c >= 0xE0 && i + 2 < text.size()) {
      codepoint = ((c & 0x0F) << 12) | ((text[i + 1] & 0x3F) << 6) | (text[i + 2] & 0x3F);
      length = 3;
    } else if (c >= 0xC0 && i + 1 < text.size()) {
      codepoint = ((c & 0x1F) << 6) | (text[i + 1] & 0x3F);
      length = 2;
    }
    i += length;
    // Beyond the base ranges in build_fonts, and inside what ImGui's 16-bit glyphs can carry.
    const bool base = codepoint < 0x250 || (codepoint >= 0x370 && codepoint < 0x500) ||
                      (codepoint >= 0x2000 && codepoint < 0x2070) || (codepoint >= 0x2190 && codepoint < 0x2400);
    if (base || codepoint > 0xFFFF) continue;
    if (glyphs.insert(static_cast<ImWchar>(codepoint)).second) grew = true;
  }
}

// A digest of what a frame would draw: every list's vertices and indices, every command's clip, texture and range, and the
// colour the target is cleared to. Equal digests mean the pixels would be the same.
uint64_t draw_digest(const ImDrawData* data, const float clear[4]) {
  uint64_t h = digest_bytes(kDigestSeed, clear, 4 * sizeof(float));
  if (!data) return h;
  h = digest_bytes(h, &data->DisplaySize, sizeof(data->DisplaySize));
  for (int n = 0; n < data->CmdListsCount; ++n) {
    const ImDrawList* list = data->CmdLists[n];
    h = digest_bytes(h, list->VtxBuffer.Data, static_cast<size_t>(list->VtxBuffer.Size) * sizeof(ImDrawVert));
    h = digest_bytes(h, list->IdxBuffer.Data, static_cast<size_t>(list->IdxBuffer.Size) * sizeof(ImDrawIdx));
    for (const ImDrawCmd& cmd : list->CmdBuffer) {
      const ImTextureID texture = cmd.GetTexID();
      h = digest_bytes(h, &cmd.ClipRect, sizeof(cmd.ClipRect));
      h = digest_bytes(h, &texture, sizeof(texture));
      h = digest_bytes(h, &cmd.VtxOffset, sizeof(cmd.VtxOffset));
      h = digest_bytes(h, &cmd.IdxOffset, sizeof(cmd.IdxOffset));
      h = digest_bytes(h, &cmd.ElemCount, sizeof(cmd.ElemCount));
    }
  }
  return h;
}

void UiCore::request(const std::string& view) {
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    requests_.push_back(view);
  }
  wake();
}

void UiCore::offer_link(const std::string& text) {
  LinkTicket ticket;
  // A link this PC copied itself (the Share sheet's own) is not offered back to it, and one link is
  // offered once.
  if (!link_offer_wanted(text, offered_link_, store_.copied_link, last_copied_text()) || !parse_link_url(text, ticket)) return;
  const Json& known_links = store_.links;
  for (const Json& link : known_links["links"].items()) {
    if (link["url"].as_string() == text) return;
  }
  offered_link_ = text;
  panel_.link_offer = text;
  panel_.link_offer_expires = static_cast<int64_t>(ticket.expires);
  store_.dirty = true;
  // With nothing on screen the offer has nowhere to be asked: the quick panel comes up for it, as the tray does for
  // anything else that needs an answer.
  if (!any_visible()) request("compact");
}

void UiCore::bind_toast(Toast& toast) {
  toast.command = [this](const std::string& name, Json args, Toast::Reply reply) {
    bridge_.call(name, std::move(args), std::move(reply));
  };
  toast.panel_front = [this] { return foreground_is_ours(); };
  toast.load_poster = [this](const std::string& file, Toast::PosterReady ready) {
    auto still = std::make_shared<Toast::Poster>();
    bridge_.load_poster([file, still] {
      if (!library_owns_path(file)) return;
      const auto thumbnail = ensure_thumbnail(file);
      std::string error;
      if (!thumbnail.empty() && !media_decode_image(thumbnail, Toast::Poster::limit, still->pixels,
                                                    still->width, still->height, error))
        still->pixels.clear();
    }, [still, ready = std::move(ready)] {
      if (still->valid()) ready(still);
    });
  };
  toast.favorite = [this](const std::string& file, bool toggle) {
    if (!toggle) return favorite_has(store_.favorites, file);
    const bool on = favorite_toggle(store_.favorites, file);
    store_.dirty = true;
    save_layout();
    return on;
  };
}

void UiCore::open_share_for(const std::string& file) {
  if (file.empty()) return;
  // The sheet is drawn by the main panel. An editor opened from the quick panel would otherwise return to it
  // when it closes, replacing the panel and hiding the sheet the person just asked for.
  editor_return_quick_ = false;
  // The library's own entry when it is loaded (its thumbnail, length and size); otherwise one made from
  // the file, and the sheet takes the length from the engine's reply.
  UiMedia item;
  bool found = false;
  for (const UiMedia& clip : store_.clips) {
    if (clip.file == file) {
      item = clip;
      found = true;
      break;
    }
  }
  if (!found) {
    for (const UiMedia& clip : store_.recordings) {
      if (clip.file == file) {
        item = clip;
        found = true;
        break;
      }
    }
  }
  if (!found) {
    item.file = file;
    item.name = file_stem(file);
    if (fs::Info info; fs::info(file, info)) item.size = info.size;
    std::string extension = file.substr(file.find_last_of('.') == std::string::npos ? file.size() : file.find_last_of('.'));
    for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    item.clip = extension != ".png" && extension != ".jpg" && extension != ".jpeg";
  }
  panel_.settings.clear();
  panel_.preview_open = false;
  panel_.preview_fullscreen = false;
  parts::open_share(store_, panel_, item);
  request("main");
}

bool UiCore::service_store(uint32_t now) {
  std::vector<std::pair<std::string, Json>> events;
  bool changed = bridge_.pump(events);
  for (const auto& event : events) {
    if (event.first == "ui.show") request(event.second["view"].as_string("main"));
    else if (event.first == "ui.toggle") request("toggle");
    else if (event.first == "ui.share") open_share_for(event.second["file"].as_string());
    else if (event.first == "ui.favorite") {
      favorite_set(store_.favorites, event.second["file"].as_string(), event.second["on"].as_bool());
      store_.dirty = true;
      save_layout();
    }
    else {
      if (event.first == "link.received") {
        // Do not cover an editor that may contain unsaved work.
        received_preview_.clear();
        if (const std::string file = event.second["file"].as_string(); !file.empty() && !editor_open()) received_preview_ = {file};
        received_preview_until_ = tick_ms() + 15000;
        // Over a fullscreen game the notification is enough: the panel would take its focus.
        if (!received_preview_.empty() && !fullscreen_app_running()) show_panel();
      }
      store_.handle_event(event.first, event.second);
    }
  }
  // Link updates precede a clipboard check, so a link copied by another BuffrX window is not offered back.
  check_clipboard_for_link();
  if (!events.empty()) process_requests();
  changed = store_.tick(now) || changed;
  const int64_t wall_ms = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  if (update_should_check(any_visible(), buffer_active_.load(std::memory_order_relaxed), panel_.update_checking, panel_.update_checked_ms, wall_ms,
                          !panel_.update_error.empty()))
    check_update(false);
  // A quit during a download leaves no pending installer. Resume it on this run even if today's check already happened.
  if (kAutoUpdate && !update_resume_checked_ && !panel_.update_checking &&
      (any_visible() || buffer_active_.load(std::memory_order_relaxed)) &&
      store_.status["update"]["state"].as_string() == "idle" &&
      update_is_newer(panel_.update_latest, store_.hello["engine"].as_string())) {
    update_resume_checked_ = true;
    check_update(false);
  }
  // A receive that never reaches a listing (a failed move, a folder that went away) must not wait for
  // the rest of the session and then open the panel over whatever is in front.
  if (!received_preview_.empty() && static_cast<int32_t>(tick_ms() - received_preview_until_) >= 0) {
    received_preview_.clear();
  }
  if (!received_preview_.empty()) {
    const auto has_file = [&](const std::vector<UiMedia>& items) {
      return std::any_of(items.begin(), items.end(), [&](const UiMedia& item) { return item.file == received_preview_.front(); });
    };
    if (has_file(store_.clips) || has_file(store_.recordings) || has_file(store_.screenshots)) {
      panel_.preview_files = received_preview_;
      panel_.preview_index = 0;
      panel_.preview_zoom = false;
      panel_.preview_from_compact = false;
      panel_.preview_fullscreen = false;
      panel_.preview_open = true;
      received_preview_.clear();
      // The event already asked for the panel; asking again from a later listing is what could put it
      // over a game after the person had closed it.
      changed = true;
    }
  }
  return changed;
}

bool UiCore::collect_library_glyphs() {
  bool grew = false;
  if (store_.library_version != glyphs_library_version_) {
    glyphs_library_version_ = store_.library_version;
    for (const UiMedia& item : store_.clips) {
      collect_glyphs(item.folder, glyphs_, grew);
      collect_glyphs(item.name, glyphs_, grew);
    }
    for (const UiMedia& item : store_.recordings) {
      collect_glyphs(item.folder, glyphs_, grew);
      collect_glyphs(item.name, glyphs_, grew);
    }
    for (const UiMedia& item : store_.screenshots) collect_glyphs(item.name, glyphs_, grew);
  }
  const std::string target = store_.status["capture"]["target"].as_string();
  if (target != glyphs_target_) {
    glyphs_target_ = target;
    collect_glyphs(target, glyphs_, grew);
  }
  return grew;
}

void UiCore::note_input(InputKind kind) {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  frame_stats_.input(now_us(), kind);
}

void UiCore::set_audio_levels(float desktop, float mic) {
  if (store_.desktop_level == desktop && store_.mic_level == mic) return;
  store_.desktop_level = desktop;
  store_.mic_level = mic;
  store_.dirty = true;
  wake();
}

void UiCore::cancel_recorder() {
  if (!panel_.recorder_open && panel_.recording.empty()) return;
  // A panel closed mid-rebind: let go of the keys and give the hotkeys back, as Cancel would.
  panel_.recording.clear();
  panel_.recorder_preview.clear();
  panel_.recorder_open = false;
  capture_keys(false);
  Json args = Json::object();
  args.set("suspended", Json(false));
  store_.attempt("hotkeys.suspend", args, tr("Hotkeys did not come back on"));
  if (panel_.recorder_controller) {
    // A panel closed while the pads were being listened to: stop that too, or they stay captured.
    Json capture = Json::object();
    capture.set("on", Json(false));
    store_.attempt("hotkeys.capture", capture, tr("The controller kept listening"));
    panel_.recorder_controller = false;
  }
}

void UiCore::no_drag(ImVec2 min, ImVec2 max) {
  if (drawing_) drawing_->no_drag.emplace_back(min, max);
}

void UiCore::drag_area(ImVec2 min, ImVec2 max) {
  if (drawing_) drawing_->drag.emplace_back(min, max);
}

void UiCore::capture_keys(bool on) {
  capturing_keys_ = on;
  keys_.clear();
}

bool UiCore::take_key(bool& ctrl, bool& alt, bool& shift, bool& win, unsigned& virtual_key, bool& down) {
  if (keys_.empty()) return false;
  const Key key = keys_.front();
  keys_.erase(keys_.begin());
  down = key.down;
  ctrl = key.ctrl;
  alt = key.alt;
  shift = key.shift;
  win = key.win;
  virtual_key = key.vk;
  return true;
}

void UiCore::pad_event(uint32_t pressed, uint32_t released) {
  {
    std::lock_guard<std::mutex> lock(pad_mutex_);
    pad_events_.emplace_back(pressed, released);
  }
  pad_pending_ = true;
  pad_edge_ms_ = static_cast<int64_t>(uptime_ms());
  if (pressed) note_input(InputKind::pad);  // a release answers nothing, so only a press is latency
  wake();
}

void UiCore::pad_scroll(float delta_x, float delta_y) {
  if (delta_x == 0.0f && delta_y == 0.0f) return;
  {
    std::lock_guard<std::mutex> lock(pad_mutex_);
    pad_scroll_x_ += delta_x;
    pad_scroll_y_ += delta_y;
  }
  pad_pending_ = true;
  wake();
}

// Runs every pass, drawn or not. A hidden window draws nothing, so when only a drawn frame decided this the poller kept
// reading for the panel behind a game, and the next open played back every press made in between.
void UiCore::sync_pad_nav() {
  // The pad moves the interface only while one of its windows is in front; a press in a game never
  // reaches it, and the recorder's capture owns the buttons while it listens.
  const bool wanted = any_visible() && foreground_is_ours() && !panel_.recorder_open && !capturing_keys_;
  if (wanted != pad_nav_on_) {
    pad_nav_on_ = wanted;
    // The poller reads the pads for navigation alone: no binding has to exist for the pad to move the panel.
    Json args = Json::object();
    args.set("on", Json(wanted));
    store_.bridge_call("pad.navigate", args, [](bool, const Json&, const std::string&) {});
    if (!wanted) {
      pad_nav_lost_ |= pad_nav_held_;
      pad_nav_held_ = 0;
      panel_.pad_live_held = 0;
      pad_nav_dir_ = 0;
      pad_view_held_ = false;
      pad_view_dirty_ = false;
    }
  }
  if (!pad_nav_on_) {
    // Not moving the interface now: drop what arrived, or the first press after it comes to the front
    // would fire late, on its own.
    std::lock_guard<std::mutex> lock(pad_mutex_);
    pad_events_.clear();
    pad_scroll_x_ = 0.0f;
    pad_scroll_y_ = 0.0f;
  }
}

void UiCore::inject_pad_nav() {
  ImGuiIO& io = ImGui::GetIO();
  panel_.pad = PadFrame{};
  pad_nav_acted_ = false;
  // Feed ImGui's native gamepad keys for spatial 2D focus, activation and cancel; LB/RB, LT/RT, X, Y and Menu
  // stay on panel_.pad so ImGui's internal window-switcher overlay never hijacks them.
  auto send = [&](uint32_t button, bool down) {
    const PadNav nav = pad_nav_for(button);
    switch (nav) {
      case PadNav::up: io.AddKeyEvent(ImGuiKey_GamepadDpadUp, down); break;
      case PadNav::down: io.AddKeyEvent(ImGuiKey_GamepadDpadDown, down); break;
      case PadNav::left: io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, down); break;
      case PadNav::right: io.AddKeyEvent(ImGuiKey_GamepadDpadRight, down); break;
      case PadNav::accept: io.AddKeyEvent(ImGuiKey_GamepadFaceDown, down); break;
      case PadNav::back: io.AddKeyEvent(ImGuiKey_GamepadFaceRight, down); break;
      case PadNav::previous_pane:
      case PadNav::next_pane:
      case PadNav::space:
      case PadNav::action_y:
      case PadNav::prev_trigger:
      case PadNav::next_trigger:
      case PadNav::menu:
      case PadNav::help:
      case PadNav::none:
        break;
    }
  };
  // What was held when the pad stopped moving the interface is let go in the next frame there is.
  for (uint32_t bit = 1; bit; bit <<= 1) {
    if (pad_nav_lost_ & bit) send(bit, false);
  }
  pad_nav_lost_ = 0;
  if (!pad_nav_on_) return;
  std::vector<std::pair<uint32_t, uint32_t>> events;
  float scroll_x = 0.0f;
  float scroll_y = 0.0f;
  {
    std::lock_guard<std::mutex> lock(pad_mutex_);
    events.swap(pad_events_);
    scroll_x = std::exchange(pad_scroll_x_, 0.0f);
    scroll_y = std::exchange(pad_scroll_y_, 0.0f);
  }
  if (scroll_x != 0.0f || scroll_y != 0.0f) {
    pad_nav_acted_ = true;
    panel_.pad_active = true;
    panel_.kb_active = false;
    panel_.pad.scroll_x = scroll_x;
    panel_.pad.scroll_y = scroll_y;
    io.AddMouseWheelEvent(scroll_x, scroll_y);
  }
  if (!events.empty()) {
    pad_nav_acted_ = true;
    // A press that took more than two frames to reach the picture says so once a second: it names the
    // machine, not the code, when someone reports the pad feeling late.
    const int64_t age = static_cast<int64_t>(uptime_ms()) - pad_edge_ms_;
    if (age > 40 && uptime_ms() - pad_log_ms_ > 1000) {
      pad_log_ms_ = uptime_ms();
      BX_LOG_INFO("a controller press waited %lld ms before the panel drew it", static_cast<long long>(age));
    }
  }
  const int64_t now = static_cast<int64_t>(uptime_ms());
  for (auto [pressed, released] : events) {
    if (pressed) {
      panel_.pad_active = true;
      panel_.kb_active = false;
    }
    // If any button other than VIEW goes down while VIEW is held, it's a chord, not a Help tap.
    if (pad_view_held_ && (pressed & ~pad_view)) pad_view_dirty_ = true;
    pressed &= ~kPadChordUsed;
    for (uint32_t bit = 1; bit; bit <<= 1) {
      if (released & bit) {
        if (bit == pad_view) {
          if (pad_view_tap_opens_help(pad_view_held_, pad_view_dirty_)) {
            io.AddKeyEvent(ImGuiKey_F1, true);
            io.AddKeyEvent(ImGuiKey_F1, false);
          }
          pad_view_held_ = false;
          pad_view_dirty_ = false;
        } else {
          send(bit, false);
        }
        pad_nav_held_ &= ~bit;
        if (pad_nav_dir_ == bit) pad_nav_dir_ = 0;
      }
      if (pressed & bit) {
        if (bit == pad_view) {
          pad_view_held_ = true;
          pad_view_dirty_ = (pad_nav_held_ & ~pad_view) != 0;
        } else {
          send(bit, true);
        }
        pad_nav_held_ |= bit;
        const PadNav nav = pad_nav_for(bit);
        if (nav == PadNav::accept) panel_.pad.a = true;
        else if (nav == PadNav::back) panel_.pad.b = true;
        else if (nav == PadNav::space) panel_.pad.x = true;
        else if (nav == PadNav::action_y) panel_.pad.y = true;
        else if (nav == PadNav::previous_pane) panel_.pad.lb = true;
        else if (nav == PadNav::next_pane) panel_.pad.rb = true;
        else if (nav == PadNav::prev_trigger) panel_.pad.lt = true;
        else if (nav == PadNav::next_trigger) panel_.pad.rt = true;
        else if (nav == PadNav::menu) panel_.pad.menu = true;
        else if (nav == PadNav::up) panel_.pad.up = true;
        else if (nav == PadNav::down) panel_.pad.down = true;
        else if (nav == PadNav::left) panel_.pad.left = true;
        else if (nav == PadNav::right) panel_.pad.right = true;
        if (nav == PadNav::up || nav == PadNav::down || nav == PadNav::left || nav == PadNav::right) {
          pad_nav_dir_ = bit;
          pad_nav_first_ms_ = now;
          pad_nav_last_ms_ = now;
        }
      }
    }
  }
  // ImGui natively repeats held ImGuiKey_GamepadDpad* using io.KeyRepeatDelay / io.KeyRepeatRate.
  // Never inject synthetic release+press edges here (that caused double-stepping on casual taps).
  // Only advance panel_.pad directional repeat edges for custom views at the same gentle cadence.
  if (pad_nav_dir_ && pad_nav_repeat_due(now, pad_nav_first_ms_, pad_nav_last_ms_)) {
    pad_nav_acted_ = true;
    const PadNav nav = pad_nav_for(pad_nav_dir_);
    if (nav == PadNav::up) panel_.pad.up = true;
    else if (nav == PadNav::down) panel_.pad.down = true;
    else if (nav == PadNav::left) panel_.pad.left = true;
    else if (nav == PadNav::right) panel_.pad.right = true;
    pad_nav_last_ms_ = now;
  }
  panel_.pad_live_held = pad_nav_held_;
}

bool UiCore::read_layout(Json& layout) const {
  std::string text;
  if (FILE* file = std::fopen((data_root_ + fs::kSep + "ui.json").c_str(), "rb")) {
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
    std::fclose(file);
  }
  std::string error;
  return !text.empty() && Json::parse(text, layout, error);
}

void UiCore::layout_from(const Json& layout) {
  panel_.welcomed = layout["welcomed"].as_bool();
  const Json& update = layout["update"];
  panel_.update_latest = update["latest"].as_string();
  panel_.update_notes = update["notes"].as_string();
  panel_.update_error = update["error"].as_string();
  panel_.update_checked_ms = update["checked_ms"].as_int(0);
  panel_.update_offered = update["offered"].as_string();
  panel_.update_prompted = update["prompted"].as_string();
  panel_.version_seen = update["version_seen"].as_string();
  panel_.pending_version = update["pending_version"].as_string();
  panel_.pending_notes = update["pending_notes"].as_string();
  // A tab this build may have dropped (or one a newer build wrote) lands on the clips: the rail has five.
  // Files written before Recordings had its own tab used 0 clips, 1 screenshots, 2 Timeline, 3 shared.
  int saved_tab = static_cast<int>(layout["rail_tab"].as_int(0));
  if (layout["rail_tab_v"].as_int(1) < 2) {
    static const int old_tabs[4] = {0, 2, 3, 4};
    saved_tab = old_tabs[std::clamp(saved_tab, 0, 3)];
  }
  panel_.rail_tab = std::clamp(saved_tab, 0, 4);
  panel_.favorites_only = layout["favorites_only"].as_bool();
  store_.favorites.clear();
  for (const Json& file : layout["favorites"].items()) {
    const std::string path = file.as_string();
    if (!path.empty()) store_.favorites.insert(library_path_key(path));
  }
  store_.library_sort = parse_library_sort(layout["library_sort"].as_string("newest"));
}

void UiCore::layout_into(Json& layout) const {
  layout.set("welcomed", Json(panel_.welcomed));
  layout.set("rail_tab", Json(panel_.rail_tab));
  layout.set("rail_tab_v", Json(2));
  layout.set("favorites_only", Json(panel_.favorites_only));
  Json favorite_list = Json::array();
  for (const std::string& key : store_.favorites) favorite_list.push(Json(key));
  layout.set("favorites", favorite_list);
  layout.set("library_sort", Json(library_sort_id(store_.library_sort)));
  // The last check survives a restart, so the About page says when it happened and the daily throttle (a
  // later task) has a timestamp to read.
  Json update = Json::object();
  update.set("latest", Json(panel_.update_latest));
  update.set("notes", Json(panel_.update_notes));
  update.set("error", Json(panel_.update_error));
  update.set("checked_ms", Json(panel_.update_checked_ms));
  update.set("offered", Json(panel_.update_offered));
  update.set("prompted", Json(panel_.update_prompted));
  update.set("version_seen", Json(panel_.version_seen));
  update.set("pending_version", Json(panel_.pending_version));
  update.set("pending_notes", Json(panel_.pending_notes));
  layout.set("update", update);
}

void UiCore::check_update(bool force) {
  if (panel_.update_checking) return;
  panel_.update_checking = true;
  if (force) panel_.update_offered.clear();
  panel_.update_error.clear();
  panel_.update_checked_ms = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  // Persist the attempt before networking, even if the app closes before its reply arrives.
  save_layout();
  Json args = Json::object();
  args.set("force", Json(force));
  store_.bridge_call("update.check", args, [this](bool ok, const Json& data, const std::string& error) {
    panel_.update_checking = false;
    if (!ok) {
      // A check that could not reach GitHub says so and keeps the answer it already had: a laptop that
      // opened offline must not lose the update it was already told about.
      panel_.update_error = error.empty() ? N_("GitHub could not be reached.") : error;
    } else {
      // A check GitHub did not answer keeps the release it already knew.
      if (data["found"].as_bool()) {
        panel_.update_latest = data["latest"].as_string();
        panel_.update_notes = data["notes"].as_string();
      }
      panel_.update_error = data["error"].as_string();
      panel_.update_checked_ms = data["checked_ms"].as_int(panel_.update_checked_ms);
    }
    save_layout();
  });
}

void UiCore::install_update() {
  // The engine verifies the installer once more, stops the outputs, starts it silently and quits. This request
  // is asynchronous on purpose: the reply would otherwise have to arrive on this very window thread.
  panel_.update_restart_open = false;
  store_.bridge_call("update.install", Json::object(), [this](bool ok, const Json&, const std::string& error) {
    if (!ok) {
      store_.toast(UiToast::error, tr("The update did not start"),
                   error.empty() ? tr("Try again in a moment, or use the release page.") : error);
    }
    store_.dirty = true;
  });
}

bool UiCore::capture(const std::string& view, const std::string& png_path, std::string& error) {
  std::unique_lock<std::mutex> lock(requests_mutex_);
  if (!started_) {
    error = "the interface is not running";
    return false;
  }
  if (capture_.pending) {
    error = "a capture is already running";
    return false;
  }
  capture_ = Capture{};
  capture_.view = view;
  capture_.path = png_path;
  capture_.pending = true;
  wake();
  if (!capture_done_.wait_for(lock, std::chrono::seconds(15), [&] { return capture_.done; })) {
    capture_.pending = false;
    error = "the interface did not draw in time";
    return false;
  }
  error = capture_.error;
  return capture_.ok;
}

void UiCore::answer_capture(bool ok, const std::string& error) {
  std::lock_guard<std::mutex> lock(requests_mutex_);
  if (!capture_.pending) return;
  capture_.ok = ok;
  capture_.error = error;
  capture_.done = true;
  capture_.pending = false;
  capture_done_.notify_all();
}

void UiCore::prepare_capture(const std::string& view, const std::function<void(bool tray)>& open) {
  if (view == "current") return;  // what is on screen now, as it is: a preview, a dialog, an open section
  if (view == "tray" || view == "compact") {
    open(true);
    return;
  }
  panel_.preview_open = false;
  panel_.preview_fullscreen = false;
  if (view == "share") {
    // The share sheet on the newest clip or recording, as a person would open it from the card's menu.
    panel_.settings.clear();
    const UiMedia* newest = store_.clips.empty() ? nullptr : &store_.clips.front();
    if (!store_.recordings.empty() && (!newest || store_.recordings.front().mtime > newest->mtime)) newest = &store_.recordings.front();
    if (newest) parts::open_share(store_, panel_, *newest);
  } else {
    panel_.settings = view.rfind("settings:", 0) == 0 ? view.substr(9) : std::string();
    if (panel_.share_open) parts::close_share(store_, panel_);
  }
  open(false);
}

bool UiCore::input(const Json& args, std::string& error) {
  if (!started_) {
    error = "the interface is not running";
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    inputs_.push_back(InputRequest{args, tick_ms()});
  }
  note_input(ui_input_kind(args.has("click"), args.has("keys") || args.has("chord") || args.has("text"), args.has("wheel")));
  wake();
  return true;
}

void UiCore::feed_input(UiSurface& window, const Json& args) {
  // A chord goes where the hotkey recorder listens, the way a real key press does.
  if (args.has("chord")) {
    unsigned modifiers = 0, key = 0;
    std::string problem;
    const std::string chord = args["chord"].as_string();
    if (capturing_keys_ && (parse_chord(chord, modifiers, key, problem) || key != 0)) {
      keys_.push_back(Key{(modifiers & mod::control) != 0, (modifiers & mod::alt) != 0, (modifiers & mod::shift) != 0,
                          (modifiers & mod::win) != 0, key, true});
    }
  }
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGui::SetCurrentContext(window.imgui);
  ImGuiIO& io = ImGui::GetIO();
  if (args["click"].is_array() && args["click"].items().size() == 2) {
    panel_.pad_active = false;
    panel_.kb_active = false;
    const float x = static_cast<float>(args["click"].items()[0].as_double());
    const float y = static_cast<float>(args["click"].items()[1].as_double());
    const int button = static_cast<int>(args["button"].as_int(0));
    // ImGui spreads queued events over frames: hover, press, release, then the pointer leaves again.
    io.AddMousePosEvent(x, y);
    io.AddMouseButtonEvent(button, true);
    io.AddMouseButtonEvent(button, false);
    if (args["double"].as_bool()) {
      io.AddMouseButtonEvent(button, true);
      io.AddMouseButtonEvent(button, false);
    }
    if (!args["stay"].as_bool()) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
  }
  // The pointer alone, to hover (a tooltip, a hover state) without pressing anything.
  if (args["move"].is_array() && args["move"].items().size() == 2) {
    io.AddMousePosEvent(static_cast<float>(args["move"].items()[0].as_double()), static_cast<float>(args["move"].items()[1].as_double()));
  }
  // `mods` ("ctrl", "shift", "alt", joined by +) are held for the keys of this call.
  const std::string mods = args["mods"].as_string();
  auto modifier = [&](const char* name, ImGuiKey key, bool down) {  // the virtual modifier keys, as the Win32 backend sends them
    if (mods.find(name) != std::string::npos) io.AddKeyEvent(key, down);
  };
  for (const Json& name : args["keys"].items()) {
    static const std::pair<const char*, ImGuiKey> keys[] = {
        {"Escape", ImGuiKey_Escape}, {"Enter", ImGuiKey_Enter},       {"Tab", ImGuiKey_Tab},
        {"Left", ImGuiKey_LeftArrow}, {"Right", ImGuiKey_RightArrow}, {"Up", ImGuiKey_UpArrow},
        {"Down", ImGuiKey_DownArrow}, {"Backspace", ImGuiKey_Backspace}, {"Delete", ImGuiKey_Delete},
        {"End", ImGuiKey_End},         {"Home", ImGuiKey_Home}, {"Space", ImGuiKey_Space}, {"Comma", ImGuiKey_Comma},
        {"Slash", ImGuiKey_Slash}};
    const std::string text = name.as_string();
    ImGuiKey found = ImGuiKey_None;
    for (const auto& key : keys) {
      if (text == key.first) found = key.second;
    }
    // One capital letter or digit, or F1-F12.
    if (found == ImGuiKey_None && text.size() == 1 && text[0] >= 'A' && text[0] <= 'Z') found = static_cast<ImGuiKey>(ImGuiKey_A + (text[0] - 'A'));
    if (found == ImGuiKey_None && text.size() == 1 && text[0] >= '0' && text[0] <= '9') found = static_cast<ImGuiKey>(ImGuiKey_0 + (text[0] - '0'));
    if (found == ImGuiKey_None && text.size() >= 2 && text[0] == 'F') {
      const int number = std::atoi(text.c_str() + 1);
      if (number >= 1 && number <= 12) found = static_cast<ImGuiKey>(ImGuiKey_F1 + number - 1);
    }
    if (found == ImGuiKey_None) continue;
    panel_.kb_active = true;
    panel_.pad_active = false;
    modifier("ctrl", ImGuiMod_Ctrl, true);
    modifier("shift", ImGuiMod_Shift, true);
    modifier("alt", ImGuiMod_Alt, true);
    io.AddKeyEvent(found, true);
    io.AddKeyEvent(found, false);
    modifier("ctrl", ImGuiMod_Ctrl, false);
    modifier("shift", ImGuiMod_Shift, false);
    modifier("alt", ImGuiMod_Alt, false);
  }
  // The wheel, for reaching anything below the fold in a screenshot check: `{"wheel":-1}` is one
  // notch up. A notch needs the pointer already over the window, so a "click" with "stay" in the
  // same call positions it first. `wheel_this_frame_` lifts NoScrollWithMouse for this frame only.
  if (args.has("wheel")) {
    io.AddMouseWheelEvent(0.0f, static_cast<float>(args["wheel"].as_double()));
    wheel_this_frame_ = true;
  }
  if (args.has("text")) io.AddInputCharactersUTF8(args["text"].as_string().c_str());
  ImGui::SetCurrentContext(previous);
  // An injected move on its own is the pointer alone, like a real one; anything else is drawn at the display's rate.
  window.pointer_only = args.has("move") && !args.has("click") && !args.has("keys") && !args.has("wheel") && !args.has("text") && !args.has("chord");
  if (!window.pointer_only) {
    window.input_fresh = true;  // a click, keys, a chord, the wheel or text: deliberate, as a person's would be
  }
  window.dirty = true;
  window.settle_us = now_us() + kSettleUs;
}

void UiCore::build_view(UiSurface& window, const Palette& palette, int display_w, int display_h, bool for_capture) {
  // The panel never scrolls with the mouse on purpose - a stray wheel over the panel must not move
  // the page under someone's cursor. An injected wheel lifts that for its own frame, so a screenshot
  // check can reach anything below the fold. Nothing else about the frame changes.
  ImGui::SetNextWindowPos(ImVec2(0, 0));
  ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
  ImGui::PushFont(window.fonts.body);
  ImGui::Begin(window.tray ? "tray" : "panel", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                   ImGuiWindowFlags_NoBringToFrontOnFocus |
                   // The panel never scrolls with the mouse on purpose - a stray wheel over it must
                   // not move the page under someone's cursor - and ImGui passes that down to every
                   // child, so an injected wheel has nothing to scroll either. The frame a wheel
                   // arrives on lifts it, which is what makes a screenshot check able to reach
                   // anything below the fold.
                   (wheel_this_frame_ ? ImGuiWindowFlags(0) : ImGuiWindowFlags_NoScrollWithMouse));
  ViewEnv env{store_, images_, *this, panel_, tick_ms()};
  // The monitor's pixels: a preview at 100% is decoded no larger than the display it is shown on (B17).
  env.display_w = display_w;
  env.display_h = display_h;
  if (window.tray) { draw_tray(env); maybe_show_whats_new(env); }
  else if (!editor_open() || editor_loading_) {
    if (editor_loading_) ImGui::BeginDisabled();
    draw_panel(env);
    maybe_show_whats_new(env);
    maybe_show_update_restart(env);
    if (editor_loading_) ImGui::EndDisabled();
  }
  ImGui::End();
  ImGui::PopFont();
  // A popup lies over the titlebar's drag area and its padding and edge are not items, so Windows took a grab on
  // them for a grab on the titlebar and moved the window (the theme list). Whatever is open is a client area.
  for (const ImGuiPopupData& popup : ImGui::GetCurrentContext()->OpenPopupStack) {
    if (!popup.Window) continue;
    window.no_drag.emplace_back(popup.Window->Pos,
                                ImVec2(popup.Window->Pos.x + popup.Window->Size.x, popup.Window->Pos.y + popup.Window->Size.y));
  }
  // A window that has just opened comes in from the ground; anything still moving asks for the next frame.
  if (window.opening) {
    window.opening = false;
    window.shown_us = now_us();
  }
  rise_ = 0.0f;  // V1: the content rises 8 px as the window's ground fades away
  if (window.closing) {
    // V2: the ground comes up over the content on the exit token, ease-in: the window leaves sooner than it arrived.
    anim_touch();
    const float leaving = progress(static_cast<double>(now_us() - window.closing_us) / 1e6, kDurFast);
    fade_in_from(ImGui::GetForegroundDrawList(), ImVec2(0, 0), ImGui::GetIO().DisplaySize, palette.canvas, 1.0f - ease_in(leaving));
  }
  if (anim_enabled() && !window.tray) {
    const float opened = ease_out(progress(static_cast<double>(now_us() - window.shown_us) / 1e6, kDurSlow));
    if (opened < 1.0f) {
      anim_touch();
      rise_ = px(8) * (1.0f - opened);
      fade_in_from(ImGui::GetForegroundDrawList(), ImVec2(0, 0), ImGui::GetIO().DisplaySize, palette.canvas, opened);
    }
  }
  if (!window.tray && editor_loading_) {
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    draw->AddRectFilled(ImVec2(0, 0), size, with_alpha(palette.canvas, 0.82f));
    const ImVec2 center(size.x * 0.5f, size.y * 0.5f - px(12));
    spinner(draw, center, px(10), palette.accent);
    const char* label = tr("LOADING EDITOR...");
    const ImVec2 words = text_size(window.fonts.body, window.fonts.body->LegacySize, 0, label);
    put_text(draw, window.fonts.body, window.fonts.body->LegacySize,
                  ImVec2(center.x - words.x * 0.5f, center.y + px(24)), palette.ink, label);
  }
  if (!for_capture) {
    window.update_badge_redraw_us = env.update_badge_redraw_ms ? now_us() + 1000LL * env.update_badge_redraw_ms : 0;
  }
  window.moving = anim_take();
  window.spinning = anim_take_slow();
  // ImGui moves the focus for keys and pads alike everywhere, except while the recorder listens for a chord.
  ImGuiIO& nav_io = ImGui::GetIO();
  nav_io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
  if (capturing_keys_) {
    nav_io.ConfigFlags &= ~(ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad);
  } else {
    nav_io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
  }
  ImGui::Render();
  const ImGuiContext* context = ImGui::GetCurrentContext();
  nav_queued_ = context->NavMoveSubmitted || context->NavMoveScoringItems;
  nav_moved_ = pad_nav_acted_ || kb_nav_acted_ || nav_queued_ || context->NavJustMovedToId != 0;
  pad_nav_acted_ = false;
  kb_nav_acted_ = false;
}

}  // namespace bx::ui
