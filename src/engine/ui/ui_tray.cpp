// The tray panel (the quick panel): opens by the tray icon and stays until its minimize or close button, Esc or the tray icon (on top only while pinned). Everything a player wants without
// opening BuffrX, set out as a launcher: the buffer as it fills, a run list worked from the keyboard
// (up and down to move, Enter to run), every save (clips, recordings and screenshots, newest first, scrolled), and a hint bar saying
// which keys do what. One window with a 2 px accent frame, as a focused window has on a tiling desktop. The window is moved by its
// header and sized from its edges, about 30% either side of the size it opens at (ui_window_math.h); everything here lays out from
// the width and height it is given.

#include <algorithm>
#include <ctime>

#include "imgui_internal.h"
#include "ui_pad_nav.h"
#include "ui_parts.h"
#include "ui_window_math.h"

namespace bx::ui {

using namespace parts;

namespace {

constexpr float kGap = 8;

struct RunItem {
  const char* id;
  std::string icon, title, detail, tip;
  const char* action;
  bool live;  // drawn in the recording colour while what the row started is running
};

// A paging key's request for the saves' list, in pages (a large number is the top or the bottom); the list applies it on the next frame.
float list_scroll = 0.0f;

// The saves of one tab (0 clips, 1 recordings, 2 screenshots), newest first. Pointers into the store's list, rebuilt when a list arrives (a
// thumbnail's reply edits an item in place, so a pointer stays good) - sorting a long library every frame is what a scrolled
// list cannot afford.
int saves_tab = 0;
const std::vector<const UiMedia*>& saves_of(const UiStore& store, int tab) {
  static std::vector<const UiMedia*> lists[3];
  static int versions[3] = {-1, -1, -1};
  static size_t sizes[3] = {0, 0, 0};
  const size_t stamp = store.clips.size() + store.recordings.size() + store.screenshots.size();
  if (versions[tab] != store.library_version || sizes[tab] != stamp) {
    lists[tab].clear();
    lists[tab].reserve(stamp);
    const std::vector<UiMedia>& source = tab == 0 ? store.clips : tab == 1 ? store.recordings : store.screenshots;
    for (const UiMedia& item : source)
      if (!shared_item(item)) lists[tab].push_back(&item);  // received files live under Shared, in the panel
    std::stable_sort(lists[tab].begin(), lists[tab].end(), [](const UiMedia* a, const UiMedia* b) { return a->mtime > b->mtime; });
    versions[tab] = store.library_version;
    sizes[tab] = stamp;
  }
  return lists[tab];
}

// Whether the library holds anything a link brought in for this tab: the empty list then has a better
// sentence than "nothing saved yet", because the saves exist, under Shared in the panel.
bool has_shared(const UiStore& store, int tab) {
  const std::vector<UiMedia>& source = tab == 0 ? store.clips : tab == 1 ? store.recordings : store.screenshots;
  for (const UiMedia& item : source)
    if (shared_item(item)) return true;
  return false;
}

// Keep the last row when the bumpers take focus to another pane.
TrayZone zone = TrayZone::run;
int saves_cursor = 0;

// Move focus into the child first. Otherwise a later child submitting the old navigation
// ID cancels SetKeyboardFocusHere, e.g. when going back from Recent to Run.
void focus_tray_item(int offset = 0) {
  ImGui::SetWindowFocus();
  ImGui::SetKeyboardFocusHere(offset);
}

// A save plays in the viewer of BuffrX itself (never the machine's default player): in the main panel's preview, the same
// place a screenshot opens.
void open_save(ViewEnv& env, const UiMedia& item) {
  // The viewer pages through what the tab could show, so a left or right never lands on a hidden shared file.
  std::vector<UiMedia> list;
  const std::vector<UiMedia>& source =
      item.clip ? (item.recording ? env.store.recordings : env.store.clips) : env.store.screenshots;
  for (const UiMedia& save : source)
    if (!shared_item(save)) list.push_back(save);
  open_preview(env, item, list);
  env.panel.preview_from_compact = true;
  env.shell.show("main");
}

// One save: its picture (a click plays it), what it is and when, and the things to do with it. `w` is the row's width.
void recent_row(ViewEnv& env, const UiMedia& item, int index, float w, float row_h, int64_t now, bool jumping) {
  UiStore& store = env.store;
  const Palette& p = pal();
  ImGui::PushID(item.file.c_str());
  const ImVec2 min = ImGui::GetCursorScreenPos();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const bool current = zone == TrayZone::recent && index == saves_cursor;
  // The hover lights the whole row, so the words and the gap beside the picture read as part of the same click target.
  const bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(min, ImVec2(min.x + w, min.y + row_h));
  if (current || hovered) {
    draw->AddRectFilled(ImVec2(min.x - px(4), min.y - px(3)), ImVec2(min.x + w + px(2), min.y + row_h + px(3)), p.raised);
  }
  // The picture gives way before the words do when the window is narrow.
  const ImVec2 thumb_size(std::round(std::clamp(w * 0.3f, px(50), px(63))), row_h);
  // The whole row plays it, not the square alone. The buttons on the right are submitted over this one and take the click
  // where they sit.
  if (jumping && current) focus_tray_item();
  ImGui::SetNextItemAllowOverlap();
  if (ImGui::InvisibleButton("play", ImVec2(w, row_h), ImGuiButtonFlags_EnableNav)) {
    zone = TrayZone::recent;
    saves_cursor = index;
    open_save(env, item);
  }
  const bool row_focused = !jumping && ImGui::IsItemFocused();
  if (row_focused) {
    saves_cursor = index;
  }
  draw_focus_ring(draw, min, ImVec2(min.x + w, min.y + row_h), row_focused);
  if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  tooltip(tr("Play"));
  thumbnail(env, item, min, thumb_size, 0);
  const bool lit = hovered || current || item.file == store.newest;
  const float lit_t = anim_to(ImGui::GetID("lit"), lit ? 1.0f : 0.0f, kRateState);
  draw->AddRect(min, ImVec2(min.x + thumb_size.x, min.y + thumb_size.y), mix(p.line, p.accent, lit_t), 0, 0, 1.0f + (px(2) - 1.0f) * lit_t);

  const float buttons = px(72);
  const float text_x = min.x + thumb_size.x + px(8);
  const float text_w = std::max(px(24), min.x + w - buttons - px(6) - text_x);
  // The two lines sit centred against the picture; a narrow window keeps the time whole and drops the size, never half a number.
  const float block = fonts().label->LegacySize + ImGui::GetStyle().ItemSpacing.y + fonts().tiny->LegacySize;
  ImGui::SetCursorScreenPos(ImVec2(text_x, min.y + std::floor((row_h - block) / 2)));
  ImGui::BeginGroup();
  // The name is the row's own (a rename shows here), without the file's stamp: the line under it says when.
  const std::string title = (item.clip ? format_duration(item.duration) + " " : std::string()) + short_title(item.name);
  text_ellipsis(fonts().label, p.ink, title, text_w);
  const std::string when = format_when(item.mtime, now, true);
  const std::string meta = when + " \xC2\xB7 " + format_bytes(static_cast<double>(item.size));
  text_ellipsis(fonts().tiny, p.muted, text_width(fonts().tiny, meta) <= text_w ? meta : when, text_w);
  ImGui::EndGroup();
  ImGui::SetCursorScreenPos(ImVec2(min.x + w - buttons, min.y + (row_h - px(24)) / 2));
  if (icon_button("##edit", "scissors", tr("Edit (E)"), false, 24, 12)) open_editor(env, {item.file});
  ImGui::SameLine(0, 0);
  // The sheet needs room for its picture and buttons, so it opens in the panel; only one window exists at a time, and the
  // panel draws it.
  if (icon_button("##share", "share", tr("Share (S)"), false, 24, 12)) open_share(env, item);
  ImGui::SameLine(0, 0);
  if (icon_button("##reveal", "folder", tr("Show in folder"), false, 24, 12))
    run_media_action(env, "reveal", item,
                     item.clip ? (item.recording ? store.recordings : store.clips) : store.screenshots);
  // The row is one item to the list's clipper, whatever was placed inside it.
  ImGui::SetCursorScreenPos(min);
  ImGui::Dummy(ImVec2(w, row_h));
  ImGui::PopID();
}

// The hint bar's keys, the focused part's own, most useful first. They are laid out at the width the window has, so a resize wraps
// them instead of leaving the last ones out.
struct TrayHint {
  const char* key;
  const char* word;
};
const TrayHint kRunHints[] = {{"tab", N_("next")}, {"\xE2\x86\x91\xE2\x86\x93", N_("move")}, {"enter", N_("select")},
                              {"b", N_("buffer")}, {"m", N_("mic")}};
const TrayHint kBufferHints[] = {{"tab", N_("next")}, {"enter", N_("select")}, {"b", N_("buffer")}};
const TrayHint kSaveHints[] = {{"tab", N_("next")}, {"\xE2\x86\x91\xE2\x86\x93", N_("move")}, {"\xE2\x86\x90\xE2\x86\x92", N_("tabs")},
                               {"enter", N_("select")}, {"e", N_("edit")}, {"s", N_("share")}};
constexpr int kRunHintCount = static_cast<int>(sizeof(kRunHints) / sizeof(TrayHint));
constexpr int kBufferHintCount = static_cast<int>(sizeof(kBufferHints) / sizeof(TrayHint));
constexpr int kSaveHintCount = static_cast<int>(sizeof(kSaveHints) / sizeof(TrayHint));

float hint_key_width(const TrayHint& hint) {
  return text_width(fonts().strong, hint.key) * fonts().small->LegacySize / fonts().strong->LegacySize;
}
float hint_width(const TrayHint& hint) { return hint_key_width(hint) + px(5) + text_width(fonts().small, tr(hint.word)); }
// The gap between hints at this width: the widest list always stays on one line, so a narrow window closes the gaps (to a floor)
// instead of wrapping or dropping a hint.
float hint_gap(const TrayHint* hints, int count, float available) {
  float sum = 0;
  for (int i = 0; i < count; ++i) sum += hint_width(hints[i]);
  const float gaps = static_cast<float>(count > 1 ? count - 1 : 1);
  return ImClamp((available - sum) / gaps, px(2), px(6));
}

}  // namespace

void draw_tray(ViewEnv& env) {
  UiStore& store = env.store;
  const Json& status = store.status;
  timeline_notices(store);  // a writer state change is said once, by whichever window is open
  const Palette& p = pal();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float frame = px(2);
  draw->AddRectFilled(ImVec2(0, 0), display, p.canvas);
  draw->AddRect(ImVec2(frame / 2, frame / 2), ImVec2(display.x - frame / 2, display.y - frame / 2), p.accent, 0, 0, frame);
  const float gap = px(kGap), side = frame + gap;
  const float inner_w = display.x - side * 2;
  // A short window tightens the run list and the gaps between panes, so the saves keep room to scroll in.
  const bool tight = display.y < px(590);
  const float pane_gap = tight ? px(6) : gap;

  const std::string state = !store.connected ? "disconnected" : status["buffer_state"].as_string("off");
  const bool on = state == "on";
  const bool buffer_busy = !store.connected || state == "stopping";
  const PadFrame& pad = env.panel.pad;
  const auto keys_free = [&] {
    return !env.panel.buffer_stop_open && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
           !ImGui::GetIO().WantTextInput;
  };
  // ImGui resolves a focus request on its next pass. Ignore the old item's focus until then,
  // and submit the destination before drawing it so A and the highlight always use the same row.
  const bool change_zone = pad.lb != pad.rb && keys_free();
  const bool change_tab = pad.lt != pad.rt && keys_free();
  const bool jumping = change_zone || change_tab || (ImGui::IsWindowAppearing() && keys_free());
  if (change_tab) {
    saves_tab = (saves_tab + (pad.rt ? 1 : 2)) % 3;
    saves_cursor = 0;
    zone = TrayZone::recent;
  } else if (change_zone) {
    zone = tray_step(zone, pad.lb, !buffer_busy);
  } else if (jumping && zone == TrayZone::buffer && buffer_busy) {
    zone = TrayZone::run;
  }
  if (change_zone || change_tab) ImGui::SetNavCursorVisible(true);
  const auto follow_focus = [&](TrayZone pane) {
    if (!jumping && ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows)) zone = pane;
  };
  // Games only: the buffer is wanted and waits for a game. It is not "off" - the switch is on and says what it waits for.
  const buffrx::GameOnlyShow games = game_only_state(status, store.config);
  const bool waiting = games == buffrx::GameOnlyShow::waiting;

