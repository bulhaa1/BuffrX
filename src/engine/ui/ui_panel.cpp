// The panel: Rewind's two columns (the buffer, actions and options on the left, the library on the
// right) over one status strip, Settings in the same window, the screenshot preview. Every area is a
// pane on the ground, with the gaps between them showing; the buffer's pane holds the focus border.
// The quick panel is the tray panel: there is one small interface, not two.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <set>

#include "../themes.h"
#include "imgui_internal.h"
#include "ui_library_math.h"
#include "ui_widgets.h"
#include "misc/cpp/imgui_stdlib.h"
#include "ui_parts.h"
#include "ui_window_math.h"

namespace bx::ui {

void draw_settings(ViewEnv& env, float height);  // ui_settings.cpp
void draw_live_timeline(ViewEnv& env);           // ui_live.cpp
void draw_audio(ViewEnv& env, ImVec2 size);      // ui_live.cpp

namespace {

using namespace parts;

int64_t now_unix() { return static_cast<int64_t>(std::time(nullptr)); }

constexpr float kGap = 8;  // between panes, and between the panes and the window's edge
constexpr uint32_t kGameChoicesPeriodMs = 1000;

// ---------------------------------------------------------------- the deck

// One row of the run list: an icon, the action, what it does, and its chord at the right (which
// rebinds). The primary action is the selected row: filled with the accent.
void action_row(ViewEnv& env, const char* id, const std::string& icon, const std::string& title, const std::string& detail,
                const std::string& tone, bool busy, const std::string& hotkey_action, const std::function<void()>& run,
                bool focused) {
  const Palette& p = pal();
  ImGui::PushID(id);
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float w = ImGui::GetContentRegionAvail().x, h = px(32);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const bool primary = tone == "primary", recording = tone == "record";
  // Every row is a box of its own, the way the reference sets them: a filled one for the main action, an outline for
  // the rest.
  // A code-less row has no chord to draw, and no "set" cap that would open the recorder for one.
  // The chord in use: the keyboard's, or the pad's when only that is set (so a pad-only binding does not
  // read as an empty one) or when a pad is moving the panel. The chip opens the recorder on the input it shows; the modal can swap it.
  const std::string key_chord = hotkey_action.empty() ? std::string() : env.store.chord(hotkey_action);
  const std::string pad_chord = hotkey_action.empty() ? std::string() : env.store.chord(hotkey_action, true);
  const bool pad_only = (key_chord.empty() || env.panel.pad_active) && !pad_chord.empty();
  const std::string chord = pad_only ? pad_chord : key_chord;
  const float chord_w = hotkey_action.empty() ? 0.0f : chord_width(chord);
  const float button_w = w - chord_w - px(18);
  ImGui::BeginDisabled(busy);
  const bool pressed = ImGui::InvisibleButton("row", ImVec2(button_w, h), ImGuiButtonFlags_EnableNav);
  if (env.panel.nav_to == id) ImGui::FocusItem();
  const bool hovered = ImGui::IsItemHovered();
  const bool item_focused = focused || item_focus_visible();
  const float hover = anim_item(hovered || item_focused ? 1.0f : 0.0f, kRateHover);
  // B1: a pressed row sinks a pixel and shades while it is held (press_t); the release settles.
  const float press = press_t();
  ImGui::EndDisabled();
  const ImVec2 max(pos.x + w, pos.y + h);
  if (press > 0.0f) draw->AddRectFilled(pos, max, with_alpha(p.canvas, 0.22f * press));
  if (primary) {
    draw->AddRectFilled(pos, max, mix(p.accent, mix(p.accent, p.ink, 0.22f), hover));
  } else {
    // The hover is a clear step up: the row fills with a wash of the accent, its frame turns accent, and a bar grows in at its left.
    if (hover > 0.0f) draw->AddRectFilled(pos, max, mix(p.surface, mix(p.raised, p.accent, 0.14f), hover));
    draw->AddRect(pos, max, mix(p.line_strong, p.accent, hover), 0.0f, 0, px(1.5f));
    if (hover > 0.0f) draw->AddRectFilled(pos, ImVec2(pos.x + px(3) * hover, max.y), p.accent);
  }
  if (primary && button_w > px(120)) {
    // Three leaning bars, drawn whole and cut by the row's own edges, in the on-accent ink so they read on every theme.
    const float lean = h * 0.5f, bar = px(5), step = px(11);
    const float right = pos.x + button_w - px(30);
    const ImU32 stripe = with_alpha(p.on_accent, 0.26f + 0.2f * hover);
    draw->PushClipRect(pos, ImVec2(pos.x + button_w, max.y), true);
    for (int i = 0; i < 3; ++i) {
      const float x = right - step * static_cast<float>(i);
      draw->AddQuadFilled(ImVec2(x + lean, pos.y), ImVec2(x + lean + bar, pos.y), ImVec2(x + bar, max.y), ImVec2(x, max.y), stripe);
    }
    draw->PopClipRect();
  }
  // The keyboard/controller focus ring wears the panes' 2 px accent border.
  draw_focus_ring(draw, pos, ImVec2(pos.x + w, pos.y + h), item_focused);
  const ImU32 fg = primary ? p.on_accent : recording ? p.rec : p.ink;
  const ImU32 sub = primary ? with_alpha(p.on_accent, 0.72f) : p.muted;
  const float glyph = px(16);
  const ImVec2 icon_at(pos.x + px(10) + px(1) * press, pos.y + (h - glyph) / 2 + px(1) * press);
  // When the action is done the icon reads as a check and fades back after 900 ms.
  static std::unordered_map<ImGuiID, bool> row_busy;
  static std::unordered_map<ImGuiID, double> row_done;
  const ImGuiID row_id = ImGui::GetID("row");
  const double now_s = anim_detail::wall_seconds();
  bool& was_busy = row_busy[row_id];
  if (was_busy && !busy) row_done[row_id] = now_s;
  was_busy = busy;
  const auto done_it = row_done.find(row_id);
  const double since_done = done_it == row_done.end() ? 10.0 : now_s - done_it->second;
  const bool checked = !busy && since_done < 0.9;
  if (busy && !primary) {
    const float t = static_cast<float>(std::fmod(now_s * 1.2, 1.0));
    const float bar = button_w * 0.3f;
    draw->PushClipRect(pos, ImVec2(pos.x + button_w, max.y), true);
    draw->AddRectFilled(ImVec2(pos.x - bar + (button_w + bar) * t, max.y - px(2)), ImVec2(pos.x + (button_w + bar) * t, max.y), primary ? p.on_accent : p.accent);
    draw->PopClipRect();
    anim_touch_slow();
  }
  if (primary && draw_save_feedback(env, draw, icon_at, glyph, fg)) {
  } else if (busy) {
    spinner(draw, ImVec2(icon_at.x + glyph / 2, icon_at.y + glyph / 2), px(6), fg);
  } else if (!primary && checked) {
    const float fade = since_done < 0.5 ? 1.0f : 1.0f - ease_in(static_cast<float>((since_done - 0.5) / 0.4));
    draw_icon(draw, "check", icon_at, glyph, with_alpha(fg, fade), 1.7f);
    anim_touch_slow();
  } else if (icon == "record") {
    // The same mark the quick panel draws: BuffrX's own red in every theme, filled while something records and a hollow box
    // otherwise, so the two windows say one thing the same way.
    const ImVec2 corner(icon_at.x + px(3), icon_at.y + px(3));
    const ImVec2 edge(icon_at.x + glyph - px(3), icon_at.y + glyph - px(3));
    const ImU32 red = kRecordRed;
    if (recording) draw->AddRectFilled(corner, edge, red);
    else draw->AddRect(corner, edge, red, 0.0f, 0, 1.7f);
  } else {
    draw_icon(draw, icon, icon_at, glyph, fg, 1.7f, icon == "stop" || icon == "play");
  }
  const float tx = pos.x + px(36);
  const float detail_w = text_width(fonts().small, detail);
  const float detail_x = std::max(tx + text_width(fonts().strong, title) + px(16), pos.x + button_w - detail_w);
  draw->PushClipRect(ImVec2(tx, pos.y), ImVec2(pos.x + button_w, pos.y + h), true);
  put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(tx, pos.y + (h - fonts().strong->LegacySize) / 2), fg, title.c_str());
  put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(detail_x, pos.y + (h - fonts().small->LegacySize) / 2), sub,
                detail.c_str());
  draw->PopClipRect();
  if (!hotkey_action.empty()) {
    ImGui::SetCursorScreenPos(ImVec2(pos.x + w - chord_w - px(8), pos.y + (h - px(20)) / 2));
    const std::string tip = pad_only ? trf("Change the controller hotkey: {action}", {{"action", hotkey_label(hotkey_action)}})
                                     : trf("Change the hotkey: {action}", {{"action", hotkey_label(hotkey_action)}});
    if (chord_button("##chord", chord, tip, true, 20, primary)) {
      env.panel.recording = hotkey_action;
      // Open on the input the chip shows: a row bound only on a pad should not ask for a key first.
      env.panel.recorder_controller = pad_only;
    }
  }
  ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + h + px(3)));
  ImGui::PopID();
  if (pressed && run) run();
}

// The buffer length: preset chips, then a field for a custom one. Returns the field's box, so the row below can centre
// its control under it.
ImVec2 limit_picker(ViewEnv& env, const char* id, float cell) {
  ImGui::PushID(id);
  const int seconds = static_cast<int>(env.store.config["buffer_seconds"].as_int(60));
  auto commit = [&](int value) {
    const int clamped = clamp_buffer_seconds(value);
    if (clamped != seconds) set(env, "buffer_seconds", Json(clamped));
  };
  const std::vector<int> chips = limit_chips(seconds);
  // A fifth chip (a custom value such as 10m) tightens the cells and custom field so the row still fits beside Quick clip.
  const bool compact = chips.size() > 4;
  std::vector<std::string> labels;
  int selected = -1;
  for (size_t i = 0; i < chips.size(); ++i) {
    labels.push_back(format_span(chips[i]));
    if (chips[i] == seconds) selected = static_cast<int>(i);
  }
  int chosen = selected;
  if (segmented("##chips", labels, chosen, compact ? 36.0f : cell, 24, fonts().small) && chosen >= 0)
    commit(chips[static_cast<size_t>(chosen)]);
  ImGui::SameLine(0, px(compact ? 4 : 8));
  // A custom length: type it, or step by five seconds. It is exactly as tall as the chips beside it.
  ImGuiStorage* storage = ImGui::GetStateStorage();
  static std::string draft;
  const ImGuiID editing_id = ImGui::GetID("editing");
  if (!storage->GetBool(editing_id)) draft = std::to_string(seconds);
  const ImVec2 field = ImGui::GetCursorScreenPos();
  ImGui::PushFont(fonts().small);
  const float field_box = compact ? 42.0f : 46.0f;
  ImGui::SetNextItemWidth(px(field_box));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, pal().canvas);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                      ImVec2(px(compact ? 4 : 8), (px(24) - fonts().small->LegacySize) * 0.5f));
  ImGui::InputText("##custom", &draft, ImGuiInputTextFlags_CharsDecimal);
  const float field_w = ImGui::GetItemRectSize().x;
  storage->SetBool(editing_id, ImGui::IsItemActive());
  if (ImGui::IsItemDeactivatedAfterEdit()) commit(draft.empty() ? seconds : std::atoi(draft.c_str()));
  if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_UpArrow)) commit(seconds + 5);
  if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_DownArrow)) commit(seconds - 5);
  ImGui::PopStyleVar();
  ImGui::PopStyleColor();
  ImGui::PopFont();
  tooltip(tr("Custom buffer length in seconds. Up and Down step by five."));
  // The unit rides the field's own centre line, so the whole row keeps one baseline.
  ImGui::SetCursorScreenPos(
      ImVec2(field.x + field_w + px(compact ? 2 : 4), field.y + (px(24) - fonts().small->LegacySize) * 0.5f));
  text(fonts().small, pal().muted, tr("s"));
  ImGui::PopID();
  return ImVec2(field.x, field_w);
}

// A heading's info, as a card rather than a line running across the screen: the title says what is described, the body
// says what it does and what it leaves alone. `IsItemHovered` refers to the control before it.
void info_card(const char* title, const char* body, float wrap = px(270)) {
  if (!ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) return;
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(12), px(9)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().raised);
  ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
  ImGui::BeginTooltip();
  ImGui::PushFont(fonts().strong);
  ImGui::TextUnformatted(drawn(title).c_str());
  ImGui::PopFont();
  ImGui::PushStyleColor(ImGuiCol_Text, pal().muted);
  ImGui::PushFont(fonts().small);
  unformatted_wrapped(body, wrap - ImGui::GetCursorPosX());
  ImGui::PopFont();
  ImGui::PopStyleColor();
  ImGui::EndTooltip();
  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar();
}

// Performance mode's switch, drawn as the quick panel's buffer switch: three cells, OFF, AUTO and ON, the live one
// filled. The heading's info icon says what the modes do; the switch itself says only why it is locked.
float performance_cell_width(const char* label) { return text_width(fonts().label, label) + px(16); }
float performance_switch_width() {
  return performance_cell_width(tr("off")) + performance_cell_width(tr("auto")) + performance_cell_width(tr("on"));
}

void performance_control(ViewEnv& env) {
  const Json& status = env.store.status;
  const std::string when = env.store.config["performance_when"].as_string("off");
  const int chosen = when == "games" ? 1 : when == "always" ? 2 : 0;
  const Palette& p = pal();
  const float cell_h = px(22);
  const float widths[3] = {performance_cell_width(tr("off")), performance_cell_width(tr("auto")), performance_cell_width(tr("on"))};
  const float w = widths[0] + widths[1] + widths[2];
  const ImVec2 at = ImGui::GetCursorScreenPos();
  ImGui::PushID("performance");
  // Rebuilding the encoder behind the switch cuts a running recording in two, so the switch waits for it (and for a rebuild in progress).
  const bool locked = !env.store.connected || status["rebuilding"].as_bool(false) || status["recording"].as_bool(false);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const char* labels[3] = {tr("off"), tr("auto"), tr("on")};
  const char* values[3] = {"off", "games", "always"};
  const char* ids[3] = {"##perf_off", "##perf_auto", "##perf_on"};
  float x = at.x;
  bool any_hovered = false;
  ImGui::BeginDisabled(locked);
  for (int i = 0; i < 3; ++i) {
    const float x1 = x + widths[i];
    ImGui::SetCursorScreenPos(ImVec2(x, at.y));
    const bool cell_pressed = ImGui::InvisibleButton(ids[i], ImVec2(widths[i], cell_h), ImGuiButtonFlags_EnableNav);
    const bool cell_hovered = ImGui::IsItemHovered();
    const bool cell_focused = item_focus_visible() && !locked;
    any_hovered = any_hovered || cell_hovered;
    draw->AddRectFilled(ImVec2(x, at.y), ImVec2(x1, at.y + cell_h),
                        chosen == i ? p.accent : (cell_hovered || cell_focused) ? p.raised : p.canvas);
    if (i > 0) draw->AddLine(ImVec2(x, at.y), ImVec2(x, at.y + cell_h), p.line);
    put_text(draw, fonts().label, fonts().label->LegacySize, ImVec2(x + px(8), at.y + (cell_h - fonts().label->LegacySize) / 2),
                  chosen == i ? p.on_accent : (cell_hovered || cell_focused) ? p.ink : p.muted, labels[i]);
    draw_focus_ring(draw, ImVec2(x, at.y), ImVec2(x1, at.y + cell_h), cell_focused);
    if (cell_pressed && !locked && i != chosen) set(env, "performance_when", Json(values[i]));
    x = x1;
  }
  ImGui::EndDisabled();
  draw->AddRect(at, ImVec2(at.x + w, at.y + cell_h), any_hovered ? p.muted : p.line);
  if (status["recording"].as_bool(false) && any_hovered)
    tooltip(tr("Stop the recording to change this: the encoder is rebuilt, which would cut the recording in two."));
  ImGui::SetCursorScreenPos(at);
  ImGui::Dummy(ImVec2(w, cell_h));
  ImGui::PopID();
}

// The length a quick clip really keeps: one of the offered lengths the buffer can keep; 0 when the buffer is shorter
// than all of them.
int quick_seconds_now(const ViewEnv& env) {
  const QuickClipRow row = quick_clip_row(static_cast<int>(env.store.config["quick_clip_seconds"].as_int(20)),
                                          static_cast<int>(env.store.config["buffer_seconds"].as_int(60)));
  return row.selected >= 0 ? row.values[static_cast<size_t>(row.selected)] : 0;
}

void quick_picker(ViewEnv& env, float width = 132.0f, bool strong = false) {
  const int buffer = static_cast<int>(env.store.config["buffer_seconds"].as_int(60));
  const int configured = static_cast<int>(env.store.config["quick_clip_seconds"].as_int(20));
  // A quick clip never exceeds the buffer, and is always one of the offered lengths. The row greys the lengths the buffer
  // cannot keep instead of hiding them, and a length that no longer fits has already fallen to the closest one at or
  // below the buffer (the engine does that once, so the hotkey and the tray say the same).
  const QuickClipRow row = quick_clip_row(configured, buffer);
  std::vector<std::string> labels;
  for (int value : row.values) labels.push_back(trn("{n} second", "{n} seconds", value));
  const bool any = std::find(row.unavailable.begin(), row.unavailable.end(), false) != row.unavailable.end();
  int selected = row.selected;
  if (select("##quick", labels, selected, width, !any, {}, strong, {}, false, row.unavailable)) {
    set(env, "quick_clip_seconds", Json(row.values[static_cast<size_t>(selected)]));
  }
  // The length only: the action and its chord live on the row above and in Settings > Hotkeys.
  tooltip(row.selected >= 0 ? trn("Saves the last {n} second of play.", "Saves the last {n} seconds of play.", quick_seconds_now(env))
                            : any ? tr("Choose how much of the buffer a quick clip keeps.")
                                  : trn("The buffer must be longer than {n} second for a quick clip.", "The buffer must be longer than {n} seconds for a quick clip.", row.values.front()));
}

void welcome(ViewEnv& env) {
  if (env.panel.welcomed) return;
  // The guide has done its job once there is a clip: it was written for the first save. A replay from the help sheet stays.
  if (!env.panel.guide_replay && env.store.library_loaded && (!env.store.clips.empty() || !env.store.recordings.empty())) {
    env.panel.welcomed = true;
    env.panel.deck_fill_ready = false;
    env.shell.save_layout();
    return;
  }
  auto keys_of = [&](const char* action, const char* fallback) {
    std::string keys = env.store.chord(action);
    std::string pad = env.store.chord(action, true);
    const std::string nice_pad = pad.empty() ? std::string() : format_pad_combo(pad);
    if (keys.empty() && nice_pad.empty()) return std::string(fallback);
    if (keys.empty()) return nice_pad;
    if (nice_pad.empty()) return keys;
    return keys + " (" + nice_pad + ")";
  };
  const std::string folder = env.store.config["clips_dir"].as_string(per_system("Videos\\BuffrX", "Videos/BuffrX"));
  const std::string length = format_span(static_cast<int>(env.store.config["buffer_seconds"].as_double(60)));
  const std::vector<std::pair<std::string, std::string>> steps = {
      {tr("Welcome to BuffrX"),
       tr("Always-ready replay buffer, Timeline, editor and peer-to-peer sharing. No account, no cloud upload, nothing leaves your PC unless you share it.")},
      {tr("Save a clip anytime"),
       trf("Press {keys} in any game to save the last {length}. Clips file automatically by game in {folder}.",
           {{"keys", keys_of("save_replay", "Alt+1")}, {"length", length}, {"folder", file_name(folder).empty() ? folder : file_name(folder)}})},
      {per_system(tr("Expand notification cards"), tr("Use the notification")),
       trf(per_system(N_("When a save card pops up, press {keys} to preview, star, copy or share right over your game without alt-tabbing."),
                      N_("Share, copy or star a clip from its notification, or press {keys} to play it in BuffrX.")),
           {{"keys", keys_of("expand_notification", "Alt+C")}})},
      {tr("Record, screenshot & Timeline"),
       trf("{record} records, {shot} takes a screenshot, and {timeline} opens Timeline to scrub back through recent play.", {{"record", keys_of("toggle_record", "Alt+3")}, {"shot", keys_of("screenshot", "Alt+2")}, {"timeline", keys_of("view_clip", "Alt+4")}})},
      {tr("Library, mass delete & profiles"),
       tr("Use Select (or Ctrl+Click) to mass delete clips. Switch 1-4 profiles in the top bar (or LT / RT on a controller) and edit presets in Settings > Profiles.")},
      {tr("Built for controller"),
       tr("All pad chords use VIEW + a button so they never clash with games. Inside BuffrX, navigate with D-pad/left stick, scroll with right stick, and press VIEW for Help.")}};
  const int last = static_cast<int>(steps.size()) - 1;
  int& step = env.panel.guide_step;
  step = std::clamp(step, 0, last);
  auto finish = [&] {
    env.panel.welcomed = true;
    env.panel.guide_replay = false;
    env.panel.deck_pad = 0;
    env.panel.deck_pad_seen = -1;
    env.panel.deck_fill_ready = false;
    env.shell.save_layout();
  };
  begin_pane("welcome", trf("quick start {n} / {total}", {{"n", std::to_string(step + 1)}, {"total", std::to_string(steps.size())}}), ImVec2(-1, 0), true);
  // V11: a step slides 12 px in the direction of travel and fades in when the step changes (Next or Back).
  static int shown_step = -1;
  static int travel = 1;
  static double step_changed_at = -10.0;
  if (shown_step != step) {
    travel = shown_step < 0 || step > shown_step ? 1 : -1;
    shown_step = step;
    step_changed_at = anim_detail::wall_seconds();
  }
  const float arrived = ease_out(progress(anim_detail::wall_seconds() - step_changed_at, kDurBase));
  if (arrived < 1.0f) anim_touch();
  const float w = ImGui::GetContentRegionAvail().x;
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const float top = ImGui::GetCursorPosY();
  const float text_w = w - px(92);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  // Step progress bars along the top of the card.
  const float seg_gap = px(4);
  const float seg_w = (w - seg_gap * static_cast<float>(last)) / static_cast<float>(steps.size());
  for (int i = 0; i <= last; ++i) {
    const float sx = origin.x + static_cast<float>(i) * (seg_w + seg_gap);
    draw->AddRectFilled(ImVec2(sx, origin.y), ImVec2(sx + seg_w, origin.y + px(2)),
                        i <= step ? pal().accent : pal().line);
  }
  const float body_top = top + px(8);
  ImGui::SetCursorPosY(body_top);
  const int card_v = draw->VtxBuffer.Size;
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(12) * (1.0f - arrived) * static_cast<float>(travel));
  text_wrapped(fonts().strong, pal().accent, steps[step].first, text_w);
  text_wrapped(fonts().small, pal().ink, steps[step].second, text_w);
  fade_since(draw, card_v, arrived);
  ImGui::SetCursorPosX(ImGui::GetCursorStartPos().x);
  if (step == 1) tooltip(folder);
  ImGui::SetCursorPosY(body_top);
  ImGui::Dummy(ImVec2(w, px(76)));  // the same height at every step, so the deck below never moves
  const float x = ImGui::GetCursorStartPos().x + w - px(76);
  ImGui::SetCursorPos(ImVec2(x, body_top));
  if (button((step == last ? tr("Got it##welcome") : tr("Next##welcome")), step == last ? Variant::primary : Variant::normal, nullptr, false, 76, 26)) {
    if (step == last) {
      finish();
    } else {
      ++step;
      anim_touch();
    }
  }
  ImGui::SetCursorPos(ImVec2(x, body_top + px(30)));
  if (step == 0) {
    if (button(tr("Skip##welcome"), Variant::ghost, nullptr, false, 76, 24)) finish();
  } else {
    if (button(tr("Back##welcome"), Variant::normal, nullptr, false, 76, 24)) {
      --step;
      anim_touch();
    }
  }
  end_pane();
  ImGui::Dummy(ImVec2(0, px(kGap - 8)));
}

void request_game_choices(ViewEnv& env) {
  PanelState& panel = env.panel;
  if (panel.game_choices_loading) return;
  panel.game_choices_loading = true;
  panel.game_choices_at = env.now_ms;
  env.store.bridge_call("game.choices", Json::object(),
                       [&panel](bool ok, const Json& data, const std::string&) {
    panel.game_choices_loading = false;
    panel.game_choices_failed = !ok;
    if (ok) panel.game_choices = data;
  });
}

void choose_game(ViewEnv& env, const std::string& id) {
  PanelState& panel = env.panel;
  if (panel.game_choosing) return;
  panel.game_choosing = true;
  Json args = Json::object();
  args.set("window_id", Json(id));
  env.store.bridge_call("game.choose", std::move(args),
                       [&panel, &store = env.store](bool ok, const Json& data, const std::string& error) {
    panel.game_choosing = false;
    if (ok) {
      panel.game_picker_open = false;
      store.status = data;
      store.refresh_config();
    } else {
      store.toast(UiToast::error, tr("Could not capture that game"), error);
    }
  });
}

float game_picker_height(const PanelState& panel) {
  const size_t rows = std::clamp<size_t>(panel.game_choices.items().size(), 1, 3);
  return px(12 + 26 * rows + 4 * (rows - 1));
}

void draw_game_picker(ViewEnv& env, float height) {
  PanelState& panel = env.panel;
  if (env.now_ms - panel.game_choices_at >= kGameChoicesPeriodMs)
    request_game_choices(env);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(6), px(6)));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(6), px(4)));
  ImGui::BeginChild("##choosegamewindows", ImVec2(0, height), ImGuiChildFlags_Borders);
  if (panel.game_choices.items().empty()) {
    const char* message = panel.game_choices_failed ? tr("Could not list games. Retrying...")
                          : panel.game_choices.is_null() ? tr("Looking for games...")
                                                        : tr("Open a game to see it here.");
    text(fonts().small, pal().muted, message);
  }
  const char* const action = tr("Capture & remember");
  const float action_w = unpx(text_width(fonts().strong, action)) + 24;
  for (const Json& window : panel.game_choices.items()) {
    const std::string id = window["id"].as_string();
    ImGui::PushID(id.c_str());
    const std::string name = window["name"].as_string();
    const float row_w = ImGui::GetContentRegionAvail().x;
    const float start_x = ImGui::GetCursorPosX();
    const float top = ImGui::GetCursorPosY();
    const float label_w = row_w - px(action_w + 6);
    ImGui::SetCursorPosY(top + (px(26) - fonts().strong->LegacySize) / 2);
    text_ellipsis(fonts().strong, pal().ink, name, label_w);
    tooltip(window["exe"].as_string());
    ImGui::SetCursorPos(ImVec2(start_x + row_w - px(action_w), top));
    if (button(tr("Capture & remember##chosenwindow"), Variant::normal, nullptr, panel.game_choosing, action_w, 26))
      choose_game(env, id);
    ImGui::PopID();
  }
  ImGui::EndChild();
  ImGui::PopStyleVar(2);
}

void buffer_pane(ViewEnv& env, float height) {
  const Json& status = env.store.status;
  const Json& config = env.store.config;
  const std::string state = !env.store.connected ? "disconnected" : status["buffer_state"].as_string("off");
  const double filled = status["stats"]["ring"]["filled"].as_double();
  const double seconds = config["buffer_seconds"].as_double(status["stats"]["ring"]["seconds"].as_double(60));
  // The one focused pane: the buffer, until the arrows are over the library.
  // Games only is named on the pane the buffer lives in, whatever the buffer is doing.
  const bool games_only = game_only_state(status, config) != buffrx::GameOnlyShow::off;
  const bool waiting_for_game = state == "off" && status["game_wait"].as_bool();
  const Json& game = status["game"];
  const bool can_try_window = game["can_try_window"].as_bool();
  const bool found_game = games_only && game["capturing_game"].as_bool() && (state == "starting" || can_try_window);
  if (!waiting_for_game) env.panel.game_picker_open = false;
  const float picker_h = env.panel.game_picker_open ? game_picker_height(env.panel) : 0;
  const float extra = (waiting_for_game || found_game ? px(34) : 0) + (picker_h > 0 ? picker_h - px(5) : 0);
  begin_pane("buffer", tr("buffer"), ImVec2(-1, height + extra), false, games_only ? tr("games only") : std::string());
  // The tape across the pane, and its Start / Stop switch at the top right. Nothing else: the rate, the ring and the drops
  // are in the status strip, and the speaker and the mic in the AUDIO pane.
  const float inner_h = ImGui::GetContentRegionAvail().y - extra;
  const float top = ImGui::GetCursorPosY();
  const float tape_w = ImGui::GetContentRegionAvail().x;
  const uint32_t pulse_age = env.store.pulse_at ? env.now_ms - env.store.pulse_at : 100000;
  // The tape takes the pane's whole content: the deck's leftover height lives here, in taller cells.
  if (timeline("##tape", waiting_for_game ? "waiting" : state, filled, seconds, pulse_age, unpx(tape_w), inner_h)) toggle_buffer(env);
  // Start while the buffer is off, Stop while it runs: the one switch, at the tape's top right.
  if (!config.is_null()) {
    const bool on = state == "on" || state == "starting" || status["game_wait"].as_bool();
    const char* word = on ? tr("stop") : tr("start");
    const float icon = px(12), chip_h = px(24);
    const float chip_w = px(7) + icon + px(6) + text_width(fonts().strong, word) + px(9);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    // Right edge on the tape's, level with the big readout's cap height.
    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorStartPos().x + tape_w - chip_w, top + px(8)));
    const ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + chip_w, a.y + chip_h);
    const bool pressed = ImGui::InvisibleButton("##bufswitch", ImVec2(chip_w, chip_h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = item_focus_visible();
    if (hovered || focused) draw->AddRectFilled(a, b, pal().accent);
    else draw->AddRect(a, b, pal().accent);
    draw_focus_ring(draw, a, b, focused);
    const ImU32 fg = (hovered || focused) ? pal().on_accent : pal().accent;
    // B2: the label and icon fade in when the state flips (Start to Stop and back): each state has its own arrival slot.
    const float flipped = appear(ImGui::GetID(on ? "##bufon" : "##bufoff"), kDurBase);
    const int chip_v = draw->VtxBuffer.Size;
    draw_icon(draw, on ? "stop" : "play", ImVec2(a.x + px(7), a.y + (chip_h - icon) / 2), icon, fg, 1.7f, true);
    put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(a.x + px(7) + icon + px(6), a.y + (chip_h - fonts().strong->LegacySize) / 2), fg, word);
    fade_since(draw, chip_v, flipped);
    // No tooltip of its own: the chip sits on the tape, whose tooltip already says the same words, and two hovered items
    // draw two cards.
    if (pressed) toggle_buffer(env);
  }
  if (extra > 0) {
    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorStartPos().x, top + inner_h + px(4)));
    if (waiting_for_game) {
      const float row_top = ImGui::GetCursorPosY();
      const std::string suggested = game["suggested_window"].as_string();
      begin_row(env.panel.game_picker_open ? tr("Choose a running game") :
                    suggested.empty() ? tr("Already playing?") : game["suggested_title"].as_string(),
                tr("Choose the game window to start buffering and remember it."), 0, px(28));
      if (button(env.panel.game_picker_open ? tr("Cancel##choosegame") : tr("Choose game##choosegame"),
                 Variant::normal, nullptr, false, 0, 26)) {
        env.panel.game_picker_open = !env.panel.game_picker_open;
        if (env.panel.game_picker_open) {
          env.panel.game_choices = Json();
          env.panel.game_choices_failed = false;
          request_game_choices(env);
        }
      }
      if (!suggested.empty() && !env.panel.game_picker_open) {
        ImGui::SameLine(0, px(6));
        if (button(tr("Capture & remember##suggestedgame"), Variant::normal, nullptr, env.panel.game_choosing, 0, 26))
          choose_game(env, suggested);
      }
      end_row();
      if (env.panel.game_picker_open && picker_h > 0) {
        ImGui::SetCursorPosY(row_top + px(31));
        draw_game_picker(env, picker_h);
      }
    } else {
      const char* detail = state == "starting" ? tr("Waiting for frames") : tr("Using the game window");
      begin_row(detail, game["detected_title"].as_string(), 0, px(28));
      if (can_try_window &&
          button(tr("Try window capture"), Variant::normal, nullptr, false, 0, 26)) {
        env.store.attempt("game.window_capture", Json::object(), tr("Could not capture the game window"),
                          [&store = env.store](const Json& data) { store.status = data; });
      }
      end_row();
    }
  }
  end_pane();
}

void deck(ViewEnv& env, float width, float height) {
  const Json& status = env.store.status;
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(kGap), px(kGap)));
  // A scrollbar for the case the work area is shorter than the panes need (150% on a 1366x768 laptop is
  // about 390 design units): the options at the foot are then reachable by the bar instead of clipped.
  // The wheel moves this column too, through smooth_scroll, so a short window is not a dead end.
  begin_nav_column("deck", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollWithMouse);
  // The timeline strip (it zooms), the actions list (it scrolls) and a fader (it takes the wheel) took it last frame: the deck
  // stays put under them.
  const bool inner_wheel = env.panel.live.wheel || env.panel.live.audio_hover;
  env.panel.live.wheel = false;
  smooth_scroll(px(96), !inner_wheel);
  env.panel.live.deck_scrolls = ImGui::GetScrollMaxY() > 0.0f;
  ImGui::Dummy(ImVec2(0, px(2)));  // room for the first pane's title above its border
  // The tape is fixed: count, cells and legend need about two lines of type and a row of cells, and it is the
  // same height at every window size. The other panes hug their content too, so the column ends after the
  // options instead of stretching the ticker.
  const float tape = timeline_height() + px(15) * 2 + px(12);
  buffer_pane(env, tape);
  welcome(env);

  begin_pane("run", tr("run"), ImVec2(-1, 0));
  const bool recording = status["recording"].as_bool();
  // Record starts and stops the same standalone recording regardless of Timeline state.
  action_row(env, "save", "save", tr("Save clip"), "", "primary",
             env.panel.saving && env.now_ms < env.panel.saving_until, "save_replay", [&] { save_clip(env); },
             env.panel.deck_cursor == 0);
  const int quick_now = quick_seconds_now(env);
  action_row(env, "quick", "history", tr("Quick clip"), quick_now > 0 ? trf("last {length}", {{"length", format_span(quick_now)}}) : "",
             "", false, "quick_clip", [&] { quick_clip(env); }, env.panel.deck_cursor == 1);
  action_row(env, "record", record_icon(recording), record_label(recording),
             recording ? format_duration(status["recording_seconds"].as_double()) : "",
             recording ? "record" : "", false, "toggle_record", [&] { toggle_recording(env); },
             env.panel.deck_cursor == 2);
  action_row(env, "shot", "camera", tr("Screenshot"), "", "", false, "screenshot", [&] { screenshot(env); },
             env.panel.deck_cursor == 3);
  action_row(env, "timeline", "film", tr("Timeline"), "", "", false, "view_clip", [&] { timeline_action(env); },
             env.panel.deck_cursor == 4);
  // The last row's trailing gap would leave more room under it than above the first: take it back.
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() - px(9));
  end_pane();

  // Options: one grid on a single 28-unit control line. Rules separate the rows, a seam splits the pair, and each
  // label sits on its own column's first line, so the two headings and their controls share one y each.
  // The pane's usual 13-unit top, with a foot a little tighter: the ON/OFF line is the last, and a full 13 under it
  // read as slack. The padding is the same above and below, so the top is put back with a spacer.
  begin_pane("options", tr("options"), ImVec2(-1, 0), false, std::string(), 0, false, 9);
  ImGui::Dummy(ImVec2(0, px(4)));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), px(6)));
  const float wide = ImGui::GetContentRegionAvail().x;
  const float label_h = fonts().label->LegacySize;
  const float control_h = px(24);
  const float row_gap = px(5);
  const auto rule = [&] {
    ImGui::Dummy(ImVec2(0, px(5)));
    const ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(a, ImVec2(a.x + ImGui::GetContentRegionAvail().x, a.y), pal().line, 1.0f);
    // The only rule is above the last row, which has the pane's trimmed foot under it: 2 units here rather than 5
    // leaves the row the same 9-unit gap above as below.
    ImGui::Dummy(ImVec2(0, px(2)));
  };
  // Two rows, two columns, each setting a heading over its control: buffer limit and quick clip, then timeline and
  // performance mode. A seam splits the columns; when the pane is too narrow for the second column it stacks under the first.
  const float chip_cell = 38.0f;  // design units: "30s", "1m", "2m", "5m"
  // Room for a fifth chip (custom value) and its seconds field without crossing the seam into Quick clip.
  const float left_w = px(chip_cell * 4 + 82);
  const float gutter = px(20);
  const float right_w = wide - left_w - gutter;
  const bool pair = right_w >= px(100);
  // Midway between where the left column's controls end and where the right column starts, so the line has the same
  // room on both sides whether or not a fifth chip has widened the left one.
  const auto seam = [&](const ImVec2& row, float left_end, float bottom) {
    if (pair) {
      const float x = std::round((left_end + row.x + left_w + gutter) * 0.5f);
      ImGui::GetWindowDrawList()->AddLine(ImVec2(x, row.y), ImVec2(x, bottom), pal().line, 1.0f);
    }
  };
  // The right column's heading and control, beside the left one (or under it when the pane is narrow).
  const auto right_column = [&](const ImVec2& row, float& bottom, const char* heading, const std::function<void(float)>& control) {
    ImVec2 at = ImVec2(pair ? row.x + left_w + gutter : row.x, pair ? row.y : bottom + row_gap);
    ImGui::SetCursorScreenPos(at);
    label(heading);
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + label_h + row_gap));
    control(pair ? right_w : wide);
    bottom = std::max(bottom, ImGui::GetCursorScreenPos().y);
  };

  // Row 1
  ImVec2 row = ImGui::GetCursorScreenPos();
  label(tr("buffer limit"));
  ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + label_h + row_gap));
  limit_picker(env, "limit", chip_cell);
  const float left_end = ImGui::GetItemRectMax().x;  // the field's unit, the last thing the picker draws
  float bottom = std::max(row.y + label_h + row_gap + control_h, ImGui::GetCursorScreenPos().y);
  right_column(row, bottom, tr("quick clip"), [&](float w) {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(8), (control_h - fonts().body->LegacySize) * 0.5f));
    quick_picker(env, unpx(w), false);
    ImGui::PopStyleVar();
  });
  seam(row, left_end, bottom);
  ImGui::SetCursorScreenPos(ImVec2(row.x, bottom));
  rule();

  // Row 2: performance mode across the whole pane (the Timeline's length lives in its own pane below). The heading and
  // its info icon sit at the left, the switch at the pane's right edge, both on the same control line as Row 1.
  row = ImGui::GetCursorScreenPos();
  const float switch_h = px(24);  // the same control line as Row 1
  const float switch_w = performance_switch_width();
  const bool performance_on = env.store.config["performance_when"].as_string("off") != "off";
  ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + (switch_h - label_h) * 0.5f));
  const float heading_w = label(tr("performance mode"), performance_on ? pal().accent : 0);
  ImGui::SetCursorScreenPos(ImVec2(row.x + heading_w + px(6), row.y + (switch_h - px(20)) * 0.5f));
  icon_button("##perfhelp", "info", "", false, 20, 15);
  info_card(tr("performance mode"),
            tr("Off: Performance Mode is disabled.\n\nAuto: Activates only while a listed game is running.\n\nOn: "
            "Performance Mode stays enabled.\n\nNote: Reduces recording quality to improve gaming performance. Your "
            "original video settings are restored when Performance Mode turns off."),
            px(330));
  ImGui::SetCursorScreenPos(ImVec2(row.x + wide - switch_w, row.y + (switch_h - px(22)) * 0.5f));
  performance_control(env);
  // End on the switch's own line: the 24-unit row exists to centre it, and its trailing 2 units would only read as
  // padding under the pane's border.
  ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + px(22)));
  ImGui::PopStyleVar();
  end_pane();

  draw_live_timeline(env);
  // Audio takes the rest of the column, down to the library's bottom border; its list scrolls inside when it outgrows
  // the room, so resizing never stretches a row.
  draw_audio(env, ImVec2(-1, std::max(px(210), ImGui::GetContentRegionAvail().y)));
  end_nav_column();
  ImGui::PopStyleVar();
}