  // Header. The empty part of it drags the window; the buttons do not.
  const float header = px(34);
  env.shell.drag_area(ImVec2(0, 0), ImVec2(display.x - px(128), header));
  // The icon alone: what the buffer is doing is in its own pane, and a status word up here only said it twice.
  draw_app_icon(draw, ImVec2(side + px(15), frame + header / 2), px(15));
  const bool recording = status["recording"].as_bool();
  // The microphone's mute, beside the buffer's switch while something is capturing (M from the keyboard).
  const bool mic_enabled = store.config["mic_enabled"].as_bool(), mic_muted = store.config["mic_muted"].as_bool();
  const bool mic_silent = !mic_enabled || mic_muted;
  const auto toggle_mic = [&] {
    Json patch = Json::object();
    if (mic_enabled) {
      patch.set("mic_muted", Json(!mic_muted));
    } else {
      patch.set("mic_enabled", Json(true));
      patch.set("mic_muted", Json(false));
    }
    store.set_config(patch);
  };
  // Pin, expand, minimize to the tray, close: the quick panel is an ordinary window until it is pinned.
  const std::string update_text = update_state_text(env);
  const bool update_offered = !update_text.empty();
  if (update_offered) {
    put_text(draw, fonts().label, fonts().label->LegacySize,
                  ImVec2(side + px(32), frame + (header - fonts().label->LegacySize) / 2), p.accent,
                  update_text.c_str());
  }
  const bool can_pin = env.shell.can_pin();
  const float buttons_w = px(can_pin ? 112 : 84);
  ImGui::SetCursorScreenPos(ImVec2(display.x - side - buttons_w, frame + (header - px(28)) / 2));
  if (can_pin) {
    if (icon_button("##pin", "pin", env.shell.pinned() ? tr("Unpin") : tr("Keep on top"),
                    env.shell.pinned(), 28, 14)) {
      env.shell.set_pinned(!env.shell.pinned());
    }
    env.shell.no_drag(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    ImGui::SameLine(0, 0);
  }
  if (icon_button("##open", "expand", tr("Expand BuffrX"), false, 28, 14)) {
    env.shell.show("main");
    env.shell.close_window();
  }
  env.shell.no_drag(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
  ImGui::SameLine(0, 0);
  if (icon_button("##minimise", "minus", per_system(tr("Minimize to the tray"), tr("Hide BuffrX")), false, 28, 14)) env.shell.close_window();
  env.shell.no_drag(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
  ImGui::SameLine(0, 0);
  if (icon_button("##close", "close", tr("Close (Esc)"), false, 28, 14, true)) env.shell.close_window();
  env.shell.no_drag(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());

  // The hint bar is one row at every width: the gaps close before anything wraps or drops.
  const float hints_x = side + px(2);
  // The update badge sits at the far right of this bar; the hints stop short of it instead of running under it.
  const float hints_right = display.x - side - px(2) - (update_offered ? px(30) : 0.0f);
  const float hints_h = px(26);
  ImGui::SetCursorScreenPos(ImVec2(side, frame + header + px(2)));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), pane_gap));
  // A scrollbar for a work area shorter than the panes need: 470 design units are 1128 pixels at 200%, more than a laptop's
  // work area has. Without it the last panes were simply clipped. The wheel does not move it (the saves' list is what scrolls).
  ImGui::BeginChild("##trayscroll", ImVec2(inner_w, display.y - frame * 2 - header - px(2) - hints_h - gap), ImGuiChildFlags_NavFlattened,
                    ImGuiWindowFlags_NoScrollWithMouse);
  ImGui::Dummy(ImVec2(0, px(2)));