// ---------------------------------------------------------------- keys

// Nothing else wants the keyboard: no dialog, field, popup, Settings or preview. Alt chords are the global hotkeys.
bool keys_free(const PanelState& panel) {
  const ImGuiIO& io = ImGui::GetIO();
  return panel.settings.empty() && !panel.preview_open && !panel.share_open && !panel.rename_open && !panel.remove_open &&
         !panel.remove_batch_open && !panel.buffer_stop_open && !panel.recorder_open && panel.recording.empty() &&
         panel.link_offer.empty() && !panel.keys_open && !panel.keybinds_open && !panel.popup_was_open &&
         !io.WantTextInput && !io.KeyAlt && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
}

// Global window shortcuts that coexist cleanly with ImGui's native 2D spatial keyboard and gamepad navigation.
void panel_keys(ViewEnv& env) {
  PanelState& panel = env.panel;
  if (!keys_free(panel)) return;
  const ImGuiIO& io = ImGui::GetIO();
  auto pressed = [](ImGuiKey key) { return ImGui::IsKeyPressed(key, false); };
  auto clear_select = [&] {
    panel.select_mode = false;
    panel.selected_files.clear();
    panel.select_anchor.clear();
  };
  auto switch_rail_tab = [&](int delta) {
    clear_select();
    panel.rail_tab = (panel.rail_tab + delta + 5) % 5;
    env.shell.save_layout();
    if (panel.pad_active) panel.nav_to = "tab";
  };
  // LB/RB (controller) or [/] or Ctrl+Tab (keyboard) switch Library categories cleanly from anywhere.
  if (panel.pad.rb || pressed(ImGuiKey_RightBracket) || (io.KeyCtrl && !io.KeyShift && pressed(ImGuiKey_Tab))) {
    switch_rail_tab(1);
  } else if (panel.pad.lb || pressed(ImGuiKey_LeftBracket) || (io.KeyCtrl && io.KeyShift && pressed(ImGuiKey_Tab))) {
    switch_rail_tab(-1);
  }
  // Quick actions matching the quick panel: B toggles buffer, M toggles mic mute, / focuses search.
  if (!io.KeyCtrl && !io.KeyAlt && !io.KeyShift) {
    if (pressed(ImGuiKey_B)) toggle_buffer(env);
    if (pressed(ImGuiKey_M)) {
      const bool mic_enabled = env.store.config["mic_enabled"].as_bool();
      const bool mic_muted = env.store.config["mic_muted"].as_bool();
      Json patch = Json::object();
      if (mic_enabled) {
        patch.set("mic_muted", Json(!mic_muted));
      } else {
        patch.set("mic_enabled", Json(true));
        patch.set("mic_muted", Json(false));
      }
      env.store.set_config(patch);
    }
    if (pressed(ImGuiKey_Slash)) {
      if (io.KeyShift) panel.keys_open = true;
      else if (panel.rail_tab != 3) panel.focus_search = true;
      else panel.keys_open = true;
    }
  }
  if (pressed(ImGuiKey_Comma) || panel.pad.menu) {
    panel.settings = "capture";
  } else if (pressed(ImGuiKey_F1) || (io.KeyShift && pressed(ImGuiKey_Slash))) {
    panel.keys_open = true;
  } else if (pressed(ImGuiKey_Escape) || (panel.pad.b && !ImGui::IsAnyItemActive())) {
    // Hierarchical back: exit select mode -> clear search -> hide panel.
    if (panel.select_mode) clear_select();
    else if (!env.store.library_query.empty()) env.store.library_query.clear();
    else env.shell.close_window();
  }
  // LT / RT cycle profiles natively with a controller; 1-4 switch profiles on keyboard.
  if ((panel.pad.lt || panel.pad.rt) && !env.store.profiles.empty()) {
    const int n = static_cast<int>(env.store.profiles.size());
    const int cur = static_cast<int>(env.store.config["active_profile"].as_int(0));
    const int next = (cur + (panel.pad.rt ? 1 : n - 1)) % n;
    if (next != cur) apply_profile(env, next);
  }
  for (int i = 0; i < 4; ++i) {
    if (!io.KeyCtrl && !io.KeyAlt && pressed(static_cast<ImGuiKey>(ImGuiKey_1 + i)) &&
        i < static_cast<int>(env.store.profiles.size()) && i != env.store.config["active_profile"].as_int(-1)) {
      apply_profile(env, i);
    }
  }
}

// ---------------------------------------------------------------- the rail

// What a Timeline card's menu (and its keyboard) does. Erase is the one that cannot be undone, so the menu asks
// twice - Settings holds the same rule for the same footage - and the first press only arms it.
void run_session_action(ViewEnv& env, const std::string& action, const std::string& id) {
  Json args = Json::object();
  args.set("session", Json(id));
  if (action == "preview") {
    bool live = false;
    for (const UiSession& session : env.store.sessions) {
      if (session.id == id) { live = session.live; break; }
    }
    env.store.attempt(live ? "timeline.open" : "timeline.preview", args, tr("The footage did not open"));
  } else if (action == "trim") {
    for (const UiSession& session : env.store.sessions) {
      if (session.id == id && session.live) {
        env.store.toast(UiToast::info, tr("Live footage is not editable yet"),
                        tr("Trim it in Timeline and save a clip."));
        return;
      }
    }
    env.store.attempt("timeline.edit", args, tr("The editor did not open"));
  } else if (action == "erase") {
    env.panel.timeline_erase.clear();
    env.store.attempt("timeline.erase", args, tr("The footage was not erased"), [&store = env.store](const Json&) { store.refresh_sessions(0); });
  } else if (action == "arm") {
    env.panel.timeline_erase = id;
    env.panel.timeline_erase_until = env.now_ms + 4000;
  } else if (action == "folder") {
    args.set("kind", Json("timeline"));
    env.store.attempt("app.open_folder", args, tr("The folder did not open"));
  }
}

// The last clip or recording saved, in its own pane above the tabs: the library should not make the person hunt
// for the thing they just made. It is the newest video on disk (lists are newest first), so it is there after a reopen too.
void last_saved(ViewEnv& env) {
  UiStore& store = env.store;
  const UiMedia* latest = store.clips.empty() ? nullptr : &store.clips.front();
  if (!store.recordings.empty() && (!latest || store.recordings.front().mtime > latest->mtime)) {
    latest = &store.recordings.front();
  }
  if (!latest) return;
  const UiMedia item = *latest;  // a copy: the reply's lambda may replace the list under this frame
  const std::vector<UiMedia>& item_list = item.recording ? store.recordings : store.clips;
  const float content = px(76) - px(26);
  // The face is one target, so the pane's own border lights wherever the pointer is on it, not only over the picture.
  begin_pane("lastsaved", tr("last saved"), ImVec2(-1, px(76)), false, std::string(), 0, true);
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float inner_w = ImGui::GetContentRegionAvail().x;
  const float thumb_w = std::round(content * 16.0f / 9.0f);
  ImGui::SetCursorScreenPos(pos);
  // The whole face opens the clip. Overlap is allowed so the three framed icons at its right, added after it,
  // take their own clicks: without that the face swallows them and the menu never opens.
  ImGui::SetNextItemAllowOverlap();
  const bool clicked = ImGui::InvisibleButton("##lastsaved", ImVec2(inner_w, content), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered();
  const bool focused = ImGui::IsItemFocused();
  const bool menu = ImGui::IsItemClicked(ImGuiMouseButton_Right) || (focused && env.panel.pad.y);
  // The play mark belongs to the picture alone: the rest of the row still opens the clip but does not light it.
  const bool over_picture = item_focus_visible() || (hovered && ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + thumb_w, pos.y + content)));
  const float hover = anim_item(over_picture ? 1.0f : 0.0f, kRateHover);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw_focus_ring(draw, pos, ImVec2(pos.x + inner_w, pos.y + content), focused);
  // C10: a new save fades its picture, name and time in (the base token); a pane that shows the same clip keeps it.
  const int face_v = draw->VtxBuffer.Size;
  const ImGuiID last_scope = ImHashStr("last_saved");
  arrivals_update(last_scope, {ImHashStr(item.file.c_str())});
  const float arrived = arrival(last_scope, ImHashStr(item.file.c_str()));
  parts::thumbnail(env, item, pos, ImVec2(thumb_w, content), 0);
  if (hover > 0.0f) {
    // The same play mark a card grows, so the pane reads as a thing that opens.
    draw->AddRectFilled(pos, ImVec2(pos.x + thumb_w, pos.y + content), with_alpha(pal().canvas, 0.35f * hover));
    const ImVec2 c(pos.x + thumb_w / 2, pos.y + content / 2);
    const float half = px(16) * (0.6f + 0.4f * hover);
    draw->AddRectFilled(ImVec2(c.x - half, c.y - half), ImVec2(c.x + half, c.y + half), with_alpha(pal().accent, hover));
    draw_icon(draw, "play", ImVec2(c.x - px(7.5f), c.y - px(7.5f)), px(15), with_alpha(pal().on_accent, hover), 1.7f, true);
  }
  if (item.clip && item.hdr) hdr_mark(draw, ImVec2(pos.x + px(6), pos.y + px(6)));
  const std::string size = format_bytes(static_cast<double>(item.size));
  const float side = px(26);
  const float gap = px(6);
  const float buttons_w = side * 3 + gap * 2;
  const float size_pad = px(8);
  const float size_w = text_width(fonts().small, size) + size_pad * 2;
  // The clip's name tells more than its byte count: when the pane is too narrow for both, the size box gives way.
  const bool room_for_size = inner_w - thumb_w - px(12) - buttons_w - px(10) > px(150);
  const float right_w = (room_for_size ? size_w + px(10) : 0.0f) + buttons_w;
  const float text_x = pos.x + thumb_w + px(12);
  const float text_w = std::max(px(40), inner_w - thumb_w - px(12) - right_w - px(12));
  // The monitor and folder identify the newest clip; the file's own name says nothing a person can use.
  const float strong_h = fonts().strong->LegacySize;
  const float title_y = pos.y + (content - strong_h) * 0.5f;
  draw_icon(draw, "monitor", ImVec2(text_x, title_y + (strong_h - px(13)) * 0.5f), px(13), pal().muted, 1.5f);
  ImGui::SetCursorScreenPos(ImVec2(text_x + px(18), title_y));
  text_ellipsis(fonts().strong, pal().ink, item.folder.empty() ? tr("Clips") : item.folder, text_w - px(18));
  // One band at the pane's right, centred like the text: the size framed, then Edit, Share and the menu.
  const float icon_y = pos.y + (content - side) * 0.5f;
  if (room_for_size) {
    const ImVec2 size_min(pos.x + inner_w - right_w, icon_y);
    draw->AddRect(size_min, ImVec2(size_min.x + size_w, size_min.y + side), pal().line, 0.0f, 0, 1.0f);
    put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(size_min.x + size_pad, size_min.y + (side - fonts().small->LegacySize) * 0.5f),
                  pal().muted, size.c_str());
  }
  float icon_x = pos.x + inner_w - buttons_w;
  const auto framed = [&](const char* id, const char* icon, const std::string& tip) {
    draw->AddRect(ImVec2(icon_x, icon_y), ImVec2(icon_x + side, icon_y + side), pal().line, 0.0f, 0, 1.0f);
    ImGui::SetCursorScreenPos(ImVec2(icon_x, icon_y));
    const bool pressed = icon_button(id, icon, tip, false, 26, 15);
    icon_x += side + gap;
    return pressed;
  };
  if (framed("##lastedit", "scissors", tr("Trim in editor"))) open_editor(env, {item.file});
  if (framed("##lastshare", "share", tr("Share"))) open_share(env, item);
  if (framed("##lastmenu", "dots", tr("More")) || menu) ImGui::OpenPopup("##lastsavedmenu");
  parts::media_menu(env, "##lastsavedmenu", item, item_list);
  fade_since(draw, face_v, arrived);
  end_pane();
  const ImVec2 mouse = ImGui::GetIO().MousePos;
  const bool on_icons = mouse.x >= pos.x + inner_w - right_w && mouse.y >= icon_y && mouse.y <= icon_y + side;
  if (clicked && !on_icons) open_preview(env, item, item_list);
}

// A link this PC is serving, between the last save and the library. The rail keeps LAST SAVED in place and grows this
// pane only while something is live; the height is animated so the library moves instead of jumping.
void live_link(ViewEnv& env, const LinkView& link, const std::vector<LinkView>& links, const std::vector<size_t>& order,
               size_t chosen, float height, int64_t now, bool live) {
  UiStore& store = env.store;
  const float content = std::max(0.0f, height - px(26));
  std::string aside = link_expiry(link.expires - now);
  if (order.size() > 1) aside += " \xC2\xB7 " + std::to_string(chosen + 1) + "/" + std::to_string(order.size());
  begin_pane("livelink", tr("live link"), ImVec2(-1, height), false, aside);
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float inner_w = ImGui::GetContentRegionAvail().x;
  const float thumb_w = std::round(std::max(px(24), content * 16.0f / 9.0f));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const UiMedia* media = find_media(env, link.file);
  if (media) {
    parts::thumbnail(env, *media, pos, ImVec2(thumb_w, content), 0);
  } else {
    draw->AddRectFilled(pos, ImVec2(pos.x + thumb_w, pos.y + content), pal().canvas);
    draw->AddRect(pos, ImVec2(pos.x + thumb_w, pos.y + content), pal().line, 0, 0, px(1));
    draw_icon(draw, "film", ImVec2(pos.x + (thumb_w - px(18)) / 2, pos.y + (content - px(18)) / 2), px(18), pal().muted, 1.6f);
  }
  if (media && media->clip && media->hdr) hdr_mark(draw, ImVec2(pos.x + px(6), pos.y + px(6)));
  const float side = px(26);
  const float gap = px(6);
  // No wrap: the arrow that would leave the list is not drawn, so the first and last links are visible
  // as the ends and a two-link list no longer flips back and forth under the pointer.
  const int arrows = order.size() > 1 ? (chosen > 0 ? 1 : 0) + (chosen + 1 < order.size() ? 1 : 0) : 0;
  const int buttons = 2 + arrows;
  const float buttons_w = live ? side * buttons + gap * (buttons - 1) : 0.0f;
  const float text_x = pos.x + thumb_w + px(12);
  const float text_w = std::max(px(40), inner_w - thumb_w - px(12) - buttons_w - px(12));
  const float strong_h = fonts().strong->LegacySize;
  const float line_y = pos.y + std::max(0.0f, (content - (strong_h + px(4) + fonts().small->LegacySize)) * 0.5f);
  const float dot = px(3);
  draw->AddCircleFilled(ImVec2(text_x + dot, line_y + strong_h / 2), dot, pal().danger);
  ImGui::SetCursorScreenPos(ImVec2(text_x + dot * 2 + px(5), line_y));
  text_ellipsis(fonts().strong, pal().ink, link.name, text_w - dot * 2 - px(5));
  ImGui::SetCursorScreenPos(ImVec2(text_x, line_y + strong_h + px(4)));
  text_ellipsis(fonts().small, pal().muted, link_activity(link.watching, link.viewers), text_w);
  const float icon_y = pos.y + (content - side) * 0.5f;
  if (live) {
    float icon_x = pos.x + inner_w - buttons_w;
    const auto framed = [&](const char* id, const char* icon, const std::string& tip) {
      draw->AddRect(ImVec2(icon_x, icon_y), ImVec2(icon_x + side, icon_y + side), pal().line, 0.0f, 0, 1.0f);
      ImGui::SetCursorScreenPos(ImVec2(icon_x, icon_y));
      const bool pressed = icon_button(id, icon, tip, false, 26, 15);
      icon_x += side + gap;
      return pressed;
    };
    if (order.size() > 1 && chosen > 0) {
      if (framed("##linknewer", "chevronLeft", tr("Previous link"))) {
        env.panel.link_chosen = links[order[link_step(chosen, order.size(), -1)]].id;
      }
    }
    if (order.size() > 1 && chosen + 1 < order.size()) {
      if (framed("##linkolder", "chevronRight", tr("Next link"))) {
        env.panel.link_chosen = links[order[link_step(chosen, order.size(), 1)]].id;
      }
    }
    // C11: after a copy the icon reads as a check and the tip says Copied, then it goes back after 1.5 s.
    static double copied_at = -10.0;
    const bool just_copied = anim_detail::wall_seconds() - copied_at < 1.5;
    if (framed("##linkcopy", just_copied ? "check" : "copy", just_copied ? tr("Copied") : tr("Copy link"))) {
      copy_link(store, link.url);
      copied_at = anim_detail::wall_seconds();
    }
    if (just_copied) anim_touch_slow();
    ImGui::SetCursorScreenPos(ImVec2(icon_x, icon_y));
    link_stop_button(env, "##linkstop", link, 26, 15, true);
  }
  end_pane();
  const ImVec2 min = ImGui::GetItemRectMin();
  const ImVec2 max = ImGui::GetItemRectMax();
  const float share = link_life_share(link_full_seconds(env.panel.link_book, link.id), link.expires, now);
  const ImVec2 bar_min(min.x + px(1), max.y - px(3));
  const ImVec2 bar_max(max.x - px(1), max.y - px(1));
  draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(bar_min, bar_max, pal().line);
  if (share > 0.0f) draw->AddRectFilled(bar_min, ImVec2(bar_min.x + (bar_max.x - bar_min.x) * share, bar_max.y), pal().accent);
  fade_in_from(ImGui::GetForegroundDrawList(), min, max, pal().surface, appear(ImGui::GetID("##livelinkarrive"), kDurBase));
}

void live_link_slot(ViewEnv& env) {
  const std::vector<LinkView> links = link_views(env.store.links);
  const int64_t now = now_unix();
  if (link_book_update(env.panel.link_book, links, now)) env.panel.link_chosen.clear();
  const std::vector<size_t> order = live_link_order(links, env.panel.link_book, now);
  const bool live = !order.empty();
  if (!live && !env.panel.link_last_valid) return;
  const ImGuiID key = ImGui::GetID("##livelinkheight");
  float& height = *ImGui::GetStateStorage()->GetFloatRef(key, 0.0f);
  height = anim_to(key, live ? px(76) : 0.0f, kRateLayout);
  if (height <= 0.5f) {
    env.panel.link_last_valid = false;
    return;
  }
  size_t chosen = 0;
  if (live) {
    for (size_t i = 0; i < order.size(); ++i) {
      if (links[order[i]].id == env.panel.link_chosen) {
        chosen = i;
        break;
      }
    }
    env.panel.link_chosen = links[order[chosen]].id;
    env.panel.link_last = links[order[chosen]];
    env.panel.link_last_valid = true;
  }
  live_link(env, env.panel.link_last, links, order, chosen, height, now, live);
  // The pane spacing already separates the two boxes; the library then starts under this one.
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() - px(4));
}

// V10: the card a screenshot was opened from. Its picture grows out of that rectangle for the first base-token
// beat; set by a card click, and cleared when the preview closes, so a key or menu open does not grow from a stale card.
struct PreviewOrigin {
  bool set = false;
  ImVec2 min, max;
  double at = -10.0;
};
PreviewOrigin g_preview_origin;