  // The buffer: the seconds, the switch, the ring filling in cells.
  {
    const std::string codec = lower_ascii(codec_name(store.config["codec"].as_string("h264")));
    std::string aside = on ? codec + " \xC2\xB7 " + trf("{n} fps", {{"n", std::to_string(status["capture"]["fps"].as_int())}}) : std::string();
    // The mode is named wherever the buffer is, so a buffer that waits for a game never reads as a switch that does nothing.
    if (games != buffrx::GameOnlyShow::off) aside = aside.empty() ? tr("games only") : trf("games only \xC2\xB7 {aside}", {{"aside", aside}});
    // The capture method belongs next to the buffer: a game that fell back to a window reads "window", never "hook".
    const std::string method = status["stats"]["capture_method"].as_string();
    if (on && capture_delivers(method)) aside = aside.empty() ? method : aside + " \xC2\xB7 " + method;
    begin_pane("##buffer", tr("buffer"), ImVec2(-1, 0), zone == TrayZone::buffer, aside);
    follow_focus(TrayZone::buffer);
    const float w = ImGui::GetContentRegionAvail().x;
    const double filled = status["stats"]["ring"]["filled"].as_double();
    const double seconds = store.config["buffer_seconds"].as_double(status["stats"]["ring"]["seconds"].as_double(60));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList* pane = ImGui::GetWindowDrawList();
    const std::string big = on ? format_span(filled) : state == "starting" ? "..." : waiting ? tr("waiting") : tr("off");
    // The switch as two cells, on and off, the live one filled; the seconds end where it begins.
    const float cell_h = px(22);
    const float on_w = text_width(fonts().label, tr("on")) + px(16), off_w = text_width(fonts().label, tr("off")) + px(16);
    const ImVec2 min(at.x + w - on_w - off_w, at.y + (fonts().big->LegacySize - cell_h) / 2);
    const bool show_mic = on || recording;
    pane->PushClipRect(at, ImVec2(min.x - px(show_mic ? 42 : 6), at.y + fonts().big->LegacySize + px(6)), true);
    put_text(pane, fonts().big, fonts().big->LegacySize, at, on ? p.ink : p.muted, big.c_str());
    const std::string of = on ? "/ " + format_span(seconds) : "";
    put_text(pane, fonts().body, fonts().body->LegacySize,
                  ImVec2(at.x + text_width(fonts().big, big) + px(8), at.y + fonts().big->LegacySize - fonts().body->LegacySize - px(4)),
                  p.muted, of.c_str());
    pane->PopClipRect();
    if (show_mic) {
      ImGui::SetCursorScreenPos(ImVec2(min.x - px(36), min.y + (cell_h - px(28)) / 2));
      if (icon_button("##mic", mic_silent ? "micOff" : "mic",
                      !mic_enabled ? tr("Turn the microphone on (M)") : mic_muted ? tr("Unmute the microphone (M)") : tr("Mute the microphone (M)"),
                      !mic_silent, 28, 15)) {
        toggle_mic();
      }
    }
    {
      ImGui::SetCursorScreenPos(min);
      // A buffer still waiting for its first frame can be stopped: the switch used to go dead for exactly the state a person
      // wants out of.
      if (jumping && zone == TrayZone::buffer) focus_tray_item();
      ImGui::BeginDisabled(buffer_busy);
      const bool pressed = ImGui::InvisibleButton("##switch", ImVec2(on_w + off_w, cell_h), ImGuiButtonFlags_EnableNav);
      const bool hovered = ImGui::IsItemHovered();
      const bool sw_focused = !jumping && ImGui::IsItemFocused() && !buffer_busy;
      ImGui::EndDisabled();
      draw_focus_ring(pane, min, ImVec2(min.x + on_w + off_w, min.y + cell_h), sw_focused);
      const bool lit = on || state == "starting" || waiting;
      tooltip(waiting ? tr("Waiting for a game. Press to stop.")
              : state == "starting" ? tr("Starting. Press to stop.")
              : on ? tr("Stop the buffer") : tr("Start the buffer"));
      pane->AddRectFilled(min, ImVec2(min.x + on_w, min.y + cell_h), lit ? p.accent : 0);
      pane->AddRectFilled(ImVec2(min.x + on_w, min.y), ImVec2(min.x + on_w + off_w, min.y + cell_h), lit ? 0 : p.raised);
      pane->AddRect(min, ImVec2(min.x + on_w + off_w, min.y + cell_h), hovered ? p.muted : p.line);
      put_text(pane, fonts().label, fonts().label->LegacySize, ImVec2(min.x + px(8), min.y + (cell_h - fonts().label->LegacySize) / 2),
                    lit ? p.on_accent : p.muted, tr("on"));
      put_text(pane, fonts().label, fonts().label->LegacySize,
                    ImVec2(min.x + on_w + px(8), min.y + (cell_h - fonts().label->LegacySize) / 2), lit ? p.muted : p.ink, tr("off"));
      if (pressed && !buffer_busy) toggle_buffer(env);
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + fonts().big->LegacySize + px(8)));
    cells(unpx(w), on && seconds > 0 ? static_cast<float>(filled / seconds) : 0.0f, 40, 9);
    end_pane();
  }

  // The run list: the selected row is filled with the accent; arrows move it, Enter runs it.
  // The ticker follows the standalone recording, independently of Timeline.
  const double running = recording ? status["recording_seconds"].as_double() : 0.0;
  const int item_count = 5;
  const RunItem items[item_count] = {
      {"save", "save", tr("Save clip"), "", "", "save_replay", false},
      {"quick", "history", tr("Quick clip"), "", "", "quick_clip", false},
      {"shot", "camera", tr("Screenshot"), "", "", "screenshot", false},
      {"record", record_icon(recording), record_label(recording),
       recording ? format_duration(running) : "", record_hint(recording),
       "toggle_record", recording},
      {"timeline", "film", tr("Timeline"), "", "", "view_clip", false}};
  ImGuiStorage* storage = ImGui::GetStateStorage();
  const ImGuiID selected_id = ImGui::GetID("##selected");
  int selected = storage->GetInt(selected_id, 0);
  auto run = [&](int i) {
    if (i == 0) save_clip(env);
    else if (i == 1) quick_clip(env);
    else if (i == 2) screenshot(env);
    else if (i == 3) toggle_recording(env);
    else timeline_action(env);
  };
  {
    begin_pane("##run", tr("run"), ImVec2(-1, 0), zone == TrayZone::run);
    follow_focus(TrayZone::run);
    const float w = ImGui::GetContentRegionAvail().x;
    for (int i = 0; i < item_count; ++i) {
      const RunItem& item = items[i];
      ImGui::PushID(item.id);
      const ImVec2 min = ImGui::GetCursorScreenPos();
      const float h = tight ? px(27) : px(32);
      if (jumping && zone == TrayZone::run && selected == i) focus_tray_item();
      const bool pressed = ImGui::InvisibleButton("row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
      if (!jumping && ImGui::IsItemFocused()) selected = i;
      const float press = press_t();
      if (!jumping && ImGui::IsItemHovered() && ImGui::GetIO().MouseDelta.x * ImGui::GetIO().MouseDelta.x + ImGui::GetIO().MouseDelta.y * ImGui::GetIO().MouseDelta.y > 0) {
        selected = i;
      }
      if (!item.tip.empty()) tooltip(item.tip);
      ImGui::PopID();
      ImDrawList* pane = ImGui::GetWindowDrawList();
      // The accent row is where Enter lands, so it shows only while the run list has the keyboard; otherwise a hovered row is raised.
      const bool sel = zone == TrayZone::run && selected == i;
      // The accent follows the keyboard from row to row and a hovered row warms up, instead of both switching on in one frame.
      ImGui::PushID(item.id);
      const float sel_t = tween_to(ImGui::GetID("sel"), sel ? 1.0f : 0.0f, 0.070f);
      const float hov_t = tween_to(ImGui::GetID("hov"), ImGui::IsMouseHoveringRect(min, ImVec2(min.x + w, min.y + h)) ? 1.0f : 0.0f, 0.070f);
      ImGui::PopID();
      if (hov_t > 0.0f && sel_t < 1.0f) pane->AddRectFilled(min, ImVec2(min.x + w, min.y + h), with_alpha(p.raised, hov_t * (1.0f - sel_t)));
      if (sel_t > 0.0f) pane->AddRectFilled(min, ImVec2(min.x + w, min.y + h), with_alpha(p.accent, sel_t));
      const ImU32 fg = mix(item.live ? p.rec : p.ink, p.on_accent, sel_t);
      const float glyph = px(15);
      const ImVec2 icon(min.x + px(8) + px(1) * press, min.y + (h - glyph) / 2 + px(1) * press);
      if (i == 0 && draw_save_feedback(env, pane, icon, glyph, fg)) {
      } else if (item.icon == "record") {
        // BuffrX's own recording red, the mark's own, in every theme: filled while something records, a hollow box otherwise.
        const ImVec2 corner(icon.x + px(3), icon.y + px(3));
        const ImVec2 edge(icon.x + glyph - px(3), icon.y + glyph - px(3));
        const ImU32 red = sel ? p.on_accent : kRecordRed;
        if (item.live) pane->AddRectFilled(corner, edge, red);
        else pane->AddRect(corner, edge, red, 0.0f, 0, 1.7f);
      } else {
        draw_icon(pane, item.icon, icon, glyph, fg, 1.7f, item.icon == "stop" || item.icon == "play");
      }
      const float tx = min.x + px(32);
      const std::string pad_chord = env.panel.pad_active ? store.chord(item.action, true) : std::string();
      const std::string chord = pad_chord.empty() ? store.chord(item.action) : pad_chord;
      // The key caps are the point of the row and are never dropped; the detail (a running recording's time) shows only when the
      // title, the detail and the caps all fit. Nothing is cut in half.
      const float cw = chord.empty() ? 0.0f : chord_width(chord) + px(12);
      const float title_w = text_width(fonts().strong, item.title);
      const float detail_w = item.detail.empty() ? 0.0f : px(8) + text_width(fonts().small, "\xC2\xB7 " + item.detail);
      const float room = w - px(32) - px(6);
      const bool caps = cw > 0 && title_w + cw <= room;
      const bool detail = detail_w > 0 && title_w + detail_w + (caps ? cw : 0.0f) <= room;
      pane->PushClipRect(ImVec2(tx, min.y), ImVec2(min.x + w - (caps ? cw : px(6)), min.y + h), true);
      put_text(pane, fonts().strong, fonts().strong->LegacySize, ImVec2(tx, min.y + (h - fonts().strong->LegacySize) / 2), fg, item.title.c_str());
      if (detail) {
        put_text(pane, fonts().small, fonts().small->LegacySize,
                      ImVec2(tx + title_w + px(8), min.y + (h - fonts().small->LegacySize) / 2),
                      sel ? with_alpha(p.on_accent, 0.72f) : p.muted, ("\xC2\xB7 " + item.detail).c_str());
      }
      pane->PopClipRect();
      if (caps) {
        ImGui::SetCursorScreenPos(ImVec2(min.x + w - cw + px(6), min.y + (h - px(20)) / 2));
        chord_button("##cap", chord, "", false, 20, sel);
      }
      ImGui::SetCursorScreenPos(ImVec2(min.x, min.y + h + px(1)));
      if (pressed) {
        zone = TrayZone::run;
        selected = i;
        run(i);
      }
    }
    end_pane();
  }

  // Every save, newest first. The list is its own scrolling child, so the wheel moves it and nothing else; only the rows on screen
  // are drawn and asked for a picture.
  const std::vector<const UiMedia*>* recent_ptr = nullptr;
  {
    const float remaining = std::max(px(96), ImGui::GetContentRegionAvail().y - px(1));
    begin_pane("##recent", tr("recent"), ImVec2(-1, remaining), zone == TrayZone::recent);
    follow_focus(TrayZone::recent);
    const bool focus_recent = jumping && zone == TrayZone::recent;
    // Clips, recordings and screenshots apart, each with its count, in the smallest cells the panel has; shorter words
    // only when the window is too narrow for them.
    {
      const std::string clips = trf("Clips {n}", {{"n", std::to_string(saves_of(store, 0).size())}});
      std::string recordings = trf("Recordings {n}", {{"n", std::to_string(saves_of(store, 1).size())}});
      std::string shots = trf("Screenshots {n}", {{"n", std::to_string(saves_of(store, 2).size())}});
      const float avail = ImGui::GetContentRegionAvail().x;
      const auto fit = [&] {
        return text_width(fonts().small, clips) + text_width(fonts().small, recordings) + text_width(fonts().small, shots) +
                   px(48) <=
               avail;
      };
      if (!fit()) shots = trf("Shots {n}", {{"n", std::to_string(saves_of(store, 2).size())}});
      if (!fit()) recordings = trf("Recs {n}", {{"n", std::to_string(saves_of(store, 1).size())}});
      int chosen = saves_tab;
      // The active tab is a real navigation target even when its list has no rows.
      if (focus_recent && saves_of(store, saves_tab).empty()) focus_tray_item(saves_tab);
      if (segmented("##savestab", {clips, recordings, shots}, chosen, 0.0f, 24, fonts().small, 8) && chosen != saves_tab) {
        saves_tab = chosen;
        zone = TrayZone::recent;
        saves_cursor = 0;
        list_scroll = -1000.0f;  // each tab opens at its newest
      }
      ImGui::Dummy(ImVec2(0, px(2)));
    }
    const auto& recent = saves_of(store, saves_tab);
    recent_ptr = &recent;
    int tab_direction = 1;
    const float tab_t = tab_arrival("##recent_transition", saves_tab, tab_direction);
    const ImVec2 area = ImGui::GetContentRegionAvail();
    if (recent.empty()) {
      ImDrawList* tab_draw = ImGui::GetWindowDrawList();
      const int tab_vertex = tab_draw->VtxBuffer.Size;
      const std::string message =
          has_shared(store, saves_tab)
              ? (saves_tab == 0   ? tr("Received clips are under Shared in the panel.")
                 : saves_tab == 1 ? tr("Received recordings are under Shared in the panel.")
                                  : tr("Received screenshots are under Shared in the panel."))
              : (saves_tab == 0   ? tr("No clips yet. Save clip keeps the last moments.")
                 : saves_tab == 1 ? tr("No recordings yet. Record saves one.")
                                  : tr("No screenshots yet. Screenshot takes one."));
      text_wrapped(fonts().small, p.muted, message, area.x);
      fade_since(tab_draw, tab_vertex, tab_t);
      shift_since(tab_draw, tab_vertex, px(6) * (1.0f - tab_t) * tab_direction, 0.0f);
    } else {
      const float row_h = px(41);
      const int64_t now = static_cast<int64_t>(std::time(nullptr));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
      ImGui::BeginChild("##recentlist", ImVec2(0, area.y), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollWithMouse);
      ImGui::PopStyleVar();
      smooth_scroll(px(72), true, 32.0f);
      if (env.panel.pad.scroll_y != 0.0f && ImGui::GetScrollMaxY() > 0.0f) {
        scroll_to_glide(ImGui::GetScrollY() - env.panel.pad.scroll_y * px(100));
      }
      ImDrawList* tab_draw = ImGui::GetWindowDrawList();
      const int tab_vertex = tab_draw->VtxBuffer.Size;
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), px(4)));
      // Page Up, Page Down, Home and End (read below, once nothing else wants the keys) move the list a page at a time.
      if (list_scroll != 0.0f) {
        scroll_to_glide(ImGui::GetScrollY() + list_scroll * ImGui::GetWindowHeight() * 0.9f);
        list_scroll = 0.0f;
      }
      const float w = ImGui::GetContentRegionAvail().x;
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(recent.size()), row_h + ImGui::GetStyle().ItemSpacing.y);
      // The row the keys are on is always drawn, so the list can scroll to it from anywhere.
      saves_cursor = std::clamp(saves_cursor, 0, static_cast<int>(recent.size()) - 1);
      if (focus_recent) clipper.IncludeItemByIndex(saves_cursor);
      while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
          recent_row(env, *recent[static_cast<size_t>(i)], i, w, row_h, now, jumping);
        }
      }
      ImGui::PopStyleVar();
      fade_since(tab_draw, tab_vertex, tab_t);
      shift_since(tab_draw, tab_vertex, px(6) * (1.0f - tab_t) * tab_direction, 0.0f);
      ImGui::EndChild();
    }
    end_pane();
  }
  ImGui::EndChild();
  ImGui::PopStyleVar();

  // Evaluate shortcuts against the same tab and cursor that were drawn above.
  const auto& recent = *recent_ptr;
  const int saves_count = static_cast<int>(recent.size());
  if (keys_free()) {
    const auto pressed = [](ImGuiKey key) { return ImGui::IsKeyPressed(key); };
    // E and S (keyboard) or X and Y (controller) act on the selected save, or the newest from the run list.
    const bool in_recent = zone == TrayZone::recent;
    const UiMedia* target = saves_count == 0 ? nullptr : recent[static_cast<size_t>(in_recent ? saves_cursor : 0)];
    if (target && (pressed(ImGuiKey_E) || (in_recent && pad.x))) open_editor(env, {target->file});
    if (target && (pressed(ImGuiKey_S) || (in_recent && pad.y))) open_share(env, *target);
    if (pad.menu) {
      env.shell.show("main");
      env.shell.close_window();
    }
    if (pressed(ImGuiKey_B)) toggle_buffer(env);
    if (pressed(ImGuiKey_M) && (on || recording)) toggle_mic();
    if (pressed(ImGuiKey_Escape) || (pad.b && !ImGui::IsAnyItemActive())) env.shell.close_window();
  }
  storage->SetInt(selected_id, selected);

  // The hint bar: which keys or controller buttons do what.
  static const TrayHint kPadRunHints[] = {{"ls/dpad", N_("move")}, {"a", N_("run")}, {"lb/rb", N_("zone")}, {"menu", N_("expand")}, {"b", N_("close")}};
  static const TrayHint kPadBufferHints[] = {{"a", N_("toggle")}, {"lb/rb", N_("zone")}, {"menu", N_("expand")}, {"b", N_("close")}};
  static const TrayHint kPadSaveHints[] = {{"a", N_("play")}, {"lb/rb", N_("zone")}, {"lt/rt", N_("tabs")}, {"x", N_("edit")}, {"y", N_("share")}};
  static const TrayHint kPadEmptyHints[] = {{"lb/rb", N_("zone")}, {"lt/rt", N_("tabs")}, {"menu", N_("expand")}, {"b", N_("close")}};
  const float top = display.y - frame - hints_h;
  draw->AddRectFilled(ImVec2(frame, top), ImVec2(display.x - frame, display.y - frame), p.surface);
  draw->AddLine(ImVec2(frame, top), ImVec2(display.x - frame, top), p.line);
  // The keys of the focused part, most useful first, on one line at every width.
  const bool pad_connected = store.hotkeys["controllers"].as_int(0) > 0;
  const bool pad_hints = env.panel.pad_active || (pad_connected && !env.panel.kb_active);
  const bool run_zone = zone == TrayZone::run, buffer_zone = zone == TrayZone::buffer;
  const TrayHint* hints = pad_hints ? (run_zone ? kPadRunHints : buffer_zone ? kPadBufferHints : kPadSaveHints)
                                    : (run_zone ? kRunHints : buffer_zone ? kBufferHints : kSaveHints);
  int hint_count = pad_hints ? (run_zone ? 5 : buffer_zone ? 4 : 5)
                             : (run_zone ? kRunHintCount : buffer_zone ? kBufferHintCount : kSaveHintCount);
  if (pad_hints && zone == TrayZone::recent && recent.empty()) {
    hints = kPadEmptyHints;
    hint_count = static_cast<int>(std::size(kPadEmptyHints));
  }
  // The update badge takes room from a narrow bar: the last hint goes rather than running under it.
  const auto hints_need = [&] {
    float need = px(2) * static_cast<float>(hint_count - 1);
    for (int h = 0; h < hint_count; ++h) need += hint_width(hints[h]);
    return need;
  };
  while (hint_count > 1 && hints_need() > hints_right - hints_x) --hint_count;
  const float hint_step = hint_gap(hints, hint_count, hints_right - hints_x);
  const float ty = top + (hints_h - fonts().small->LegacySize) / 2;
  float x = hints_x;
  for (int h = 0; h < hint_count; ++h) {
    const TrayHint& hint = hints[h];
    put_text(draw, fonts().strong, fonts().small->LegacySize, ImVec2(x, ty), p.accent, hint.key);
    x += hint_key_width(hint) + px(5);
    put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(x, ty), p.muted, tr(hint.word));
    x += text_width(fonts().small, tr(hint.word)) + hint_step;
  }
  // The update badge lives in the bottom-right corner of the quick panel, so it stays put at every size and
  // never competes with the window buttons.
  if (update_offered) {
    const float badge = px(22);
    ImGui::SetCursorScreenPos(ImVec2(display.x - side - badge, top + (hints_h - badge) / 2));
    update_badge(env, true);
  }
  // The share sheet and the other dialogs open here, over the quick panel: no need to expand it first.
  media_dialogs(env);
  draw_toasts(store, ImVec2(display.x - side, top - gap), std::min(300.0f, unpx(inner_w)));
}

}  // namespace bx::ui