// 6.6: the card a click went to shows a sweep along its foot until its picture answers (the lightbox clears it), or 5 s.
struct OpeningState {
  bool set = false;
  std::string file;
  double at = -10.0;
};
OpeningState g_opening;

void rail(ViewEnv& env, float width, float height) {
  PanelState& panel = env.panel;
  UiStore& store = env.store;
  // A new save switches the rail to where it went, so the highlight is visible.
  static std::string followed;
  if (!store.newest.empty() && store.newest != followed) {
    for (const UiMedia& item : store.screenshots) {
      if (item.file == store.newest) panel.rail_tab = shared_item(item) ? 4 : 2;
    }
    for (const UiMedia& item : store.recordings) {
      if (item.file == store.newest) panel.rail_tab = shared_item(item) ? 4 : 1;
    }
    for (const UiMedia& item : store.clips) {
      if (item.file == store.newest) panel.rail_tab = shared_item(item) ? 4 : 0;
    }
    followed = store.newest;
  }
  begin_nav_column("railouter", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollWithMouse);
  ImGui::Dummy(ImVec2(0, px(2)));
  last_saved(env);
  live_link_slot(env);
  // The library sits close under it: the pane spacing already separates them, so no extra gap.
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() - px(4));
  begin_pane("rail", "", ImVec2(-1, ImGui::GetContentRegionAvail().y), false);
  const ImVec2 tabs_origin = ImGui::GetCursorScreenPos();
  const float tabs_inner = ImGui::GetContentRegionAvail().x;
  static std::vector<UiMedia> shared;
  static int shared_version = -1;
  static size_t local_clips = 0, local_recordings = 0, local_shots = 0;
  if (shared_version != store.library_version) {
    shared.clear();
    // Count what each tab holds: a received file belongs to Shared alone, and recordings keep their own tab.
    const auto add_shared = [&items = shared](const std::vector<UiMedia>& tab) {
      const size_t before = items.size();
      for (const UiMedia& item : tab) if (shared_item(item)) items.push_back(item);
      return tab.size() - (items.size() - before);
    };
    local_clips = add_shared(store.clips);
    local_recordings = add_shared(store.recordings);
    local_shots = add_shared(store.screenshots);
    std::stable_sort(shared.begin(), shared.end(), [](const UiMedia& a, const UiMedia& b) { return a.mtime > b.mtime; });
    shared_version = store.library_version;
  }
  // Option B: underline tabs without boxes, with cleaner labels and counts; refresh and folder at the right.
  {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float tab_h = px(28);
    float tab_pad = px(9);
    const float button_side = px(28);
    const bool can_select = panel.rail_tab != 3;
    const float buttons_w = button_side * (can_select ? 3 : 2) + px(can_select ? 4 : 2);
    struct RailTabSpec {
      int tab;
      const char* label;
      const char* compact;
      std::string count;
    };
    const RailTabSpec specs[5] = {
        {0, tr("clips"), tr("clips"), std::to_string(local_clips)},
        {1, tr("recordings"), tr("recordings"), std::to_string(local_recordings)},
        {2, tr("screenshots"), tr("shots"), std::to_string(local_shots)},
        {3, tr("timeline"), tr("timeline"), std::to_string(store.sessions.size())},
        {4, tr("shared"), tr("shared"), std::to_string(shared.size())},
    };
    auto label_of = [&](const RailTabSpec& spec, bool compact) { return compact ? spec.compact : spec.label; };
    auto tab_width = [&](const RailTabSpec& spec, bool compact) {
      return text_width(fonts().small, label_of(spec, compact)) + px(4) + text_width(fonts().small, spec.count) + tab_pad * 2;
    };
    auto row_width = [&](int first, int last, bool compact) {
      float sum = 0.0f;
      for (int i = first; i < last; ++i) sum += tab_width(specs[i], compact);
      return sum;
    };
    bool compact = row_width(0, 5, false) + buttons_w + px(8) > tabs_inner;
    if (compact) tab_pad = px(7);
    bool two_rows = row_width(0, 5, compact) + buttons_w + px(8) > tabs_inner;
    if (two_rows) compact = true;
    const int row_count = two_rows ? 2 : 1;
    int button_row = 0;
    if (two_rows) {
      if (row_width(0, 3, compact) + buttons_w + px(6) > tabs_inner) button_row = 1;
    }
    for (int r = 0; r < row_count; ++r) {
      const float y = tabs_origin.y + static_cast<float>(r) * tab_h;
      const int first = r == 0 ? 0 : 3;
      const int last = two_rows ? (r == 0 ? 3 : 5) : 5;
      draw->AddLine(ImVec2(tabs_origin.x, y + tab_h), ImVec2(tabs_origin.x + tabs_inner, y + tab_h), pal().line, 1.0f);
      float x = tabs_origin.x;
      for (int i = first; i < last; ++i) {
        const RailTabSpec& spec = specs[i];
        const float tw = tab_width(spec, compact);
        const bool active = panel.rail_tab == spec.tab;
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        ImGui::PushID(spec.tab);
        const bool pressed = ImGui::InvisibleButton("##railtab", ImVec2(tw, tab_h), ImGuiButtonFlags_EnableNav);
        if (active && panel.nav_to == "tab") ImGui::FocusItem();
        const bool hovered = ImGui::IsItemHovered();
        const bool tab_focused = ImGui::IsItemFocused();
        ImGui::PopID();
        draw_focus_ring(draw, ImVec2(x, y), ImVec2(x + tw, y + tab_h), tab_focused);
        if (pressed && !active) {
          panel.rail_tab = spec.tab;
          panel.clear_selection();
          env.shell.save_layout();
        }
        const char* label = label_of(spec, compact);
        const float text_y = y + (tab_h - fonts().small->LegacySize) * 0.5f - px(1);
        put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(x + tab_pad, text_y),
                      active || hovered ? pal().ink : pal().muted, label);
        const float count_x = x + tab_pad + text_width(fonts().small, label) + px(4);
        put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(count_x, text_y),
                      active ? pal().accent : pal().muted, spec.count.c_str());
        if (active) {
          draw->AddRectFilled(ImVec2(x + tab_pad * 0.35f, y + tab_h - px(2)),
                              ImVec2(x + tw - tab_pad * 0.35f, y + tab_h), pal().accent);
        }
        x += tw;
      }
    }
    const float tabs_rows_h = static_cast<float>(row_count) * tab_h;
    const float buttons_y = tabs_origin.y + static_cast<float>(button_row) * tab_h + (tab_h - button_side) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(tabs_origin.x + tabs_inner - buttons_w, buttons_y));
    if (can_select) {
      if (icon_button("##selectmode", "checklist", panel.select_mode ? tr("Stop selecting (Esc)") : tr("Select several clips"),
                      panel.select_mode, 28, 14)) {
        if (panel.select_mode) panel.clear_selection();
        else panel.select_mode = true;
      }
      ImGui::SameLine(0, px(2));
    }
    if (icon_button("##refresh", "refresh", tr("Refresh the library"), false, 28, 14)) store.refresh_library(0);
    ImGui::SameLine(0, px(2));
    if (icon_button("##folder", "folder", tr("Open the folder"), false, 28, 14)) {
      Json args = Json::object();
      const char* kind = panel.rail_tab == 1   ? "recordings"
                         : panel.rail_tab == 2 ? "screenshots"
                         : panel.rail_tab == 3 ? "timeline"
                                               : "clips";
      args.set("kind", Json(kind));
      store.attempt("app.open_folder", args, tr("The folder did not open"));
    }
    ImGui::SetCursorScreenPos(ImVec2(tabs_origin.x, tabs_origin.y + tabs_rows_h + px(8)));
  }

  // The filter rail: one recessed bar with seamed cells - Favorites, All games, Search, Newest first.
  // The selection strip takes its place while clips are being picked.
  if (panel.rail_tab != 3 && !panel.select_mode) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const bool has_game = panel.rail_tab != 4;
    const std::vector<UiMedia>& game_source = panel.rail_tab == 0   ? store.clips
                                              : panel.rail_tab == 1 ? store.recordings
                                                                    : store.screenshots;
    std::string* game_filter = panel.rail_tab == 0   ? &panel.game
                               : panel.rail_tab == 1 ? &panel.recording_game
                               : panel.rail_tab == 2 ? &panel.screenshot_game
                                                     : nullptr;
    const size_t total_for_tab = panel.rail_tab == 0   ? local_clips
                                 : panel.rail_tab == 1 ? local_recordings
                                 : panel.rail_tab == 2 ? local_shots
                                                       : shared.size();
    const auto game_folder = [&](const UiMedia& item) {
      if (panel.rail_tab == 1 && item.recording && item.folder == "Recordings") return std::string();
      return item.folder;
    };
    std::map<std::string, size_t> games;
    if (has_game) {
      for (const UiMedia& item : game_source) {
        if (shared_item(item)) continue;
        const std::string folder = game_folder(item);
        if (!folder.empty()) ++games[folder];
      }
      if (store.library_loaded && game_filter && !game_filter->empty() && !games.count(*game_filter)) game_filter->clear();
    }
    size_t favorite_count = 0;
    const std::vector<UiMedia>& fav_source = panel.rail_tab == 0   ? store.clips
                                             : panel.rail_tab == 1 ? store.recordings
                                             : panel.rail_tab == 2 ? store.screenshots
                                                                   : shared;
    for (const UiMedia& item : fav_source) {
      if (panel.rail_tab != 4 && shared_item(item)) continue;
      if (has_game && game_filter && !game_filter->empty() && game_folder(item) != *game_filter) continue;
      if (favorite_has(store.favorites, item.file)) ++favorite_count;
    }
    const std::string favorite_number = std::to_string(favorite_count);
    const float rail_h = px(28);
    const float rail_gap = px(6);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float star_size = px(14);
    const float fav_full = px(9) + star_size + px(6) + text_width(fonts().small, tr("favorites")) + px(5) +
                           text_width(fonts().small, favorite_number) + px(10);
    const float fav_compact = px(7) + star_size + px(4) + text_width(fonts().small, favorite_number) + px(8);
    const float game_full = px(124), game_mid = px(90);
    const float sort_full = std::max(px(132), text_width(fonts().body, tr("newest first")) + px(44));
    const float sort_mid = std::max(px(90), text_width(fonts().body, tr("newest")) + px(38));
    const float min_search = px(56);
    bool one_row = true, compact_filter = false;
    float fav_w = fav_full, game_w = 0.0f, sort_w = 0.0f, search_w = 0.0f;
    if (has_game) {
      if (avail >= fav_full + game_full + sort_full + px(64)) {
        game_w = game_full;
        sort_w = sort_full;
        search_w = avail - fav_full - game_w - sort_w;
      } else if (avail >= fav_compact + game_mid + sort_mid + min_search) {
        compact_filter = true;
        fav_w = fav_compact;
        game_w = game_mid;
        sort_w = sort_mid;
        search_w = avail - fav_w - game_w - sort_w;
      } else {
        one_row = false;
        compact_filter = true;
        fav_w = fav_compact;
        search_w = avail;
        const float remain = std::max(px(120), avail - fav_w);
        game_w = std::round(remain * 0.46f);
        sort_w = remain - game_w;
      }
    } else {
      if (avail >= fav_full + sort_full + px(64)) {
        sort_w = sort_full;
        search_w = avail - fav_full - sort_w;
      } else if (avail >= fav_compact + sort_mid + min_search) {
        compact_filter = true;
        fav_w = fav_compact;
        sort_w = sort_mid;
        search_w = avail - fav_w - sort_w;
      } else {
        one_row = false;
        compact_filter = true;
        fav_w = fav_compact;
        search_w = avail;
        sort_w = std::max(0.0f, avail - fav_w);
      }
    }
    const ImVec2 row1_min = ImGui::GetCursorScreenPos();
    const ImVec2 row1_max(row1_min.x + avail, row1_min.y + rail_h);
    draw->AddRectFilled(row1_min, row1_max, pal().canvas);

    // Favorites chip.
    ImGui::SetCursorScreenPos(row1_min);
    ImGui::PushID("##favorites_filter");
    const bool fav_pressed = ImGui::InvisibleButton("##favorites", ImVec2(fav_w, rail_h), ImGuiButtonFlags_EnableNav);
    const bool fav_hovered = ImGui::IsItemHovered();
    const bool fav_focused = item_focus_visible();
    ImGui::PopID();
    if (fav_hovered || fav_focused) draw->AddRectFilled(row1_min, ImVec2(row1_min.x + fav_w, row1_max.y), with_alpha(pal().raised, 0.85f));
    draw_focus_ring(draw, row1_min, ImVec2(row1_min.x + fav_w, row1_max.y), fav_focused);
    if (panel.favorites_only) {
      draw->AddRectFilled(row1_min, ImVec2(row1_min.x + fav_w, row1_max.y), with_alpha(pal().accent, 0.09f));
      draw->AddRectFilled(row1_min, ImVec2(row1_min.x + px(2), row1_max.y), pal().accent);
    }
    const bool fav_any = favorite_count > 0;
    const ImU32 star_color = panel.favorites_only || fav_any ? pal().accent : fav_hovered ? pal().ink : pal().muted;
    draw_star(draw, ImVec2(row1_min.x + px(8) + star_size * 0.5f, row1_min.y + rail_h * 0.5f), star_size, star_color,
              fav_any || panel.favorites_only);
    const float fav_text_y = row1_min.y + (rail_h - fonts().small->LegacySize) * 0.5f;
    const ImU32 fav_ink = panel.favorites_only ? pal().accent : fav_hovered ? pal().ink : pal().ink;
    if (compact_filter) {
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(row1_min.x + px(8) + star_size + px(4), fav_text_y), fav_ink, favorite_number.c_str());
    } else {
      put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(row1_min.x + px(8) + star_size + px(6), fav_text_y),
                    fav_ink, tr("favorites"));
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(row1_min.x + px(8) + star_size + px(6) + text_width(fonts().small, tr("favorites")) + px(5), fav_text_y),
                    panel.favorites_only ? pal().accent : pal().muted, favorite_number.c_str());
    }
    if (fav_hovered) tooltip(panel.favorites_only ? tr("Show every file") : tr("Show favorites only"));
    if (fav_pressed) {
      panel.favorites_only = !panel.favorites_only;
      store.dirty = true;
      env.shell.save_layout();
    }

    float cursor_x = row1_min.x + fav_w;
    float game_right = cursor_x;
    if (has_game) {
      ImGui::SetCursorScreenPos(ImVec2(cursor_x, row1_min.y));
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(8), (rail_h - fonts().body->LegacySize) * 0.5f));
      std::vector<std::string> labels{tr("all games")};
      std::vector<std::string> counts{std::to_string(total_for_tab)};
      std::vector<std::string> names{""};
      int selected = 0;
      for (const auto& [game, count] : games) {
        labels.push_back(lower_ascii(game));
        counts.push_back(std::to_string(count));
        names.push_back(game);
        if (game_filter && game == *game_filter) selected = static_cast<int>(names.size()) - 1;
      }
      if (select("##game", labels, selected, unpx(game_w), false, {}, false, counts, true, {}, false, true) && game_filter) {
        *game_filter = names[static_cast<size_t>(selected)];
      }
      ImGui::PopStyleVar();
      cursor_x += game_w;
      game_right = cursor_x;
    }

    const auto draw_search = [&](float x, float y, float w) {
      ImGui::SetCursorScreenPos(ImVec2(x, y));
      if (panel.focus_search) {
        ImGui::SetKeyboardFocusHere();
        panel.focus_search = false;
      }
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(24), (rail_h - fonts().body->LegacySize) * 0.5f));
      text_field("##library_search", store.library_query, unpx(w), tr("search the library"), 128, 0, true);
      ImGui::PopStyleVar();
      draw_icon(draw, "search", ImVec2(x + px(8), y + (rail_h - px(13)) * 0.5f), px(13), pal().muted, 1.5f);
    };
    const auto draw_sort = [&](float x, float y, float w) {
      ImGui::SetCursorScreenPos(ImVec2(x, y));
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(8), (rail_h - fonts().body->LegacySize) * 0.5f));
      const LibrarySort sorts[] = {LibrarySort::newest, LibrarySort::oldest, LibrarySort::largest, LibrarySort::longest,
                                   LibrarySort::name};
      const bool short_names = w < text_width(fonts().body, tr("newest first")) + px(44);
      std::vector<std::string> sort_labels;
      for (LibrarySort sort : sorts) sort_labels.emplace_back(short_names ? library_sort_compact_label(sort) : library_sort_label(sort));
      int sort_index = static_cast<int>(store.library_sort);
      if (select("##library_sort", sort_labels, sort_index, unpx(w), false, {}, false, {}, false, {}, false, true)) {
        store.library_sort = static_cast<LibrarySort>(sort_index);
        env.shell.save_layout();
      }
      ImGui::PopStyleVar();
    };

    float search_x = 0.0f, search_y = row1_min.y, sort_x = 0.0f, sort_y = row1_min.y;
    if (one_row) {
      search_x = cursor_x;
      search_y = row1_min.y;
      cursor_x += search_w;
      sort_x = cursor_x;
      sort_y = row1_min.y;
      draw_search(search_x, search_y, search_w);
      draw_sort(sort_x, sort_y, sort_w);
    } else {
      sort_x = cursor_x;
      sort_y = row1_min.y;
      draw_sort(sort_x, sort_y, sort_w);
      search_x = row1_min.x;
      search_y = row1_min.y + rail_h + rail_gap;
      draw->AddRectFilled(ImVec2(search_x, search_y), ImVec2(search_x + avail, search_y + rail_h), pal().canvas);
      draw_search(search_x, search_y, search_w);
    }

    const ImVec2 row2_min(row1_min.x, row1_min.y + rail_h + rail_gap);
    const ImVec2 row2_max(row1_min.x + avail, row2_min.y + rail_h);
    const auto seam = [&](float x, ImVec2 min, ImVec2 max) {
      draw->AddLine(ImVec2(x, min.y + px(4)), ImVec2(x, max.y - px(4)), pal().line, 1.0f);
    };
    seam(row1_min.x + fav_w, row1_min, row1_max);
    if (has_game) seam(game_right, row1_min, row1_max);
    if (one_row) seam(search_x + search_w, row1_min, row1_max);
    draw->AddRect(ImVec2(row1_min.x + 0.5f, row1_min.y + 0.5f), ImVec2(row1_max.x - 0.5f, row1_max.y - 0.5f), pal().line, 0.0f, 0, 1.0f);
    if (!one_row) {
      draw->AddRect(ImVec2(row2_min.x + 0.5f, row2_min.y + 0.5f), ImVec2(row2_max.x - 0.5f, row2_max.y - 0.5f), pal().line, 0.0f, 0, 1.0f);
    }
    const float filter_height = one_row ? rail_h : rail_h * 2 + rail_gap;
    ImGui::SetCursorScreenPos(ImVec2(row1_min.x, row1_min.y + filter_height + px(8)));
  }

  std::vector<UiMedia> list;
  if (panel.rail_tab != 3) {
    const auto& source = panel.rail_tab == 0   ? store.clips
                         : panel.rail_tab == 1 ? store.recordings
                         : panel.rail_tab == 2 ? store.screenshots
                                               : shared;
    for (const UiMedia& item : source) {
      if (panel.rail_tab != 4 && shared_item(item)) continue;  // received files live under Shared
      if (panel.rail_tab == 0 && !panel.game.empty() && item.folder != panel.game) continue;
      if (panel.rail_tab == 1 && !panel.recording_game.empty()) {
        const std::string folder = item.recording && item.folder == "Recordings" ? std::string() : item.folder;
        if (folder != panel.recording_game) continue;
      }
      if (panel.rail_tab == 2 && !panel.screenshot_game.empty() && item.folder != panel.screenshot_game) continue;
      if (!library_matches(store.library_query, item.name, item.folder)) continue;
      if (panel.favorites_only && !favorite_has(store.favorites, item.file)) continue;
      list.push_back(item);
    }
    sort_library(list, store.library_sort);
    selection_prune(panel.selected_files, list);
  } else {
    panel.select_mode = false;
    panel.selected_files.clear();
    panel.select_anchor.clear();
    // The Timeline is read again while its tab is on screen: its chunks leave as the retention window moves, and one
    // session can open or end while the panel is open.
    store.refresh_sessions(store.sessions_loaded ? 5000 : 0);
  }

  auto begin_batch_delete = [&] {
    if (panel.selected_files.empty()) return;
    panel.removing_batch.clear();
    for (const UiMedia& item : list) {
      if (selection_has(panel.selected_files, item.file)) panel.removing_batch.push_back(item);
    }
    if (!panel.removing_batch.empty()) panel.remove_batch_open = true;
  };

  // Match the filter rail's height. Reserve both actions so picking another clip never moves them.
  if (panel.rail_tab != 3 && panel.select_mode) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const Palette& sp = pal();
    constexpr float action_h = 28;
    const float bar_h = px(action_h), gap = px(6), pad = px(8);
    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 bmin = ImGui::GetCursorScreenPos();
    const ImVec2 bmax(bmin.x + avail, bmin.y + bar_h);
    const float mid_y = bmin.y + bar_h * 0.5f;

    const size_t sel_count = panel.selected_files.size();
    const bool all_selected = !list.empty() && sel_count == list.size();
    const std::string size_lbl = sel_count > 0 ? format_bytes(static_cast<double>(selection_total_bytes(panel.selected_files, list))) : std::string();
    const auto measure = [](const std::string& label) { return text_width(fonts().strong, label); };
    const float action_pad = avail < px(300) ? px(8) : px(14);
    const float del_w = measure(tr("Delete")) + 2 * action_pad;
    const float done_w = measure(tr("Done")) + 2 * action_pad;
    const float left_btn_w = avail - del_w - done_w - 2 * gap;
    const ImVec2 left_max(bmin.x + left_btn_w, bmax.y);
    const float sq = px(14), count_x = bmin.x + pad * 2 + sq;
    const float room = left_max.x - pad - count_x;
    const std::string count_lbl = selection_count_label(sel_count, list.size(), room, measure);
    ImGui::SetCursorScreenPos(bmin);
    ImGui::PushID("##sel_master");
    const bool toggle_all = ImGui::InvisibleButton("##all", ImVec2(left_btn_w, bar_h), ImGuiButtonFlags_EnableNav);
    const bool all_hov = ImGui::IsItemHovered();
    const bool all_foc = ImGui::IsItemFocused();
    ImGui::PopID();
    if (toggle_all && !list.empty()) {
      if (all_selected) panel.selected_files.clear();
      else selection_select_all(panel.selected_files, list);
    }
    tooltip(all_selected ? tr("Clear selection") : tr("Select all"));
    draw->AddRectFilled(bmin, left_max, all_hov ? sp.raised : sp.canvas);
    draw->AddRect(bmin, left_max, sp.line);
    const ImVec2 sq_min(bmin.x + pad, mid_y - sq * 0.5f);
    const ImVec2 sq_max(sq_min.x + sq, sq_min.y + sq);
    draw->AddRectFilled(sq_min, sq_max, sel_count > 0 ? with_alpha(sp.accent, 0.20f) : sp.canvas);
    draw->AddRect(sq_min, sq_max, sel_count > 0 || all_hov ? sp.accent : sp.line_strong, 0.0f, 0, 1.0f);
    if (all_selected) {
      draw_icon(draw, "check", ImVec2(sq_min.x + px(1.5f), sq_min.y + px(1.5f)), sq - px(3), sp.accent, 1.7f);
    } else if (sel_count > 0) {
      draw->AddLine(ImVec2(sq_min.x + px(3), mid_y), ImVec2(sq_max.x - px(3), mid_y), sp.accent, px(1.6f));
    }
    draw_focus_ring(draw, bmin, left_max, all_foc);
    draw->PushClipRect(bmin, left_max, true);
    put_text(draw, fonts().strong, fonts().strong->LegacySize,
                  ImVec2(count_x, mid_y - fonts().strong->LegacySize * 0.5f), sp.ink, count_lbl.c_str());
    const float divider = count_x + measure(count_lbl) + pad;
    if (!size_lbl.empty() && divider + pad + text_width(fonts().small, size_lbl) <= left_max.x - pad) {
      draw->AddLine(ImVec2(divider, mid_y - px(6)), ImVec2(divider, mid_y + px(6)), sp.line_strong);
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(divider + pad, mid_y - fonts().small->LegacySize * 0.5f), sp.muted, size_lbl.c_str());
    }
    draw->PopClipRect();

    ImGui::SetCursorScreenPos(ImVec2(left_max.x + gap, bmin.y));
    if (button(tr("Delete##seldel"), Variant::danger, nullptr, sel_count == 0, unpx(del_w), action_h)) {
      begin_batch_delete();
    }
    ImGui::SetCursorScreenPos(ImVec2(bmax.x - done_w, bmin.y));
    if (button(tr("Done##seldone"), Variant::normal, nullptr, false, unpx(done_w), action_h)) {
      panel.select_mode = false;
      panel.selected_files.clear();
      panel.select_anchor.clear();
    }
    ImGui::SetCursorScreenPos(ImVec2(bmin.x, bmax.y + px(8)));
  }

  // Ctrl+A selects all visible cards in the library.
  if (panel.rail_tab != 3 && keys_free(panel) && ImGui::GetIO().KeyCtrl && !list.empty() && ImGui::IsKeyPressed(ImGuiKey_A, false)) {
    panel.select_mode = true;
    selection_select_all(panel.selected_files, list);
  }

  // Batch-delete shortcut when selecting multiple clips (Y on controller or Delete on keyboard).
  if (panel.rail_tab != 3 && panel.select_mode && !panel.selected_files.empty() && keys_free(panel) &&
      (panel.pad.y || ImGui::IsKeyPressed(ImGuiKey_Delete, false))) {
    begin_batch_delete();
  }

  // The filter and selection strips already leave the same gap as the tabs above them.
  if (panel.rail_tab == 3) ImGui::Dummy(ImVec2(0, px(2)));
  int tab_direction = 1;
  const float tab_t = tab_arrival("##rail_transition", panel.rail_tab, tab_direction);
  // Each tab owns its own scroll and layout state, so the previous tab cannot resize or shift its cards.
  const char* card_views[] = {"cards_clips", "cards_recordings", "cards_screenshots", "cards_timeline", "cards_shared"};
  ImGui::BeginChild(card_views[std::clamp(panel.rail_tab, 0, 4)], ImVec2(0, 0), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollWithMouse);
  smooth_scroll(px(96), true, 32.0f);
  // Right stick glides the library list smoothly regardless of where the mouse pointer sits.
  if (panel.pad.scroll_y != 0.0f && ImGui::GetScrollMaxY() > 0.0f &&
      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
    scroll_to_glide(ImGui::GetScrollY() - panel.pad.scroll_y * px(120));
  }
  ImDrawList* tab_draw = ImGui::GetWindowDrawList();
  const int tab_vertex = tab_draw->VtxBuffer.Size;
  const Palette& p = pal();
  // Said over the list as well as on an empty one: the footage is temporary whether or not something is kept now.
  if (panel.rail_tab == 3) {
    text_ellipsis(fonts().small, p.faint, tr("Temporary footage: the oldest deletes itself. Trim a part in the editor to keep it."),
                  ImGui::GetContentRegionAvail().x);
    ImGui::Dummy(ImVec2(0, px(6)));
  }
  if (!store.library_loaded || (panel.rail_tab == 3 && !store.sessions_loaded)) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + w / 2, pos.y + px(60)), px(9), p.accent);
    // A word under it: on a slow disk the round spinner alone reads as a frozen list.
    const std::string waiting = tr("Reading the library\xE2\x80\xA6");
    ImGui::SetCursorScreenPos(ImVec2(pos.x + (w - text_width(fonts().small, waiting)) / 2, pos.y + px(76)));
    text(fonts().small, p.muted, waiting);
  } else if (panel.rail_tab == 3 && store.sessions.empty()) {
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy(ImVec2(0, px(40)));
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 box_min(pos.x + w / 2 - px(24), pos.y), box_max(pos.x + w / 2 + px(24), pos.y + px(48));
    draw->AddRect(box_min, box_max, p.line);
    draw_icon(draw, "film", ImVec2(pos.x + w / 2 - px(10), pos.y + px(14)), px(20), p.muted);
    ImGui::Dummy(ImVec2(0, px(62)));
    // The footage is the engine's, not the person's: it is here only while it is kept, and that is said where it is seen.
    const std::string title = tr("No footage kept yet");
    const std::string body = tr("Timeline records gameplay on disk while it is on. Footage older than the window deletes itself.");
    ImGui::SetCursorPosX((w - text_width(fonts().strong, title)) / 2);
    text(fonts().strong, p.ink, title);
    ImGui::SetCursorPosX(std::max(0.0f, (w - text_width(fonts().small, body)) / 2));
    text(fonts().small, p.muted, body);
    ImGui::SetCursorPosX(std::max(0.0f, (w - text_width(fonts().small, tr("Save a clip from the footage to keep it for good."))) / 2));
    text(fonts().small, p.muted, tr("Save a clip from the footage to keep it for good."));
    // The deck's Timeline row opens the viewer over a game; this tab is only the list of what is kept.
    const std::string key = store.chord("view_clip");
    if (!key.empty()) {
      const std::string hint = trf("{key} opens it over your game.", {{"key", key}});
      ImGui::SetCursorPosX(std::max(0.0f, (w - text_width(fonts().small, hint)) / 2));
      text(fonts().small, p.muted, hint);
    }
  } else if (panel.rail_tab == 3) {
    // The Timeline: one card per session, never one per chunk (a half hour of footage is hundreds of chunks). A card is
    // a stretch of play the engine kept, so its length is what is left of it, and its poster is the engine's own still.
    const float gap = px(10), min_card = px(190);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float full = ImGui::GetWindowWidth();
    const float viewport = ImGui::GetContentRegionAvail().y;
    const float inset = px(2);
    const bool bar = avail < full - 0.5f;
    float layout_w = bar ? avail : full;
    GridSpec grid = card_grid(layout_w, gap, min_card);
    if (!bar) {
      const float thumb_h = std::round((grid.width - inset * 2) * 9.0f / 16.0f);
      const float card_h = inset + thumb_h + px(30);
      const int rows = (static_cast<int>(store.sessions.size()) + grid.columns - 1) / grid.columns;
      if (rows * (card_h + gap) + px(12) > viewport) {
        layout_w = full - ImGui::GetStyle().ScrollbarSize;
        grid = card_grid(layout_w, gap, min_card);
      }
    }
    const int columns = grid.columns;
    panel.rail_columns = columns;
    const float card_w = grid.width;
    const float thumb_w = card_w - inset * 2;
    const float thumb_h = std::round(thumb_w * 9.0f / 16.0f);
    const float card_h = inset + thumb_h + px(30);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const int64_t now = now_unix();
    for (size_t i = 0; i < store.sessions.size(); ++i) {
      const UiSession& item = store.sessions[i];
      const int column = static_cast<int>(i) % columns, row = static_cast<int>(i) / columns;
      const ImVec2 min(origin.x + column * (card_w + gap), origin.y + row * (card_h + gap));
      const ImVec2 max(min.x + card_w, min.y + card_h);
      ImGui::SetCursorScreenPos(min);
      ImGui::PushID(item.id.c_str());
      if (!ImGui::IsRectVisible(min, max)) {
        ImGui::Dummy(ImVec2(card_w, card_h));
        ImGui::PopID();
        continue;
      }
      const ImVec2 thumb_min(min.x + inset, min.y + inset);
      ImGui::SetCursorScreenPos(thumb_min);
      const bool clicked = ImGui::InvisibleButton("thumb", ImVec2(thumb_w, thumb_h), ImGuiButtonFlags_EnableNav);
      const bool hovered = ImGui::IsItemHovered();
      const bool card_focused = ImGui::IsItemFocused();
      const bool lit = hovered || item_focus_visible();
      const float hover = anim_item(lit ? 1.0f : 0.0f, kRateHover);
      const bool menu = ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
                        (card_focused && (panel.pad.y || (ImGui::GetIO().KeyShift && ImGui::IsKeyPressed(ImGuiKey_F10, false))));
      if (card_focused && keys_free(panel) && !ImGui::GetIO().KeyCtrl) {
        if (ImGui::IsKeyPressed(ImGuiKey_E, false)) run_session_action(env, "trim", item.id);
        else if (ImGui::IsKeyPressed(ImGuiKey_F, false)) run_session_action(env, "folder", item.id);
        else if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) {
          const bool armed = panel.timeline_erase == item.id && static_cast<int32_t>(env.now_ms - panel.timeline_erase_until) < 0;
          run_session_action(env, armed ? "erase" : "arm", item.id);
        }
      }
      if (item.poster.empty()) store.refresh_poster(item.id);
      picture(env, item.poster, "film", thumb_min, ImVec2(thumb_w, thumb_h), 0);
      // What is left of the session, not what it once was: the start of it has usually expired.
      const std::string length = format_duration(static_cast<double>(item.duration_ms) / 1000.0);
      const float lw = text_width(fonts().strong, length) + px(12), lh = fonts().strong->LegacySize + px(4);
      const ImVec2 badge(thumb_min.x, thumb_min.y + thumb_h - lh);
      draw->AddRectFilled(badge, ImVec2(badge.x + lw, badge.y + lh), with_alpha(p.canvas, 0.92f));
      put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(badge.x + px(6), badge.y + px(2)), p.ink, length.c_str());
      if (item.live) {
        // The writer is on this session now: the recording mark's dot, with its word, on a chip the poster cannot
        // eat. A bare dot in the corner reads as a speck of the picture.
        const std::string word = tr("live");
        const float cw = text_width(fonts().small, word) + px(20);
        const float ch = fonts().small->LegacySize + px(6);
        const ImVec2 chip(thumb_min.x + thumb_w - px(6) - cw, thumb_min.y + px(6));
        draw->AddRectFilled(chip, ImVec2(chip.x + cw, chip.y + ch), with_alpha(p.canvas, 0.92f));
        draw->AddCircleFilled(ImVec2(chip.x + px(7), chip.y + ch / 2), px(3), p.danger);
        put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(chip.x + px(13), chip.y + px(3)), p.ink,
                      word.c_str());
      }
      if (hover > 0.0f) {
        draw->AddRectFilled(thumb_min, ImVec2(thumb_min.x + thumb_w, thumb_min.y + thumb_h), with_alpha(p.canvas, 0.35f * hover));
        const ImVec2 c(thumb_min.x + thumb_w / 2, thumb_min.y + thumb_h / 2);
        const float half = px(16) * (0.6f + 0.4f * hover);
        draw->AddRectFilled(ImVec2(c.x - half, c.y - half), ImVec2(c.x + half, c.y + half), with_alpha(p.accent, hover));
        draw_icon(draw, "play", ImVec2(c.x - px(7.5f), c.y - px(7.5f)), px(15), with_alpha(p.on_accent, hover), 1.7f, true);
      }
      if (item.hdr) hdr_mark(draw, ImVec2(thumb_min.x + px(6), thumb_min.y + px(6)));
      const float lit_t = anim_to(ImGui::GetID("lit"), lit ? 1.0f : 0.0f, kRateState);
      const float border = 1.0f + (px(2) - 1.0f) * lit_t;
      draw->AddRect(ImVec2(min.x + border / 2, min.y + border / 2), ImVec2(max.x - border / 2, max.y - border / 2),
                    mix(p.line, p.accent, lit_t), 0, 0, border);
      // The same seamed footer the clips carry: what was played, when, how big, and the menu - one row,
      // one seam between each, so a Timeline card and a clip card read as the same kind of thing.
      const std::string size = format_bytes(static_cast<double>(item.bytes));
      const std::string when = format_when(item.started_at, now);
      const float foot_h = card_h - inset - thumb_h;
      const float foot_top = thumb_min.y + thumb_h;
      const float pad = px(7);
      const float size_cell = text_width(fonts().small, size) + pad * 2;
      const float menu_cell = px(28);
      const float when_cell = when.empty() ? 0.0f : text_width(fonts().small, when) + pad * 2;
      const bool show_when = when_cell > 0.0f && thumb_w - size_cell - menu_cell - when_cell >= px(56);
      const float menu_x0 = thumb_min.x + thumb_w - menu_cell;
      const float size_x0 = menu_x0 - size_cell;
      const float when_x0 = size_x0 - when_cell;
      const float name_x0 = thumb_min.x + pad;
      const float name_w = std::max(0.0f, (show_when ? when_x0 : size_x0) - name_x0 - pad);
      const float small_y = foot_top + (foot_h - fonts().small->LegacySize) * 0.5f;
      draw->AddLine(ImVec2(min.x + 1, foot_top), ImVec2(max.x - 1, foot_top), p.line, 1.0f);
      draw->AddLine(ImVec2(menu_x0, foot_top), ImVec2(menu_x0, max.y - 1), p.line, 1.0f);
      draw->AddLine(ImVec2(size_x0, foot_top), ImVec2(size_x0, max.y - 1), p.line, 1.0f);
      if (show_when) draw->AddLine(ImVec2(when_x0, foot_top), ImVec2(when_x0, max.y - 1), p.line, 1.0f);
      ImGui::SetCursorScreenPos(ImVec2(name_x0, small_y));
      // A session with no game marker is a desktop one: its card says so, where its own tab's name would say nothing.
      text_ellipsis(fonts().small, p.ink, item.title.empty() ? tr("Desktop") : item.title, name_w);
      if (show_when)
        put_text(draw, fonts().small, fonts().small->LegacySize,
                      ImVec2(when_x0 + (when_cell - text_width(fonts().small, when)) * 0.5f, small_y), p.muted, when.c_str());
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(size_x0 + (size_cell - text_width(fonts().small, size)) * 0.5f, small_y), p.muted, size.c_str());
      ImGui::SetCursorScreenPos(ImVec2(menu_x0 + (menu_cell - px(24)) * 0.5f, foot_top + (foot_h - px(24)) * 0.5f));
      ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);  // the arrows and a pad go from card to card: Y or Shift+F10 opens it
      const bool more = icon_button("##menu", "dots", tr("More"), false, 24, 14);
      ImGui::PopItemFlag();
      if (more || menu) ImGui::OpenPopup("##sessionmenu");
      if (hovered) tooltip(trf("{title}: temporary footage, deleted when its retention window passes.", {{"title", item.title.empty() ? tr("Desktop") : item.title}}));
      const bool armed = panel.timeline_erase == item.id && static_cast<int32_t>(env.now_ms - panel.timeline_erase_until) < 0;
      session_menu(env, "##sessionmenu", armed, [&env, id = item.id](const char* action) { run_session_action(env, action, id); });
      ImGui::SetCursorScreenPos(min);
      ImGui::Dummy(ImVec2(card_w, card_h));
      ImGui::PopID();
      if (clicked) run_session_action(env, "preview", item.id);
    }
    const int rows = (static_cast<int>(store.sessions.size()) + columns - 1) / columns;
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (card_h + gap)));
    ImGui::Dummy(ImVec2(layout_w, px(8)));
  } else if (list.empty()) {
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy(ImVec2(0, px(40)));
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 box_min(pos.x + w / 2 - px(24), pos.y), box_max(pos.x + w / 2 + px(24), pos.y + px(48));
    draw->AddRect(box_min, box_max, p.line);
    const char* empty_icon = panel.rail_tab == 0 ? "film" : panel.rail_tab == 1 ? "record" : panel.rail_tab == 2 ? "image" : "share";
    draw_icon(draw, empty_icon, ImVec2(pos.x + w / 2 - px(10), pos.y + px(14)), px(20), p.muted);
    ImGui::Dummy(ImVec2(0, px(62)));
    // A filter that matches nothing says so, and says how to see the rest: "No clips yet" would be a lie.
    const bool searching = !store.library_query.empty();
    const bool game_filtered = (panel.rail_tab == 0 && !panel.game.empty()) ||
                               (panel.rail_tab == 1 && !panel.recording_game.empty()) ||
                               (panel.rail_tab == 2 && !panel.screenshot_game.empty());
    const std::string shot_chord = env.store.chord("screenshot");
    const std::string record_chord = env.store.chord("toggle_record");
    std::string title;
    if (searching) {
      title = panel.rail_tab == 1   ? tr("No recordings match your search")
              : panel.rail_tab == 2 ? tr("No screenshots match your search")
              : panel.rail_tab == 4 ? tr("Nothing matches your search")
                                    : tr("No clips match your search");
    } else if (panel.favorites_only) {
      title = panel.rail_tab == 1   ? tr("No favorite recordings")
              : panel.rail_tab == 2 ? tr("No favorite screenshots")
              : panel.rail_tab == 4 ? tr("No favorite shared files")
                                    : tr("No favorite clips");
    } else if (game_filtered) {
      title = panel.rail_tab == 1   ? tr("No recordings from this game")
              : panel.rail_tab == 2 ? tr("No screenshots from this game")
                                    : tr("No clips from this game");
    } else {
      title = panel.rail_tab == 4   ? tr("Nothing shared yet")
              : panel.rail_tab == 1 ? tr("No recordings yet")
              : panel.rail_tab == 2 ? tr("No screenshots yet")
                                    : tr("No clips yet");
    }
    std::string body;
    if (searching) {
      body = tr("Clear the search to see the rest.");
    } else if (panel.favorites_only) {
      body = game_filtered ? tr("Pick all games or turn off favorites to see the rest.") : tr("Click the star on a card to keep it here.");
    } else if (game_filtered) {
      body = tr("Pick all games to see the rest.");
    } else if (panel.rail_tab == 4) {
      body = tr("Clips, recordings and screenshots shared with you appear here.");
    } else if (panel.rail_tab == 1) {
      body = record_chord.empty() ? std::string(tr("Press Record, or the record hotkey, and finished recordings land here."))
                                  : trf("Press Record, or {keys}, and finished recordings land here.", {{"keys", record_chord}});
    } else if (panel.rail_tab == 2) {
      body = shot_chord.empty() ? std::string(tr("Press Screenshot, or its hotkey, and it lands here."))
                                : trf("Press Screenshot, or {keys}, and it lands here.", {{"keys", shot_chord}});
    } else {
      body = tr("Press Save clip and the last moment lands here.");
    }
    ImGui::SetCursorPosX((w - text_width(fonts().strong, title)) / 2);
    text(fonts().strong, p.ink, title);
    ImGui::SetCursorPosX(std::max(0.0f, (w - text_width(fonts().small, body)) / 2));
    text(fonts().small, p.muted, body);
  } else {
    const float gap = px(10), min_card = px(190);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float full = ImGui::GetWindowWidth();
    const float viewport = ImGui::GetContentRegionAvail().y;
    const float inset = px(2);
    // Build the grid from the width the cards really have. When the list overflows, the vertical
    // scrollbar takes width away; reserving it before the cards are placed keeps the column count from
    // flipping between frames at a threshold.
    const bool bar = avail < full - 0.5f;
    float layout_w = bar ? avail : full;
    GridSpec grid = card_grid(layout_w, gap, min_card);
    if (!bar) {
      const float thumb_h = std::round((grid.width - inset * 2) * 9.0f / 16.0f);
      const float card_h = inset + thumb_h + px(30);
      const int rows = (static_cast<int>(list.size()) + grid.columns - 1) / grid.columns;
      if (rows * (card_h + gap) + px(12) > viewport) {
        layout_w = full - ImGui::GetStyle().ScrollbarSize;
        grid = card_grid(layout_w, gap, min_card);
      }
    }
    const int columns = grid.columns;
    panel.rail_columns = columns;
    const float card_w = grid.width;
    const float thumb_w = card_w - inset * 2;
    const float thumb_h = std::round(thumb_w * 9.0f / 16.0f);
    const float card_h = inset + thumb_h + px(30);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const std::string highlight = store.newest;
    const int64_t now = now_unix();
    for (size_t i = 0; i < list.size(); ++i) {
      const UiMedia& item = list[i];
      const int column = static_cast<int>(i) % columns, row = static_cast<int>(i) / columns;
      const ImVec2 min(origin.x + column * (card_w + gap), origin.y + row * (card_h + gap));
      const ImVec2 max(min.x + card_w, min.y + card_h);
      ImGui::SetCursorScreenPos(min);
      ImGui::PushID(item.file.c_str());
      if (!ImGui::IsRectVisible(min, max)) {
        ImGui::Dummy(ImVec2(card_w, card_h));
        ImGui::PopID();
        continue;
      }
      const bool newest = item.file == highlight;
      const ImVec2 thumb_min(min.x + inset, min.y + inset);
      ImGui::SetCursorScreenPos(thumb_min);
      ImGui::SetNextItemAllowOverlap();
      const bool clicked = ImGui::InvisibleButton("thumb", ImVec2(thumb_w, thumb_h), ImGuiButtonFlags_EnableNav);
      if (panel.nav_to == item.file) ImGui::FocusItem();
      const bool hovered = ImGui::IsItemHovered();
      const bool card_focused = ImGui::IsItemFocused();
      const bool nav_focus = item_focus_visible();
      if (hovered) tooltip(item.folder.empty() ? item.name : item.name + "\n" + item.folder);
      const float hover = anim_item(hovered || nav_focus ? 1.0f : 0.0f, kRateHover);
      const float press = press_t();  // C3: the card sinks a pixel and shades while it is held
      const bool menu = ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
                        (card_focused && !panel.select_mode &&
                         (panel.pad.y || (ImGui::GetIO().KeyShift && ImGui::IsKeyPressed(ImGuiKey_F10, false))));
      if (card_focused && keys_free(panel) && !ImGui::GetIO().KeyCtrl) {
        if (panel.pad.x || ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
          panel.select_mode = true;
          selection_toggle(panel.selected_files, item.file);
          panel.select_anchor = item.file;
        } else if (ImGui::IsKeyPressed(ImGuiKey_E, false)) run_media_action(env, "edit", item, list);
        else if (ImGui::IsKeyPressed(ImGuiKey_S, false)) run_media_action(env, "share", item, list);
        else if (ImGui::IsKeyPressed(ImGuiKey_C, false)) run_media_action(env, "copy", item, list);
        else if (ImGui::IsKeyPressed(ImGuiKey_F, false)) run_media_action(env, "reveal", item, list);
        else if (ImGui::IsKeyPressed(ImGuiKey_F2, false)) run_media_action(env, "rename", item, list);
        else if (!panel.select_mode && ImGui::IsKeyPressed(ImGuiKey_Delete, false)) run_media_action(env, "delete", item, list);
      }
      // C2: the picture grows 3% under the pointer (the same texture, a tighter window).
      const float sink = px(1) * press;
      thumbnail(env, item, ImVec2(thumb_min.x + sink, thumb_min.y + sink), ImVec2(thumb_w - 2 * sink, thumb_h - 2 * sink), 0,
                1.0f);
      if (press > 0.0f) draw->AddRectFilled(thumb_min, ImVec2(thumb_min.x + thumb_w, thumb_min.y + thumb_h), with_alpha(p.canvas, 0.2f * press));
      if (item.clip) {
        // The length on the frame's corner, in the card's own ink: the accent belongs to the pointer.
        const std::string length = format_duration(item.duration);
        const float lw = text_width(fonts().strong, length) + px(12), lh = fonts().strong->LegacySize + px(4);
        const ImVec2 badge(thumb_min.x, thumb_min.y + thumb_h - lh);
        draw->AddRectFilled(badge, ImVec2(badge.x + lw, badge.y + lh), with_alpha(p.canvas, 0.92f));
        put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(badge.x + px(6), badge.y + px(2)), p.ink, length.c_str());
      }
      const bool selected_card = panel.select_mode && selection_has(panel.selected_files, item.file);
      if (hover > 0.0f && !panel.select_mode) {
        // The play mark grows out of the picture as the pointer arrives.
        draw->AddRectFilled(thumb_min, ImVec2(thumb_min.x + thumb_w, thumb_min.y + thumb_h), with_alpha(p.canvas, 0.35f * hover));
        const ImVec2 c(thumb_min.x + thumb_w / 2, thumb_min.y + thumb_h / 2);
        const float half = px(16) * (0.6f + 0.4f * hover);
        draw->AddRectFilled(ImVec2(c.x - half, c.y - half), ImVec2(c.x + half, c.y + half), with_alpha(p.accent, hover));
        draw_icon(draw, item.clip ? "play" : "expand", ImVec2(c.x - px(7.5f), c.y - px(7.5f)), px(15), with_alpha(p.on_accent, hover), 1.7f, item.clip);
      } else if (selected_card) {
        draw->AddRectFilled(thumb_min, ImVec2(thumb_min.x + thumb_w, thumb_min.y + thumb_h), with_alpha(p.accent, 0.11f));
      }
      if (item.clip && item.hdr) hdr_mark(draw, ImVec2(thumb_min.x + px(6), thumb_min.y + px(6)));
      // Selection markers: a 3 px accent ribbon and a checked PICKED badge on selected cards only
      // (unselected cards stay clean with zero floating checkboxes).
      bool star_pressed = false, star_hovered = false;
      if (panel.select_mode) {
        if (selected_card) {
          draw->AddRectFilled(thumb_min, ImVec2(thumb_min.x + thumb_w, thumb_min.y + px(3)), p.accent);
          const char* const label = tr("PICKED");
          const float tag_h = px(18), tag_w = px(24) + text_width(fonts().label, label);
          const ImVec2 mark(thumb_min.x + thumb_w - tag_w - px(6), thumb_min.y + px(8));
          draw->AddRectFilled(mark, ImVec2(mark.x + tag_w, mark.y + tag_h), p.accent);
          draw_icon(draw, "check", ImVec2(mark.x + px(4), mark.y + (tag_h - px(11)) / 2), px(11), p.on_accent, 2.0f);
          put_text(draw, fonts().label, fonts().label->LegacySize,
                        ImVec2(mark.x + px(17), mark.y + (tag_h - fonts().label->LegacySize) / 2), p.on_accent, label);
        }
      } else {
        // The star sits on the card's corner: a click toggles its favorite without opening the preview.
        const bool favorite = favorite_has(store.favorites, item.file);
        const float star_side = px(24);
        const ImVec2 star_min(thumb_min.x + thumb_w - star_side - px(2), thumb_min.y + px(2));
        ImGui::SetCursorScreenPos(star_min);
        ImGui::PushID("##favorite");
        // Not a stop for the arrows or a pad, or every row would take two steps: the card's menu has it too.
        star_pressed = ImGui::InvisibleButton("##star", ImVec2(star_side, star_side));
        star_hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        draw->AddRectFilled(star_min, ImVec2(star_min.x + star_side, star_min.y + star_side),
                            with_alpha(p.canvas, star_hovered || favorite ? 0.92f : 0.68f));
        draw_star(draw, ImVec2(star_min.x + star_side * 0.5f, star_min.y + star_side * 0.5f), px(14),
                  favorite ? p.accent : star_hovered ? p.ink : p.muted, favorite);
        if (star_hovered) tooltip_rect(star_min, ImVec2(star_min.x + star_side, star_min.y + star_side),
                                       favorite ? tr("Remove from favorites") : tr("Add to favorites"));
        if (star_pressed) {
          favorite_toggle(store.favorites, item.file);
          store.dirty = true;
          env.shell.save_layout();
        }
      }
      // Animate emphasis only. The focus outline shares the card's bounds on every scroll frame.
      const bool lit = newest || hovered || nav_focus || selected_card;
      const float lit_t = anim_to(ImGui::GetID("lit"), lit ? 1.0f : 0.0f, kRateState);
      const float border = nav_focus ? px(3) : 1.0f + (px(2) - 1.0f) * lit_t;
      draw->AddRect(ImVec2(min.x + border / 2, min.y + border / 2), ImVec2(max.x - border / 2, max.y - border / 2),
                    nav_focus ? p.accent : mix(p.line, p.accent, lit_t), 0, 0, border);
      // The caption is one row of cells: the file's own name (a screenshot carries its icon), when it was saved, its
      // size and the menu, divided by the same 1 px seams the panes use. Nothing stands in for a separator, and the row
      // stays one row - the name gives way first, the size never does.
      const std::string size = format_bytes(static_cast<double>(item.size));
      const std::string when = format_when(item.mtime, now);
      const float foot_h = card_h - inset - thumb_h;
      const float foot_top = thumb_min.y + thumb_h;
      const float pad = px(7);
      // A screenshot and a recording are marked as such; an ordinary clip carries no mark.
      const char* foot_icon = !item.clip ? "image" : item.recording ? "record" : nullptr;
      const float icon_w = foot_icon ? px(14) : 0.0f, icon_gap = foot_icon ? px(6) : 0.0f;
      const float size_cell = text_width(fonts().small, size) + pad * 2;
      const float menu_cell = px(28);
      const float when_cell = when.empty() ? 0.0f : text_width(fonts().small, when) + pad * 2;
      const bool show_when = when_cell > 0.0f && thumb_w - size_cell - menu_cell - when_cell >= px(56);
      const float menu_x0 = thumb_min.x + thumb_w - menu_cell;
      const float size_x0 = menu_x0 - size_cell;
      const float when_x0 = size_x0 - when_cell;
      const float name_x0 = thumb_min.x + pad;
      const float name_w = std::max(0.0f, (show_when ? when_x0 : size_x0) - name_x0 - pad - icon_w - icon_gap);
      const float small_y = foot_top + (foot_h - fonts().small->LegacySize) * 0.5f;
      draw->AddLine(ImVec2(min.x + 1, foot_top), ImVec2(max.x - 1, foot_top), p.line, 1.0f);
      draw->AddLine(ImVec2(menu_x0, foot_top), ImVec2(menu_x0, max.y - 1), p.line, 1.0f);
      draw->AddLine(ImVec2(size_x0, foot_top), ImVec2(size_x0, max.y - 1), p.line, 1.0f);
      if (show_when) draw->AddLine(ImVec2(when_x0, foot_top), ImVec2(when_x0, max.y - 1), p.line, 1.0f);
      if (foot_icon) {
        if (item.recording) {
          // The card's recording mark: one clean solid dot, matching the footer's quiet icon weight.
          draw->AddCircleFilled(ImVec2(name_x0 + icon_w * 0.5f, foot_top + foot_h * 0.5f), std::max(px(2.0f), icon_w * 0.30f),
                                p.muted, 20);
        } else {
          draw_icon(draw, foot_icon, ImVec2(name_x0, foot_top + (foot_h - icon_w) * 0.5f), icon_w, p.muted, 1.4f);
        }
      }
      ImGui::SetCursorScreenPos(ImVec2(name_x0 + icon_w + icon_gap, small_y));
      text_ellipsis(fonts().small, p.ink, item.name, name_w);
      if (show_when)
        put_text(draw, fonts().small, fonts().small->LegacySize,
                      ImVec2(when_x0 + (when_cell - text_width(fonts().small, when)) * 0.5f, small_y), p.muted, when.c_str());
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(size_x0 + (size_cell - text_width(fonts().small, size)) * 0.5f, small_y), p.muted, size.c_str());
      ImGui::SetCursorScreenPos(ImVec2(menu_x0 + (menu_cell - px(24)) * 0.5f, foot_top + (foot_h - px(24)) * 0.5f));
      ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);  // the arrows and a pad go from card to card: Y or Shift+F10 opens it
      const bool more = icon_button("##menu", "dots", tr("More"), false, 24, 14);
      ImGui::PopItemFlag();
      if (more || menu) ImGui::OpenPopup("##cardmenu");
      media_menu(env, "##cardmenu", item, list);
      ImGui::SetCursorScreenPos(min);
      ImGui::Dummy(ImVec2(card_w, card_h));
      ImGui::PopID();
      if (clicked && !star_hovered && !star_pressed) {
        const ImGuiIO& io = ImGui::GetIO();
        if (panel.select_mode || io.KeyCtrl || io.KeyShift) {
          panel.select_mode = true;
          if (io.KeyShift && !panel.select_anchor.empty()) {
            selection_select_range(panel.selected_files, list, panel.select_anchor, item.file);
          } else {
            selection_toggle(panel.selected_files, item.file);
            panel.select_anchor = item.file;
          }
        } else {
          open_preview(env, item, list);
          g_preview_origin = PreviewOrigin{true, min, max, anim_detail::wall_seconds()};
          g_opening = OpeningState{true, item.file, anim_detail::wall_seconds()};
        }
      }
      if (g_opening.set && g_opening.file == item.file) {
        const double age = anim_detail::wall_seconds() - g_opening.at;
        if (age < 5.0) {
          // 30 frames a second while it runs, the one loop the card allows.
          anim_touch_slow();
          const float bar = card_w * 0.35f;
          const float sweep = static_cast<float>(std::fmod(age * 1.2, 1.0));
          const float x = min.x + (card_w + bar) * sweep - bar;
          draw->AddRectFilled(ImVec2(std::max(min.x, x), max.y - px(2)), ImVec2(std::min(max.x, x + bar), max.y), p.accent);
        } else {
          g_opening.set = false;
        }
      }
    }
    const int rows = (static_cast<int>(list.size()) + columns - 1) / columns;
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (card_h + gap)));
    ImGui::Dummy(ImVec2(layout_w, px(4)));
  }
  fade_since(tab_draw, tab_vertex, tab_t);
  shift_since(tab_draw, tab_vertex, px(6) * (1.0f - tab_t) * tab_direction, 0.0f);
  ImGui::EndChild();
  end_pane();
  end_nav_column();
}

// ---------------------------------------------------------------- status strip

void status_strip(ViewEnv& env) {
  // The bottom bar: a square dot and the state on the left, and the help key at the right.
  const Json& status = env.store.status;
  const StatusLine line = status_line(status, env.store.connected);
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float w = ImGui::GetContentRegionAvail().x, h = px(26);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), pal().canvas);
  draw->AddLine(pos, ImVec2(pos.x + w, pos.y), pal().accent, px(1));
  const float cy = pos.y + h / 2;
  const ImU32 dot = tone_color(line.tone);
  draw->AddRectFilled(ImVec2(pos.x + px(12), cy - px(3.5f)), ImVec2(pos.x + px(19), cy + px(3.5f)), dot);
  ImFont* small = fonts().small;
  const float text_y = cy - small->LegacySize / 2;
  const float x = pos.x + px(28);
  float right = pos.x + w - px(12);
  {
    const bool pad_connected = env.store.hotkeys["controllers"].as_int(0) > 0;
    const bool show_pad = env.panel.pad_active || (pad_connected && !env.panel.kb_active);
    struct HintPair { const char* key; const char* verb; };
    const auto draw_hints = [&](const HintPair* hints, int count) {
      float total_w = 0.0f;
      for (int i = 0; i < count; ++i) {
        total_w += text_width(fonts().strong, hints[i].key) * small->LegacySize / fonts().strong->LegacySize +
                   px(4) + text_width(small, tr(hints[i].verb));
        if (i + 1 < count) total_w += px(12);
      }
      // Trim trailing hints if the window is narrow so they never run over the status text.
      const float max_hints_w = std::max(px(120), w * 0.68f);
      while (count > 2 && total_w > max_hints_w) {
        --count;
        total_w = 0.0f;
        for (int i = 0; i < count; ++i) {
          total_w += text_width(fonts().strong, hints[i].key) * small->LegacySize / fonts().strong->LegacySize +
                     px(4) + text_width(small, tr(hints[i].verb));
          if (i + 1 < count) total_w += px(12);
        }
      }
      right -= total_w;
      float px_x = right;
      for (int i = 0; i < count; ++i) {
        put_text(draw, fonts().strong, small->LegacySize, ImVec2(px_x, text_y), pal().accent, hints[i].key);
        px_x += text_width(fonts().strong, hints[i].key) * small->LegacySize / fonts().strong->LegacySize + px(4);
        put_text(draw, small, small->LegacySize, ImVec2(px_x, text_y), pal().muted, tr(hints[i].verb));
        px_x += text_width(small, tr(hints[i].verb)) + px(12);
      }
      right -= px(12);
    };
    if (show_pad) {
      // Contextual controller prompts (shown whenever controller is active or connected).
      static const HintPair settings_p[] = {{"ls/dpad", N_("move")}, {"a", N_("change")}, {"lb/rb", N_("section")}, {"rs", N_("scroll")}, {"b", N_("panel")}};
      static const HintPair select_p[] = {{"a", N_("toggle")}, {"y", N_("delete")}, {"b", N_("done")}};
      static const HintPair panel_p[] = {{"ls/dpad", N_("move")}, {"a", N_("select")}, {"x", N_("multi")}, {"y", N_("menu")}, {"lb/rb", N_("tabs")}, {"lt/rt", N_("profile")}, {"menu", N_("settings")}};
      if (!env.panel.settings.empty()) draw_hints(settings_p, 5);
      else if (env.panel.select_mode) draw_hints(select_p, 3);
      else draw_hints(panel_p, 7);
    } else if (env.panel.kb_active) {
      // Contextual keyboard-driven prompts matching BuffrX's crisp Omarchy hint bar.
      static const HintPair settings_k[] = {{"tab/\xE2\x86\x91\xE2\x86\x93", N_("move")}, {"enter", N_("change")}, {"1-9", N_("section")}, {"esc", N_("panel")}};
      static const HintPair select_k[] = {{"space", N_("toggle")}, {"ctrl+a", N_("all")}, {"del", N_("delete")}, {"esc", N_("done")}};
      static const HintPair panel_k[] = {{"tab/\xE2\x86\x91\xE2\x86\x93\xE2\x86\x90\xE2\x86\x92", N_("move")}, {"enter", N_("select")}, {"[/]", N_("tabs")}, {"b", N_("buffer")}, {"m", N_("mic")}, {"/", N_("search")}, {",", N_("settings")}, {"f1", N_("help")}};
      if (!env.panel.settings.empty()) draw_hints(settings_k, 4);
      else if (env.panel.select_mode) draw_hints(select_k, 4);
      else draw_hints(panel_k, 8);
    } else {
      // The way to the guide: always at the right end of the strip, and a button.
      // One font for both words: the keycap and its label share a baseline instead of sitting at two heights.
      const float hint_w = text_width(small, "F1") + px(6) + text_width(small, tr("help"));
      right -= hint_w;
      ImGui::SetCursorScreenPos(ImVec2(right - px(4), pos.y));
      if (ImGui::InvisibleButton("##keyshint", ImVec2(hint_w + px(8), h), ImGuiButtonFlags_EnableNav)) env.panel.keys_open = true;
      const bool over = ImGui::IsItemHovered() || item_focus_visible();
      put_text(draw, small, small->LegacySize, ImVec2(right, text_y), pal().accent, "F1");
      put_text(draw, small, small->LegacySize, ImVec2(right + text_width(small, "F1") + px(6), text_y), over ? pal().ink : pal().muted, tr("help"));
      ImGui::SetCursorScreenPos(pos);
      right -= px(12);
    }
  }
  // A clip on its way whose sheet was put away: one line, and a press brings the sheet back.
  for (const Json& receive : env.store.links["receives"].items()) {
    if (env.panel.receive_hidden.empty() || receive["id"].as_string() != env.panel.receive_hidden) continue;
    const std::string receive_state = receive["state"].as_string();
    if (receive_state != "connecting" && receive_state != "receiving" && receive_state != "retrying") continue;
    const std::string words = receive_line(receive);
    const float words_w = text_width(small, words);
    right -= words_w + px(12);
    ImGui::SetCursorScreenPos(ImVec2(right - px(4), pos.y));
    if (ImGui::InvisibleButton("##receiving", ImVec2(words_w + px(8), h))) env.panel.receive_hidden.clear();
    put_text(draw, small, small->LegacySize, ImVec2(right, text_y), ImGui::IsItemHovered() ? pal().ink : pal().accent, words.c_str());
    ImGui::SetCursorScreenPos(pos);
    right -= px(12);
    break;
  }
  float limit = right;
  if (status["recording"].as_bool()) {
    const std::string recording = trf("rec {time}", {{"time", format_duration(status["recording_seconds"].as_double())}});
    const float rw = text_width(fonts().strong, recording) + px(24);
    const float text_end = std::min(x + text_width(small, line.tone == Tone::ok ? std::string(tr("buffering")) : line.text), limit - rw - px(16));
    const bool lit = (env.now_ms / 500) % 2 == 0;  // the same beat animation_reason asks frames on
    const ImVec2 tag(text_end + px(16), pos.y + px(4));
    draw->AddRectFilled(tag, ImVec2(tag.x + rw, pos.y + h - px(4)), lit ? pal().rec : with_alpha(pal().rec, 0.55f));
    put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(tag.x + px(12), cy - fonts().strong->LegacySize / 2), pal().canvas,
                  recording.c_str());
    limit = text_end;
  }
  // The buffer pane carries the count; the strip says only the state, and the long line when it is news.
  // It is ellipsised rather than clipped, so a fault never ends mid-word with the cause cut off.
  std::string state_text = line.tone == Tone::ok ? tr("buffering")
                           : line.tone == Tone::idle ? (status["game_wait"].as_bool() ? tr("waiting for a game") : tr("paused"))
                                                     : line.text;
  // What the encoder controller is doing, in the person's words ("effort -1", "120 -> 60 fps"): nothing at full speed (plan 008).
  if (line.tone == Tone::ok) {
    const std::string running = status["encoder_control"]["label"].as_string("");
    if (!running.empty()) state_text += " - " + running;
  }
  const float stripe_start = x + text_width(small, state_text) + px(20);
  if (!status["recording"].as_bool() && stripe_start + px(56) < limit) {
    for (int i = 0; i < 5; ++i) {
      const float sx = stripe_start + px(static_cast<float>(i) * 9);
      draw->AddLine(ImVec2(sx + px(10), pos.y + px(6)), ImVec2(sx, pos.y + h - px(6)), pal().line_strong, px(2));
    }
  }
  ImGui::SetCursorScreenPos(ImVec2(x, text_y));  // the cursor was left on the help hint: the state sits beside the dot
  text_ellipsis(small, line.tone == Tone::bad ? pal().danger : pal().ink, state_text, std::max(0.0f, limit - x - px(2)));
  if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(x, pos.y), ImVec2(limit, pos.y + h))) {
    const std::string full = line.text.empty() ? state_text : line.text;
    if (text_width(small, full) > std::max(0.0f, limit - x - px(2))) set_tooltip(full);
  }
  ImGui::SetCursorScreenPos(pos);
  ImGui::Dummy(ImVec2(w, h));
}

// ---------------------------------------------------------------- screenshot preview

void lightbox(ViewEnv& env) {
  PanelState& panel = env.panel;
  hint_keepout(ImVec2(0, 0), ImVec2(0, 0));
  if (!panel.preview_open) {
    panel.preview_fullscreen = false;
    g_preview_origin.set = false;
    env.shell.clip_picture_close();  // a preview that is no longer open takes its clip's page with it
    return;
  }
  if (panel.preview_files.empty()) {
    panel.preview_open = false;
    panel.preview_fullscreen = false;
    return;
  }
  panel.preview_index = std::clamp(panel.preview_index, 0, static_cast<int>(panel.preview_files.size()) - 1);
  if (!panel.preview_zoom) {  // fitted: nothing is zoomed or moved (opening, stepping and closing all land here)
    panel.preview_z = 1.0f;
    panel.preview_pan_x = panel.preview_pan_y = 0.0f;
  }
  const UiMedia* found = find_media(env, panel.preview_files[static_cast<size_t>(panel.preview_index)]);
  if (!found) {
    // It was moved, renamed in Explorer or deleted: say so instead of the picture just vanishing.
    const bool others = panel.preview_files.size() > 1;
    panel.preview_files.erase(panel.preview_files.begin() + panel.preview_index);
    if (others) env.store.toast(UiToast::info, tr("That file is gone"), tr("It was moved or deleted, so the preview moved on."));
    if (panel.preview_files.empty()) {
      panel.preview_open = false;
      panel.preview_fullscreen = false;
      env.store.toast(UiToast::info, tr("That file is gone"), tr("It was moved or deleted, so the preview closed."));
    }
    return;
  }
  const UiMedia item = *found;
  std::vector<UiMedia> list;
  for (const std::string& file : panel.preview_files) {
    if (const UiMedia* entry = find_media(env, file)) list.push_back(*entry);
  }
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  // Full screen fills the whole window (the titlebar is not drawn); windowed sits under it.
  const float top = panel.preview_fullscreen ? 0.0f : px(36);
  ImGui::SetNextWindowPos(ImVec2(0, top));
  ImGui::SetNextWindowSize(ImVec2(display.x, display.y - top));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, pal().canvas);
  ImGui::Begin("##preview", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
  ImGui::PopStyleColor();
  const int count = static_cast<int>(panel.preview_files.size());
  // Back and Esc: a preview opened from the quick panel goes back to it (the main panel is replaced there), any other just closes.
  // While full screen Esc first leaves full screen and keeps the preview open.
  auto leave = [&] {
    if (panel.preview_fullscreen) env.shell.set_preview_fullscreen(false);
    panel.preview_open = false;
    if (panel.pad_active) panel.nav_to = item.file;
    if (panel.preview_from_compact) {
      panel.preview_from_compact = false;
      env.shell.show("compact");
    }
  };
  auto step = [&](int delta) {
    panel.preview_index = (panel.preview_index + delta + count) % count;
    panel.preview_zoom = false;
  };
  if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) && !panel.popup_was_open) {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) || (panel.pad.b && !ImGui::IsAnyItemActive())) {
      if (panel.preview_fullscreen) env.shell.set_preview_fullscreen(false);
      else leave();
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.KeyCtrl && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_F) && panel.preview_open) {
      env.shell.set_preview_fullscreen(!panel.preview_fullscreen);
    }
    // The arrows seek where the player is part of the panel; LB / RB step the list everywhere.
    const bool arrows_step = !item.clip || !env.shell.clip_owns_arrows();
    if (count > 1 && ((arrows_step && ImGui::IsKeyPressed(ImGuiKey_RightArrow)) || panel.pad.rb)) step(1);
    if (count > 1 && ((arrows_step && ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) || panel.pad.lb)) step(-1);
    // Native controller playback & media actions inside Preview (when a header button isn't taking A).
    const bool nav_on_button = GImGui && GImGui->NavCursorVisible && GImGui->NavId != 0;
    if ((panel.pad.a && !nav_on_button) || (!nav_on_button && arrows_step && ImGui::IsKeyPressed(ImGuiKey_Space, false))) {
      if (item.clip) env.shell.clip_picture_control("toggle");
      else {
        panel.preview_zoom = !panel.preview_zoom;
        panel.preview_z = panel.preview_zoom ? 2.0f : 1.0f;
        panel.preview_pan_x = panel.preview_pan_y = 0.0f;
      }
    }
    if (item.clip && panel.pad.lt) env.shell.clip_picture_control("seek-back");
    if (item.clip && panel.pad.rt) env.shell.clip_picture_control("seek-forward");
    if (!item.clip && (panel.pad.lt || panel.pad.rt)) {
      panel.preview_z = std::clamp(panel.preview_z * (panel.pad.rt ? 1.35f : 0.74f), 1.0f, 8.0f);
      panel.preview_zoom = panel.preview_z > 1.001f;
      if (!panel.preview_zoom) panel.preview_pan_x = panel.preview_pan_y = 0.0f;
    }
    if (!item.clip && panel.preview_zoom && (panel.pad.scroll_x != 0.0f || panel.pad.scroll_y != 0.0f)) {
      panel.preview_pan_x -= panel.pad.scroll_x * px(36);
      panel.preview_pan_y += panel.pad.scroll_y * px(36);
    }
    if (panel.pad.x) run_media_action(env, "favorite", item, list);
    if (panel.pad.y) run_media_action(env, "share", item, list);
    if (panel.pad.menu) run_media_action(env, "edit", item, list);
  }
  const bool fullscreen = panel.preview_fullscreen;
  // The header is a pane of its own: what it is, where it is, and the card's actions.
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float gap = px(kGap);
  const bool received = shared_item(item);
  const ImVec2 head_min(gap, origin.y + gap), head_max(display.x - gap, origin.y + gap + px(40));
  draw_pane(draw, head_min, head_max, item.clip ? tr("clip") : tr("screenshot"), true);
  // The clip's page is a window of its own over the picture area: a hint there would be drawn under it.
  if (item.clip) hint_keepout(ImVec2(0, head_max.y + gap), ImVec2(display.x, display.y));
  // Left to right: the file's own name with when it was made on one line (a rename shows here at once), then the way
  // through the others (previous, where this one is, next), then the card's actions, which end a margin short of the
  // right edge like every other bar.
  const float actions_w = px(item.clip ? 334 : 364);  // a clip's full screen key is on its own control bar
  const float actions_x = head_max.x - px(10) - actions_w;
  const std::string place = std::to_string(panel.preview_index + 1) + " / " + std::to_string(count);
  const float counter_w = std::max(px(48), text_width(fonts().strong, place) + px(12));
  const float nav_w = px(56) + counter_w;
  const float nav_x = actions_x - nav_w - px(12);
  const float info_w = std::max(0.0f, (count > 1 ? nav_x : actions_x) - head_min.x - px(26));
  const size_t dot = item.file.find_last_of('.');
  std::string kind = dot == std::string::npos ? std::string() : item.file.substr(dot + 1);
  for (char& c : kind) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  const std::string when = format_when(item.mtime, now_unix());
  const bool hdr = item.clip && item.hdr;
  // Beside the HDR mark the line starts at its dot: the space would widen the gap on that side only.
  const std::string rest = std::string(hdr ? "" : " ") + "\xC2\xB7 " + when + " \xC2\xB7 " + format_bytes(static_cast<double>(item.size)) +
                           (kind.empty() ? std::string() : " \xC2\xB7 " + kind);
  const std::string shared_notice = tr("Shared by a friend");
  const float notice_width = received ? text_width(fonts().small, shared_notice) : 0.0f;
  const float info_at_x = head_min.x + px(14);
  const float notice = received ? notice_width + px(12) : 0.0f;
  const float rest_w = text_width(fonts().strong, rest);
  // From the name's end to the rest of the line: the mark with the same space either side, or a small gap.
  const float after_name = hdr ? px(8) + text_width(fonts().small, "HDR") + px(10) + px(6) : px(4);
  const float name_cap = std::max(0.0f, info_w - notice - rest_w - after_name);
  const ImVec2 info_at(info_at_x, head_min.y + px(12));
  ImGui::SetCursorScreenPos(info_at);
  text_ellipsis(fonts().strong, pal().ink, item.name, name_cap);
  const float name_w = std::min(text_width(fonts().strong, item.name), name_cap);
  if (hdr) {  // centred on the line's text
    const float mark_h = fonts().small->LegacySize + px(6);
    hdr_mark(draw, ImVec2(info_at.x + name_w + px(8), std::round(info_at.y + (fonts().strong->LegacySize - mark_h) / 2)));
  }
  ImGui::SetCursorScreenPos(ImVec2(info_at.x + name_w + after_name, info_at.y));
  text_ellipsis(fonts().strong, pal().muted, rest, std::max(0.0f, info_w - notice - name_w - after_name));
  if (received) {
    put_text(draw, fonts().small, fonts().small->LegacySize,
                  ImVec2(info_at.x + info_w - notice_width, info_at.y), pal().accent, shared_notice.c_str());
  }
  tooltip_rect(ImVec2(info_at.x, head_min.y), ImVec2(info_at.x + info_w, head_max.y),
               item.name + (item.folder.empty() ? std::string() : "\n" + item.folder));
  if (count > 1) {
    ImGui::SetCursorScreenPos(ImVec2(nav_x, head_min.y + px(6)));
    if (icon_button("##prev", "chevronLeft", item.clip && env.shell.clip_owns_arrows() ? tr("Previous") : tr("Previous (Left arrow)"), false, 28, 15)) step(-1);
    const ImVec2 cell(nav_x + px(28), head_min.y + px(6));
    ImGui::SetCursorScreenPos(ImVec2(cell.x + (counter_w - text_width(fonts().strong, place)) / 2, cell.y + px(6)));
    text(fonts().strong, pal().ink, place);
    ImGui::SetCursorScreenPos(ImVec2(cell.x + counter_w, cell.y));
    if (icon_button("##next", "chevronRight", item.clip && env.shell.clip_owns_arrows() ? tr("Next") : tr("Next (Right arrow)"), false, 28, 15)) step(1);
    // A seam between the way through and the actions.
    const float seam = actions_x - px(6);
    draw->AddLine(ImVec2(seam, head_min.y + px(7)), ImVec2(seam, head_max.y - px(7)), pal().line);
  }
  ImGui::SetCursorScreenPos(ImVec2(actions_x, head_min.y + px(6)));
  if (button(tr("Edit##preview"), Variant::normal, "scissors", false, 88, 28)) run_media_action(env, "edit", item, list);
  ImGui::SameLine(0, px(4));
  favorite_button(env, "##favorite", item.file, 28, 15);
  ImGui::SameLine(0, px(2));
  if (icon_button("##share", "share", tr("Share"), false, 28, 15)) run_media_action(env, "share", item, list);
  ImGui::SameLine(0, px(2));
  if (icon_button("##copy", "copy", tr("Copy to clipboard"), false, 28, 15)) run_media_action(env, "copy", item, list);
  ImGui::SameLine(0, px(2));
  if (icon_button("##reveal", "folder", tr("Show in folder"), false, 28, 15)) run_media_action(env, "reveal", item, list);
  ImGui::SameLine(0, px(2));
  if (icon_button("##rename", "edit", tr("Rename"), false, 28, 15)) run_media_action(env, "rename", item, list);
  ImGui::SameLine(0, px(2));
  if (icon_button("##delete", "trash", per_system(tr("Delete"), tr("Move to Trash")), false, 28, 15, true)) run_media_action(env, "delete", item, list);
  if (!item.clip) {
    ImGui::SameLine(0, px(2));
    if (icon_button("##fullscreen", fullscreen ? "compact" : "expand",
                    fullscreen ? tr("Exit full screen (Esc)") : tr("Full screen (F)"), false, 28, 15)) {
      env.shell.set_preview_fullscreen(!fullscreen);
    }
  }
  ImGui::SameLine(0, px(8));
  if (button(tr("Back##preview"), Variant::ghost, nullptr, false, 56, 28)) leave();
  tooltip(tr("Back (Esc)"));

  // The picture: a clip is the page's own, a screenshot is fitted here and zooms with the wheel (middle button moves it).
  const ImVec2 area_min(gap, head_max.y + gap);
  const ImVec2 area_size(display.x - gap * 2, std::max(0.0f, display.y - area_min.y - gap));
  draw->AddRect(area_min, ImVec2(area_min.x + area_size.x, area_min.y + area_size.y), pal().line);
  if (item.clip) {
    // A clip is the page's own picture: a WebView2 child of this window, placed on this rectangle, so nothing is drawn over it.
    // A sheet over the picture hides it; a file the page cannot play says so here, with the screenshot's own way out.
    const PixelRect place{static_cast<int>(area_min.x + 1), static_cast<int>(area_min.y + 1), static_cast<int>(area_min.x + area_size.x - 1),
                     static_cast<int>(area_min.y + area_size.y - 1)};
    // A sheet or a popup that the panel draws over the picture (keys_free counts the preview itself, so it is not used here).
    const bool sheet_up = panel.share_open || panel.rename_open || panel.remove_open || panel.remove_batch_open || panel.buffer_stop_open || panel.recorder_open ||
                          panel.keys_open || !panel.recording.empty() || !panel.link_offer.empty() ||
                          ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    const ClipPicture picture = env.shell.clip_picture(item.file, place, sheet_up);
    if (picture == ClipPicture::playing) g_opening.set = false;  // 6.6: the card's sweep ends when the picture answers
    if (picture == ClipPicture::failed) {
      const std::string message = tr("This file could not be shown here.");
      ImGui::SetCursorScreenPos(ImVec2(area_min.x + (area_size.x - text_width(fonts().body, message)) / 2, area_min.y + area_size.y / 2 - px(30)));
      text(fonts().body, pal().muted, message);
      // The panel's page plays what WebView2 decodes. The preview window makes an H.264 copy for
      // anything else, so a format the page refuses still has a way to play inside BuffrX.
      ImGui::SetCursorScreenPos(ImVec2(area_min.x + area_size.x / 2 - px(170), area_min.y + area_size.y / 2));
      if (button(tr("Preview in BuffrX##preview"), Variant::normal, "play")) {
        Json files = Json::array();
        files.push(Json(item.file));
        Json args = Json::object();
        args.set("files", files);
        args.set("preview", Json(true));
        env.store.attempt("editor.open", args, tr("The preview did not open"));
      }
      tooltip(tr("Opens the preview window, which can make this format play"));
      ImGui::SameLine(0, px(6));
      if (button(tr("Open file##preview"), Variant::normal, "external")) run_media_action(env, "open", item, list);
      tooltip(tr("Open in the default app"));
    } else if (picture != ClipPicture::playing) {
      spinner(ImGui::GetWindowDrawList(), ImVec2(area_min.x + area_size.x / 2, area_min.y + area_size.y / 2), px(12), pal().accent);
    }
  } else {
    env.shell.clip_picture_close();  // stepping from a clip in a mixed list (Shared) takes its page with it
    // A screenshot fills the same frame a clip does: the area edge to edge, an accent line inside its border. It is fitted;
    // the wheel zooms around the pointer, the middle button drags the zoomed picture, a double click fits it again.
    ImGui::SetCursorScreenPos(ImVec2(area_min.x + 1, area_min.y + 1));
    const ImVec2 inner(area_size.x - 2, area_size.y - 2);
    ImGui::BeginChild("##image", inner, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImVec2 size;
    bool failed = false;
    // Zoomed, the picture is decoded no larger than the display it is shown on: a 4K shot on a 1080p panel gains
    // nothing from a 4K texture, and decoding every one of them at 8192 px is what held gigabytes (B17). 4096 when the
    // monitor is unknown.
    const int display_box = std::max(env.display_w, env.display_h);
    const int zoom_box = display_box > 0 ? std::min(display_box, 8192) : 4096;
    const ImTextureID texture = env.images.get(item.file, panel.preview_zoom ? zoom_box : 2560, &size, &failed);
    const ImVec2 child_min = ImGui::GetCursorScreenPos();
    const ImVec2 child_max(child_min.x + inner.x, child_min.y + inner.y);
    if (texture && size.x > 0) {
      g_opening.set = false;  // 6.6: the card's sweep ends when the picture is ready
      ImGuiIO& io = ImGui::GetIO();
      const float fit = std::min(1.0f, std::min(inner.x / size.x, inner.y / size.y));  // all of it in view, never past its own pixels
      const float zoom_max = std::clamp(4.0f / fit, 1.0f, 32.0f);                         // up to four screen pixels to a picture pixel
      float z = std::clamp(panel.preview_z, 1.0f, zoom_max);
      ImVec2 pan(panel.preview_pan_x, panel.preview_pan_y);
      const ImVec2 center(child_min.x + inner.x / 2, child_min.y + inner.y / 2);
      ImGui::InvisibleButton("##picture", inner);
      const bool hover = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
      if (hover && io.MouseWheel != 0.0f) {
        // The point under the pointer stays under it.
        const float next = std::clamp(z * std::pow(1.2f, io.MouseWheel), 1.0f, zoom_max);
        const ImVec2 at(io.MousePos.x - center.x, io.MousePos.y - center.y);
        const float ratio = next / z;
        pan = ImVec2(at.x - (at.x - pan.x) * ratio, at.y - (at.y - pan.y) * ratio);
        z = next;
      }
      if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) panel.preview_panning = true;
      if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle)) panel.preview_panning = false;
      if (panel.preview_panning) {
        pan = ImVec2(pan.x + io.MouseDelta.x, pan.y + io.MouseDelta.y);
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
      }
      if (hover && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        z = 1.0f;
        pan = ImVec2(0, 0);
      }
      const ImVec2 shown(size.x * fit * z, size.y * fit * z);
      // The picture cannot be pulled off the area: a side that fits stays centred, a side that overflows keeps its edge in view.
      const float room_x = std::max(0.0f, (shown.x - inner.x) / 2), room_y = std::max(0.0f, (shown.y - inner.y) / 2);
      pan = ImVec2(std::clamp(pan.x, -room_x, room_x), std::clamp(pan.y, -room_y, room_y));
      panel.preview_z = z;
      panel.preview_pan_x = pan.x;
      panel.preview_pan_y = pan.y;
      panel.preview_zoom = z > 1.001f;
      const ImVec2 at_min(std::floor(center.x + pan.x - shown.x / 2), std::floor(center.y + pan.y - shown.y / 2));
      const ImVec2 at_max(at_min.x + std::round(shown.x), at_min.y + std::round(shown.y));
      const float grow = g_preview_origin.set && !panel.preview_zoom
                             ? ease_out(progress(anim_detail::wall_seconds() - g_preview_origin.at, kDurBase))
                             : 1.0f;
      if (grow < 1.0f) {
        // Still growing: the picture is drawn from the card's rectangle to its place (foreground, so the child does not clip it).
        anim_touch();
        const ImVec2 from_min = g_preview_origin.min, from_max = g_preview_origin.max;
        ImGui::GetForegroundDrawList()->AddImage(
            texture, ImVec2(from_min.x + (at_min.x - from_min.x) * grow, from_min.y + (at_min.y - from_min.y) * grow),
            ImVec2(from_max.x + (at_max.x - from_max.x) * grow, from_max.y + (at_max.y - from_max.y) * grow));
      } else {
        ImGui::GetWindowDrawList()->AddImage(texture, at_min, at_max);  // the child's clip keeps a zoomed picture inside the frame
      }
      if (panel.preview_zoom) {
        // What the wheel has done, and the way back; nothing is drawn over a picture that is simply fitted.
        char times[16];
        std::snprintf(times, sizeof(times), "%.1fx", static_cast<double>(z));
        const std::string level = local_number(times) + "  \xC2\xB7  " + tr("double click to fit");
        const float tag_w = text_width(fonts().small, level) + px(16), tag_h = px(24);
        const ImVec2 tag_min(child_min.x + px(10), child_max.y - tag_h - px(10));
        ImDrawList* over = ImGui::GetWindowDrawList();
        over->AddRectFilled(tag_min, ImVec2(tag_min.x + tag_w, tag_min.y + tag_h), with_alpha(pal().canvas, 0.82f));
        over->AddRect(tag_min, ImVec2(tag_min.x + tag_w, tag_min.y + tag_h), pal().line_strong);
        put_text(over, fonts().small, fonts().small->LegacySize, ImVec2(tag_min.x + px(8), tag_min.y + (tag_h - fonts().small->LegacySize) / 2),
                      pal().ink, level.c_str());
      } else {
        tooltip(tr("Scroll to zoom, middle-drag to move"));
      }
    } else if (failed) {
      const std::string message = tr("This file could not be shown here.");
      ImGui::SetCursorScreenPos(ImVec2(child_min.x + (area_size.x - text_width(fonts().body, message)) / 2, child_min.y + area_size.y / 2 - px(30)));
      text(fonts().body, pal().muted, message);
      ImGui::SetCursorScreenPos(ImVec2(child_min.x + area_size.x / 2 - px(110), child_min.y + area_size.y / 2));
      if (button(tr("Open in the default app##preview"), Variant::normal, "external")) run_media_action(env, "open", item, list);
    } else {
      spinner(ImGui::GetWindowDrawList(), ImVec2(child_min.x + area_size.x / 2, child_min.y + area_size.y / 2), px(12), pal().accent);
    }
    // The clip's page draws one accent line just inside the border; the screenshot's is drawn here, over the picture.
    ImGui::GetWindowDrawList()->AddRect(child_min, child_max, pal().accent);
    ImGui::EndChild();
  }
  // Previous and next again over the image, where the pointer already is: larger square keys at the sides, framed in
  // the accent like the focused pane so they are seen at once. A clip's picture is the page's: its keys are the header's.
  if (count > 1 && !item.clip) {
    for (int side = 0; side < 2; ++side) {
      const float half = px(24);
      const float cx = side == 0 ? area_min.x + px(40) : area_min.x + area_size.x - px(40);
      const ImVec2 c(cx, area_min.y + area_size.y / 2);
      ImGui::SetCursorScreenPos(ImVec2(c.x - half, c.y - half));
      ImGui::PushID(side);
      const bool pressed = ImGui::InvisibleButton("step", ImVec2(half * 2, half * 2), ImGuiButtonFlags_EnableNav);
      const bool hovered = ImGui::IsItemHovered() || item_focus_visible();
      ImGui::PopID();
      ImDrawList* fg = ImGui::GetWindowDrawList();
      fg->AddRectFilled(ImVec2(c.x - half, c.y - half), ImVec2(c.x + half, c.y + half), hovered ? pal().accent : with_alpha(pal().canvas, 0.82f));
      fg->AddRect(ImVec2(c.x - half, c.y - half), ImVec2(c.x + half, c.y + half), pal().accent, 0.0f, 0, px(hovered ? 2.0f : 1.0f));
      draw_icon(fg, side == 0 ? "chevronLeft" : "chevronRight", ImVec2(c.x - px(11), c.y - px(11)), px(22),
                hovered ? pal().on_accent : pal().ink);
      if (pressed) step(side == 0 ? -1 : 1);
    }
  }
  ImGui::End();
}

// ---------------------------------------------------------------- the panel

}  // namespace

void draw_panel(ViewEnv& env) {
  PanelState& panel = env.panel;
  static bool settings_was_open = false;
  static std::string nav_was;
  if (panel.nav_to == nav_was) panel.nav_to.clear();
  const bool settings_open = !panel.settings.empty();
  if (settings_open && !settings_was_open) ++panel.settings_open_epoch;
  if (settings_open != settings_was_open && panel.pad_active) panel.nav_to = settings_open ? "section" : "save";
  nav_was = panel.nav_to;
  settings_was_open = settings_open;
  timeline_notices(env.store);  // a writer state change is said once, by whichever window is open
  if (panel.settings.empty()) panel.settings_loaded.clear();  // reopening a section reads it again
  // After a rebind, say so when Windows refused the chord.
  if (!panel.check_hotkey.empty() && env.store.hotkeys_version > panel.check_hotkey_version) {
    const std::string problem = env.store.hotkeys["problems"][panel.check_hotkey].as_string();
    if (!problem.empty()) env.store.toast(UiToast::error, per_system(tr("Saved, but Windows refused it"), tr("Saved, but the desktop refused it")), problem);
    panel.check_hotkey.clear();
  }
  // The panel's keys first: while Settings is open they read nothing, so the Escape below only leaves Settings. Read the
  // other way round, one press left Settings and then hid the window.
  panel_keys(env);
  // Escape, controller B (when not editing a field), or controller MENU leaves Settings.
  // Only a Settings that was open before this frame: the MENU press that opens it is still set here.
  if (settings_open && !panel.preview_open && panel.recording.empty() && !panel.popup_was_open &&
      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
      (ImGui::IsKeyPressed(ImGuiKey_Escape) || (panel.pad.b && !ImGui::IsAnyItemActive()) || panel.pad.menu)) {
    panel.settings.clear();
  }
  // Full screen preview replaces the panel's own frame: no titlebar, deck, rail or strip under the lightbox.
  if (panel.preview_open && panel.preview_fullscreen) {
    lightbox(env);
    media_dialogs(env);
    hotkey_recorder(env);
    panel.popup_was_open = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    draw_toasts(env.store, ImVec2(display.x - px(16), display.y - px(36)), 340);
    return;
  }
  titlebar(env, panel.settings.empty() ? std::string() : std::string(tr("settings")), [&] {
    // An update waiting is the one thing the bar must say without being asked: the state beside the
    // badge, whose popup offers Restart or Later.
    if (parts::update_badge(env, false, true)) ImGui::SameLine();
    if (bar_button(env, "##editor", "scissors", tr("Open the editor"))) open_editor(env, {});
    ImGui::SameLine();
    if (bar_button(env, "##quick", "compact", tr("Compact mode"))) env.shell.show("compact");
    ImGui::SameLine();
    if (bar_button(env, "##settings", "settings", panel.settings.empty() ? tr("Settings") : tr("Back to the panel (Esc)"),
                   !panel.settings.empty())) {
      panel.settings = panel.settings.empty() ? "capture" : std::string();
    }
  });
  const float strip = px(26);
  const float gap = px(kGap);
  // The panes end a gap above the status strip, as they start a gap under the titlebar: every pane's bottom border shows.
  const float body = ImGui::GetContentRegionAvail().y - strip - gap;
  // Settings and the panel each come in when they open: the picture fades up from the ground, and Settings also rises a
  // few pixels into place.
  const ImVec2 view_at = ImGui::GetCursorScreenPos();
  const ImVec2 view_min(ImGui::GetWindowPos().x, view_at.y);
  const ImVec2 view_max(ImGui::GetWindowPos().x + ImGui::GetWindowWidth(), view_at.y + body);
  float view_arrived = 1.0f;
  if (!panel.settings.empty()) {
    view_arrived = appear(ImGui::GetID("##settings_view"), kDurBase);
    const float lift = (1.0f - view_arrived) * px(10);
    const float top = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(top + lift);
    draw_settings(env, body - lift);
    ImGui::SetCursorPosY(top + body + gap);
  } else {
    view_arrived = appear(ImGui::GetID("##panel_view"), kDurBase);
    const float total = ImGui::GetContentRegionAvail().x - gap * 2;
    // The columns are locked, not dragged: the deck keeps the 400 design units its panes need and the library takes
    // all the rest, which is the most clips the window can show, up to four columns of cards.
    const float rail_w = px(std::max(unpx(total) - 400.0f, 260.0f));
    const float row_top = ImGui::GetCursorPosY();
    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + gap, row_top));
    deck(env, total - rail_w - gap, body);
    ImGui::SameLine(0, gap);
    rail(env, rail_w, body);
    ImGui::SetCursorPosY(row_top + body + gap);
  }
  fade_in_from(ImGui::GetForegroundDrawList(), view_min, view_max, pal().canvas, view_arrived);
  status_strip(env);
  lightbox(env);
  media_dialogs(env);
  hotkey_recorder(env);
  panel.popup_was_open = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  draw_toasts(env.store, ImVec2(display.x - px(16), display.y - px(36)), 340);
}

Animation animation_reason(const ViewEnv& env) {
    constexpr uint32_t kSmooth = 16;   // a fade the eye follows (a save's flash, a row finding its place)
  const Json& status = env.store.status;
  const std::string state = status["buffer_state"].as_string();
  // A stopped buffer draws nothing that moves: its dial is still, so an idle panel does not redraw.
  if (layout_settling()) return {"layout", kSmooth};                                            // a row found its place
  if (!env.store.connected) return {"disconnected", kSpinnerMs};                                  // the spinner
  if (state == "starting" || state == "stopping") return {"buffer_changing", kSpinnerMs};         // the spinner
  // The blinking rec tag toggles every 500 ms on the wall clock; the ticker's seconds arrive with the status.
  if (status["recording"].as_bool()) return {"recording", 500, true};
  for (const Json& receive : env.store.links["receives"].items()) {                            // a clip arriving
    const std::string state = receive["state"].as_string();
    if (receive["id"].as_string() == env.panel.receive_hidden) continue;  // put away: its line changes with the state alone
    if (state == "connecting" || state == "receiving" || state == "retrying") return {"link_receiving", kSpinnerMs};
  }
  if (env.panel.settings == "storage") {                                                       // the import's spinner and bar
    const std::string import = env.store.imports["state"].as_string();
    if (import == "scanning" || import == "importing") return {"import_working", kSpinnerMs};
  }
  if (env.panel.share_open) {                                                                  // the share sheet's spinner
    const std::string share = env.store.share["state"].as_string();
    if (share == "preparing" || share == "fitting" || share == "posting") return {"share_working", kSpinnerMs};
    // The preview's dissolve between stills is drawn at the display's rate: it is only on screen while the sheet is open.
    if (env.panel.share_playing) return {"share_preview", 16};
  }
  // The strip's Save spinner, and its live edge while it is on screen: one frame each time the edge moves about a pixel
  // (100-500 ms, ui_live.cpp). Only for the window that drew the strip within the last second: the tray panel shares the state.
  const bool strip_shown = env.panel.settings.empty() && env.now_ms - env.panel.live.drawn_at < 1000;
  if (strip_shown && env.panel.live.saving) return {"timeline_saving", kSpinnerMs};
  if (strip_shown && env.panel.live.tick_ms) return {"timeline_live", env.panel.live.tick_ms};
  // A speaker on the Audio page is sounding: its waves move at 8 frames a second, and only while one is drawn.
  if (env.panel.settings == "audio" && env.now_ms < env.panel.audio_meter_until) return {"audio_meter", 125};
  // The deck's audio pane and its mixer use the same speaker: frames only while the pane drew that speaker.
  if (env.panel.settings.empty() && env.now_ms - env.panel.live.audio_drawn_at < 1000 &&
      env.now_ms < env.panel.audio_meter_until)
    return {"audio_meter", 125};
  // The app picker's peaks are measured at 4 Hz only while it is open; its rows re-sort on the same beat.
  if (env.panel.settings == "audio" && env.panel.picking_audio_app) return {"audio_picker", 250};
  if (env.panel.settings.empty() && !env.panel.preview_open &&
      env.panel.game_picker_open && status["game_wait"].as_bool())
    return {"game_picker", kGameChoicesPeriodMs};
  // About's easter egg has something due (the count forgotten, the achievement leaving): look again soon. Only for the window
  // that drew the page within the last second: the tray panel shares the state.
  if (env.panel.settings == "about" && env.now_ms - env.panel.about_drawn_at < 1000 &&
      about_frame(env.panel.about, anim_detail::wall_seconds(), anim_enabled()).waiting) {
    return {"about_egg", 100};
  }
  if (!env.store.toasts.empty()) return {};  // toasts are static; they expire through the store
  if (env.store.pulse_at && env.now_ms - env.store.pulse_at < 1000) return {"save_pulse", kSmooth};  // the tick flash a save leaves
  if (!env.store.library_loaded) return {"library_loading", kSpinnerMs};
  if (env.panel.saving && env.now_ms < env.panel.saving_until + 50) return {"saving", kSpinnerMs};
  if (env.panel.settings == "about" && !env.panel.update_checking && env.panel.update_checked_ms > 0) {
    const int64_t age = static_cast<int64_t>(std::time(nullptr)) - env.panel.update_checked_ms / 1000;
    return {"update_age", age < 60 ? 1000u : 60000u};
  }
  return {};
}


void maybe_show_whats_new(ViewEnv& env) { parts::whats_new(env); }
void maybe_show_update_restart(ViewEnv& env) { parts::update_restart_dialog(env); }
}  // namespace bx::ui
