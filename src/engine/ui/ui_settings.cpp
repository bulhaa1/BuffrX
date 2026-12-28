// Settings: nine pages on a numbered spine. Each page shows the few choices a player
// makes and keeps everything else behind one Advanced disclosure (AGENTS.md: depth never in the way).

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <unordered_map>
#include <utility>

#include "imgui_internal.h"
#include "../platform.h"
#include "../../platform/linux/game_layer.h"
#include "../update_math.h"
#include "../update_policy.h"
#include "../../version.h"
#include "../public_links.h"
#include "misc/cpp/imgui_stdlib.h"
#include "../config.h"
#include "../performance.h"
#include "../displays.h"
#include "../audio_routing.h"
#include "audio_speaker.h"
#include "ui_audio_math.h"
#include "ui_display_math.h"
#include "ui_hdr_math.h"
#include "../encoder_settings.h"
#include "../game_watch.h"
#include "../themes.h"
#include "ui_parts.h"
#include "ui_sounds.h"
#include "ui_icons.h"
#include "../../shared/fs.h"
#include "../../shared/system_words.h"

namespace bx::ui {
// A section caption: a name over a hairline (ui_live.cpp), shared with the panel's audio rack.
bool audio_caption(const char* id, const char* label, float width, const std::string& add_tip = {}, bool add_disabled = false,
                   const char* add_icon = "plus", const char* note = nullptr);
namespace {

using namespace parts;

struct Section {
  const char* id;
  const char* label;
  const char* icon;
  void (*draw)(ViewEnv&);
};
void capture_section(ViewEnv& env);
void encoder_section(ViewEnv& env);
void audio_section(ViewEnv& env);
void profiles_section(ViewEnv& env);
void storage_section(ViewEnv& env);
void hotkeys_section(ViewEnv& env);
void sharing_section(ViewEnv& env);
void theme_section(ViewEnv& env);
void about_section(ViewEnv& env);
void system_section(ViewEnv& env);
// One row per page: the id it is opened by (`settings:<id>`), its label and icon in the spine, and the
// function that draws it. The page index and the switch that used to live in draw_settings cannot drift.
const Section kSections[] = {{"capture", "Capture", "monitor", capture_section},   {"encoder", "Video", "cpu", encoder_section},
                             {"audio", "Audio", "speaker", audio_section},         {"profiles", "Profiles", "layers", profiles_section},
                             {"storage", "Storage", "hdd", storage_section},       {"hotkeys", "Hotkeys", "keyboard", hotkeys_section},
                             {"sharing", "Sharing", "share", sharing_section},     {"theme", "Theme", "palette", theme_section},
                             {"system", "System", "bell", system_section},         {"about", "About", "info", about_section}};
constexpr int kSectionCount = static_cast<int>(sizeof(kSections) / sizeof(kSections[0]));

// Loads a list a section needs once, when the section opens. A caller that names a `failure` says so on a card when the
// list cannot be read; the rest stay quiet, because a list re-read on a slow beat would repeat the same card forever.
void load(ViewEnv& env, const char* command, Json& into, bool& loading, Json args = Json::object(), const char* failure = nullptr) {
  if (loading) return;
  loading = true;
  UiStore& store = env.store;
  store.bridge_call(command, std::move(args), [&into, &loading, &store, failure](bool ok, const Json& data, const std::string&) {
    into = ok ? data : Json::array();
    loading = false;
    // `failure` points at a string literal, so it outlives the reply; the list is empty because the read failed, not because there is none.
    if (!ok && failure) store.toast(UiToast::error, failure, "Close BuffrX and open it again, then try once more.");
  });
}

// A select over integer presets that always shows the current value.
bool int_select(const char* id, int& value, const std::vector<int>& presets, const std::function<std::string(int)>& name,
                float width = 160) {
  const std::vector<int> values = with_current(presets, value);
  std::vector<std::string> labels;
  int selected = 0;
  for (size_t i = 0; i < values.size(); ++i) {
    labels.push_back(name(values[i]));
    if (values[i] == value) selected = static_cast<int>(i);
  }
  if (select(id, labels, selected, width)) {
    value = values[static_cast<size_t>(selected)];
    return true;
  }
  return false;
}

// `hint_color` 0: the hint is a description, shown on hover. A colour: the hint is state, shown on the row.
void switch_row(ViewEnv& env, const char* key, const std::string& title, const std::string& hint = std::string(),
                bool disabled = false, ImU32 hint_color = 0) {
  begin_row(title, hint, hint_color);
  const bool on = env.store.config[key].as_bool();
  if (toggle(key, on, disabled)) set(env, key, Json(!on));
  end_row();
}

// ---------------------------------------------------------------- capture

// ---------------------------------------------------------------- timeline (on the Capture page)

// What Timeline is doing, as a card at the top of its settings: a dot, a headline, one line under it, and the way out when
// it took the wrong program for a game.
void timeline_status_card(ViewEnv& env, const TimelineStatus& status, const std::string& recorded) {
  const float w = ImGui::GetContentRegionAvail().x;
  const float h = px(52);
  const ImVec2 min = ImGui::GetCursorScreenPos();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(min, ImVec2(min.x + w, min.y + h), pal().canvas);
  draw->AddRect(min, ImVec2(min.x + w, min.y + h), status.tone == 1 ? pal().accent_line : pal().line);
  const ImU32 dot = status.tone == 1 ? pal().accent : status.tone == 2 ? pal().warn : pal().faint;
  draw->AddCircleFilled(ImVec2(min.x + px(18), min.y + h / 2), px(5), dot);
  const float text_x = min.x + px(34);
  const bool button_here = !recorded.empty() && status.tone == 1;
  const float button_w = button_here ? px(112) : 0.0f;
  const float text_w = w - px(34) - px(12) - (button_here ? button_w + px(10) : 0.0f);
  ImGui::SetCursorScreenPos(ImVec2(text_x, min.y + px(9)));
  text_ellipsis(fonts().strong, pal().ink, status.headline, text_w);
  ImGui::SetCursorScreenPos(ImVec2(text_x, min.y + px(28)));
  text_ellipsis(fonts().small, pal().muted, status.detail, text_w);
  if (button_here) {
    ImGui::SetCursorScreenPos(ImVec2(min.x + w - px(12) - button_w, min.y + (h - px(28)) / 2));
    // The button takes its width in design units, like its height, and scales it itself: handed pixels it came out wider
    // than the card on a scaled monitor and ran over its edge.
    if (button("Not a game", Variant::normal, nullptr, false, 112, 28)) {
      Json list = Json::array();
      for (const Json& kept : env.store.config["game_exclusions"].items()) list.push(Json(kept.as_string()));
      list.push(Json(recorded));
      set(env, "game_exclusions", list);
    }
    tooltip("Timeline took this for a game. If it is not one, it stops, and is never taken for one again.");
  }
  ImGui::SetCursorScreenPos(ImVec2(min.x, min.y + h));
  ImGui::Dummy(ImVec2(0, px(8)));
}

// Timeline: footage kept on the disk beside the RAM ring (timeline_state.h). The ring is untouched by it. It sits with the
// other capture choices because it is one: what is recorded, and when.
void timeline_settings(ViewEnv& env) {
  const Json& config = env.store.config;
  const int minutes = static_cast<int>(config["timeline_minutes"].as_int(0));
  const bool on = minutes > 0;
  const bool everywhere = config["timeline_everywhere"].as_bool(false);
  const std::string state = env.store.status["timeline"]["state"].as_string("off");
  const std::string recorded = env.store.status["timeline"]["game"].as_string("");

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##timeline_capture", "Timeline");
  timeline_status_card(env, timeline_status(state, recorded, everywhere, minutes), recorded);

  begin_row("Keep the last", timeline_disclosure());
  {
    int chosen = timeline_length_index(minutes);
    if (segmented("##timelinelength", timeline_length_choices(), chosen)) {
      set(env, "timeline_minutes", Json(timeline_length_minutes(chosen)));
    }
  }
  end_row();

  // Everything below is about what the window records, so it waits for a window: dimmed, never hidden, so the page does
  // not change shape under a click.
  if (!on) ImGui::BeginDisabled();
  begin_row("Records", everywhere ? "Games and everything else on your screen: the desktop, browsers, any program. Only a long spell with no keyboard or mouse pauses it (below)."
                                  : "Only while a game is running. The rest of the time nothing is written.");
  {
    int where = everywhere ? 1 : 0;
    if (segmented("##timelinewhere", {"Games only", "Everywhere"}, where)) set(env, "timeline_everywhere", Json(where == 1));
  }
  end_row();
  if (!on || everywhere) ImGui::BeginDisabled();
  switch_row(env, "timeline_windowed_games", "Windowed games",
             everywhere ? "Not needed: everywhere records windowed games too."
                        : per_system("Also record when a windowed game is in front, not only a fullscreen one. A game is recognised by where it is installed (a Steam, Epic, GOG, Xbox, Riot or EA library), never by looking inside it, so a game kept elsewhere is not: pick that one under Source.",
                                     "Also record when a windowed game is in front, not only a fullscreen one. A game is recognised by its program name and known game clients (Steam, Lutris, Heroic, Bottles, Prism Launcher), never by looking inside it, so a game kept elsewhere is not: add that one under Games > Remembered games."));
  if (!on || everywhere) ImGui::EndDisabled();
  if (!on || !everywhere) ImGui::BeginDisabled();
  begin_row("Pause when idle", "Stops writing the desktop after this long without keyboard or mouse, and writes again when you are back. A game is never paused for it: a controller does not count as input.");
  {
    int idle = static_cast<int>(config["timeline_idle_minutes"].as_int(0));
    if (int_select("##timelineidle", idle, timeline_idle_choices(), [](int v) { return timeline_idle_label(v); }, 160)) {
      set(env, "timeline_idle_minutes", Json(idle));
    }
  }
  end_row();
  if (!on || !everywhere) ImGui::EndDisabled();
  if (!on) ImGui::EndDisabled();
  note("What is on the disk, Erase, and when old footage is deleted are under Storage.");
  end_section();
}

void change_remembered(UiStore& store, const std::string& exe, bool forget) {
  Json args = Json::object();
  args.set("exe", Json(exe));
  args.set("forget", Json(forget));
  store.attempt("game.remembered.set", std::move(args), forget ? "Could not forget game" : "Could not remember game");
}

// One program added to a Games list (tab 0 not a game, 1 never inject, 2 remembered), typed or picked in Explorer.
void add_game_rule(UiStore& store, PanelState& panel, int tab, const std::string& raw) {
  const std::string name = normalized_exe_name(raw);
  if (name.empty()) return;
  if (tab == 2) {
    change_remembered(store, name, false);
    return;
  }
  // A preselected game shows as blocked in its own row, so open that fold.
  if (tab == 1 && hook_builtin_game(name)) panel.games_hook_builtins_open = true;
  const char* key = tab == 0 ? "game_exclusions" : "hook_off_games";
  Json list = Json::array();
  for (const Json& item : store.config[key].items()) {
    if (normalized_exe_name(item.as_string()) == name) return;
    list.push(Json(item.as_string()));
  }
  list.push(Json(name));
  Json patch = Json::object();
  patch.set(key, list);
  store.set_config(patch);
}

void capture_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  const Json& config = env.store.config;
  // A monitor plugged in while this page is open has to appear without leaving it: the list is re-read
  // on a slow beat, and the cards keep the last answer until the new one lands.
  const bool displays_stale =
      panel.displays.is_null() || (env.now_ms - panel.displays_at) >= 2000;
  if (displays_stale && !panel.displays_loading) {
    panel.displays_at = env.now_ms;
    load(env, "sources.displays", panel.displays, panel.displays_loading);
  }
  const bool window_mode = config["capture_mode"].as_string() == "window";
  // 0 Games + display, 1 Games only, 2 Display, 3 Window.
  const bool detecting = config["auto_game_capture"].as_bool();
  const int source = window_mode ? 3 : !detecting ? 2 : config["game_only"].as_bool() ? 1 : 0;
  if ((window_mode || panel.picking_window) && panel.windows.is_null() && !panel.windows_loading) load(env, "sources.windows", panel.windows, panel.windows_loading);

  begin_section("##source", "Source");
  {
    // The method actually delivering the picture, not the mode the person picked: a game that fell back to its window
    // says so here, and a refused hook never reads as one (hook-plan item 8).
    const std::string method = env.store.status["stats"]["capture_method"].as_string();
    const std::string why = env.store.status["stats"]["fallback_reason"].as_string();
    if (!why.empty() || capture_delivers(method)) {
      begin_row("Capture method", why.empty() ? "The " + method + " source is delivering the picture." : why,
                why.empty() ? pal().muted : pal().warn);
      end_row();
    }
  }
  // R2 (hook-plan): games the crash breaker decided never to hook again. This is the engine's own memory, not a
  // setting, so the row offers only the Undo. It sits by the method it explains, and says nothing when there are none.
  for (const bool crashed : {true, false})
  for (const Json& item : env.store.status["game"][crashed ? "hook_crashed" : "hook_skipped"].items()) {
    const std::string name = item.as_string();
    if (name.empty()) continue;
    ImGui::PushID(((crashed ? "hookcrash" : "hookskip") + name).c_str());
    begin_row(name, crashed ? "THE HOOK CRASHED THIS GAME; IT USES WINDOW CAPTURE" : "THE HOOK FAILED HERE; IT USES WINDOW CAPTURE",
              pal().warn);
    if (button(crashed ? "Undo##hook_crash_clear" : "Try again##hook_retry", Variant::normal, nullptr, false, 0, 28)) {
      Json args = Json::object();
      args.set("exe", Json(name));
      env.store.bridge_call("game.hook_crash_clear", std::move(args),
                            [&store = env.store](bool ok, const Json&, const std::string&) {
                              if (!ok) return;
                              store.bridge_call("status.get", Json::object(), [&store](bool got, const Json& status, const std::string&) {
                                if (got) store.status = status;
                              });
                            });
    }
    end_row();
    ImGui::PopID();
  }
  // The desktop's own dialog picks the window where BuffrX is not told which windows there are.
  const bool desktop_picks = !captures_window_by_id();
  const auto ask_for_window = [&] {
    Json args = Json::object();
    args.set("auto_game_capture", Json(false));
    args.set("game_only", Json(false));
    args.set("mode", Json("window"));
    args.set("window_id", Json(""));
    args.set("window_name", Json(""));
    env.store.attempt("capture.set", args, "Window not selected", [&store = env.store](const Json&) { store.refresh_config(); });
  };
  // One description per choice, shown when the pointer is over that choice (and the chosen one's when it is not).
  const std::vector<std::string> source_hints = {
      "Your display, switching to a game on its own when one is fullscreen, and back when it closes.",
      "Only games. The buffer pauses when the game closes and starts on the next one. The desktop is never captured.",
      "Always the whole display. Games are not detected, but a clip is still filed under the game on screen.",
      "One window, wherever it is. Nothing else is captured."};
  begin_row("What to capture", source_hints[static_cast<size_t>(source)]);
  int choice = source;
  if (segmented("##source", {"Games + display", "Games only", "Display", "Window"}, choice, 0.0f, 28.0f, nullptr, 12.0f, source_hints)) {
    panel.picking_window = choice == 3 && !desktop_picks;
    if (choice == 3 && desktop_picks) ask_for_window();
    Json patch = Json::object();
    if (choice < 3) {
      patch.set("auto_game_capture", Json(choice < 2));
      patch.set("game_only", Json(choice == 1));
      // Between the two game modes a game that is being captured stays captured: forcing the display here left the ring
      // on the desktop while games only claimed it never would (and the game poll thought the game was still captured).
      if (!(choice < 2 && config["capture_mode"].as_string() == "game")) patch.set("capture_mode", Json("display"));
      env.store.set_config(patch);
    } else if (!desktop_picks) {
      // The choice is not made until a window is: nothing is applied here.
      panel.windows = Json();
    }
  }
  end_row();
  if (!panel.picking_window && source != 3 && panel.displays.is_array() && !panel.displays.items().empty()) {
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, px(4)));
    const float avail = ImGui::GetContentRegionAvail().x;
    const float gap = px(8);
    const auto& displays = panel.displays.items();
    size_t primary = 0;
    for (size_t i = 0; i < displays.size(); ++i) if (displays[i]["primary"].as_bool()) primary = i;
    const DisplayCardLayout layout = display_card_layout(displays.size(), primary, unpx(avail));
    const float card_w = px(layout.width), card_h = px(52);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    // Which card the capture is on now. The saved device is the choice, followed wherever a reorder puts
    // it; while that device is gone ObsHost captures the primary and says so, so the primary card is on.
    // The old index is never the answer: after a rearrange it is another screen.
    const std::string saved_device = config["display_name"].as_string();
    std::string captured_device;
    for (const Json& display : panel.displays.items()) {
      if (!saved_device.empty() && display["device"].as_string() == saved_device) captured_device = saved_device;
    }
    if (saved_device.empty()) {
      const int saved_id = config["display_id"].as_int(-1);
      for (const Json& display : panel.displays.items())
        if (display["id"].as_int(-1) == saved_id) captured_device = display["device"].as_string();
    }
    if (captured_device.empty()) {
      for (const Json& display : panel.displays.items())
        if (display["primary"].as_bool()) captured_device = display["device"].as_string();
    }
    for (const DisplayCardSlot& slot : layout.slots) {
      const Json& display = displays[slot.index];
      const int id = static_cast<int>(display["id"].as_int());
      const ImVec2 min(origin.x + px(slot.x), origin.y + px(slot.y));
      ImGui::SetCursorScreenPos(min);
      ImGui::PushID(id);
      const bool chosen = !config["capture_all_displays"].as_bool() &&
                          config["capture_mode"].as_string() != "window" && !captured_device.empty() &&
                          display["device"].as_string() == captured_device;
      if (ImGui::InvisibleButton("display", ImVec2(card_w, card_h))) {
        Json args = Json::object();
        args.set("mode", Json("display"));
        args.set("display_id", Json(id));
        // The card's device travels with its number: the engine refuses the pair if a rearrange made it
        // stale instead of capturing whatever is at that index now.
        args.set("display_name", Json(display["device"].as_string()));
        args.set("capture_all_displays", Json(false));
        panel.displays_at = 0;  // the list is redrawn from the desk as it is now, even after a refusal
        env.store.attempt("capture.set", args, "Display not selected", [&store = env.store](const Json&) { store.refresh_config(); });
      }
      const bool hovered = ImGui::IsItemHovered();
      ImDrawList* draw = ImGui::GetWindowDrawList();
      draw->AddRectFilled(min, ImVec2(min.x + card_w, min.y + card_h), chosen ? pal().raised : pal().canvas);
      draw->AddRect(min, ImVec2(min.x + card_w, min.y + card_h), chosen ? pal().accent : (hovered ? pal().muted : pal().line), 0, 0, chosen ? px(2) : 1.0f);
      draw_icon(draw, "monitor", ImVec2(min.x + px(12), min.y + (card_h - px(20)) / 2), px(20), chosen ? pal().accent : pal().faint);
      const std::string name = display["primary"].as_bool() ? "Primary display" : "Display " + std::to_string(id + 1);
      tooltip(display["name"].as_string() + "\n" + display["device"].as_string());
      // The name ends in an ellipsis at the card's edge, never under it.
      ImGui::SetCursorScreenPos(ImVec2(min.x + px(42), min.y + px(9)));
      text_ellipsis(fonts().strong, pal().ink, name, card_w - px(42) - px(10));
      const std::string size = std::to_string(display["width"].as_int()) + " \xC3\x97 " + std::to_string(display["height"].as_int());
      draw->AddText(fonts().small, fonts().small->LegacySize, ImVec2(min.x + px(42), min.y + px(28)), pal().faint, size.c_str());
      ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + px(layout.height) + gap));
    ImGui::Dummy(ImVec2(0, px(2)));
  }
  // The picker closes on the pick and this line says what is captured: standing open after a choice, the only answer to a
  // click was a thin border that was already there, so a pick looked like nothing happened. Change brings the list back.
  if (window_mode && !panel.picking_window) {
    std::string capturing = config["window_name"].as_string();
    if (desktop_picks) capturing = "The window you picked";
    if (capturing.empty()) capturing = env.store.status["capture"]["target"].as_string();
    // The line is a row like every other one, so its label and its Change box share one centre and one pair of
    // seams. Placed by hand it drifted off both, because the label and the box were measured separately. The box is
    // taller than a usual row, so the row is told its height (in window pixels) and the label centres on it.
    const float change_h = 34;  // design units, as every control height here
    const char* capturing_hint = desktop_picks
        ? "Your desktop's screen-sharing dialog chooses what is recorded. Change asks it again."
        : "The window BuffrX records. Change picks another one.";
    begin_row("Capturing", capturing_hint, 0, px(change_h),
              capturing.empty() ? std::string("one window") : capturing);
    if (button("Change##window", Variant::normal, "window", false, px(124), change_h)) {
      // The list is read again on the way in: a window opened since it was last read had to be waited for and refreshed by
      // hand, which is why the list felt stale.
      panel.windows = Json();
      if (desktop_picks) ask_for_window();
      else panel.picking_window = true;
    }
    end_row();
  }
  if (panel.picking_window) {
    // The picker's own line is a row too, so its label, its two buttons and the seams above and below line up with every
    // other row in the pane instead of being placed beside them by hand.
    begin_row("Pick the window to capture", "One window is recorded. Cancel keeps the one already chosen.", 0, px(34));
    if (button("Cancel##windows", Variant::ghost, "close", false, 0, 34)) panel.picking_window = false;
    ImGui::SameLine();
    if (button("Refresh##windows", Variant::ghost, "refresh", panel.windows_loading, 0, 34)) {
      panel.windows = Json();
      load(env, "sources.windows", panel.windows, panel.windows_loading);
    }
    end_row();
    if (panel.windows_loading || panel.windows.is_null()) {
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + ImGui::GetContentRegionAvail().x / 2, pos.y + px(24)), px(8), pal().accent);
      ImGui::Dummy(ImVec2(0, px(48)));
    } else if (panel.windows.items().empty()) {
      text(fonts().small, pal().faint, "No windows found. Open the app, then refresh.");
    } else {
      // One row a window, its title on the left and its executable on the right. The rows take the list's own gap, and
      // the box is told the height they really need: it used to be told 38 px a row while the rows took 44, so a
      // six-window list always carried a scrollbar and cut its last window in half.
      const float row_h = px(40), row_gap = px(6), list_pad = px(6);
      const int count = static_cast<int>(panel.windows.items().size());
      // Whole rows only: a box that stops between two rows cuts the last window in half, and that half row is what made the
      // list look cramped. It grows to eight rows and scrolls for the rest. The padding is set here, not taken from the
      // style, so the height the box is given is the height its rows take.
      const int fit = std::max(3, static_cast<int>((px(360) - list_pad * 2) / (row_h + row_gap)));
      const int shown = std::min(count, fit);
      const float list_h = shown * row_h + (shown - 1) * row_gap + list_pad * 2;
      // The executable never takes more than half the row: a long name keeps room to read its start.
      const float exe_room = std::max(px(60), ImGui::GetContentRegionAvail().x * 0.5f);
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, row_gap));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8), list_pad));
      ImGui::BeginChild("##windows", ImVec2(0, list_h));
      for (const Json& window : panel.windows.items()) {
        const std::string id = window["id"].as_string();
        ImGui::PushID(id.c_str());
        const ImVec2 min = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x, h = row_h;
        const bool chosen = config["capture_mode"].as_string() == "window" && config["window_id"].as_string() == id;
        if (ImGui::InvisibleButton("window", ImVec2(w, h))) {
          // The picker closes now, not when the engine answers: the list is one long wait otherwise, and the page says
          // what was chosen the moment the row is pressed.
          panel.picking_window = false;
          // One window, nothing else: game detection off so it does not switch away. In the same command as the window, so
          // the game poll never runs between the two and puts the capture back on the display.
          Json args = Json::object();
          args.set("auto_game_capture", Json(false));
          args.set("game_only", Json(false));
          args.set("mode", Json("window"));
          args.set("window_id", Json(id));
          args.set("window_name", Json(window["name"].as_string()));
          env.store.attempt("capture.set", args, "Window not selected", [&store = env.store, &panel](const Json&) {
            panel.picking_window = false;
            store.refresh_config();
          });
        }
        const bool hovered = ImGui::IsItemHovered();
        // A minimised window is listed like any other, but it hands over no picture until it is restored, so
        // the row says so instead of recording black frames. Its name is dimmed for the same reason.
        const bool minimized = window["minimized"].as_bool();
        // The row says the whole title and its program on hover: the row itself has one line to give.
        tooltip(window["name"].as_string() + "  -  " + window["exe"].as_string() +
                (minimized ? "\nMinimized: restore it so the picture can be recorded." : std::string()));
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(min, ImVec2(min.x + w, min.y + h), chosen ? pal().raised : pal().canvas);
        draw->AddRect(min, ImVec2(min.x + w, min.y + h), chosen ? pal().accent : (hovered ? pal().muted : pal().line), 0, 0, chosen ? px(2) : 1.0f);
        const std::string exe = window["exe"].as_string();
        // The program's own icon when Windows has one (a minimised window's dimmed); the window glyph otherwise.
        if (!draw_program_icon(env.images, exe, ImVec2(min.x + px(9), min.y + (h - px(20)) / 2), px(20), minimized ? 0.55f : 1.0f))
          draw_icon(draw, "window", ImVec2(min.x + px(10), min.y + (h - px(16)) / 2), px(16), pal().faint);
        const float exe_w = std::min(text_width(fonts().small, exe), exe_room);
        const float name_max = std::max(px(40), w - px(36) - exe_w - px(20));
        draw->PushClipRect(min, ImVec2(min.x + px(36) + name_max, min.y + h), true);
        draw->AddText(fonts().body, fonts().body->LegacySize, ImVec2(min.x + px(36), min.y + (h - fonts().body->LegacySize) / 2),
                      minimized ? pal().muted : pal().ink, window["name"].as_string().c_str());
        draw->PopClipRect();
        draw->PushClipRect(ImVec2(min.x + w - exe_w - px(10), min.y), ImVec2(min.x + w - px(10), min.y + h), true);
        draw->AddText(fonts().small, fonts().small->LegacySize, ImVec2(min.x + w - px(10) - text_width(fonts().small, exe), min.y + (h - fonts().small->LegacySize) / 2),
                      pal().faint, exe.c_str());
        draw->PopClipRect();
        ImGui::PopID();
      }
      ImGui::EndChild();
      ImGui::PopStyleVar(2);
    }
  }
  // How the display is read. It sits under where the window is picked because both answer the same question - what is
  // recorded - and it used to stand above that pick, so the page asked how before it asked what.
  if (source != 3 && kOnWindows) {
    const std::string method = config["display_method"].as_string("auto");
    const int current = method == "dxgi" ? 1 : method == "wgc" ? 2 : 0;
    // The list names each API beside plain words, because "desktop duplication" alone named nothing a person could choose
    // between. What the one chosen costs stays in the row's hover hint.
    static const char* const what[3] = {
        "Fast copy, falling back to Windows' own capture.",
        "Fastest. Reads the picture from the graphics card.",
        "Asks Windows. Works where the fast copy fails."};
    begin_row("Screen capture method", what[current]);
    {
      int selected = current;
      if (select("##capturemethod", {"Automatic", "Desktop duplication (DXGI)", "Windows capture (WGC)"}, selected, 260,
                 false, {}, false, {}, false, {}, false)) {
        set(env, "display_method", Json(selected == 1 ? "dxgi" : selected == 2 ? "wgc" : "auto"));
      }
    }
    end_row();
  }
  begin_row("Stretched resolutions",
            "How a picture whose shape differs from the canvas is fitted. Stretch to fill records a 4:3 stretched-resolution game the way the monitor shows it, without black bars.");
  {
    const std::string modes[2] = {"fit", "stretch"};
    int selected = config["stretch_mode"].as_string("auto") == "stretch" ? 1 : 0;
    if (select("##stretch", {"Keep their shape", "Stretch to fill"}, selected, 260,
               false, {}, false, {}, false, {}, false)) {
      set(env, "stretch_mode", Json(modes[selected]));
    }
  }
  end_row();
  if (source != 3) switch_row(env, "capture_all_displays", "Capture all displays side by side",
                               "One wide picture of every connected display, left to right. Off records only the display chosen above; click a display card to capture just that screen.");
  switch_row(env, "capture_cursor", "Capture the cursor");
  if (env.store.status["game"]["capturing_game"].as_bool()) {
    const std::string target = env.store.status["capture"]["target"].as_string();
    note("Game selected: " + target + (config["game_only"].as_bool()
                                          ? ". The buffer waits for the next game when this one closes."
                                          : ". Capture returns to the display when the game closes."));
  }
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##buffer", "Buffer");
  begin_row("Buffer length", "How far back a saved clip reaches. The buffer always keeps all of it; its memory is shown under Video.");
  {
    int seconds = static_cast<int>(config["buffer_seconds"].as_int(60));
    if (int_select("##bufferlength", seconds, {15, 30, 60, 90, 120, 180, 300, 600, 900, 1800},
                   [](int v) { return format_span(v); })) {
      set(env, "buffer_seconds", Json(seconds));
    }
  }
  end_row();
  // Never longer than the buffer: a quick clip is a save from the same ring, and always one of the offered lengths.
  // The lengths the buffer cannot keep stay in the list, greyed, so raising the buffer again does not need the old
  // value retyped. A buffer shorter than every length leaves the control off rather than naming one it cannot keep.
  const int buffer = static_cast<int>(config["buffer_seconds"].as_int(60));
  const QuickClipRow quick = quick_clip_row(static_cast<int>(config["quick_clip_seconds"].as_int(20)), buffer);
  const bool quick_any =
      std::find(quick.unavailable.begin(), quick.unavailable.end(), false) != quick.unavailable.end();
  begin_row("Quick clip", quick_any ? "A shorter save from the same buffer."
                                    : "The buffer must be longer than " +
                                          std::to_string(quick.values.front()) + " seconds for a quick clip.",
            quick_any ? 0 : pal().muted);
  {
    std::vector<std::string> labels;
    for (int value : quick.values) labels.push_back(std::to_string(value) + " seconds");
    int selected = quick.selected;
    if (select("##quickclip", labels, selected, 160, !quick_any, {}, false, {}, false, quick.unavailable)) {
      set(env, "quick_clip_seconds", Json(quick.values[static_cast<size_t>(selected)]));
    }
  }
  end_row();
  switch_row(env, "pause_on_lock", "Pause when the PC is locked");
  switch_row(env, "pause_on_battery", "Pause on battery");
  end_section();

  timeline_settings(env);

  ImGui::Dummy(ImVec2(0, px(6)));
  // What counts as a game. Rewind's denylist is carried over and already decides; what was missing was
  // that a person could not see it. Ours are shown read-only because deleting one only brings it back
  // at the next launch - the engine's list is the authority, not this page.
  begin_section("##games", "Games");
#ifndef _WIN32
  // Linux game layer: off until asked; the engine installs or removes its files when this switches.
  begin_row("Record games directly", "Start a game with buffrx-game. In Steam: buffrx-game %command%", 0, px(28));
  {
    const char* home_env = std::getenv("HOME");
    const char* path_env = std::getenv("PATH");
    if (button("Copy##game_layer_copy", Variant::normal, "copy", false, 0, 28)) {
      if (!copy_text_to_clipboard(game_layer_copy_command(home_env ? home_env : "", path_env ? path_env : ""))) {
        env.store.toast(UiToast::error, "Command not copied", "The clipboard could not be set");
      }
    }
    tooltip("Some anti-cheat software may object.");
    ImGui::SameLine(0, px(8));
    const bool on = config["game_layer"].as_bool();
    if (toggle("##game_layer", on)) set(env, "game_layer", Json(!on));
  }
  end_row();
#endif
  {
    const Json& included = config["game_inclusions"];
    const Json& inclusion_labels = config["game_inclusion_labels"];
    env.store.ensure_exclusions(config["game_exclusions"]);
    const Json& all = env.store.exclusions;
    const std::vector<Json>& entries = all.items();
    int builtin = 0, mine = 0;
    for (const Json& entry : entries) (entry["builtin"].as_bool() ? builtin : mine) += 1;
    const Json& off = config["hook_off_games"];
    int off_count = 0;
#ifdef _WIN32
    std::vector<std::string> off_names, allowed_names;
    for (const Json& item : off.items()) {
      if (item.as_string().empty()) continue;
      off_names.push_back(item.as_string());
      // A preselected game shows in its own row, not again in the person's list.
      if (!hook_builtin_game(item.as_string())) ++off_count;
    }
    for (const Json& item : config["hook_allowed_games"].items()) allowed_names.push_back(item.as_string());
    panel.games_tab = std::clamp(panel.games_tab, 0, 2);
#else
    panel.games_tab = panel.games_tab == 2 ? 2 : 0;
#endif

    // One row for the app in front of you. Both rules live here so the same detected game never produces two
    // separate duplicate buttons under two headings.
    const std::string detected = env.store.status["game"]["detected_exe"].as_string();
    if (!detected.empty()) {
      const std::string detected_key = normalized_exe_name(detected);
      bool in_exclusions = false;
      for (const Json& item : config["game_exclusions"].items()) {
        in_exclusions = in_exclusions || normalized_exe_name(item.as_string()) == detected_key;
      }
#ifdef _WIN32
      const bool in_hook_off = game_hook_off(detected, off_names, allowed_names);
#endif
      begin_row("Detected now", "", 0, 28, detected);
      if (button("Not a game##exclude_detected", Variant::normal, nullptr, in_exclusions, 0, 28)) {
        Json list = Json::array();
        for (const Json& item : config["game_exclusions"].items()) list.push(Json(item.as_string()));
        list.push(Json(detected));
        set(env, "game_exclusions", list);
      }
      tooltip(in_exclusions ? "Already never treated as a game." : "Never treat this app as a game.");
#ifdef _WIN32
      ImGui::SameLine(0, px(8));
      if (button("Never inject##hookoff_detected", Variant::normal, nullptr, in_hook_off, 0, 28)) {
        Json list = Json::array();
        for (const Json& item : off.items()) list.push(Json(item.as_string()));
        list.push(Json(detected));
        set(env, "hook_off_games", list);
        if (hook_builtin_game(detected)) panel.games_hook_builtins_open = true;
      }
      tooltip(in_hook_off ? "Already never injected into." : "Still record this game, but capture its window and never inject the hook.");
#endif
      end_row();
    }

    const char* rule_labels[] = {"Not a game", "Never inject", "Remembered games"};
    const std::string rule_counts[] = {std::to_string(mine), std::to_string(off_count),
                                       std::to_string(included.items().size())};
    const std::vector<std::string> tab_hints = {
        "Apps that are never treated as games. Built-in exclusions stay read-only.",
        "Add games that crash or use anti-cheat. BuffrX records their window and never injects into them.",
        "Games BuffrX detects, you add by name, or you choose in the buffer are remembered here."};
    const ImVec2 rules_at = ImGui::GetCursorScreenPos();
    const float rule_width = px(174), rule_height = px(26);
    ImGui::BeginGroup();
#ifdef _WIN32
    for (const int i : {2, 0, 1}) {
#else
    for (const int i : {2, 0}) {
#endif
      ImGui::PushID(i);
      const ImVec2 at = ImGui::GetCursorScreenPos();
      if (ImGui::InvisibleButton(rule_labels[i], ImVec2(rule_width, rule_height), ImGuiButtonFlags_EnableNav))
        panel.games_tab = i;
      const bool selected = panel.games_tab == i;
      ImDrawList* draw = ImGui::GetWindowDrawList();
      const ImVec2 end(at.x + rule_width, at.y + rule_height);
      if (selected || ImGui::IsItemHovered())
        draw->AddRectFilled(at, end, pal().raised);
      if (selected) draw->AddRectFilled(at, ImVec2(at.x + px(2), end.y), pal().accent);
      if (ImGui::IsItemFocused()) draw->AddRect(at, end, pal().accent);
      ImFont* font = fonts().small;
      const float y = at.y + (rule_height - font->LegacySize) / 2;
      draw->AddText(font, font->LegacySize, ImVec2(at.x + px(8), y),
                    selected ? pal().accent : pal().ink, rule_labels[i]);
      const float count_x = end.x - px(8) - text_width(font, rule_counts[i]);
      draw->AddText(font, font->LegacySize, ImVec2(count_x, y), pal().muted, rule_counts[i].c_str());
      tooltip(tab_hints[i]);
      ImGui::PopID();
    }
    ImGui::EndGroup();
    const float rules_bottom = ImGui::GetItemRectMax().y;
    ImGui::SameLine(0, px(20));
    ImGui::BeginGroup();
    const int tab = panel.games_tab;

    const bool remembered = panel.games_tab == 2;
    const Json& source = panel.games_tab == 0 ? config["game_exclusions"] : remembered ? included : off;
    const char* rule_key = panel.games_tab == 0 ? "game_exclusions" : remembered ? "game_inclusions" : "hook_off_games";
    const char* add_label = remembered ? "Remember" : tab == 0 ? "Add exclusion" : "Add game";
    // One action column for every tab: row buttons and the add button share its width and right edge. The list's
    // scrollbar lives in the gutter to the right of it, so the column stays put whether the list scrolls or not.
    const float box_pad = px(6);  // inside the list's frame, and room for a button's focus ring
    const float gutter = ImGui::GetStyle().ScrollbarSize + box_pad;  // the same inset left and right
    const float column_right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x - gutter;
    const float action_width =
        std::max(text_width(fonts().strong, "Add exclusion"), text_width(fonts().strong, "Allow hook")) + px(24);
    const float inset = ImGui::GetStyle().FramePadding.x;
    const float row_h = std::max(ImGui::GetTextLineHeight(), px(28));
    const float row_gap = px(2);

    // A name and, when `action` is given, its button in the action column. True when the button is pressed.
    const auto list_row = [&](const std::string& label, ImU32 color, const char* action, const std::string& hint) {
      const ImVec2 at = ImGui::GetCursorScreenPos();
      if (action && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, ImVec2(column_right, at.y + row_h)))
        ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(column_right, at.y + row_h), pal().raised);
      ImGui::SetCursorScreenPos(ImVec2(at.x + inset, at.y + (row_h - fonts().body->LegacySize) / 2));
      text_ellipsis(fonts().body, color, label, column_right - at.x - inset - (action ? action_width + px(8) : 0.0f));
      bool pressed = false;
      if (action) {
        ImGui::SetCursorScreenPos(ImVec2(column_right - action_width, at.y));
        pressed = button(action, Variant::normal, nullptr, false, unpx(action_width), unpx(row_h));
        tooltip(hint);
      }
      ImGui::SetCursorScreenPos(at);
      ImGui::Dummy(ImVec2(0, row_h));
      return pressed;
    };
    // The fold for the built-in names. It sits inside the list, above what it opens, so nothing above the click moves.
    const auto fold = [&](const std::string& label, bool& open) {
      if (button(label.c_str(), Variant::normal, open ? "chevronDown" : "chevronRight", false, 0, 28)) open = !open;
    };

    // The same height on every tab and with the fold open or shut, so the add row never moves.
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, row_gap));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(gutter, box_pad));
    // The child's own border, so rows scrolled to its edge never paint over it.
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, px(1));
    ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);  // not NoBackground: ImGui drops the border with it
    ImGui::BeginChild(("##gameslist" + std::to_string(tab)).c_str(),
                      ImVec2(0, 7 * (row_h + row_gap) - row_gap + 2 * box_pad), ImGuiChildFlags_Borders);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    int own = 0;
    for (const Json& item : source.items()) {
      const std::string name = item.as_string();
      if (name.empty()) continue;
      const std::string key = normalized_exe_name(name);
      // A custom exclusion that repeats a built-in is listed once, under the built-ins.
      if (tab == 0 && exclusion_is_builtin(name)) continue;
      if (tab == 1 && hook_builtin_game(name)) continue;
      ++own;
      const std::string label = remembered ? inclusion_labels[key].as_string(name) : name;
      ImGui::PushID((std::string(rule_key) + name).c_str());
      if (list_row(label, pal().ink, remembered ? "Forget" : "Remove",
                   remembered ? "Remove " + label + " from the list and stop remembering it automatically."
                   : tab == 0 ? "Remove exclusion for " + name
                              : "Remove " + name + " from your never-inject list.")) {
        if (remembered) {
          change_remembered(env.store, key, true);
        } else {
          Json list = Json::array();
          for (const Json& kept : source.items()) {
            if (normalized_exe_name(kept.as_string()) != key) list.push(Json(kept.as_string()));
          }
          set(env, rule_key, list);
        }
      }
      ImGui::PopID();
    }
    if (own == 0) {
      list_row(remembered ? "No games remembered yet." : tab == 0 ? "No custom exclusions." : "No games added yet.",
               pal().muted, nullptr, std::string());
    }
    if (tab == 0 && builtin > 0) {
      fold("Built-in exclusions (" + std::to_string(builtin) + ")##builtintoggle", panel.games_builtins_open);
      if (panel.games_builtins_open) {
        for (const Json& entry : entries) {
          if (entry["builtin"].as_bool()) list_row(entry["name"].as_string(), pal().faint, nullptr, std::string());
        }
      }
    }
#ifdef _WIN32
    else if (tab == 1) {
      const std::vector<HookOffGame>& games = builtin_hook_off();
      fold("Preselected anti-cheat games (" + std::to_string(games.size()) + ")##hooktoggle", panel.games_hook_builtins_open);
      if (panel.games_hook_builtins_open) {
        for (const HookOffGame& game : games) {
          const bool blocked = hook_game_blocked(game, off_names, allowed_names);
          ImGui::PushID(game.title);
          if (list_row(blocked ? std::string(game.title) + " \xC2\xB7 blocked" : std::string(game.title), pal().ink,
                       blocked ? "Allow hook" : "Block hook",
                       blocked ? std::string("Use the game hook for ") + game.title + "."
                               : std::string("Never inject into ") + game.title + ".")) {
            std::vector<std::string> names = off_names, allowed = allowed_names;
            hook_game_set(game, !blocked, names, allowed);
            Json off_list = Json::array(), allowed_list = Json::array();
            for (const std::string& name : names) off_list.push(Json(name));
            for (const std::string& name : allowed) allowed_list.push(Json(name));
            Json patch = Json::object();
            patch.set("hook_off_games", off_list);
            patch.set("hook_allowed_games", allowed_list);
            env.store.set_config(patch);
          }
          ImGui::PopID();
        }
      }
    }
#endif
    ImGui::EndChild();
    ImGui::PopStyleVar();

    // One shared add row. The active tab decides the rule, so the same name never needs two duplicate fields.
    {
      ImGui::Dummy(ImVec2(0, px(6)));
      std::string& add_text = remembered ? panel.remembered_game_text
                                        : panel.games_tab == 0 ? panel.exclusions_text : panel.hook_off_text;
      const float gap = px(8);
      const float browse_width = px(96);
      const float field_height = ImGui::GetFrameHeight();
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + gutter);
      const float field_width =
          std::max(px(60), column_right - ImGui::GetCursorScreenPos().x - action_width - browse_width - 2 * gap);
      ImGui::PushID(tab);
      const bool committed = text_field("##games_add", add_text,
                                        unpx(field_width), panel.games_tab == 0 ? per_system("myapp.exe", "myapp") : per_system("mygame.exe", "mygame"));
      tooltip(per_system("Enter the executable name, with or without .exe.", "Enter the program's file name. A Windows game keeps its own, with or without .exe."));
      ImGui::SameLine(0, gap);
      if (button("Browse##games_browse", Variant::normal, "folder", !env.store.connected, unpx(browse_width),
                 unpx(field_height))) {
        browse_program(env.store, "Choose the game's executable",
                       [&store = env.store, &panel, rule = panel.games_tab](const std::string& path) {
                         add_game_rule(store, panel, rule, path);
                       });
      }
      tooltip(per_system("Pick the .exe in Explorer", "Pick the program's file"));
      ImGui::SameLine(0, gap);
      const bool clicked = button(add_label, Variant::normal, nullptr, normalized_exe_name(add_text).empty(),
                                  unpx(action_width), unpx(field_height));
      if ((committed || clicked) && !normalized_exe_name(add_text).empty()) {
        add_game_rule(env.store, panel, panel.games_tab, add_text);
        add_text.clear();
      }
      ImGui::PopID();
    }
    ImGui::EndGroup();
    const float divider_x = rules_at.x + rule_width + px(10);
    ImGui::GetWindowDrawList()->AddLine(ImVec2(divider_x, rules_at.y),
                                      ImVec2(divider_x, std::max(rules_bottom, ImGui::GetItemRectMax().y)),
                                      pal().line);

#ifdef _WIN32
    // The card on a hook miss: name the anti-cheat found beside the game and offer the one action that stops future
    // injection. An exclusive-fullscreen game is told to change its mode, never offered a false window fallback.
    const Json miss = env.store.status["game"]["hook_miss"];
    const std::string anticheat = miss["anticheat"].as_string();
    if (miss["active"].as_bool(false) && !anticheat.empty()) {
      const std::string name = miss["exe"].as_string();
      const bool exclusive = miss["exclusive"].as_bool(false);
      if (exclusive) {
        begin_row(("Hook missed \xC2\xB7 " + anticheat).c_str(),
                  "Exclusive fullscreen: set " + (name.empty() ? std::string("this game") : name) +
                      " to Borderless Windowed. BuffrX did not inject.", pal().warn);
        end_row();
      } else {
        begin_row(("Hook missed \xC2\xB7 " + anticheat).c_str(),
                  name + " was captured through its window. BuffrX did not change the game.", pal().warn);
        if (!name.empty() && !game_hook_off(name, off_names, allowed_names) &&
            button("Never inject this game##hook_miss", Variant::normal, nullptr, false, 0, 28)) {
          Json list = Json::array();
          bool already = false;
          for (const Json& item : off.items()) {
            already = already || normalized_exe_name(item.as_string()) == normalized_exe_name(name);
            list.push(Json(item.as_string()));
          }
          if (!already) list.push(Json(name));
          set(env, "hook_off_games", list);
        }
        end_row();
      }
    }
#endif
  }
  end_section();
  // "Capture games automatically" lived here as well, a second switch for the Games + display choice
  // at the top of the page. One control for one setting.
}

// ---------------------------------------------------------------- audio

void refresh_audio_devices(ViewEnv& env) {
  PanelState& panel = env.panel;
  if (panel.devices_loading) return;
  panel.devices_loading = true;
  UiStore& store = env.store;
  store.bridge_call("devices.list", audio_devices_request(true), [&panel, &store](bool ok, const Json& data, const std::string&) {
    panel.devices_loading = false;
    panel.devices_at = tick_ms();
    if (ok) panel.devices = data;
    else store.toast(UiToast::error, "The device list did not load", "Close BuffrX and open it again, then try once more.");
  });
}

void set_audio_sources(ViewEnv& env, const Json& list) { env.store.set_config(audio_sources_patch(list)); }

// Adds one source to the latest stored list, never to the frame's snapshot: the whole array is rewritten with
// a one-field patch and every existing source keeps its ID, fields and unknown keys.
void add_audio_source(ViewEnv& env, const std::string& kind, const std::string& device_id = std::string(),
                      const std::string& device_name = std::string(), const Json& window = Json::object()) {
  const Json& latest = audio_sources_of(env.store.config);
  const std::string identity = audio_source_is_device(kind) ? device_id
                               : kind == "app"            ? window["exe"].as_string()
                                                          : std::string();
  const std::string block = audio_source_is_device(kind) || kind == "app"
                                ? audio_source_add_block_reason(latest, kind, identity)
                                : audio_source_add_block_reason(latest, kind);
  if (!block.empty()) {
    env.store.toast(UiToast::error, "Source not added", block);
    return;
  }
  if (!audio_source_kind_valid(kind)) return;
  const std::string id = audio_source_mint_id(latest);
  Json entry;
  if (kind == "output") entry = audio_source_make_output(id, device_id, device_name);
  else if (kind == "input") entry = audio_source_make_input(id, device_id, device_name);
  else if (kind == "app") entry = audio_source_make_app(id, window);
  else if (kind == "game") entry = audio_source_make_game(id);
  else entry = audio_source_make_auto(id);
  set_audio_sources(env, audio_sources_with_entry(latest, entry));
}

void draw_audio_source_add_popup(ViewEnv& env, const std::string& lock_reason, const ImVec2* anchor = nullptr) {
  PanelState& panel = env.panel;
  const Json latest = audio_sources_of(env.store.config);
  // Opened from a button, the card sits just above it instead of wherever the pointer was.
  if (anchor) ImGui::SetNextWindowPos(*anchor, ImGuiCond_Appearing, ImVec2(0.0f, 1.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(10), px(8)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().surface);
  ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
  if (ImGui::BeginPopup("##audiosourceadd")) {
    const std::string kind = panel.audio_add_kind;
    if (kind == "output" || kind == "input") {
      // The devices are the list itself: one press adds one. Esc or a press outside closes it, so there is no Cancel.
      const AudioOutputList choices = kind == "output" ? audio_output_choices(env.panel.devices, "", true)
                                                       : audio_input_choices(env.panel.devices, "", true);
      const std::string block = lock_reason.empty() ? audio_source_add_block_reason(latest, kind) : lock_reason;
      const float row_w = px(340), row_h = px(32);
      const ImVec2 head = ImGui::GetCursorScreenPos();
      ImDrawList* draw = ImGui::GetWindowDrawList();
      ImGui::SetCursorScreenPos(ImVec2(head.x, head.y + px(5)));
      text(fonts().strong, pal().ink, kind == "output" ? "ADD OUTPUT DEVICE" : "ADD MICROPHONE");
      ImGui::SetCursorScreenPos(ImVec2(head.x + row_w - px(26), head.y));
      if (icon_button("##newsourcedevicerefresh", "refresh",
                      env.panel.devices_loading ? "Reading the devices\xE2\x80\xA6" : "Refresh the device list",
                      env.panel.devices_loading, 26, 13))
        refresh_audio_devices(env);
      ImGui::SetCursorScreenPos(ImVec2(head.x, head.y + px(34)));
      draw->AddLine(ImVec2(head.x, head.y + px(31)), ImVec2(head.x + row_w, head.y + px(31)), pal().line);
      if (!block.empty()) {
        text_wrapped(fonts().small, pal().muted, block, row_w);
      } else {
        // Up to six rows show at once; a longer list scrolls inside the card.
        const size_t shown = choices.ids.size() > 0 ? choices.ids.size() - 1 : 0;
        const float list_h = std::min<float>(static_cast<float>(shown), 6.0f) * row_h;
        const float item_w = shown > 6 ? row_w - px(10) : row_w;  // a scrolling list keeps its bar clear of the names
        if (env.panel.devices_loading && shown <= 1)
          text(fonts().small, pal().faint, "Reading the devices\xE2\x80\xA6");
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::BeginChild("##newsourcelist", ImVec2(row_w, list_h), ImGuiChildFlags_None, ImGuiWindowFlags_None);
        for (size_t i = 1; i < choices.ids.size(); ++i) {
          const std::string reason = choices.unavailable[i] ? std::string("This device is not connected")
                                                            : audio_source_device_duplicate_reason(latest, kind, choices.ids[i]);
          const bool taken = !reason.empty();
          ImGui::PushID(static_cast<int>(i));
          const ImVec2 at = ImGui::GetCursorScreenPos();
          const bool pressed = ImGui::InvisibleButton("##device", ImVec2(item_w, row_h));
          const bool hovered = ImGui::IsItemHovered();
          ImDrawList* rows = ImGui::GetWindowDrawList();
          if (hovered && !taken) rows->AddRectFilled(at, ImVec2(at.x + item_w, at.y + row_h), pal().raised);
          const ImU32 ink = taken ? pal().faint : pal().ink;
          const float mid = at.y + row_h / 2;
          draw_icon(rows, kind == "output" ? "speaker" : "mic", ImVec2(at.x + px(8), mid - px(7)), px(14), taken ? pal().faint : pal().muted, 1.5f);
          const char* tag = taken ? (choices.unavailable[i] ? "offline" : "added") : nullptr;
          const float tag_w = tag ? text_width(fonts().small, tag) + px(14) : 0.0f;
          // A long device name ends in an ellipsis; the whole of it is on hover.
          ImGui::SetCursorScreenPos(ImVec2(at.x + px(30), mid - fonts().strong->LegacySize / 2));
          text_ellipsis(fonts().strong, ink, choices.labels[i], item_w - px(30) - tag_w - px(8));
          ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + row_h));
          if (tag)
            rows->AddText(fonts().small, fonts().small->LegacySize,
                          ImVec2(at.x + item_w - tag_w + px(2), mid - fonts().small->LegacySize / 2), pal().faint, tag);
          if (hovered && !taken && text_width(fonts().strong, choices.labels[i]) > item_w - px(30) - tag_w - px(8))
            tooltip(choices.labels[i]);
          if (taken && hovered) tooltip(reason);
          ImGui::PopID();
          if (pressed && !taken) {
            const std::string& label = choices.labels[i];
            add_audio_source(env, kind, choices.ids[i], label == kSystemDefaultDevice ? std::string() : label);
            panel.audio_add_kind.clear();
            ImGui::CloseCurrentPopup();
          }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
      }
    } else {
      for (const std::string& option : audio_source_menu_kinds()) {
        const std::string block = !lock_reason.empty() ? lock_reason : audio_source_add_block_reason(latest, option);
        const std::string label = audio_source_kind_label(option) + "##sourcekind" + option;
        if (button(label.c_str(), Variant::ghost, nullptr, !block.empty(), 250, 30)) {
          if (option == "output" || option == "input") {
            panel.audio_add_kind = option;
          } else if (option == "app") {
            panel.picking_audio_app = true;
            panel.audio_replace_source.clear();
            panel.audio_picked.clear();
            panel.audio_search.clear();
            panel.audio_programs_first = panel.audio_programs.is_null();
            panel.audio_add_kind.clear();
            ImGui::CloseCurrentPopup();
          } else {
            add_audio_source(env, option);
            panel.audio_add_kind.clear();
            ImGui::CloseCurrentPopup();
          }
        }
        if (!block.empty()) tooltip(block);
      }
    }
    ImGui::EndPopup();
  }
  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar();
}

bool program_active(const Json& sessions, const std::string& exe) {
  for (const Json& session : sessions["sessions"].items()) {
    if (same_program(session["exe"].as_string(), exe)) return session["active"].as_bool();
  }
  return false;
}

// The Settings application picker: same sources.windows snapshot, safe program filtering, search, loud-first
// ordering, fixed six-row footprint and multi-select add. A replace keeps the source's ID and every field
// except its program identity.
void draw_audio_settings_app_picker(ViewEnv& env, const std::string& lock_reason) {
  PanelState& panel = env.panel;
  UiStore& store = env.store;
  const Json latest_sources = audio_sources_of(store.config);
  const bool replace = !panel.audio_replace_source.empty();
  const Json replace_source = replace && audio_sources_index_of(latest_sources, panel.audio_replace_source) <
                                            latest_sources.items().size()
                                  ? latest_sources.items()[audio_sources_index_of(latest_sources, panel.audio_replace_source)]
                                  : Json::object();
  const size_t active = audio_source_manual_active(latest_sources);
  const size_t active_room = active < kAudioSourceManualAppMax ? kAudioSourceManualAppMax - active : 0;
  const bool keep = panel.audio_keep_pick;
  const Json kept_prefs = store.config["audio_app_prefs"];
  const size_t capacity = keep ? 64 : replace ? 1 : active_room;

  const float row_h = px(36), row_gap = px(4), list_pad = px(6);
  const float list_h = 6 * row_h + 5 * row_gap + list_pad * 2;
  begin_row(keep ? "Keep apps listed" : replace ? "Change application" : "Add applications",
            keep ? "Kept apps stay in the list, with their settings, even when closed. Open apps appear first."
            : replace ? "One entry per running program. The chosen app keeps this source's ID, level, mute and routing."
                    : "One entry per running program. Apps playing audio appear first.",
            0, px(34));
  if (button("Cancel##appcancel", Variant::ghost, "close", false, 0, 34)) {
    panel.audio_keep_pick = false;
    panel.picking_audio_app = false;
    panel.audio_replace_source.clear();
    panel.audio_picked.clear();
  }
  ImGui::SameLine();
  if (!replace) {
    const int picks = static_cast<int>(panel.audio_picked.size());
    const bool can_add = picks > 0 && static_cast<size_t>(picks) <= capacity && (keep || lock_reason.empty());
    if (button(("Add" + (picks > 1 ? " " + std::to_string(picks) + "##appadd" : std::string("##appadd"))).c_str(),
               Variant::primary, "plus", !can_add, 0, 34)) {
      Json latest = audio_sources_of(store.config);
      if (keep) {
        store.set_config(audio_pin_many_patch(panel.audio_picked));
      } else {
        for (const std::string& picked : panel.audio_picked) {
          for (const Json& window : panel.audio_programs.items()) {
            if (audio_exe_key(window["exe"].as_string()) != audio_exe_key(picked)) continue;
            if (!audio_source_add_block_reason(latest, "app", window["exe"].as_string()).empty()) break;
            latest = audio_sources_with_entry(latest, audio_source_make_app(audio_source_mint_id(latest), window));
            break;
          }
        }
        set_audio_sources(env, latest);
      }
      panel.audio_keep_pick = false;
      panel.picking_audio_app = false;
      panel.audio_replace_source.clear();
      panel.audio_picked.clear();
    }
    if (keep) {
      ImGui::SameLine(0, px(8));
      if (button("Browse##appbrowse", Variant::ghost, "folder", false, 0, 34)) {
        browse_program(store, "Choose the program", [&store, &panel](const std::string& path) {
          const std::string why = audio_browse_block_reason(path);
          if (!why.empty()) {
            store.toast(UiToast::error, "That program cannot be recorded", why);
            return;
          }
          store.set_config(audio_pin_many_patch({path}));
          panel.audio_keep_pick = false;
          panel.picking_audio_app = false;
          panel.audio_picked.clear();
          store.dirty = true;
        });
      }
      tooltip(per_system("Pick the program's .exe, even when it isn't open", "Pick the program's file, even when it isn't open"));
    }
  }
  end_row();
  if (!lock_reason.empty()) note(lock_reason, true);
  begin_row("Search", per_system("Filter by program name or executable. Windows audio components, virtual mixers and BuffrX are never listed.",
                                 "Filter by program name or executable. The sound system's own parts and BuffrX are never listed."));
  if (text_field("##audiosearch", panel.audio_search, 220, "Search apps", 64)) panel.audio_activity_at = env.now_ms;
  ImGui::SameLine(0, px(8));
  if (button("Refresh##apprefresh", Variant::ghost, "refresh", panel.audio_programs_loading, 0, 26)) {
    panel.audio_programs_at = 0;
    panel.audio_activity_at = env.now_ms;
  }
  end_row();

  const bool frozen = env.now_ms - panel.audio_activity_at < 1500;
  if (panel.audio_order.empty() || (!frozen && env.now_ms - panel.audio_order_at >= 1000)) {
    std::vector<Json> choices = audio_program_choices(panel.audio_programs);
    std::sort(choices.begin(), choices.end(), [&](const Json& left, const Json& right) {
      const bool loud_left = program_sounding(panel.audio_sessions, left["exe"].as_string());
      const bool loud_right = program_sounding(panel.audio_sessions, right["exe"].as_string());
      if (loud_left != loud_right) return loud_left;
      const bool run_left = program_active(panel.audio_sessions, left["exe"].as_string());
      const bool run_right = program_active(panel.audio_sessions, right["exe"].as_string());
      if (run_left != run_right) return run_left;
      return lower_text(left["exe"].as_string()) < lower_text(right["exe"].as_string());
    });
    panel.audio_order.clear();
    for (const Json& choice : choices) panel.audio_order.push_back(choice["exe"].as_string());
    panel.audio_order_at = env.now_ms;
  }

  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, row_gap));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8), list_pad));
  ImGui::BeginChild("##audioprograms", ImVec2(0, list_h), ImGuiChildFlags_None, ImGuiWindowFlags_None);
  wheel_owner_rect(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x,
                                                   ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
  const bool pointer_in_list = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
  if (pointer_in_list) panel.audio_activity_at = env.now_ms;
  const bool first_load = panel.audio_programs_first || (panel.audio_programs.is_null() && panel.audio_programs_loading);
  if (first_load) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    spinner(ImGui::GetWindowDrawList(),
            ImVec2(pos.x + ImGui::GetContentRegionAvail().x / 2, pos.y + list_h / 2 - list_pad), px(8), pal().accent);
  } else {
    int drawn = 0;
    const std::string search = lower_text(panel.audio_search);
    const auto picker_row = [&](const char* id, const std::string& name, const std::string& details, bool ticked,
                                bool in_use, bool selectable, bool activity) {
      ImGui::PushID(id);
      const ImVec2 min = ImGui::GetCursorScreenPos();
      const float width = ImGui::GetContentRegionAvail().x;
      const bool pressed = ImGui::InvisibleButton("program", ImVec2(width, row_h)) && selectable;
      const bool hovered = ImGui::IsItemHovered();
      if (hovered || ticked || ImGui::IsItemFocused() || ImGui::IsItemActive()) panel.audio_activity_at = env.now_ms;
      ImDrawList* draw = ImGui::GetWindowDrawList();
      const ImVec2 max(min.x + width, min.y + row_h);
      if (hovered) draw->AddRectFilled(min, max, pal().raised);
      draw->AddRect(min, max, ticked ? pal().accent : (hovered ? pal().line_strong : pal().line), 0, 0, 1.0f);
      audio_speaker_icon(panel.audio_sessions, id, ImVec2(min.x + px(7), min.y + (row_h - px(16)) / 2), px(16),
                         env.now_ms, panel, &env.images);
      const ImVec2 name_min(min.x + px(28), min.y + (row_h - fonts().strong->LegacySize) / 2);
      const float name_right = min.x + width - px(76);
      ImGui::PushFont(fonts().strong);
      ImGui::PushStyleColor(ImGuiCol_Text, pal().ink);
      ImGui::RenderTextEllipsis(draw, name_min, ImVec2(name_right, name_min.y + fonts().strong->LegacySize),
                                name_right, name.c_str(), nullptr, nullptr);
      ImGui::PopStyleColor();
      ImGui::PopFont();
      if (ticked) {
        draw_icon(draw, "check", ImVec2(min.x + width - px(20), min.y + px(10)), px(13), pal().accent, 1.6f);
      } else if (in_use) {
        const std::string marker = keep ? "Kept" : "In use";
        const float marker_w = text_width(fonts().small, marker);
        draw->AddText(fonts().small, fonts().small->LegacySize,
                      ImVec2(min.x + width - px(12) - marker_w, min.y + (row_h - fonts().small->LegacySize) / 2),
                      pal().muted, marker.c_str());
      }
      if (hovered) {
        const float peak = program_peak(panel.audio_sessions, id);
        std::string tip = details;
        if (!selectable) tip = "Already selected in another source" + (tip.empty() ? "" : "\n" + tip);
        else if (activity) {
          if (!tip.empty()) tip += "\n";
          tip += peak < 0.0f ? "Audio activity is unavailable"
               : peak >= kAudiblePeak ? "Making sound now"
                                      : "No sound right now";
        }
        tooltip_rect(min, max, tip);
      }
      ImGui::PopID();
      return pressed;
    };
    for (const std::string& exe : panel.audio_order) {
      if (!search.empty() && lower_text(exe).find(search) == std::string::npos &&
          lower_text(program_name(exe)).find(search) == std::string::npos)
        continue;
      Json window = Json::object();
      for (const Json& choice : panel.audio_programs.items()) {
        if (same_program(choice["exe"].as_string(), exe)) {
          window = choice;
          break;
        }
      }
      if (window.is_null() || window["exe"].as_string().empty()) continue;
      const bool chosen = keep ? kept_prefs[audio_exe_key(exe)]["pinned"].as_bool(false)
                               : audio_source_has_program(latest_sources, exe);
      const bool ticked = std::find(panel.audio_picked.begin(), panel.audio_picked.end(), exe) != panel.audio_picked.end();
      const bool ticked_here = replace ? false : ticked;
      const bool replacing_this =
          replace && audio_source_kind(replace_source) == "app" &&
          audio_exe_key(replace_source["exe"].as_string()) == audio_exe_key(exe);
      const bool has_room = panel.audio_picked.size() < capacity;
      const bool selectable =
          replace ? (!chosen || replacing_this) : (!chosen && (ticked || has_room));
      if (picker_row(exe.c_str(), program_name(exe), exe + "\n" + window["name"].as_string(), ticked_here, chosen,
                     selectable, true)) {
        if (replace) {
          Json latest = audio_sources_of(store.config);
          Json fields = Json::object();
          fields.set("exe", Json(window["exe"].as_string()));
          fields.set("window", Json(window["id"].as_string()));
          fields.set("legacy_blocked", Json(false));
          const std::string label = window["name"].as_string();
          fields.set("name", Json(label.empty() ? audio_source_default_name("app", window["exe"].as_string()) : label));
          set_audio_sources(env, audio_sources_with_fields(latest, panel.audio_replace_source, fields));
          panel.picking_audio_app = false;
          panel.audio_replace_source.clear();
          panel.audio_picked.clear();
        } else {
          const auto found = std::find(panel.audio_picked.begin(), panel.audio_picked.end(), exe);
          if (found != panel.audio_picked.end()) panel.audio_picked.erase(found);
          else if (panel.audio_picked.size() < capacity) panel.audio_picked.push_back(exe);
        }
      }
      ++drawn;
    }
    if (drawn == 0) {
      text(fonts().small, pal().faint,
           panel.audio_order.empty() ? per_system("No application windows found. Open the app, then refresh.",
                                                  "No apps found. Play sound in an app, then refresh.")
                                     : "No app matches that search.");
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleVar(2);
}

// Every control under a source is this wide, so volume, device and threshold start and end on one line.
constexpr float kAudioControlW = 240.0f;
// The refresh button's slot beside a device: rows without one keep the slot empty, so the right edges agree too.
constexpr float kAudioTrailW = 26.0f;

void audio_trail_slot() {
  ImGui::SameLine(0, px(6));
  ImGui::Dummy(ImVec2(px(kAudioTrailW), px(26)));
}

// Group layout's app list under the Desktop source: placement, pin and removal patches, plus the excluded
// apps fold. Everything here is a preference patch addressed by the pref key; the engine merges it per key.
// One app's settings, on the right of the list: where it is recorded, its volume, mute, keep listed, don't record.
void draw_audio_app_details(ViewEnv& env, const GroupAppRow& row, bool recorded, bool capturing) {
  UiStore& store = env.store;
  const Json prefs = store.config["audio_app_prefs"];
  const bool failed = row.state == "failed";
  const bool own = row.track != 3;
  const StripState state = audio_strip_state(true, row.muted, recorded, row.state, capturing);
  const std::string word = failed ? std::string("Not recorded") : audio_strip_label(state);
  const ImU32 word_color = failed ? pal().danger : state == StripState::recording ? pal().accent : pal().muted;
  ImGui::PushID(("app" + row.key).c_str());
  begin_row(row.name.empty() ? program_name(row.exe) : row.name, word, word_color);
  if (icon_button("##appremove", "close", "Don't record", false, 28, 14, true)) store.set_config(audio_remove_patch(row.key));
  end_row();

  ImGui::Dummy(ImVec2(0, px(2)));
  ImGui::Indent(px(16));
  ImGui::PushID("track");
  const std::string holder = row.game ? std::string() : audio_own_holder(prefs, row.key);
  const std::string hint = !row.capturable ? (row.note.empty() ? std::string("This app can't have a track of its own.") : row.note)
                           : !holder.empty() ? "Shared track: heard with Desktop sounds.\nOwn track: alone in your clips, editable by itself. "
                                               "Only one app at a time; " + holder + " goes back to the shared track."
                                             : std::string("Shared track: heard with Desktop sounds.\nOwn track: alone in your clips, editable by itself.");
  begin_row("Track", hint);
  int pick = own ? 1 : 0;
  ImGui::BeginDisabled(!row.capturable && !own);
  if (segmented("##apptrack", {"Shared track", row.game ? "Game track" : "Own track"}, pick, 0.0f, 26) && (pick == 1) != own) {
    if (pick == 1) store.set_config(audio_move_out_patch(store.config["audio_app_prefs"], row.key, row.game));
    else store.set_config(audio_move_back_patch(row.key, row.game));
  }
  ImGui::EndDisabled();
  end_row();
  ImGui::PopID();

  ImGui::PushID("volume");
  begin_row("Volume", "Applied when you let go.");
  int percent = static_cast<int>(std::lround(row.volume * 100.0));
  if (slider_commit("##appvolume", percent, 0, 100, "%d%%", kAudioControlW))
    store.set_config(audio_pref_patch(row.key, audio_volume_field(percent / 100.0)));
  end_row();
  ImGui::PopID();

  if (row.key != kWindowsSoundsKey) {
    ImGui::PushID("pin");
    begin_row(row.pinned ? "Added to list" : "Keep in list",
              row.pinned ? "Stays listed after the app closes. Removing it only takes it off this list; it still shows while it plays sound."
                         : "Stays in this list after the app closes, with its settings.");
    if (row.pinned) {
      if (button("Remove from list##appunkeep", Variant::normal, "trash", false, kAudioControlW, 26))
        store.set_config(audio_pin_patch(row.key, false));
    } else if (button("Keep in list##appkeep", Variant::normal, "plus", false, kAudioControlW, 26)) {
      store.set_config(audio_pin_patch(row.key, true));
    }
    end_row();
    ImGui::PopID();
  }
  ImGui::Unindent(px(16));
  ImGui::PopID();
}

// The apps taken out of the recording, each with Record again.
void draw_audio_removed_details(ViewEnv& env, const Json& removed) {
  UiStore& store = env.store;
  begin_row("Not recorded", "Apps you chose not to record.", pal().muted);
  if (button("Record all##recordall", Variant::ghost, "undo", false, 0, 26))
    store.set_config(audio_restore_excluded_patch(store.config["audio_app_prefs"]));
  end_row();
  ImGui::Indent(px(16));
  for (const Json& item : removed.items()) {
    const std::string key = item["key"].as_string();
    const std::string name = item["name"].as_string();
    ImGui::PushID(key.c_str());
    begin_row(name.empty() ? key : name);
    if (icon_button("##bringback", "undo", "Record again", false, 28, 14)) store.set_config(audio_bring_back_patch(key));
    end_row();
    ImGui::PopID();
  }
  ImGui::Unindent(px(16));
}

// One source as a group: a head line (name, state, switch, rename, remove) and its settings indented under it.
// Each setting row gets its own ID scope, so begin_row draws no seam inside the group; groups are split by the caller.
void draw_audio_source_group(ViewEnv& env, const Json& source, const Json& sources, const std::string& source_lock,
                             bool capturing) {
  PanelState& panel = env.panel;
  UiStore& store = env.store;
  const Json& config = store.config;
  const Json& audio_status = store.status["audio"];
  const std::string sid = audio_source_id(source);
  const std::string kind = audio_source_kind(source);
  const std::string name = audio_source_settings_name(source);
  const bool enabled = audio_source_enabled(source);
  const AudioSourceState state = audio_source_state_for(audio_status, source);
  const std::string enable_block = enabled ? std::string() : audio_source_enable_block_reason(sources, sid);
  const ImU32 state_color = audio_source_needs_attention(state) ? pal().danger
                            : state.state == "recording"         ? pal().accent
                                                                 : pal().muted;
  ImGui::PushID(sid.c_str());
  begin_row(name, audio_source_state_line(state), state_color);
  if (toggle("##sourceenabled", enabled)) {
    const Json latest = audio_sources_of(store.config);
    if (enabled) {
      set_audio_sources(env, audio_sources_with_field(latest, sid, "enabled", Json(false)));
    } else {
      const std::string block = audio_source_enable_block_reason(latest, sid);
      if (!block.empty()) store.toast(UiToast::error, "Source not enabled", block);
      else set_audio_sources(env, audio_sources_with_field(latest, sid, "enabled", Json(true)));
    }
  }
  tooltip(enabled ? "Turn this source off" : !enable_block.empty() ? enable_block : "Turn this source on");
  audio_trail_slot();  // the switch ends where the rows below end
  end_row();

  ImGui::Dummy(ImVec2(0, px(2)));
  ImGui::Indent(px(16));
  ImGui::PushID("volume");
  begin_row("Volume", "Applied when you let go.");
  int percent = static_cast<int>(std::lround(audio_source_volume(source) * 100.0));
  if (slider_commit("##sourcevolume", percent, 0, 100, "%d%%", kAudioControlW)) {
    const Json latest = audio_sources_of(store.config);
    set_audio_sources(env, audio_sources_with_field(latest, sid, "volume", Json(percent / 100.0)));
  }
  audio_trail_slot();
  end_row();
  ImGui::PopID();

  if (audio_source_is_device(kind)) {
    if (audio_status["auto"]["group"].as_bool()) {
      ImGui::PushID("device_track");
      std::vector<std::string> labels = {
          kind == "input" ? "Shared microphone track" : "Shared desktop track",
          "Track 4 (Game)", per_system("Track 5 (App)", "Track 5 (Separate app)"), "Track 6 (Backup)"};
      for (int extra = 7; extra <= kMixerLastDeviceTrack; ++extra) labels.push_back("Track " + std::to_string(extra));
      std::vector<bool> unavailable(labels.size(), false);
      for (const Json& other : sources.items()) {
        if (audio_source_id(other) == sid) continue;
        const int track = static_cast<int>(other["device_track"].as_int());
        if (track >= kMixerFirstDeviceTrack && track <= kMixerLastDeviceTrack)
          unavailable[static_cast<size_t>(track - kMixerFirstDeviceTrack + 1)] = true;
      }
      const int track = static_cast<int>(source["device_track"].as_int());
      int selected = track >= kMixerFirstDeviceTrack && track <= kMixerLastDeviceTrack
                         ? track - kMixerFirstDeviceTrack + 1 : 0;
      begin_row("Recording track",
                "A device on its own track still feeds the mix. Game or a separate app goes through Desktop sounds "
                "while its slot is in use. Using track 6 turns off the backup copy.");
      const bool default_output = kind == "output" && audio_source_endpoint_key(audio_source_device_id(source)) == "default";
      if (select("##devicetrack", labels, selected, kAudioControlW, !source_lock.empty() || default_output,
                 {}, false, {}, false, unavailable, false) && selected >= 0 &&
          static_cast<size_t>(selected) < labels.size() && !unavailable[static_cast<size_t>(selected)]) {
        const Json latest = audio_sources_of(store.config);
        const int selected_track = selected == 0 ? 0 : kMixerFirstDeviceTrack + selected - 1;
        set_audio_sources(env, audio_sources_with_field(latest, sid, "device_track", Json(selected_track)));
      }
      if (!source_lock.empty()) tooltip(source_lock);
      audio_trail_slot();
      end_row();
      ImGui::PopID();
    }

    ImGui::PushID("device");
    begin_row("Device", kind == "output" ? "The speakers or headset you listen on. Changing it restarts capture."
                                         : "The microphone to record. Changing it restarts capture.");
    const AudioOutputList choices = kind == "output"
                                        ? audio_output_choices(panel.devices, audio_source_device_id(source), false)
                                        : audio_input_choices(panel.devices, audio_source_device_id(source), false);
    const Json latest = audio_sources_of(store.config);
    std::vector<bool> unavailable = choices.unavailable;
    for (size_t i = 0; i < choices.ids.size(); ++i) {
      if (!unavailable[i] && !choices.ids[i].empty() &&
          !audio_source_device_duplicate_reason(latest, kind, choices.ids[i], sid).empty())
        unavailable[i] = true;
    }
    int selected = choices.selected;
    if (select("##sourcedevice", choices.labels, selected, kAudioControlW, !source_lock.empty(), {}, false, {}, false,
               unavailable, false) &&
        selected >= 0 && static_cast<size_t>(selected) < choices.ids.size() &&
        !unavailable[static_cast<size_t>(selected)]) {
      set_audio_sources(env, audio_sources_with_field(latest, sid, "device_id",
                                                      Json(choices.ids[static_cast<size_t>(selected)])));
    }
    ImGui::SameLine(0, px(6));
    if (icon_button("##sourcedevicerefresh", "refresh",
                    panel.devices_loading ? "Reading the devices\xE2\x80\xA6" : "Refresh audio devices",
                    panel.devices_loading, kAudioTrailW, 13))
      refresh_audio_devices(env);
    end_row();
    ImGui::PopID();
  } else if (kind == "app") {
    ImGui::PushID("app");
    begin_row("Application", "Change this source to another running application. It keeps its level, mute and track.");
    if (button((program_name(source["exe"].as_string()) + "##sourceappchange").c_str(), Variant::normal, "edit",
               !source_lock.empty(), kAudioControlW, 26)) {
      panel.picking_audio_app = true;
      panel.audio_replace_source = sid;
      panel.audio_picked.clear();
      panel.audio_search.clear();
      panel.audio_programs_first = panel.audio_programs.is_null();
    }
    tooltip(source_lock.empty() ? "Pick another application" : source_lock);
    audio_trail_slot();
    end_row();
    ImGui::PopID();
  }

  if (kind == "input") {
    ImGui::PushID("threshold");
    const int threshold = audio_source_threshold_db(source);
    begin_row("Noise cancelling","Cuts the quiet sounds around you, like fans and keys, while you are not talking. Higher cuts more.");
    const std::vector<int> noise = audio_noise_steps(threshold);
    std::vector<std::string> noise_labels;
    int noise_pick = 0;
    for (size_t i = 0; i < noise.size(); ++i) {
      noise_labels.push_back(audio_noise_text(noise[i]));
      if (noise[i] == threshold) noise_pick = static_cast<int>(i);
    }
    if (slider_steps("##sourcethreshold", noise_pick, noise_labels, kAudioControlW) &&
        noise_pick >= 0 && static_cast<size_t>(noise_pick) < noise.size()) {
      const Json latest = audio_sources_of(store.config);
      set_audio_sources(env, audio_sources_with_field(latest, sid, "threshold_db", Json(noise[static_cast<size_t>(noise_pick)])));
    }
    audio_trail_slot();
    end_row();
    ImGui::PopID();

    // Boost lifts a quiet mic before the volume slider; mono plays a mic heard on one side only on both.
    ImGui::PushID("boost");
    begin_row("Mic boost", "Makes a quiet mic louder. Too much makes loud speech distort.");
    const int gain = audio_source_gain_db(source);
    const std::vector<int> steps = audio_gain_steps(gain);
    std::vector<std::string> labels;
    int chosen = 0;
    for (size_t i = 0; i < steps.size(); ++i) {
      labels.push_back(audio_gain_text(steps[i]));
      if (steps[i] == gain) chosen = static_cast<int>(i);
    }
    if (slider_steps("##sourceboost", chosen, labels, kAudioControlW) && chosen >= 0 && static_cast<size_t>(chosen) < steps.size()) {
      const Json latest = audio_sources_of(store.config);
      set_audio_sources(env, audio_sources_with_field(latest, sid, "gain_db", Json(steps[static_cast<size_t>(chosen)])));
    }
    audio_trail_slot();
    end_row();
    ImGui::PopID();

    ImGui::PushID("mono");
    begin_row("Mono microphone", "On if the mic is only heard on the left, e.g. an XLR mic on an interface.");
    const bool mono = audio_source_mono(source);
    if (toggle("##sourcemono", mono)) {
      const Json latest = audio_sources_of(store.config);
      set_audio_sources(env, audio_sources_with_field(latest, sid, "mono", Json(!mono)));
    }
    audio_trail_slot();
    end_row();
    ImGui::PopID();

    if (audio_source_is_legacy_mic(sources, sid)) {
      ImGui::PushID("noisesuppress");
      begin_row("Noise suppression", "Removes fans, keyboards and hum (RNNoise).");
      const bool suppress = store.config["mic_noise_suppress"].as_bool();
      if (toggle("##sourcenoisesuppress", suppress)) set(env, "mic_noise_suppress", Json(!suppress));
      audio_trail_slot();
      end_row();
      ImGui::PopID();
    }
  }

  if (kind == "auto" && enabled) {
    // The apps it found, on one line; a failed app gets its own red line.
    const AutoAudioState auto_state = audio_auto_state(audio_status, capturing);
    std::string found;
    std::vector<std::string> failed_apps;
    if (auto_state == AutoAudioState::active) {
      for (const Json& lane : audio_lanes_of(audio_status).items()) {
        const std::string title = audio_lane_other(lane) ? std::string("Other audio") : audio_lane_title(lane);
        if (lane["state"].as_string() == "failed") failed_apps.push_back(title);
        else found += (found.empty() ? "" : ", ") + title;
      }
    }
    const std::vector<std::string> excluded = audio_excluded(config["audio_app_prefs"]);
    if (!excluded.empty())
      found += (found.empty() ? "" : " \xC2\xB7 ") + std::to_string(excluded.size()) + " excluded";
    ImGui::PushID("apps");
    begin_row("Apps", found.empty() ? audio_auto_line(auto_state) : found, pal().muted);
    end_row();
    ImGui::PopID();
    int line = 0;
    for (const std::string& title : failed_apps) {
      ImGui::PushID(++line);
      begin_row(title, "Not recorded \xC2\xB7 capture failed", pal().danger);
      end_row();
      ImGui::PopID();
    }
    const std::vector<AutoWarning> uncaptured = audio_uncaptured_warnings(audio_status, 4);
    for (const AutoWarning& warning : uncaptured) {
      ImGui::PushID(++line);
      begin_row(warning.name, "Not recorded \xC2\xB7 " + warning.reason, pal().danger);
      end_row();
      ImGui::PopID();
    }
    if (audio_uncaptured_total(audio_status) > uncaptured.size())
      note(std::to_string(audio_uncaptured_total(audio_status) - uncaptured.size()) + " more apps are not recorded.",
           true);
  }
  if (kind != "desktop") {
    ImGui::PushID("manage");
    begin_row(std::string());
    if (panel.audio_rename_id == sid) {
      // Renaming happens in this row, where the buttons were.
      const bool committed = text_field("##sourcerenametext", panel.audio_rename_text, kAudioControlW - 74, "Name", 80);
      ImGui::SameLine(0, px(6));
      if (button("Save##sourcerenamesave", Variant::primary, nullptr, false, 68, 26) || committed) {
        const Json latest = audio_sources_of(store.config);
        set_audio_sources(env, audio_sources_with_field(latest, sid, "name", Json(panel.audio_rename_text)));
        panel.audio_rename_id.clear();
      }
      ImGui::SameLine(0, px(6));
      if (icon_button("##sourcerenamecancel", "close", "Cancel", false, kAudioTrailW, 13)) panel.audio_rename_id.clear();
    } else {
      if (button("Rename##sourcerename", Variant::normal, nullptr, false, kAudioControlW / 2 - 3, 26)) {
        panel.audio_rename_id = sid;
        panel.audio_rename_text = name;
      }
      ImGui::SameLine(0, px(6));
      if (button("Remove##sourceremove", Variant::danger, nullptr, !source_lock.empty(), kAudioControlW / 2 - 3, 26)) {
        const Json latest = audio_sources_of(store.config);
        set_audio_sources(env, audio_sources_without(latest, sid));
        if (panel.audio_rename_id == sid) panel.audio_rename_id.clear();
      }
      if (!source_lock.empty()) tooltip(source_lock);
      audio_trail_slot();
    }
    end_row();
    ImGui::PopID();
  }
  ImGui::Unindent(px(16));
  ImGui::PopID();
}

void audio_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  UiStore& store = env.store;
  const Json& config = store.config;
  const Json& status = store.status;
  if (panel.devices.is_null() && !panel.devices_loading)
    load(env, "devices.list", panel.devices, panel.devices_loading, Json::object(), "The device list did not load");

  const Json sources = audio_sources_of(config);
  const Json& audio_status = status["audio"];
  const bool group_mode = audio_status["auto"]["group"].as_bool(false);
  const bool capturing = store.buffer_on() || status["recording"].as_bool();
  const bool performance_mix = performance_one_track(status, config);
  const std::string source_lock = audio_sources_change_block_reason(status, store.connected);
  if (panel.picking_audio_app) {
    const bool replace_missing = !panel.audio_replace_source.empty() &&
                                 audio_sources_index_of(sources, panel.audio_replace_source) >= sources.items().size();
    if ((!source_lock.empty() && !panel.audio_keep_pick) || replace_missing) {
      panel.audio_keep_pick = false;
      panel.picking_audio_app = false;
      panel.audio_replace_source.clear();
      panel.audio_picked.clear();
    }
  }
  if (!panel.picking_audio_app) {
    panel.audio_replace_source.clear();
    panel.audio_keep_pick = false;
  }

  // The picker's snapshot is read only while it is open; app-session meters feed only that open list and its
  // sorting, never a hidden page or a source list made only of devices.
  if (panel.picking_audio_app) {
    const bool first = panel.audio_programs.is_null();
    if (first || env.now_ms - panel.audio_programs_at >= 3000) {
      if (!panel.audio_programs_loading) {
        panel.audio_programs_at = env.now_ms;
        panel.audio_programs_loading = true;
        auto& picker = panel;
        store.bridge_call("sources.windows", Json::object(), [&store, &picker](bool ok, const Json& reply, const std::string&) {
          picker.audio_programs_loading = false;
          picker.audio_programs_first = false;
          if (ok) picker.audio_programs = reply;
          store.dirty = true;
        });
      }
    }
  }
  // The picker and the track diagram both read each program's live peak; the diagram draws it as moving sound.
  // Only while this page is drawn, so a closed Settings window asks for nothing.
  if (panel.picking_audio_app || group_mode) {
    if (env.now_ms - panel.audio_sessions_at >= 250) {
      if (!panel.audio_sessions_loading) {
        panel.audio_sessions_at = env.now_ms;
        panel.audio_sessions_loading = true;
        auto& picker = panel;
        store.bridge_poll("audio.sessions", Json::object(), [&picker](bool ok, const Json& reply) {
          picker.audio_sessions_loading = false;
          if (ok && reply.dump() == picker.audio_sessions.dump()) return false;
          if (ok) picker.audio_sessions = reply;
          return true;
        });
      }
    }
  }

  if (!source_lock.empty()) note(source_lock, true);
  if (performance_mix) note("Performance mode is on: it records one mixed track until it ends.");
  const auto seam_between_sources = [&](size_t index) {
    if (index == 0) return;
    // Between two sources: room, a full seam, room. Inside one, rows sit tight with no seam.
    ImGui::Dummy(ImVec2(0, px(5)));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(at, ImVec2(at.x + ImGui::GetContentRegionAvail().x, at.y), pal().line);
    ImGui::Dummy(ImVec2(0, px(6)));
  };

  if (panel.picking_audio_app) {
    begin_section("##audiopicker", "Applications");
    draw_audio_settings_app_picker(env, panel.audio_keep_pick ? std::string() : source_lock);
    end_section();
  } else {
    if (!panel.audio_rename_id.empty() &&
        audio_sources_index_of(sources, panel.audio_rename_id) >= sources.items().size())
      panel.audio_rename_id.clear();
    // Microphones in their own pane, first, the same split the mixer draws: a voice never reads as one more program.
    const std::vector<const Json*> ordered = audio_sources_voice_first(sources);
    size_t voices = 0;
    while (voices < ordered.size() && audio_source_kind(*ordered[voices]) == "input") ++voices;
    const auto group = [&](const char* id, const char* title, size_t from, size_t to) {
      if (from >= to) return;
      begin_section(id, title);
      for (size_t i = from; i < to; ++i) {
        seam_between_sources(i - from);
        draw_audio_source_group(env, *ordered[i], sources, source_lock, capturing);
      }
      end_section();
    };
    if (group_mode) {
      // One card: every source and app in a list at the left, the picked one's settings at the right.
      const Json prefs = config["audio_app_prefs"];
      const std::vector<GroupAppRow> rows = audio_group_rows(audio_status, prefs, sources);
      const Json& removed = audio_status["auto"]["removed"];
      const bool recorded = audio_lanes_recorded(true, audio_status["recorded"].as_bool(true), capturing);
      std::vector<const Json*> listed;
      for (const char* kind : {"input", "desktop", "output"})
        for (const Json& source : sources.items())
          if (audio_source_kind(source) == kind) listed.push_back(&source);
      // A pick whose entry is gone (a removed device, an app that closed) falls back to the first source.
      bool pick_found = panel.audio_pick == "removed" && !removed.items().empty();
      for (const Json* source : listed) pick_found = pick_found || panel.audio_pick == "src:" + audio_source_id(*source);
      for (const GroupAppRow& row : rows) pick_found = pick_found || panel.audio_pick == "app:" + row.key;
      if (!pick_found) panel.audio_pick = listed.empty() ? std::string() : "src:" + audio_source_id(*listed.front());

      begin_section("##audiosources", "");
      const ImVec2 top = ImGui::GetCursorScreenPos();
      const float list_w = px(190), item_h = px(26);
      ImDrawList* draw = ImGui::GetWindowDrawList();
      // One entry of the list: true when pressed (the caller picks it, or adds a device).
      float dot_pad = 0.0f;  // room kept at the right for the status dot of an enabled source
      bool pin_mark = false;  // a kept app wears a small pin in the same place
      const auto entry = [&](const std::string& key, const char* icon, const std::string& label, ImU32 ink, float indent,
                             bool elbow, const char* tag) {
        ImGui::PushID(key.c_str());
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const bool pressed = ImGui::InvisibleButton("##entry", ImVec2(list_w, item_h));
        const bool picked = panel.audio_pick == key;
        const bool hovered = ImGui::IsItemHovered();
        if (picked) draw->AddRectFilled(at, ImVec2(at.x + list_w, at.y + item_h), pal().accent);
        else if (hovered) draw->AddRectFilled(at, ImVec2(at.x + list_w, at.y + item_h), pal().raised);
        const ImU32 fg = picked ? pal().on_accent : ink;
        float x = at.x + px(8) + indent;
        const float mid = at.y + item_h / 2;
        if (elbow) {
          // The tree line: the apps inside Desktop hang off it.
          const ImU32 line = picked ? pal().on_accent : pal().line_strong;
          draw->AddLine(ImVec2(x - px(14), at.y), ImVec2(x - px(14), mid), line);
          draw->AddLine(ImVec2(x - px(14), mid), ImVec2(x - px(5), mid), line);
        }
        if (icon) {
          draw_icon(draw, icon, ImVec2(x, mid - px(7)), px(14), fg, 1.5f);
          x += px(22);
        } else if (key.rfind("app:", 0) == 0 &&
                   draw_program_icon(env.images, key.substr(4), ImVec2(x, mid - px(8)), px(16), ink == pal().faint ? 0.5f : 1.0f)) {
          x += px(22);  // an app lists with its own icon; one Windows has none for stays a plain name
        }
        const float font = fonts().strong->LegacySize;
        draw->PushClipRect(at, ImVec2(at.x + list_w - px(6), at.y + item_h), true);
        std::string shown = label;
        const float room = at.x + list_w - px(6) - dot_pad - x;
        if (text_width(fonts().strong, shown) > room) {
          while (!shown.empty() && text_width(fonts().strong, shown + "\xE2\x80\xA6") > room) {
            do shown.pop_back(); while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80);
          }
          shown += "\xE2\x80\xA6";
        }
        draw->AddText(fonts().strong, font, ImVec2(x, mid - font / 2), fg, shown.c_str());
        if (tag) {
          const float tx = x + text_width(fonts().strong, shown) + px(8), tw = text_width(fonts().small, tag) + px(8);
          draw->AddRect(ImVec2(tx, mid - px(8)), ImVec2(tx + tw, mid + px(8)), picked ? pal().on_accent : pal().line);
          draw->AddText(fonts().small, fonts().small->LegacySize, ImVec2(tx + px(4), mid - fonts().small->LegacySize / 2),
                        picked ? pal().on_accent : pal().muted, tag);
        }
        draw->PopClipRect();
        if (pin_mark)
          draw_icon(draw, "pin", ImVec2(at.x + list_w - px(19), mid - px(5.5f)), px(11), picked ? pal().on_accent : pal().faint, 1.5f);
        ImGui::PopID();
        return pressed;
      };
      const auto pick = [&](const std::string& key, const char* icon, const std::string& label, ImU32 ink, float indent, bool elbow,
                            const char* tag) {
        if (entry(key, icon, label, ink, indent, elbow, tag)) panel.audio_pick = key;
      };
      const auto app_ink = [](const GroupAppRow& row) {
        return row.state == "failed" ? pal().danger : row.muted ? pal().faint : row.state == "closed" ? pal().muted : pal().ink;
      };
      const auto app_label = [](const GroupAppRow& row) { return row.name.empty() ? program_name(row.exe) : row.name; };

      // Two heads, so many devices read as two lists: what is spoken into, and what is played (Desktop sounds with its apps,
      // then any other output device). A dot at the right says what each is doing now; an off one is dim and has none.
      audio_caption("listinputs", "INPUTS", list_w);
      bool outputs_started = false;
      for (const Json* source : listed) {
        const std::string kind = audio_source_kind(*source);
        if (kind != "input" && !outputs_started) {
          outputs_started = true;
          ImGui::Dummy(ImVec2(0, px(4)));
          audio_caption("listoutputs", "OUTPUTS", list_w);
        }
        const AudioSourceState state = audio_source_state_for(audio_status, *source);
        const bool attention = audio_source_needs_attention(state);
        const ImU32 ink = attention ? pal().danger : audio_source_enabled(*source) ? pal().ink : pal().faint;
        const ImVec2 entry_at = ImGui::GetCursorScreenPos();
        const std::string key = "src:" + audio_source_id(*source);
        dot_pad = audio_source_enabled(*source) ? px(16) : 0.0f;
        pick(key, kind == "input" ? "mic" : "speaker", audio_source_settings_name(*source), ink, 0.0f, false, nullptr);
        if (dot_pad > 0.0f) tooltip(audio_source_state_line(state));  // the dot, in words
        dot_pad = 0.0f;
        if (audio_source_enabled(*source)) {
          const bool picked = panel.audio_pick == key;
          const ImU32 dot = picked ? pal().on_accent : attention ? pal().danger : state.state == "recording" ? pal().ok : pal().warn;
          draw->AddCircleFilled(ImVec2(entry_at.x + list_w - px(12), entry_at.y + item_h / 2), px(3), dot);
        }
        if (kind != "desktop") continue;
        // The apps mixed into Desktop hang off it: they share its one track.
        bool any = false;
        for (const GroupAppRow& row : rows)
          if (row.track == 3) {
            any = true;
            pin_mark = row.pinned;
            dot_pad = pin_mark ? px(20) : 0.0f;
            pick("app:" + row.key, nullptr, app_label(row), app_ink(row), px(22), true, nullptr);
            if (pin_mark) tooltip(row.state == "closed" ? "Kept in the list\nNot open now" : "Kept in the list");
            dot_pad = 0.0f; pin_mark = false;
          }
        if (!any) {
          const bool unsupported = audio_status["auto"]["unsupported"].as_bool();
          ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + px(30), ImGui::GetCursorScreenPos().y + px(2)));
          text(fonts().small, pal().faint, unsupported ? "Whole desktop only" : capturing ? "Apps show when they play" : "Apps show while recording");
          if (unsupported) tooltip(audio_status["auto"]["error"].as_string());
          ImGui::SetCursorScreenPos(ImVec2(top.x, ImGui::GetCursorScreenPos().y + px(4)));
        }
      }
      bool any_separate = false;
      for (const GroupAppRow& row : rows) any_separate = any_separate || row.track != 3;
      if (any_separate) {
        ImGui::Dummy(ImVec2(0, px(6)));
        audio_caption("listapps", "SEPARATE TRACKS", list_w, {}, false, "plus", "one each");
        // Each gets its own accent bar, against Desktop's one shared tree line.
        for (const GroupAppRow& row : rows) {
          if (row.track == 3) continue;
          const ImVec2 at = ImGui::GetCursorScreenPos();
          pin_mark = row.pinned;
            dot_pad = pin_mark ? px(20) : 0.0f;
          pick("app:" + row.key, nullptr, app_label(row), app_ink(row), px(22), false, row.game ? "game" : nullptr);
          if (pin_mark) tooltip(row.state == "closed" ? "Kept in the list\nNot open now" : "Kept in the list");
          dot_pad = 0.0f; pin_mark = false;
          const float bar_x = std::round(at.x + px(14));
          draw->AddRectFilled(ImVec2(bar_x, at.y + px(6)), ImVec2(bar_x + px(2), at.y + item_h - px(6)),
                              panel.audio_pick == "app:" + row.key ? pal().on_accent : pal().accent);
        }
      }

      // Many devices on at once is allowed, so it only gets a note.
      {
        const std::string crowded = audio_many_note(sources);
        if (!crowded.empty()) {
          ImGui::Dummy(ImVec2(0, px(6)));
          text_wrapped(fonts().small, pal().warn, crowded, list_w);
        }
      }
      if (!removed.items().empty())
        pick("removed", "undo", "Not recorded (" + std::to_string(removed.items().size()) + ")", pal().muted, 0.0f, false, nullptr);
      // The add buttons sit under the list, pinned to the card's foot, so a long list never pushes them about.
      const float foot_h = px(40);
      const float list_bottom = ImGui::GetCursorScreenPos().y + foot_h;

      // The picked entry's settings, to the right of a seam.
      const float seam_x = std::round(top.x + list_w + px(14));
      ImGui::SetCursorScreenPos(ImVec2(top.x, top.y));
      ImGui::Indent(list_w + px(24));
      if (panel.audio_pick == "removed") {
        draw_audio_removed_details(env, removed);
      } else if (panel.audio_pick.rfind("app:", 0) == 0) {
        for (const GroupAppRow& row : rows)
          if ("app:" + row.key == panel.audio_pick) draw_audio_app_details(env, row, recorded, capturing);
      } else {
        for (const Json* source : listed)
          if ("src:" + audio_source_id(*source) == panel.audio_pick) draw_audio_source_group(env, *source, sources, source_lock, capturing);
      }
      ImGui::Unindent(list_w + px(24));
      const float bottom = std::max(list_bottom, ImGui::GetCursorScreenPos().y);
      draw->AddLine(ImVec2(seam_x, top.y), ImVec2(seam_x, bottom), pal().line);
      {
        const float gap = px(6), half = (list_w - gap * 2) / 3;
        const float foot_y = bottom - foot_h + px(8);
        draw->AddLine(ImVec2(top.x, foot_y - px(6)), ImVec2(top.x + list_w, foot_y - px(6)), pal().line);
        const auto add_button = [&](const char* label, const char* kind, float x, const char* tip) {
          const std::string block = !source_lock.empty() ? source_lock : audio_source_add_block_reason(sources, kind);
          ImGui::SetCursorScreenPos(ImVec2(x, foot_y));
          if (button(label, Variant::normal, nullptr, !block.empty(), unpx(half), 26) && block.empty()) {
            panel.audio_add_kind = kind;
            ImGui::OpenPopup("##audiosourceadd");
          }
          tooltip(block.empty() ? tip : block);
        };
        add_button("+ In##addinput", "input", top.x, "Add an input: a microphone or another device you speak into");
        add_button("+ Out##addoutput", "output", top.x + half + gap,
                   "Add an output: record another speaker or headset");
        ImGui::SetCursorScreenPos(ImVec2(top.x + (half + gap) * 2, foot_y));
        if (button("+ App##addkeptapp", Variant::normal, nullptr, false, unpx(half), 26)) {
          panel.audio_keep_pick = true;
          panel.picking_audio_app = true;
          panel.audio_replace_source.clear();
          panel.audio_picked.clear();
          panel.audio_search.clear();
          panel.audio_programs_first = panel.audio_programs.is_null();
        }
        tooltip("Keep a program listed, even when it isn't open");
        const ImVec2 anchor(top.x, foot_y - px(4));
        draw_audio_source_add_popup(env, source_lock, &anchor);
      }
      ImGui::SetCursorScreenPos(ImVec2(top.x, bottom));
      ImGui::Dummy(ImVec2(0, 0));
      end_section(12);  // the card ends as close under its last row and the add buttons as it is to its sides
      // Under the sources, above Advanced: where each one lands among the tracks, and why there are that many.
      begin_section("##audiolayout", "");
      {
        const float diagram_w = ImGui::GetContentRegionAvail().x;
        parts::audio_diagram(env, diagram_w, parts::audio_diagram_height(env, diagram_w));
      }
      end_section();
    } else {
      group("##audiovoice", "Voice", 0, voices);
      group("##audiosound", "Sound", voices, ordered.size());
      if (sources.items().empty()) note("No audio sources yet. Add one to record sound.");

      // Add sits under the groups, the width of the page, as the mixer's own add tile does.
      bool can_add = false;
      for (const std::string& kind : audio_source_menu_kinds()) {
        if (source_lock.empty() && audio_source_add_block_reason(sources, kind).empty()) can_add = true;
      }
      ImGui::Dummy(ImVec2(0, px(6)));
      if (button("Add source##addaudiosource", Variant::normal, "plus", !can_add, unpx(ImGui::GetContentRegionAvail().x), 32)) {
        panel.audio_add_kind.clear();
        ImGui::OpenPopup("##audiosourceadd");
      }
      tooltip(source_lock.empty() ? (can_add ? "A microphone, an output device, an application, the current game or Automatic applications."
                                             : "No more sources can be added. Remove or turn one off first.")
                                  : source_lock);
      draw_audio_source_add_popup(env, source_lock);
    }
  }

  ImGui::Dummy(ImVec2(0, px(6)));
  if (advanced("##audioadvanced", "Advanced", panel.advanced.audio)) {
    begin_section("##audioadv", "");
    if (group_mode) {
      const std::string spare_word = audio_spare_word(audio_status["auto"]["spare"]);
      // The backup copy only shows when it is down: that is the one case with something to act on.
      if (spare_word == "Unavailable") {
        const std::string spare_error = audio_status["auto"]["spare"]["error"].as_string();
        begin_row("Backup copy", spare_error.empty() ? spare_word : spare_word + ": " + spare_error, pal().danger, 0, std::string());
        ImGui::Dummy(ImVec2(0, 0));
        end_row();
        ImGui::Dummy(ImVec2(0, px(6)));
      }
    } else if (!sources.items().empty()) {
      text(fonts().small, pal().muted, "Tracks");
      text_wrapped(fonts().small, pal().faint, audio_tracks_note(), ImGui::GetContentRegionAvail().x);
      ImGui::Dummy(ImVec2(0, px(4)));
      for (const Json& source : sources.items()) {
        ImGui::PushID(audio_source_id(source).c_str());
        const AudioSourceState state = audio_source_state_for(audio_status, source);
        // The detail (why a source shares a track, what an output device already carries) waits on hover.
        const std::string detail =
            audio_source_routing_line(source, state, sources) + (state.warning.empty() ? "" : "\n\n" + state.warning);
        if (!audio_source_routing_supported(source)) {
          begin_row(audio_source_settings_name(source), detail, 0, 0, "Tracks 3-6, one per app");
          end_row();
          ImGui::PopID();
          continue;
        }
        const std::vector<std::string> labels = audio_source_routing_choices();
        const std::vector<int> values = audio_source_routing_values();
        const std::vector<bool> unavailable = audio_source_routing_unavailable(sources, source);
        const std::string mix_block = audio_source_mix_only_block_reason(sources, source);
        int selected = audio_source_track_index(audio_source_track(source));
        // Automatic shows where the source landed; a chosen track says so in its own picker.
        const std::string landed = audio_source_enabled(source) && audio_source_track(source) == kAudioSourceTrackAutomatic
                                       ? audio_source_track_status(state.track)
                                       : std::string();
        begin_row(audio_source_settings_name(source), mix_block.empty() ? detail : mix_block + "\n\n" + detail, 0, 0,
                  landed);
        if (select("##sourcetrack", labels, selected, 200, !source_lock.empty(), {}, false, {}, false,
                   unavailable) &&
            selected >= 0 && static_cast<size_t>(selected) < values.size() && !unavailable[static_cast<size_t>(selected)]) {
          const Json latest = audio_sources_of(store.config);
          set_audio_sources(env, audio_sources_with_field(latest, audio_source_id(source), "track",
                                                          Json(values[static_cast<size_t>(selected)])));
        }
        if (!source_lock.empty()) tooltip(source_lock);
        else if (!mix_block.empty()) tooltip(mix_block);
        end_row();
        ImGui::PopID();
      }
      ImGui::Dummy(ImVec2(0, px(8)));
    }
    begin_row("Audio quality", "Changing audio quality restarts the buffer. It cannot change while a recording runs.");
    {
      int bitrate = static_cast<int>(config["audio_bitrate_kbps"].as_int(160));
      if (int_select("##audiobitrate", bitrate, {96, 128, 160, 192, 256, 320}, [](int v) { return std::to_string(v) + " kbps"; })) {
        set(env, "audio_bitrate_kbps", Json(bitrate));
      }
    }
    end_row();
    if (status["recording"].as_bool()) note("A recording is running: audio quality changes after it ends.", true);
    end_section();
  }
}


// ---------------------------------------------------------------- encoder

// Settings, Storage: the Timeline's own store (timeline.get) - what it holds on the disk now, and the one destructive
// action the interface offers. Read when the page opens, when Refresh in the section header is pressed, and after an
// erase; nothing polls it.
Json timeline_store_data;
bool timeline_store_loading = false;
std::string timeline_store_loaded_for;
std::string timeline_store_erase_asked;  // the session whose Erase was pressed once: a second press within 4 s erases
uint32_t timeline_store_erase_asked_until = 0;
bool timeline_store_erase_all_asked = false;
uint32_t timeline_store_erase_all_asked_until = 0;

void timeline_store_read(UiStore& store) {
  if (timeline_store_loading) return;
  timeline_store_loading = true;
  store.bridge_call("timeline.get", Json::object(), [](bool ok, const Json& reply, const std::string&) {
    timeline_store_loading = false;
    timeline_store_data = ok ? reply : Json::object();
  });
}

void timeline_storage_refresh_button(ViewEnv& env) {
  if (button("##timelinestore_refresh", Variant::ghost, "refresh", timeline_store_loading, 28, 28)) {
    timeline_store_data = Json();
    timeline_store_read(env.store);
  }
  tooltip("Read Timeline storage again.");
}

void timeline_storage(ViewEnv& env) {
  if (timeline_store_loaded_for != env.panel.settings + "#" + std::to_string(env.panel.settings_open_epoch)) {  // entering the page reads it again
    timeline_store_loaded_for = env.panel.settings + "#" + std::to_string(env.panel.settings_open_epoch);
    timeline_store_data = Json();
    timeline_store_loading = false;
    timeline_store_erase_asked.clear();
    timeline_store_erase_all_asked = false;
  }
  if (timeline_store_data.is_null()) timeline_store_read(env.store);

  const bool has_sessions = timeline_store_data.is_object() && timeline_store_data.has("sessions") &&
                            !timeline_store_data["sessions"].items().empty();
  begin_row("On disk", "The Timeline's own store, listed under timeline in the panel. It has its own budget, separate from "
                       "clips and recordings, and a clip you save from it is a copy.");
  const float action_w = 132;  // Delete all keeps the same right seam as the bin-only session buttons
  if (has_sessions) {
    const bool all_armed = timeline_store_erase_all_asked &&
                           static_cast<int32_t>(env.now_ms - timeline_store_erase_all_asked_until) < 0;
    if (button(all_armed ? "Delete all?" : "Delete all", all_armed ? Variant::danger : Variant::normal, "trash", false,
               action_w, 26)) {
      if (!all_armed) {
        timeline_store_erase_all_asked = true;
        timeline_store_erase_all_asked_until = env.now_ms + 4000;
        timeline_store_erase_asked.clear();
      } else {
        timeline_store_erase_all_asked = false;
        timeline_store_erase_asked.clear();
        Json args = Json::object();
        args.set("all", Json(true));
        env.store.bridge_call("timeline.erase", args, [&store = env.store](bool ok, const Json& reply, const std::string& error) {
          timeline_store_data = Json();
          if (!ok) {
            store.toast(UiToast::error, "The footage was not erased", error);
            return;
          }
          const std::vector<Json>& failed = reply["failed"].items();
          if (!failed.empty()) {
            store.toast(UiToast::error, "Some footage was not erased", failed.front()["error"].as_string());
          }
        });
      }
    }
    tooltip(all_armed ? "Press again to erase every Timeline session from the disk. It cannot be undone."
                      : "Erase every Timeline session from the disk.");
  }
  end_row();
  if (timeline_store_data.is_null()) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + px(12), pos.y + px(16)), px(7), pal().accent);
    ImGui::Dummy(ImVec2(0, px(32)));
    return;
  }
  const std::vector<Json>& sessions = timeline_store_data["sessions"].items();
  if (sessions.empty()) {
    text(fonts().small, pal().muted, "Nothing on the disk yet. Turn Timeline on under Capture and it starts recording.");
    return;
  }
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  for (const Json& session : sessions) {
    const std::string id = session["id"].as_string();
    ImGui::PushID(id.c_str());
    begin_row(format_when(session["started_at"].as_int(), now),
              format_bytes(session["bytes"].as_double()) + " \xC2\xB7 " +
                  std::to_string(session["published_chunks"].as_int()) + " chunks",
              pal().muted);
    const bool armed = timeline_store_erase_asked == id &&
                       static_cast<int32_t>(env.now_ms - timeline_store_erase_asked_until) < 0;
    if (icon_button("##erase_session", "trash",
                    armed ? "Press again to erase this session from the disk. It cannot be undone."
                          : "Erase this session from the disk.",
                    false, 28, 15, true, armed)) {
      if (!armed) {
        timeline_store_erase_asked = id;
        timeline_store_erase_asked_until = env.now_ms + 4000;
        timeline_store_erase_all_asked = false;
      } else {
        timeline_store_erase_asked.clear();
        Json args = Json::object();
        args.set("session", Json(id));
        // The engine stops that session's writer and deletes outside the lock; a file it still cannot let go of comes
        // back in `error`, named. Nothing is claimed removed here.
        env.store.attempt("timeline.erase", args, "The footage was not erased",
                          [](const Json&) { timeline_store_data = Json(); });
      }
    }
    end_row();
    ImGui::PopID();
  }
}

// The encoder's own property list and the values the current settings will build.
void ensure_encoder_properties(ViewEnv& env) {
  PanelState& panel = env.panel;
  Json key = Json::object();
  for (const char* name : {"codec", "encoder", "quality", "peak_mode", "custom_kbps", "encoder_mode", "encoder_options",
                           "encoder_speed_step", "performance_when"})
    key.set(name, env.store.config[name]);
  key.set("performance_active", env.store.status["performance"]["active"]);
  const std::string requested = key.dump();
  if (panel.encoder_key != requested) {
    panel.encoder_key = requested;
    panel.encoder = Json();
    panel.encoder_failed = false;
  }
  if (!panel.encoder.is_null() || panel.encoder_loading || panel.encoder_failed) return;
  // Test only: BUFFRX_TEST_UI_ENCODER=<file> shows a recorded encoder.properties reply (an AMD or Intel card's) in place of
  // this PC's, so the page for a vendor this machine does not have can be seen and captured. The engine still runs its own.
  if (const char* fake = std::getenv("BUFFRX_TEST_UI_ENCODER"); fake && *fake) {
    std::string text, parse_error;
    if (FILE* file = std::fopen(fake, "rb")) {
      char buffer[4096];
      size_t read = 0;
      while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
      std::fclose(file);
    }
    Json reply;
    if (Json::parse(text, reply, parse_error)) {
      panel.encoder = reply;
      return;
    }
  }
  panel.encoder_loading = true;
  Json args = Json::object();
  args.set("configured", Json(true));
  env.store.bridge_call("encoder.properties", args, [&panel, requested](bool ok, const Json& data, const std::string&) {
    panel.encoder_loading = false;
    if (panel.encoder_key != requested) return;
    if (ok) panel.encoder = data;
    else panel.encoder_failed = true;
  });
}

// The property `name` of the running encoder, or null when it has none.
const Json* encoder_property(const PanelState& panel, const char* name) {
  for (const Json& property : panel.encoder["properties"].items()) {
    if (property["name"].as_string() == name) return &property;
  }
  return nullptr;
}

// The Advanced rows that have a choice of their own. Each row shows and saves the person's choice: the engine's `base`,
// with the speed relief left out. What the encoder runs can differ from it while the relief holds a setting down, and a
// note under the rows says so; no row ever saves the running value.
const std::vector<std::string> kCuratedKeys = {"preset", "multipass", "lookahead", "adaptive_quantization", "target_usage",
                                               "pre_analysis"};

// The person's choice for `key`, or null when the reply has no base or does not list it. A read of the running
// encoder has no base, so nothing is drawn or saved from a relieved value.
const Json* chosen_value(const PanelState& panel, const char* key) {
  const Json& base = panel.encoder["base"];
  return base.is_object() && base.has(key) ? &base[key] : nullptr;
}

// The running value of a row where the relief makes it differ from the person's choice, in plain words ("Speed p5 instead
// of p7"). Empty when the two agree, or the row is not listed.
std::string relief_difference(const PanelState& panel, const char* key, const char* label) {
  const Json* property = encoder_property(panel, key);
  const Json* chosen = chosen_value(panel, key);
  if (!property || !chosen || (*property)["value"].dump() == chosen->dump()) return std::string();
  const std::string family = panel.encoder["family"].as_string();
  const auto words = [family, key](const Json& value) {
    if (value.is_bool()) return std::string(value.as_bool() ? "on" : "off");
    if (!value.is_string()) return value.dump();
    const std::string text = value.as_string();
    if (std::strcmp(key, "preset") == 0 && family == "amf") {
      if (text == "speed") return std::string("Fast");
      if (text == "balanced") return std::string("Balanced");
      if (text == "quality") return std::string("Sharper");
      if (text == "highQuality") return std::string("Sharpest");
    }
    if (std::strcmp(key, "multipass") == 0) {
      if (text == "disabled") return std::string("off");
      if (text == "qres") return std::string("quarter resolution");
      if (text == "fullres") return std::string("full resolution");
    }
    return text;
  };
  return std::string(label) + " " + words((*property)["value"]) + " instead of " + words(*chosen);
}

void curated_apply(ViewEnv& env, const std::string& name, Json value) {
  Json options = encoder_options_after_edit(env.store.config["encoder_options"], env.panel.encoder["base"], kCuratedKeys,
                                            name, std::move(value));
  Json patch = Json::object();
  patch.set("encoder_options", options);
  patch.set("encoder_mode", Json("custom"));
  patch.set("video_preset", Json("custom"));  // editing an effort row is Custom, not a preset
  env.store.set_config(patch);
  env.panel.encoder = Json();  // read the running encoder again
}

// A list property as a select. `names` gives a plainer word for a value; `keep` leaves values out of the list
// (the low-latency tunings are for streaming and have no place here).
void curated_list_row(ViewEnv& env, const Json& property, const std::function<std::string(const std::string&)>& names,
                      const std::function<bool(const std::string&)>& keep = nullptr) {
  std::vector<std::string> labels;
  std::vector<Json> values;
  int selected = 0;
  const Json& current = property["value"];
  const std::string current_text = current.is_string() ? current.as_string() : current.dump();
  for (const Json& option : property["options"].items()) {
    const std::string value = option.is_string() ? option.as_string() : option.dump();
    if (keep && !keep(value) && value != current_text) continue;
    const std::string plain = names ? names(value) : std::string();
    if (value == current_text) selected = static_cast<int>(labels.size());
    labels.push_back(plain.empty() ? value : plain);
    values.push_back(option);
  }
  ImGui::PushID(property["name"].as_string().c_str());
  if (select("##value", labels, selected, 240)) curated_apply(env, property["name"].as_string(), values[static_cast<size_t>(selected)]);
  ImGui::PopID();
}

// NVENC's presets in words: p1 is the fastest, p7 the slowest and best.
std::string preset_words(const std::string& value) {
  static const char* const words[] = {"Fastest", "Faster", "Fast", "Medium", "Slow", "Slower", "Slowest"};
  if (value.size() == 2 && value[0] == 'p' && value[1] >= '1' && value[1] <= '7') {
    return std::string(words[value[1] - '1']) + " (" + value + ")";
  }
  return std::string();
}

void encoder_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  const Json& config = env.store.config;
  const Json& status = env.store.status;
  const std::string codec = config["codec"].as_string("h264");
  const std::string quality = config["quality"].as_string("high");
  const int fps = static_cast<int>(config["capture_fps"].as_int(60));

  // The size the encoder is really fed: the configured output, else the capture's own size. Until the capture
  // has reported one (a game that has not hooked) it is the 1080p the ladder answers with. It used to be 1080p
  // always, so a 1440p screen was estimated at 1.8x too small a rate.
  int width = 0, height = 0;
  const int capture_width = static_cast<int>(status["capture"]["width"].as_int(0));
  const int capture_height = static_cast<int>(status["capture"]["height"].as_int(0));
  const PictureSize chosen = config["stretch_mode"].as_string() == "stretch"
                                 ? PictureSize{static_cast<int>(config["output_width"].as_int(0)), static_cast<int>(config["output_height"].as_int(0))}
                                 : output_on_screen(static_cast<int>(config["output_width"].as_int(0)),
                                                    static_cast<int>(config["output_height"].as_int(0)), capture_width, capture_height);
  encoder_size(chosen.width, chosen.height, capture_width > 0 ? capture_width : 1920,
               capture_height > 0 ? capture_height : 1080, width, height);

  // Locked while Performance mode is on: the rows show the choices Performance makes (its plan, encoder.properties), not the
  // ones saved in the user's own settings. They come back when Performance is turned off.
  const bool locked_by_performance = status["performance"]["active"].as_bool(false);
  const std::string locked_hint = "Performance mode is on, so this is locked. Turn it off to change it.";
  // The Advanced rows belong to Custom. While a preset is chosen they are disabled, and each hint says why.
  bool advanced_rows = false;
  bool advanced_locked = false;
  // A disabled row still shows its hint (the row itself is hovered), so the reason is appended there instead of in a
  // second card over the same rows.
  const auto lock_hint = [&](std::string hint) {
    if (advanced_rows && advanced_locked) hint += " Pick Custom in Preset to change this.";
    if (locked_by_performance) hint += " " + locked_hint;
    return hint;
  };
  // The collapsed Advanced header is the one locked control with no row of its own to hover.
  auto lock_tooltip = [&](ImVec2 start) {
    if (!locked_by_performance) return;
    const ImVec2 end = ImGui::GetCursorScreenPos();
    tooltip_rect(ImVec2(start.x, start.y - px(4)), ImVec2(start.x + ImGui::GetContentRegionAvail().x, end.y), locked_hint, 240);
  };

  // Order of the page (decided with the user, 2026-11-04): the quality first, then the picture it applies to.
  note("Changing the picture, the codec or the quality restarts the encoder and empties the buffer.");
  ImGui::Dummy(ImVec2(0, px(6)));
  // ---- Quality: one choice for the whole encoder. The four levels set the quality, an automatic bitrate and Auto
  // effort together (encoder_settings.h video_preset_patch); Custom is the only place the rate is the user's own.
  if (locked_by_performance) ImGui::BeginDisabled();
  const bool fixed_peak = config["peak_mode"].as_string("auto") == "fixed" && config["custom_kbps"].as_int(0) > 0;
  std::string preset_shown = config["video_preset"].as_string("high");
  if (fixed_peak || quality == "custom") {
    preset_shown = "custom";
  } else if (preset_shown != "low" && preset_shown != "standard" && preset_shown != "high" && preset_shown != "highest" && preset_shown != "custom") {
    preset_shown = quality == "low" || quality == "standard" || quality == "highest" ? quality : "high";
  }
  begin_section("##preset", "Quality");
  {
    const char* presets[5] = {"low", "standard", "high", "highest", "custom"};
    const char* levels[4] = {"low", "standard", "high", "highest"};
    int chosen = 4;
    for (int i = 0; i < 5; ++i) {
      if (preset_shown == presets[i]) chosen = i;
    }
    int level = 2;
    for (int i = 0; i < 4; ++i) {
      if (quality == levels[i]) level = i;
    }
    begin_row("Preset", lock_hint(chosen == 4 ? "Your own bitrate and effort. Pick a preset to go back."
                                     : "Quality, bitrate and encoder effort in one choice."));
    if (segmented("##videopreset", {"Low", "Standard", "High", "Highest", "Custom"}, chosen, 0.0f, 28.0f, nullptr, 12.0f,
                  {"Smallest clips and the least memory.",
                   "Clean in most games, a little soft in fast motion.",
                   "The default: sharp in fast motion, at a sensible size.",
                   "For editing later: the finest detail and the largest clips.",
                   "Your own bitrate and effort."})) {
      Json patch = Json::object();
      if (chosen == 4) {
        // Custom starts from the rate the current level was using, so choosing it changes nothing until it is moved.
        patch.set("video_preset", Json("custom"));
        patch.set("peak_mode", Json("fixed"));
        patch.set("custom_kbps", Json(preset_kbps(codec, width, height, fps, levels[level])));
      } else {
        patch = video_preset_patch(presets[chosen]);
        patch.set("video_preset", Json(presets[chosen]));
      }
      env.store.set_config(patch);
      panel.encoder = Json();
    }
    end_row();
    if (chosen == 4) {
      const int auto_kbps = preset_kbps(codec, width, height, fps, levels[level]);
      const int current_kbps = fixed_peak ? static_cast<int>(config["custom_kbps"].as_int(0)) : auto_kbps;
      begin_row("Bitrate", lock_hint("The most the encoder may spend on a busy scene. The picture runs at High."));
      int mbps = std::max(1, static_cast<int>(std::lround(current_kbps / 1000.0)));
      if (slider_commit("##peakrate", mbps, 2, 200, "%d Mbps", 140)) {
        Json patch = Json::object();
        patch.set("peak_mode", Json("fixed"));
        patch.set("custom_kbps", Json(mbps * 1000));
        patch.set("video_preset", Json("custom"));
        env.store.set_config(patch);
        panel.encoder = Json();
      }
      end_row();
    }
    // Plain words only: what happened, what it means, and one way back. No step counts.
    // The controller's level (status.encoder_control, plan 008): 0 is the person's own settings.
    const int speed_step = static_cast<int>(status["encoder_control"]["level"].as_int(0));
    const int speed_levels = static_cast<int>(status["encoder_control"]["levels"].as_int(0));
    if (speed_step > 0) {
      // What is running, not what is stored: the capture rate the relief layer settled on, so a lowered frame rate is visible
      // instead of the page still promising 120.
      const int running_fps = static_cast<int>(status["encoder_control"]["fps"].as_int(fps));
      note("BuffrX lowered quality to keep every frame. Your clips keep their resolution and length. Running at " +
           std::to_string(running_fps) + " fps now.");
      if (button("Try full quality again##resetstep", Variant::normal, nullptr, false, 0, 32)) {
        Json patch = Json::object();
        patch.set("encoder_speed_step", Json(0));
        env.store.set_config(patch);
        panel.encoder = Json();
      }
    }
    if (const int fallback = static_cast<int>(status["encoder_control"]["fallback"].as_int(0)); fallback > 0) {
      note(fallback >= 3 ? "The encoder you chose kept failing, so BuffrX records on the processor."
                         : "The encoder you chose kept failing, so BuffrX uses another one.");
      if (button("Try my encoder again##resetladder", Variant::normal, nullptr, false, 0, 32)) {
        Json patch = Json::object();
        patch.set("encoder_speed_step", Json(0));
        env.store.set_config(patch);
        panel.encoder = Json();
      }
    }
    // The encoder falling behind is the one thing here that makes clips stutter while the game is smooth.
    if (status["stats"]["encoder_behind"].as_bool(false)) {
      const int percent = static_cast<int>(std::lround(status["stats"]["encoder_ratio"].as_double(1.0) * 100.0));
      const std::string behind = "Only " + std::to_string(percent) + " of every 100 frames are reaching your clips, so they play too fast. ";
      const int lower_fps = fps > 60 ? 60 : 30;
      auto use_lower_rate = [&] {
        if (button(("Use " + std::to_string(lower_fps) + " fps##lowerrate").c_str(), Variant::primary, nullptr, false, 0, 32)) {
          set(env, "capture_fps", Json(lower_fps));
          panel.encoder = Json();
        }
      };
      if (speed_step < speed_levels) {
        note(behind + "BuffrX is lowering quality by itself to fix it.", true);
      } else if (locked_by_performance) {
        note(behind + "Performance mode already uses the lightest settings, so the frame rate is what is left.", true);
        if (fps > 30) use_lower_rate();
      } else {
        note(behind + "Quality is already as low as it goes, so the frame rate is what is left.", true);
        if (fps > 30) use_lower_rate();
      }
    }
  }
  end_section();
  if (locked_by_performance) ImGui::EndDisabled();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##picture", "Picture");
  if (locked_by_performance) ImGui::BeginDisabled();
  begin_row("Resolution", lock_hint("Native keeps every pixel; lower sizes make smaller clips. The width follows your screen. Performance mode records at most 1080p."));
  {
    // Performance mode owns the picture: the row shows what it runs, not the stored choice it is not using.
    const int out_height =
        locked_by_performance ? (status["performance"]["height"].as_int(1080) == 720 ? 720 : 1080) : config["output_width"].as_int() > 0 ? static_cast<int>(config["output_height"].as_int()) : 0;
    const int heights[4] = {0, 1440, 1080, 720};
    int selected = 0;
    for (int i = 0; i < 4; ++i) {
      if (heights[i] == out_height) selected = i;
    }
    if (select("##resolution", {"Native", "1440p", "1080p", "720p"}, selected, 160)) {
      Json patch = Json::object();
      int w = 0, h = 0;
      if (heights[selected] > 0) resolution_for_height(heights[selected], w, h);
      patch.set("output_width", Json(w));
      patch.set("output_height", Json(h));
      env.store.set_config(patch);
      panel.encoder = Json();
    }
  }
  end_row();
  begin_row("Frame rate", lock_hint("Higher is smoother and costs more of the encoder. Performance mode runs at most 60 fps."));
  {
    // 30, 60 and 120: the rates a clip is made at. A rate set some other way (an older config, a profile) shows as a fourth choice.
    // While they are locked the chips show the rate Performance mode runs.
    const int shown_fps = locked_by_performance ? static_cast<int>(status["performance"]["fps"].as_int(60)) : fps;
    std::vector<int> rates = {30, 60, 120};
    if (std::find(rates.begin(), rates.end(), shown_fps) == rates.end()) rates.push_back(shown_fps);
    std::vector<std::string> names;
    int selected = 0;
    for (size_t i = 0; i < rates.size(); ++i) {
      names.push_back(std::to_string(rates[i]));
      if (shown_fps == rates[i]) selected = static_cast<int>(i);
    }
    if (segmented("##fps", names, selected)) {
      set(env, "capture_fps", Json(rates[static_cast<size_t>(selected)]));
      panel.encoder = Json();
    }
  }
  end_row();
  if (locked_by_performance) ImGui::EndDisabled();
  // The codec and encoder are what Performance mode sets; the picture above is greyed too, because the plan owns it.
  if (locked_by_performance) ImGui::BeginDisabled();
  begin_row("Codec", lock_hint("A preset's rate follows the codec. A custom rate is carried across at the same picture."));
  {
    const char* codecs[3] = {"h264", "hevc", "av1"};
    int selected = 0;
    for (int i = 0; i < 3; ++i) {
      if (codec == codecs[i]) selected = i;
    }
    // A codec this PC has no hardware encoder for (H.264 always has the CPU one) is shown grey with the reason, never swapped silently.
    const Json& hardware = std::as_const(panel.encoder)["hardware"];
    std::vector<bool> unavailable(3, false);
    std::vector<std::string> codec_hints = {"Most compatible", "Smaller files", "Smallest files"};
    if (hardware["available_codecs"].is_array()) {
      const std::string label[3] = {"H.264", "HEVC", "AV1"};
      for (int i = 1; i < 3; ++i) {
        bool present = false;
        for (const Json& have : hardware["available_codecs"].items()) present = present || have.as_string() == codecs[i];
        unavailable[static_cast<size_t>(i)] = !present;
        if (!present) codec_hints[static_cast<size_t>(i)] = "This GPU has no " + label[i] + " encoder";
      }
    }
    if (const std::string locked = hardware["h264_locked"].as_string(); !locked.empty()) {
      unavailable[0] = true;
      codec_hints[0] = locked;
    }
    if (select("##codec", {"H.264", "HEVC", "AV1"}, selected, 200, false, codec_hints, false, {}, false, unavailable)) {
      set(env, "codec", Json(codecs[selected]));
      panel.encoder = Json();
    }
  }
  end_row();
  {
    const std::string dynamic_range = config["dynamic_range"].as_string("sdr");
    const Json& hdr = std::as_const(status)["hdr"];
    const bool status_present = hdr.is_object();
    if (hdr_row_hidden(status_present, hdr["display_supported"].as_bool(true))) {
      begin_row("Dynamic range");
      end_row();
      note("This display does not support HDR.");
    } else {
      begin_row("Dynamic range", lock_hint("Changing it restarts the buffer, like a resolution change."));
      int choice = hdr_choice_index(dynamic_range);
      if (segmented("##dynamicrange", {"SDR", "Auto", "HDR"}, choice, 0.0f, 28.0f, nullptr, 12.0f,
                    {"Standard colour that plays the same everywhere. HDR games are converted to look right.",
                     per_system("HDR when the screen you capture has Windows HDR on, SDR otherwise. A switch restarts the buffer.",
                                "HDR when the screen you capture is in HDR, SDR otherwise. A switch restarts the buffer."),
                     "10-bit HDR clips with HEVC or AV1. Best on HDR screens and players."})) {
        set(env, "dynamic_range", Json(hdr_choice_value(choice)));
        panel.encoder = Json();
      }
      end_row();
      const bool codec_note = hdr_needs_codec_note(dynamic_range, codec);
      if (codec_note) {
        note("HDR needs HEVC or AV1. With H.264 BuffrX records SDR.", true);
        if (button("Use HEVC##hdrcodec", Variant::normal, nullptr, false, 0, 32)) {
          set(env, "codec", Json("hevc"));
          panel.encoder = Json();
        }
      }
      const HdrRowLine live = hdr_row_line(dynamic_range, status_present, hdr["effective"].as_string(),
                                           hdr["reason"].as_string(), hdr["codec"].as_string());
      // The codec note already says why HDR is off; the engine's reason would repeat it.
      if (!live.text.empty() && !codec_note) note(live.text, live.warn);
    }
  }
  {
    // What runs and what this card can do (plan 009) sit under the label as the row's state lines, so the choice stands
    // alone at the right like every other row's control.
    // Read through a const view: the non-const Json::operator[] turns a null into an empty object, which made
    // ensure_encoder_properties think the reply had arrived and never ask again (the Advanced rows vanished).
    const std::string shown_encoder = std::as_const(panel.encoder)["id"].as_string(status["encoder"].as_string());
    std::string state = std::string(status["asleep"].as_bool() ? "Next: " : "Running: ") + encoder_name(shown_encoder);
    const Json& card = std::as_const(panel.encoder)["hardware"];
    if (card.is_object() && !card["gpu"].as_string().empty()) {
      std::string codecs_text;
      for (const Json& have : card["codecs"].items()) {
        const std::string id = have.as_string();
        codecs_text += (codecs_text.empty() ? "" : " \xC2\xB7 ") + std::string(id == "av1" ? "AV1" : id == "hevc" ? "HEVC" : "H.264");
      }
      if (codecs_text.empty()) codecs_text = "no hardware encoder";
      state += "\n" + card["gpu"].as_string() + ": " + codecs_text;
      for (const Json& note : card["driver_notes"].items()) {
        const std::string message = note["message"].as_string();
        if (!message.empty()) state += "\n" + message;
      }
      // AMD lowers the preset at init when its driver says the card cannot keep up, and says so only in its own log block.
      const std::string asked = card["asked_preset"].as_string();
      const std::string reported = card["reported_preset"].as_string();
      if (std::as_const(panel.encoder)["family"].as_string() == "amf" && card["running_id"].as_string() == shown_encoder &&
          !asked.empty() && !reported.empty() && lower_ascii(asked) != lower_ascii(reported)) {
        state += "\nPreset " + reported + " (the driver lowered it from " + asked + ")";
      }
    }
    begin_row("Encoder", state, pal().faint);
  }
  {
    // The engine's vendor names. AMD's own runtime is a Windows one: on Linux its cards encode through VA-API.
#ifdef _WIN32
    const char* encoders[5] = {"auto", "nvenc", "amf", "qsv", "software"};
    const char* second = "AMD AMF";
#else
    const char* encoders[5] = {"auto", "nvenc", "vaapi", "qsv", "software"};
    const char* second = "VA-API (AMD, Intel)";
#endif
    int selected = 0;
    for (int i = 0; i < 5; ++i) {
      if (config["encoder"].as_string("auto") == encoders[i]) selected = i;
    }
    // Unavailable vendors stay grey; until the engine has said, nothing is greyed.
    std::vector<bool> missing(5, false);
    std::vector<std::string> vendor_hints(5);
    const Json& vendors = std::as_const(panel.encoder)["hardware"]["encoder_vendors"];
    if (vendors.is_array()) {
      for (int i = 1; i <= 3; ++i) {
        bool present = false;
        for (const Json& have : vendors.items()) present = present || have.as_string() == encoders[i];
        // The one chosen stays selectable, so a config carried over from another PC can still be read and changed.
        missing[static_cast<size_t>(i)] = !present && i != selected;
        if (missing[static_cast<size_t>(i)]) vendor_hints[static_cast<size_t>(i)] = "Not detected on this PC";
      }
    }
    if (select("##encoderchoice", {"Automatic", "NVIDIA NVENC", second, "Intel Quick Sync", "CPU (x264)"}, selected, 260, false,
               vendor_hints, false, {}, false, missing)) {
      set(env, "encoder", Json(encoders[selected]));
      panel.encoder = Json();
    }
    tooltip(lock_hint("Automatic picks your GPU's encoder and falls back to the CPU if it cannot start."));
  }
  end_row();
  if (locked_by_performance) ImGui::EndDisabled();
  end_section();

  // ---- Advanced: the rows that change how the video looks or how hard the GPU works, and nothing else. A mode sets
  // them; editing one makes the mode Custom. (Profile, B-frames, split encode and the rest are fixed to sensible
  // values, not rows: they cannot make a clip better and several could only break it.)
  ImGui::Dummy(ImVec2(0, px(6)));
  // The rows below the presets belong to Custom: a preset owns them, and editing one is what Custom is for.
  advanced_rows = true;
  const ImVec2 locked_advanced_at = ImGui::GetCursorScreenPos();
  advanced_locked = preset_shown != "custom";
  if (locked_by_performance || advanced_locked) ImGui::BeginDisabled();
  begin_section("##encoderadv", "Advanced");
  ensure_encoder_properties(env);
  const std::string mode = config["encoder_mode"].as_string("auto");
  if (panel.encoder["family"].as_string() != "vaapi") {  // it has no speed to set
      const char* modes[5] = {"auto", "fast", "balanced", "quality", "custom"};
      int selected = 0;
      for (int i = 0; i < 5; ++i) {
        if (mode == modes[i]) selected = i;
      }
      // AMD and Intel have no effort steps yet (controller_build_levels), and no lower frame rate at 60 fps.
      const std::string effort_family = panel.encoder["family"].as_string();
      const bool steps_down = (effort_family != "amf" && effort_family != "qsv") || env.store.config["capture_fps"].as_int(60) > 60;
      begin_row("Encoder effort", lock_hint("How hard the encoder works. The pointer picks a row's own line."));
      if (segmented("##encodermode", {"Auto", "Fast", "Balanced", "Maximum", "Custom"}, selected, 0.0f, 28.0f, nullptr, 12.0f,
                    {steps_down ? "Follows your quality level, and steps down by itself if your GPU cannot keep up."
                                 : "Follows your quality level.",
                     "Lightest on your GPU: a little softer, the most room for the game.",
                     "The usual balance of quality and GPU use.",
                     "The most effort, for GPUs with room to spare. A busy game can make it drop frames.",
                     "Your own settings below. Pick another effort to go back."})) {
        if (selected == 4) {
          // Custom starts from the values the mode chose (the person's choices, relief left out). Saving the speed row saves
          // the other rows' choices with it.
          const Json* preset = encoder_property(panel, "preset");
          const Json* speed = preset ? preset : encoder_property(panel, "target_usage");
          const std::string speed_name = speed ? (*speed)["name"].as_string() : std::string();
          if (const Json* chosen = speed ? chosen_value(panel, speed_name.c_str()) : nullptr; chosen) {
            curated_apply(env, speed_name, *chosen);
          }
        } else {
          Json patch = Json::object();
          patch.set("encoder_mode", Json(modes[selected]));
          patch.set("encoder_options", Json::object());
          env.store.set_config(patch);
          panel.encoder = Json();
        }
      }
      end_row();
    }
    if (panel.encoder_failed) {
      note("The encoder's own settings could not be read.", true);
    } else if (panel.encoder.is_null()) {
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + px(12), pos.y + px(12)), px(7), pal().accent);
      ImGui::Dummy(ImVec2(0, px(24)));
    } else {
      const std::string family = panel.encoder["family"].as_string();
      const Json* preset = encoder_property(panel, "preset");
      const Json* usage = encoder_property(panel, "target_usage");
      // The lists and switches show the person's choice (chosen_value). Where the relief runs something else, the note
      // under the switches says so once.
      const Json* speed = preset ? preset : usage;
      const Json* speed_choice = speed ? chosen_value(panel, (*speed)["name"].as_string().c_str()) : nullptr;
      if (speed && speed_choice && (*speed)["options"].is_array()) {
        Json shown = *speed;
        shown.set("value", *speed_choice);
        begin_row("Speed", lock_hint("How hard the encoder works on each frame. Slower is a little sharper and uses more of the GPU."));
        curated_list_row(env, shown, [&](const std::string& value) {
          if (family == "nvenc") return preset_words(value);
          if (value == "speed") return std::string("Fast");
          if (value == "balanced") return std::string("Balanced");
          if (value == "quality") return std::string("Sharper");
          if (value == "highQuality") return std::string("Sharpest");
          return std::string();
        });
        end_row();
      }
      const Json* multipass = encoder_property(panel, "multipass");
      const Json* multipass_choice = chosen_value(panel, "multipass");
      if (multipass && multipass_choice && (*multipass)["options"].is_array()) {
        Json shown = *multipass;
        shown.set("value", *multipass_choice);
        begin_row("Multipass", lock_hint("A second look at each frame: a little sharper for a little more GPU."));
        curated_list_row(env, shown, [](const std::string& value) {
          return value == "disabled" ? std::string("Off") : value == "qres" ? std::string("Quarter resolution")
                                     : value == "fullres" ? std::string("Full resolution") : std::string();
        });
        end_row();
      }
      // A switch shows the person's choice, and a click saves its opposite. A row the encoder does not list is not drawn.
      const auto choice_switch = [&](const char* key, const char* label, const std::string& hint) {
        const Json* property = encoder_property(panel, key);
        const Json* chosen = chosen_value(panel, key);
        if (!property || !chosen || (*property)["kind"].as_string() != "bool") return;
        begin_row(label, hint);
        const bool on = chosen->as_bool();
        ImGui::PushID(key);
        if (toggle("##value", on)) curated_apply(env, key, Json(!on));
        ImGui::PopID();
        end_row();
      };
      choice_switch("lookahead", "Look-ahead", lock_hint("Looks ahead to spend bits where the motion is. Costs GPU and adds a little delay."));
      choice_switch("adaptive_quantization", "Adaptive quantization", lock_hint("Gives the hard parts of the picture more bits. Costs a little GPU."));
      // Where the encoder lists it (some AMD cards): extra GPU work per frame.
      choice_switch("pre_analysis", "Pre-analysis", lock_hint("Looks at each frame before encoding it, for a sharper picture. Costs extra GPU work."));
      // The rows that the speed relief runs lighter than the person chose, said once in plain words. Changing a row starts
      // the relief from full speed again (commands.cpp), so this is what runs now, not a promise it keeps.
      const std::pair<const char*, const char*> relief_rows[] = {
          {"preset", "Speed"}, {"target_usage", "Speed"}, {"multipass", "Multipass"}, {"lookahead", "Look-ahead"},
          {"adaptive_quantization", "Adaptive quantization"}, {"pre_analysis", "Pre-analysis"}};
      std::string lighter;
      for (const auto& [key, label] : relief_rows) {
        const std::string difference = relief_difference(panel, key, label);
        if (!difference.empty()) lighter += (lighter.empty() ? "" : ", ") + difference;
      }
      if (!lighter.empty()) {
        note("While the GPU is behind, BuffrX runs lighter than your settings: " + lighter + ". Your settings stay saved. "
             "Changing a row starts the relief again from your settings, and it steps down again if the GPU is still behind.");
      }
      // No Tuning row: NVENC always runs its high-quality tune (obs_host.cpp). Ultra high quality is far heavier and the
      // low-latency tunes cost 5-55% more bits for the same picture, so there is nothing to choose.
    }
    begin_row("File format", lock_hint("MP4 plays in Discord, browsers and phones. MKV survives a crash mid-recording."));
    {
      int selected = config["container"].as_string("mp4") == "mkv" ? 1 : 0;
      if (segmented("##container", {"MP4", "MKV"}, selected)) set(env, "container", Json(selected ? "mkv" : "mp4"));
    }
    end_row();
    if (config["output_width"].as_int(0) > 0) {
      begin_row("Scaling", lock_hint("How the picture is shrunk to a smaller size. Sharper costs a little more GPU."));
      {
        const std::string filter = locked_by_performance ? PerformancePlan{}.scale_filter : config["scale_filter"].as_string("bicubic");
        int selected = filter == "lanczos" ? 0 : filter == "bilinear" ? 2 : 1;
        if (select("##scalefilter", {"Sharp (Lanczos)", "Balanced (Bicubic)", "Fast (Bilinear)"}, selected, 240)) {
          set(env, "scale_filter", Json(selected == 0 ? "lanczos" : selected == 2 ? "bilinear" : "bicubic"));
        }
      }
      end_row();
    }
    if (mode == "custom") {
      ImGui::Dummy(ImVec2(0, px(4)));
      if (button("Back to Auto##resetencoder", Variant::ghost, "undo", false, 0, 28)) {
        Json patch = Json::object();
        patch.set("encoder_mode", Json("auto"));
        patch.set("encoder_options", Json::object());
        env.store.set_config(patch);
        panel.encoder = Json();
      }
    }
    end_section();
  if (locked_by_performance || advanced_locked) ImGui::EndDisabled();
  advanced_rows = false;
  lock_tooltip(locked_advanced_at);

  // The page's one highlighted card: its title is boxed in the accent. begin_section has no flag for that (its header
  // line is in use elsewhere), so the card opens the same pane itself: the two lines begin_section draws, plus the box.
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_pane("##performance", "Performance mode", ImVec2(-1, 0), false, std::string(), 0, false, 13.0f, true);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), px(3)));
  // The reference's blueprint, row for row: a label with its description stacked on the left, the control on
  // the right at the row's top, one hairline between the columns and one rule under the row. The pane's own
  // item spacing is off, so every gap below is exactly the Dummy that draws it.
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0));
  const auto rule = [] {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x, at.y),
                                       ImVec2(at.x + ImGui::GetContentRegionAvail().x, at.y), pal().line);
  };
  const auto seam = [](float x, float top, float bottom) {
    ImGui::GetWindowDrawList()->AddLine(ImVec2(x, top), ImVec2(x, bottom), pal().line);
  };
  // The words of a row: the label, the description under it, and any state line under that.
  const auto words = [](const std::string& label, const std::string& description, float width,
                        const std::vector<std::string>& state) {
    ImGui::BeginGroup();
    text(fonts().strong, pal().ink, label);
    ImGui::Dummy(ImVec2(0, px(4)));
    text_wrapped(fonts().small, pal().muted, description, width);
    for (const std::string& line : state) {
      ImGui::Dummy(ImVec2(0, px(3)));
      text_wrapped(fonts().small, pal().muted, line, width);
    }
    ImGui::EndGroup();
    return ImGui::GetCursorScreenPos().y;
  };
  const std::string perf_when = config["performance_when"].as_string("off");
  const bool active = status["performance"]["active"].as_bool(false);
  const std::string reason = status["performance"]["reason"].as_string("off");
  const bool recording = status["recording"].as_bool(false);
  const bool rebuilding = status["rebuilding"].as_bool(false);
  const bool auto_capture = status["game"]["auto_capture"].as_bool(true);
  const std::string detected_raw = status["game"]["detected_exe"].as_string();
  const std::string detected_name = normalized_exe_name(detected_raw);
  const std::string detected_display = detected_name + per_system(".exe", "");
  const bool mode_games = perf_when == "games";
  const bool deferred = recording && mode_games && active && detected_name.empty();

  std::vector<std::string> state;
  if (mode_games && !active) state.push_back("Waiting for a listed game.");
  else if (active && reason == "always") state.push_back("On in every game.");
  else if (active && !detected_name.empty()) state.push_back("On now for " + detected_display + ".");
  else if (active) state.push_back("On now.");
  if (deferred) state.push_back("Turns off when the recording ends.");
  if (mode_games && !auto_capture) state.push_back("Automatic mode needs Games + display or Games only in Capture.");

  // Row 1 â€” When to use. The strip is the row's control; its seam hugs its own left edge. The pane's own
  // padding leaves less over the row than the gap under it, so one Dummy levels the two.
  ImGui::Dummy(ImVec2(0, px(9)));
  const float strip_pad = px(20), strip_h = px(30);
  float strip_w = 0.0f;
  for (const char* item : {"OFF", "AUTO", "ON"}) strip_w += text_width(fonts().strong, item) + strip_pad * 2;
  const float when_x = ImGui::GetCursorScreenPos().x;
  const float when_top = ImGui::GetCursorScreenPos().y;
  const float when_full = ImGui::GetContentRegionAvail().x;
  const float when_left = when_full - strip_w - px(24) - px(18);
  const float when_left_bottom =
      words("When to use", performance_mixes_down(config["mixer_enabled"].as_bool(), config["audio_capture_mode"].as_string("desktop"))
                               ? "Records at most 1080p at 60 fps with the lightest encoder settings and one mixed audio track."
                               : "Records at most 1080p at 60 fps with the lightest encoder settings. Your audio tracks stay as you set them.", when_left, state);
  // Centred on the words beside it, so a shorter strip does not hang from the row's top.
  const float strip_y = when_top + std::max(0.0f, (when_left_bottom - when_top - strip_h) * 0.5f);
  ImGui::SetCursorScreenPos(ImVec2(when_x + when_full - strip_w, strip_y));
  int choice = perf_when == "games" ? 1 : perf_when == "always" ? 2 : 0;
  const bool mode_locked = !env.store.connected || rebuilding || recording;
  if (mode_locked) ImGui::BeginDisabled();
  if (segmented("##performance_when", {"OFF", "AUTO", "ON"}, choice, 0, 30, nullptr, 20,
                {"Never turns on by itself.", "On while a game in your list runs.", "On for every game."})) {
    set(env, "performance_when", Json(choice == 0 ? "off" : choice == 1 ? "games" : "always"));
  }
  if (mode_locked) ImGui::EndDisabled();
  const float when_right_bottom = ImGui::GetCursorScreenPos().y;
  seam(when_x + when_full - strip_w - px(24), strip_y, when_right_bottom);
  ImGui::SetCursorScreenPos(ImVec2(when_x, std::max(when_left_bottom, when_right_bottom)));
  ImGui::Dummy(ImVec2(0, px(18)));
  rule();
  ImGui::Dummy(ImVec2(0, px(12)));

  const std::vector<Json>& listed = config["performance_games"].items();
  std::vector<std::string> listed_names;
  listed_names.reserve(listed.size());
  for (const Json& item : listed) listed_names.push_back(normalized_exe_name(item.as_string()));

  auto add_game = [&](const std::string& raw) -> bool {
    const std::string normal = normalized_exe_name(raw);
    if (normal.empty()) return false;
    if (std::find(listed_names.begin(), listed_names.end(), normal) != listed_names.end()) return false;
    Json list = Json::array();
    for (const std::string& name : listed_names) list.push(Json(name));
    list.push(Json(normal));
    set(env, "performance_games", list);
    listed_names.push_back(normal);
    return true;
  };

  // The detected game is one press away even when the list already has games.
  const bool detected_already = detected_name.empty() ||
                                std::find(listed_names.begin(), listed_names.end(), detected_name) != listed_names.end();
  auto add_detected_button = [&]() {
    if (detected_already) return;
    if (button(("ADD " + detected_display + "##performance_detected").c_str(), Variant::normal, nullptr, false, 0, 28)) {
      add_game(detected_raw);
    }
  };

  // Explorer's own picker: the game's .exe, kept by its file name.
  auto add_by_path = [&store = env.store](const std::string& raw) {
    const std::string normal = normalized_exe_name(raw);
    if (normal.empty()) return;
    Json list = Json::array();
    bool exists = false;
    for (const Json& item : store.config["performance_games"].items()) {
      const std::string name = normalized_exe_name(item.as_string());
      if (name.empty()) continue;
      if (name == normal) exists = true;
      list.push(Json(name));
    }
    if (exists) return;
    list.push(Json(normal));
    Json patch = Json::object();
    patch.set("performance_games", list);
    store.set_config(patch);
  };
  auto pick_game = [&store = env.store, add_by_path]() {
    browse_program(store, "Choose the game's executable", add_by_path);
  };

  // Row 2 â€” the games. The count is the row's label and its description reads under it, as in row 1.
  const float games_full = ImGui::GetContentRegionAvail().x;
  words("Games (" + std::to_string(listed.size()) + ")",
        "Performance mode turns on automatically for these games.", games_full, {});
  ImGui::Dummy(ImVec2(0, px(19)));

  if (listed.empty()) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(14), px(14)));
    ImGui::BeginChild("##performance_empty", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    const float inner = ImGui::GetContentRegionAvail().x;
    const char* empty_title = "No games yet";
    const char* empty_hint = per_system("Choose the game's .exe file in Explorer. It turns Performance mode on while that game runs.",
                                        "Choose the game's program file. It turns Performance mode on while that game runs.");
    // Centred like the reference: the title, the one line under it and the button share the middle of the box.
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         std::max(0.0f, (inner - text_width(fonts().strong, empty_title)) * 0.5f));
    text(fonts().strong, pal().ink, empty_title);
    ImGui::Dummy(ImVec2(0, px(6)));
    const float hint_w = std::min(inner, text_width(fonts().small, empty_hint));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (inner - hint_w) * 0.5f));
    text_wrapped(fonts().small, pal().muted, empty_hint, hint_w);
    ImGui::Dummy(ImVec2(0, px(12)));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (inner - px(178)) * 0.5f));
    // A person picks the game's own .exe in Explorer, so the name is never typed by hand here.
    if (button("ADD GAME##performance_empty_add", Variant::primary, nullptr, !env.store.connected, 178, 34)) {
      pick_game();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
  } else {
    const float row_gap = px(8), list_pad = px(10);
    const float row_h = ImGui::GetTextLineHeight();
    const size_t shown_rows = std::min<size_t>(4, listed.size());
    // The child grows to fit a short list, so no scrollbar appears until a fifth game pushes it past four rows.
    const bool scrolls = listed.size() > shown_rows;
    const float height = static_cast<float>(shown_rows) * (row_h + row_gap) - row_gap + list_pad * 2;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, row_gap));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8), list_pad));
    ImGui::BeginChild("##performance_list", ImVec2(0, scrolls ? height + px(3) : 0),
                      ImGuiChildFlags_Borders | (scrolls ? 0 : ImGuiChildFlags_AutoResizeY));
    for (size_t i = 0; i < listed.size(); ++i) {
      const std::string& name = listed_names[i];
      const std::string display = name + per_system(".exe", "");
      const bool running = !detected_name.empty() && detected_name == name;
      ImGui::PushID(name.c_str());
      const float right = row_h + ImGui::GetStyle().ItemSpacing.x * 2 +
                          (running ? text_width(fonts().small, "RUNNING") + ImGui::GetStyle().ItemSpacing.x : 0.0f);
      text_ellipsis(fonts().body, pal().ink, display,
                    std::max(px(48), ImGui::GetContentRegionAvail().x - right));
      if (running) {
        ImGui::SameLine();
        text(fonts().small, pal().accent, "RUNNING");
      }
      ImGui::SameLine();
      if (icon_button("##removeperf", "trash", "Stop using Performance mode for " + display, false, row_h, row_h)) {
        Json list = Json::array();
        for (size_t j = 0; j < listed.size(); ++j) {
          if (j != i) list.push(Json(listed_names[j]));
        }
        set(env, "performance_games", list);
      }
      ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    if (!detected_already) add_detected_button();
  }

  ImGui::Dummy(ImVec2(0, px(16)));
  rule();
  ImGui::Dummy(ImVec2(0, px(17)));

  // Row 3 â€” Add by name. The field and its button are the row's control; the seam sits before the field. Their
  // widths follow the pane (a third of it for the field), so the words beside them keep one line at any window size.
  const float add_x = ImGui::GetCursorScreenPos().x;
  const float add_top = ImGui::GetCursorScreenPos().y;
  const float add_full = ImGui::GetContentRegionAvail().x;
  const float add_field = std::max(px(160), add_full * 0.34f);
  const float add_button = std::max(px(44), add_full * 0.075f);
  const float add_browse = px(96);
  const float add_right = add_field + px(10) + add_browse + px(10) + add_button;
  const float add_left = add_full - add_right - px(24) - px(8);
  const float add_left_bottom =
      words("Add a game", per_system("Type its name, or browse to its .exe.", "Type its name, or browse to its file."), add_left, {});
  ImGui::SetCursorScreenPos(ImVec2(add_x + add_full - add_right, add_top));
  const std::string typed = normalized_exe_name(panel.performance_text);
  const bool duplicate = !typed.empty() && std::find(listed_names.begin(), listed_names.end(), typed) != listed_names.end();
  bool added_this_frame = false;
  // The field takes the button's own height, so the two share a top and a foot on the row.
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, px(8)));
  const bool committed = text_field("##performance_add", panel.performance_text, unpx(add_field), per_system("game.exe", "game"));
  ImGui::PopStyleVar();
  if (committed && !added_this_frame && !typed.empty() && !duplicate) {
    if (add_game(panel.performance_text)) {
      panel.performance_text.clear();
      added_this_frame = true;
    }
  }
  ImGui::SameLine(0, px(10));
  if (button("Browse##performance_browse", Variant::normal, "folder", !env.store.connected, unpx(add_browse), 30)) pick_game();
  tooltip(per_system("Pick the game's .exe in Explorer", "Pick the game's program file"));
  ImGui::SameLine(0, px(10));
  const bool can_add = !typed.empty() && !duplicate;
  if (button("ADD##performance_add_button", Variant::normal, nullptr, !can_add, unpx(add_button), 30) &&
      !added_this_frame) {
    if (add_game(panel.performance_text)) {
      panel.performance_text.clear();
      added_this_frame = true;
    }
  }
  const float add_right_bottom = ImGui::GetCursorScreenPos().y;
  seam(add_x + add_full - add_right - px(24), add_top, add_right_bottom);
  ImGui::SetCursorScreenPos(ImVec2(add_x, std::max(add_left_bottom, add_right_bottom)));
  if (duplicate) {
    ImGui::Dummy(ImVec2(0, px(6)));
    note("Already in the list.", true);
  }
  if (active) {
    ImGui::Dummy(ImVec2(0, px(6)));
    // In the words column, never across the seam: the line is short enough to stay under the description.
    ImGui::SetCursorScreenPos(ImVec2(add_x, ImGui::GetCursorScreenPos().y));
    text_wrapped(fonts().small, pal().muted, "Your own settings come back when it stops.", add_left);
  }
  ImGui::PopStyleVar();  // this pane's rows
  ImGui::PopStyleVar();  // begin_section's own, which this card replaced
  end_pane();

}

// ---------------------------------------------------------------- profiles

void profiles_section(ViewEnv& env) {
  UiStore& store = env.store;
  note("Up to four profiles: buffer length, frame rate and quality together. Switch with the 1-4 chips on the panel.");
  ImGui::Dummy(ImVec2(0, px(4)));
  auto reload = [&store](const Json&) {
    store.refresh_profiles();
    store.refresh_config();
  };
  const int active = static_cast<int>(store.config["active_profile"].as_int(-1));
  // The rows are left-packed (nothing on them is labelled), so a full-width card carried a hand's width of empty face on
  // its right. The card is as wide as the rows measured last frame, which is the same trick a row uses for its controls.
  static float pane_w = -1.0f;
  begin_section("##profiles", "", {}, pane_w);
  // One height for everything on a profile's line, and the frame padding is set to reach it: a select is as tall as
  // the font plus its padding, so it came out two pixels taller than the buttons beside it and the row sat crooked.
  const float control_h = 30;  // design units
  float row_left = 0.0f, row_w = 0.0f;
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                      ImVec2(ImGui::GetStyle().FramePadding.x, (px(control_h) - ImGui::GetFontSize()) / 2));
  for (const UiProfile& profile : store.profiles) {
    ImGui::PushID(profile.index);
    // The gap a separator sits in is the same above and below it, so every line is a row of one rhythm instead of
    // two lines that each carry their own slack. Nothing is added above the first row: the card's own padding is the
    // space over it, the same as the space under the last one.
    if (profile.index > 0) {
      ImGui::Dummy(ImVec2(0, px(8)));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, px(8)));
    }
    const bool on = profile.index == active;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float side = px(control_h);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(pos, ImVec2(pos.x + side, pos.y + side), on ? pal().accent : pal().raised);
    const std::string digit = std::to_string(profile.index + 1);
    draw->AddText(fonts().strong, fonts().strong->LegacySize,
                  ImVec2(pos.x + (side - text_width(fonts().strong, digit)) / 2, pos.y + (side - fonts().strong->LegacySize) / 2),
                  on ? pal().on_accent : pal().muted, digit.c_str());
    ImGui::SetCursorScreenPos(ImVec2(pos.x + side + px(10), pos.y));
    auto update = [&](const char* key, Json value) {
      Json patch = Json::object();
      patch.set(key, std::move(value));
      Json args = Json::object();
      args.set("index", Json(profile.index));
      args.set("patch", patch);
      store.attempt("profiles.update", args, "Not changed", reload);
    };
    int buffer = profile.buffer_seconds;
    if (int_select("##buffer", buffer, {15, 30, 60, 90, 120, 180, 300, 600, 900, 1800}, [](int v) { return format_span(v); }, 90)) {
      update("buffer_seconds", Json(buffer));
    }
    ImGui::SameLine(0, px(8));
    int fps = profile.capture_fps;
    if (int_select("##fps", fps, {30, 60, 120, 144}, [](int v) { return std::to_string(v) + " fps"; }, 90)) update("capture_fps", Json(fps));
    ImGui::SameLine(0, px(8));
    // The profile's Video preset. A custom rate stays the page's own: a profile picks a preset, and the
    // automatic rate follows whatever game, size and codec it is applied to.
    const char* presets[5] = {"low", "standard", "high", "highest", "custom"};
    int preset = 2;
    for (int i = 0; i < 5; ++i) {
      if (profile.preset == presets[i]) preset = i;
    }
    if (select("##preset", {"Low", "Standard", "High", "Highest", "Custom"}, preset, 130)) {
      Json patch = Json::object();
      patch.set("video_preset", Json(presets[preset]));
      if (preset != 4) {
        patch.set("quality", Json(presets[preset]));
        patch.set("peak_mode", Json("auto"));
      }
      Json args = Json::object();
      args.set("index", Json(profile.index));
      args.set("patch", patch);
      store.attempt("profiles.update", args, "Not changed", reload);
    }
    ImGui::SameLine(0, px(8));
    Json index_args = Json::object();
    index_args.set("index", Json(profile.index));
    if (on) {
      if (button("Save current##profile", Variant::normal, nullptr, false, 116, control_h)) store.attempt("profiles.save", index_args, "Not saved", reload);
    } else {
      if (button("Apply##profile", Variant::normal, nullptr, false, 116, control_h)) store.attempt("profiles.apply", index_args, "Not applied", reload);
    }
    ImGui::SameLine(0, px(8));
    if (button("##remove", Variant::ghost, "trash", on || store.profiles.size() <= 1, 0, control_h)) {
      store.attempt("profiles.remove", index_args, "Not removed", reload);
    }
    tooltip("Remove");
    if (profile.index == 0) row_left = pos.x;
    row_w = std::max(row_w, ImGui::GetItemRectMax().x - row_left);
    ImGui::PopID();
  }
  ImGui::PopStyleVar();
  // The card's width for the next frame: the rows' own width plus its padding on both sides and its seam.
  if (row_w > 0.0f) pane_w = row_w + px(12) * 2 + px(2);
  end_section();
  ImGui::Dummy(ImVec2(0, px(8)));
  if (button("Add profile from current settings##add", Variant::normal, "plus", store.profiles.size() >= 4)) {
    store.attempt("profiles.add", Json::object(), "Not added", reload);
  }
}

// ---------------------------------------------------------------- storage

void storage_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  const Json& config = env.store.config;
  if (panel.storage.is_null() && !panel.storage_loading) load(env, "storage.usage", panel.storage, panel.storage_loading);
  auto open_folder = [&](const char* kind) {
    Json args = Json::object();
    args.set("kind", Json(kind));
    env.store.attempt("app.open_folder", args, "The folder did not open");
  };
  auto browse = [&](const std::string& title, const std::string& start, const char* key) {
    Json args = Json::object();
    args.set("title", Json(title));
    args.set("start", Json(start));
    env.store.bridge_call("app.pick_folder", args, [&store = env.store, &panel, key = std::string(key)](bool ok, const Json& data, const std::string& error) {
      if (!ok) {
        store.toast(UiToast::error, "The folder picker did not open", error);
        return;
      }
      const std::string path = data["path"].as_string();
      if (path.empty()) return;  // cancelled
      Json patch = Json::object();
      patch.set(key, Json(path));
      if (key == "clips_dir") patch.set("screenshots_dir", Json(path + fs::kSep + "Screenshots"));
      store.set_config(patch);
      panel.storage = Json();
    });
  };
  begin_section("##where", "Where things are saved");
  begin_row("Clips", short_path(config["clips_dir"].as_string(), 56), pal().muted);
  if (button("Open##clipsfolder", Variant::ghost, "folder", false, 0, 30)) open_folder("clips");
  ImGui::SameLine(0, px(4));
  if (button("Browse\xE2\x80\xA6##clips", Variant::normal, nullptr, false, 0, 30)) browse("Save clips to", config["clips_dir"].as_string(), "clips_dir");
  end_row();
  // An unset folder is stored as an empty string, not as a missing key.
  std::string recordings_dir = config["recordings_dir"].as_string();
  if (recordings_dir.empty()) recordings_dir = config["clips_dir"].as_string();
  begin_row("Recordings", short_path(recordings_dir, 56), pal().muted);
  if (button("Open##recfolder", Variant::ghost, "folder", false, 0, 30)) open_folder("recordings");
  ImGui::SameLine(0, px(4));
  if (button("Browse\xE2\x80\xA6##rec", Variant::normal, nullptr, false, 0, 30)) {
    browse("Save recordings to", recordings_dir, "recordings_dir");
  }
  end_row();
  begin_row("Screenshots", short_path(config["screenshots_dir"].as_string(), 56), pal().muted);
  if (button("Open##shotsfolder", Variant::ghost, "folder", false, 0, 30)) open_folder("screenshots");
  ImGui::SameLine(0, px(4));
  if (button("Browse\xE2\x80\xA6##shots", Variant::normal, nullptr, false, 0, 30)) {
    browse("Save screenshots to", config["screenshots_dir"].as_string(), "screenshots_dir");
  }
  end_row();
  begin_row("Screenshot format", "JPEG is smaller; PNG is exact.");
  {
    int chosen_format = config["screenshot_format"].as_string("png") == "jpg" ? 1 : 0;
    if (segmented("##shotformat", {"PNG", "JPEG"}, chosen_format)) {
      set(env, "screenshot_format", Json(chosen_format == 1 ? "jpg" : "png"));
    }
  }
  end_row();
  switch_row(env, "screenshot_clipboard", "Copy screenshot to clipboard",
             "Also copies each screenshot you take, so Ctrl+V pastes it into a chat or a folder. It replaces what you "
             "copied before. The file is saved either way.");
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##usage", "Usage");
  // Its own row: as the pane's aside the button lay over the first figure.
  begin_row("Disk usage", "Counted when this page opens.");
  if (button("Refresh##usage", Variant::ghost, "refresh", panel.storage_loading, 0, 26)) {
    panel.storage = Json();
    load(env, "storage.usage", panel.storage, panel.storage_loading);
  }
  end_row();
  if (panel.storage.is_null() || panel.storage_loading) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + px(12), pos.y + px(16)), px(7), pal().accent);
    ImGui::Dummy(ImVec2(0, px(32)));
  } else {
    const Json& usage = panel.storage;
    const std::pair<const char*, const char*> rows[4] = {{"Clips", "clips"}, {"Recordings", "recordings"}, {"Screenshots", "screenshots"}, {"Timeline", "sessions"}};
    double used = 0;
    for (const auto& row : rows) {
      const double bytes = usage[std::string(row.second) + "_bytes"].as_double();
      used += bytes;
      begin_row(row.first);
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (px(26) - fonts().body->LegacySize) / 2);  // centred on the label beside it
      text(fonts().body, pal().muted, std::to_string(usage[std::string(row.second) + "_count"].as_int()) +
                                       (std::string(row.second) == "sessions" ? " sessions \xC2\xB7 " : " files \xC2\xB7 ") +
                                       format_bytes(bytes));
      end_row();
    }
    begin_row("Free space", "On the drive holding your clips.");
    const double free_bytes = usage["free_bytes"].as_double();
    const float line_top = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(line_top + (px(26) - px(6)) / 2);
    level_bar(160, static_cast<float>(used / std::max(1.0, used + free_bytes)), 6);
    ImGui::SameLine(0, px(10));
    ImGui::SetCursorPosY(line_top + (px(26) - fonts().body->LegacySize) / 2);
    text(fonts().body, pal().muted, format_bytes(free_bytes) + " free");
    end_row();
  }
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##cleanup", "Clean-up");
  begin_row("Old recordings", "The oldest recordings are deleted beyond this. 0 keeps everything.");
  {
    int budget = static_cast<int>(config["recordings_budget_gb"].as_int());
    if (int_select("##budget", budget, {0, 20, 50, 100, 200, 500}, [](int v) { return v ? std::to_string(v) + " GB" : std::string("Unlimited"); })) {
      set(env, "recordings_budget_gb", Json(budget));
    }
  }
  end_row();
  note("Clips and screenshots are never deleted automatically. Timeline footage expires on its own window (Capture > Timeline).");
  end_section();

  // ---- Timeline footage on the disk. Its settings (how long, where it records, idle, old footage) are on the Capture page
  // with the rest of what is recorded; this is the store itself: what it holds, and Erase.
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##timeline", "Timeline footage");
  begin_row("Delete old footage", "Footage left after Timeline is turned off deletes itself after this. Never keeps it until you erase it. While Timeline is on, its length under Capture decides.", 0, 28);
  {
    timeline_storage_refresh_button(env);
    ImGui::SameLine(0, px(8));
    int keep = static_cast<int>(config["timeline_keep_hours"].as_int(24));
    if (int_select("##keepfootage", keep, {0, 1, 6, 24, 168},
                   [](int v) {
                     if (v == 0) return std::string("Never");
                     if (v == 24) return std::string("1 day");
                     if (v == 168) return std::string("7 days");
                     return std::to_string(v) + " h";
                   }, 160)) {
      set(env, "timeline_keep_hours", Json(keep));
    }
  }
  end_row();
  timeline_storage(env);
  note("How long it keeps footage, and where it records, are set under Capture > Timeline.");
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  if (advanced("##storageadvanced", "Advanced", panel.advanced.storage)) {
    begin_section("##storageadv", "");
    begin_row("Keep free on the drive", "Buffering and recording wait until this much space is free, so a full disk cannot break a capture.");
    {
      int minimum = static_cast<int>(config["min_free_gb"].as_int(2));
      if (int_select("##minfree", minimum, {1, 2, 5, 10, 20}, [](int v) { return std::to_string(v) + " GB"; })) {
        set(env, "min_free_gb", Json(minimum));
      }
    }
    end_row();
    begin_row("Clip file names", "How a new clip, recording or screenshot is named. Tokens: %CCYY %YY %MM %DD %hh %mm %ss %#m %#s.");
    if (text_field("##filename", panel.filename_format, 260, "%CCYY-%MM-%DD %hh-%mm-%ss", 120)) {
      if (panel.filename_format.empty()) {
        panel.filename_format = config["filename_format"].as_string("%CCYY-%MM-%DD %hh-%mm-%ss");
      } else {
        set(env, "filename_format", Json(panel.filename_format));
      }
    }
    end_row();
    end_section();
  }
}

// ---------------------------------------------------------------- hotkeys

namespace {
// The buttons after `Pad:`, each in a cap of its own.
std::vector<std::string> pad_button_names(const std::string& chord) {
  std::vector<std::string> buttons;
  const std::string rest = chord.size() > 4 ? chord.substr(4) : chord;
  size_t start = 0;
  while (start <= rest.size()) {
    size_t plus = rest.find('+', start);
    if (plus == std::string::npos) plus = rest.size();
    if (plus > start) buttons.push_back(rest.substr(start, plus - start));
    if (plus == rest.size()) break;
    start = plus + 1;
  }
  return buttons;
}

// A row's controller binding: one bordered chip holding the pad icon and its buttons, a clear step away
// from the keyboard caps beside it. The chip is exactly as wide as its buttons, so a two-button binding
// does not carry the dead space of a four-button one, and it is centred in the column the rows share so
// chips of unlike width sit on one axis.
bool pad_chord_control(const char* id, const std::string& chord, const std::string& tip, bool problem, float column) {
  const float h = px(24), edge_pad = px(6), gap = px(4), icon_size = px(14);
  const bool bound = !chord.empty();
  ImFont* font = fonts().small;
  const float join = text_width(font, "+");
  const auto cap_width = [&](const std::string& text) {
    return std::max(px(18), text_width(font, text) + px(8));
  };
  const std::vector<std::string> buttons = bound ? pad_button_names(chord) : std::vector<std::string>();
  const char* plus = "+";
  float caps_total = 0;
  for (size_t i = 0; i < buttons.size(); ++i) {
    caps_total += cap_width(buttons[i]);
    if (i + 1 < buttons.size()) caps_total += gap * 2 + join;
  }
  const float w = edge_pad * 2 + icon_size + gap + (bound ? caps_total : text_width(font, plus));

  // The slot is the whole column, so every row's control group is the same width; the chip is drawn
  // centred inside it.
  const ImVec2 slot = ImGui::GetCursorScreenPos();
  const bool pressed = ImGui::InvisibleButton(id, ImVec2(std::max(column, w), h), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered();
  const bool focused = ImGui::IsItemFocused();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 pos(slot.x + (std::max(column, w) - w) * 0.5f, slot.y);
  const ImVec2 max(pos.x + w, pos.y + h);

  const ImU32 edge = problem ? pal().warn
                     : bound ? (hovered || focused ? pal().accent : with_alpha(pal().accent, 0.45f))
                             : (hovered || focused ? pal().accent : pal().line_strong);
  const ImU32 legend = problem ? pal().warn : bound ? pal().ink : hovered ? pal().ink : pal().faint;
  if (bound) draw->AddRectFilled(pos, max, with_alpha(pal().accent, hovered || focused ? 0.14f : 0.08f));
  else if (hovered || focused) draw->AddRectFilled(pos, max, with_alpha(pal().accent, 0.06f));
  if (bound || hovered || focused || problem) {
    draw->AddRect(pos, max, edge);
  } else {
    // Dashed: an empty binding reads as a slot, not a key.
    const float dash = px(4);
    for (float x = pos.x; x < max.x; x += dash * 2) {
      draw->AddLine(ImVec2(x, pos.y), ImVec2(std::min(x + dash, max.x), pos.y), edge);
      draw->AddLine(ImVec2(x, max.y), ImVec2(std::min(x + dash, max.x), max.y), edge);
    }
    for (float y = pos.y; y < max.y; y += dash * 2) {
      draw->AddLine(ImVec2(pos.x, y), ImVec2(pos.x, std::min(y + dash, max.y)), edge);
      draw->AddLine(ImVec2(max.x, y), ImVec2(max.x, std::min(y + dash, max.y)), edge);
    }
  }
  if (focused) draw->AddRect(ImVec2(pos.x + 1, pos.y + 1), ImVec2(max.x - 1, max.y - 1), pal().accent, 0, 0, px(2));

  const ImU32 glyph = problem ? pal().warn : bound ? pal().accent : legend;
  const float content = icon_size + gap + (bound ? caps_total : text_width(font, plus));
  float x = pos.x + std::max(edge_pad, (w - content) / 2);
  draw_icon(draw, "game", ImVec2(x, pos.y + (h - icon_size) / 2), icon_size, glyph);
  x += icon_size + gap;
  if (bound) {
    for (size_t i = 0; i < buttons.size(); ++i) {
      const float cap_w = cap_width(buttons[i]);
      const ImVec2 cap_min(x, pos.y + (h - px(16)) / 2), cap_max(x + cap_w, pos.y + (h + px(16)) / 2);
      draw->AddRect(cap_min, cap_max, pal().line_strong);
      const float tw = text_width(font, buttons[i]);
      draw->AddText(font, font->LegacySize, ImVec2(cap_min.x + (cap_w - tw) / 2, cap_min.y + (px(16) - font->LegacySize) / 2),
                    legend, buttons[i].c_str());
      x += cap_w;
      if (i + 1 < buttons.size()) {
        draw->AddText(font, font->LegacySize, ImVec2(x + gap, pos.y + (h - font->LegacySize) / 2),
                      with_alpha(legend, 0.6f), "+");
        x += gap * 2 + join;
      }
    }
  } else {
    draw->AddText(font, font->LegacySize, ImVec2(x, pos.y + (h - font->LegacySize) / 2), legend, plus);
  }
  tooltip(tip);
  return pressed;
}

// What pad_chord_control will take, so the row can give the chip its own width and still line the
// column up: the icon, the buttons and the seams between them.
float pad_chord_width(const std::string& chord) {
  const float edge_pad = px(6), gap = px(4), icon_size = px(14);
  ImFont* font = fonts().small;
  const float join = text_width(font, "+");
  if (chord.empty()) return edge_pad * 2 + icon_size + gap + text_width(font, "+");
  float total = edge_pad * 2 + icon_size + gap;
  const std::vector<std::string> buttons = pad_button_names(chord);
  for (size_t i = 0; i < buttons.size(); ++i) {
    total += std::max(px(18), text_width(font, buttons[i]) + px(8));
    if (i + 1 < buttons.size()) total += gap * 2 + join;
  }
  return total;
}

}  // namespace

void hotkeys_section(ViewEnv& env) {
  UiStore& store = env.store;
  begin_section("##hotkeys", "Hotkeys");
  // One column each, measured from every row: the widest keyboard chord and the widest pad chip. The caps
  // are right-aligned in theirs and the chip is drawn at its own width from the second column's left edge.
  float key_column = 0, widest_chip = 0;
  for (const HotkeyDefault& row : kHotkeyDefaults) {
    key_column = std::max(key_column, chord_width(store.chord(row.action), 24));
    widest_chip = std::max(widest_chip, pad_chord_width(store.chord(row.action, true)));
  }
  const QuickClipRow quick_row = quick_clip_row(static_cast<int>(store.config["quick_clip_seconds"].as_int(20)),
                                                static_cast<int>(store.config["buffer_seconds"].as_int(60)));
  const std::string quick_hint =
      quick_row.selected >= 0
          ? "Keeps only the last " + format_span(quick_row.values[static_cast<size_t>(quick_row.selected)])
          : "Does nothing: the buffer must be longer than " +
                std::to_string(kQuickClipChoices[0]) + " seconds";
  for (const HotkeyDefault& row : kHotkeyDefaults) {
    const char* action = row.action;
    const std::string problem = store.hotkeys["problems"][action].as_string();
    const std::string pad_problem = store.hotkeys["pad_problems"][action].as_string();
    const std::string pad_chord = store.chord(action, true);
    ImGui::PushID(action);
    // What each key does, so the page explains the difference between Save clip and Quick clip.
    const std::string what = std::string(action) == "save_replay" ? "Keeps the whole buffer, the last " + format_span(store.config["buffer_seconds"].as_double(60))
                           : std::string(action) == "quick_clip" ? quick_hint
                           : std::string(action) == "screenshot" ? "A still of what is being captured"
                           : std::string(action) == "toggle_record" ? "A full recording, beside the buffer"
                           : std::string(action) == "toggle_ui" ? "Opens or hides this window"
                           : std::string(action) == "view_clip" ? "Opens the Timeline viewer over your game"
                           : std::string(action) == "add_marker" ? "Marks this moment on the Timeline"
                                                                 : "Bound to this action";
    const std::string hint = !problem.empty() ? "Not active: " + problem
                            : !pad_problem.empty() ? "Not active: " + pad_problem
                                                   : what;
    begin_row(hotkey_label(action), hint, (problem.empty() && pad_problem.empty()) ? 0 : pal().warn);
    // Two columns pinned to the pane's right seam, so every row lines up whether a pad chord is set or not:
    // the caps end a fixed gap before the pad column, and the widest chip ends at the seam. The chip is only
    // as wide as its buttons and sits centred on the column's axis, so a short binding reads as a chip of its
    // own size rather than one pushed to the left edge of a cell.
    const float column_gap = px(16);
    const float chord_w = chord_width(store.chord(action), 24);
    const float row_y = ImGui::GetCursorScreenPos().y;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         std::max(0.0f, ImGui::GetContentRegionAvail().x - (key_column + column_gap + widest_chip)));
    const float group_x = ImGui::GetCursorScreenPos().x;
    ImGui::SetCursorScreenPos(ImVec2(group_x + std::max(0.0f, key_column - chord_w), row_y));
    if (chord_button("##chord", store.chord(action), "Change the keyboard hotkey: " + hotkey_label(action), true, 24)) {
      env.panel.recording = action;
      env.panel.recorder_controller = false;
    }
    // SameLine starts from the previous item's left edge, so the pad slot is placed by hand: one column,
    // the same on every row, so the chips centre on one axis.
    ImGui::SameLine(0.0f, column_gap);
    ImGui::SetCursorScreenPos(ImVec2(group_x + key_column + column_gap, row_y));
    if (pad_chord_control("##pad", pad_chord, "Change the controller hotkey: " + hotkey_label(action),
                          !pad_problem.empty(), widest_chip)) {
      env.panel.recording = action;
      env.panel.recorder_controller = true;
    }
    end_row();
    ImGui::PopID();
  }
  end_section();
  const int controllers = static_cast<int>(store.hotkeys["controllers"].as_int(0));
  note(per_system("Hotkeys work everywhere, in games too. Click one to change it. ",
                  "Hotkeys work everywhere, in games too. Click one to change it. On Wayland, your desktop may ask you to approve shortcuts; bind any it leaves unbound in your desktop's settings. ") +
       (controllers > 0 ? std::to_string(controllers) + (controllers == 1 ? " controller connected." : " controllers connected.")
                        : std::string("Connect a controller to set its buttons.")));
  ImGui::Dummy(ImVec2(0, px(4)));
  // A mouse action only: keeping it out of keyboard navigation stops the focus ring from sitting on it after a click.
  ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
  const bool view_binds = button("View all keybinds##hotkeys", Variant::normal, "keyboard", false, 0, 32, false);
  ImGui::PopItemFlag();
  if (view_binds) env.panel.keybinds_open = true;
  ImGui::SameLine();
  if (button("Reset to defaults##hotkeys", Variant::ghost, "undo")) {
    // One table, shared with the recorder's Default button, so a reset and a per-row default cannot drift.
    for (const HotkeyDefault& row : kHotkeyDefaults) {
      for (const bool controller : {false, true}) {
        Json args = Json::object();
        args.set("action", Json(row.action));
        args.set("chord", Json(default_hotkey(row.action, controller)));
        if (controller) args.set("input", Json("controller"));
        store.attempt("hotkeys.set", args, "A hotkey was not reset");
      }
    }
    store.refresh_hotkeys(350);
    store.toast(UiToast::success, "Hotkeys reset", "Keyboard chords and pad buttons are back to their defaults");
  }
}

// ---------------------------------------------------------------- sharing

void sharing_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  UiStore& store = env.store;
  if (store.webhook.is_null() && !panel.webhook_busy) {
    panel.webhook_busy = true;
    store.bridge_call("share.webhook.get", Json::object(), [&store, &panel](bool ok, const Json& data, const std::string&) {
      panel.webhook_busy = false;
      store.webhook = ok ? data : Json::object();
    });
  }
  begin_section("##sharefit", "Fit for Discord");
  begin_row("Upload limit", "20 MB fits Discord's free limit. A boosted server takes 50 or 100 MB, Nitro 500.");
  {
    const std::vector<int> limits = share_limit_choices();
    const int current = static_cast<int>(store.config["share_limit_mib"].as_int(20));
    std::vector<std::string> labels;
    for (int limit : limits) labels.push_back(std::to_string(limit) + " MB");
    int selected = -1;
    for (size_t i = 0; i < limits.size(); ++i) {
      if (limits[i] == current) selected = static_cast<int>(i);
    }
    if (selected < 0) {  // a limit set by hand in config.json
      labels.push_back(std::to_string(current) + " MB");
      selected = static_cast<int>(limits.size());
    }
    if (segmented("##sharelimit", labels, selected) && selected < static_cast<int>(limits.size())) {
      set(env, "share_limit_mib", Json(limits[selected]));
    }
  }
  end_row();
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##webhook", "Discord servers");
  for (const Json& hook : store.webhook["webhooks"].items()) {
    const std::string id = hook["id"].as_string();
    ImGui::PushID(id.c_str());
    begin_row(hook["name"].as_string(), hook["hint"].as_string() + ". Posts go to the channel configured in Discord.", pal().muted);
    if (button("Remove##webhook", Variant::ghost, "trash", panel.webhook_busy)) {
      panel.webhook_busy = true;
      panel.webhook_problem.clear();
      Json args = Json::object();
      args.set("webhook_id", Json(id));
      store.bridge_call("share.webhook.clear", args, [&store, &panel](bool ok, const Json& data, const std::string& error) {
        panel.webhook_busy = false;
        if (ok) store.webhook = data;
        else panel.webhook_problem = error;
      });
    }
    end_row();
    ImGui::PopID();
  }
  constexpr float webhook_width = 230.0f, webhook_add_width = 44.0f;
  begin_row("Server name", "Enter a name to recognize this destination. It is only stored on this PC.");
  text_field("##webhookname", panel.webhook_name, webhook_width, "Server name", 120);
  const float webhook_field_height = unpx(ImGui::GetItemRectSize().y);
  if (panel.webhook_name.find_first_not_of(" \t\r\n") != std::string::npos &&
      panel.webhook_problem == "Enter a server name first.") {
    panel.webhook_problem.clear();
  }
  ImGui::SameLine();
  ImGui::Dummy(ImVec2(px(webhook_add_width), px(webhook_field_height)));
  end_row();
  begin_row("Webhook URL", "In Discord: Server Settings, Integrations, Webhooks. Choose the channel, then copy its webhook URL.");
  text_field("##webhookurl", panel.webhook_text, webhook_width, "Paste the webhook URL", 400, ImGuiInputTextFlags_Password);
  ImGui::SameLine();
  if (button("Add##webhook", Variant::primary, nullptr, panel.webhook_busy || panel.webhook_text.empty(),
             webhook_add_width, webhook_field_height)) {
    std::string url = panel.webhook_text, name = panel.webhook_name;
    url.erase(0, url.find_first_not_of(" \t\r\n"));
    url.erase(url.find_last_not_of(" \t\r\n") + 1);
    name.erase(0, name.find_first_not_of(" \t\r\n"));
    name.erase(name.find_last_not_of(" \t\r\n") + 1);
    if (name.empty()) {
      panel.webhook_problem = "Enter a server name first.";
    } else {
      panel.webhook_busy = true;
      panel.webhook_problem.clear();
      Json args = Json::object();
      args.set("url", Json(url));
      args.set("name", Json(name));
      args.set("add", Json(true));
      store.bridge_call("share.webhook.set", args, [&store, &panel](bool ok, const Json& data, const std::string& error) {
        panel.webhook_busy = false;
        if (ok) {
          store.webhook = data;
          panel.webhook_text.clear();
          panel.webhook_name.clear();
          store.toast(UiToast::success, "Server saved", "Choose it when posting a clip to Discord");
        } else {
          panel.webhook_problem = error;
        }
      });
    }
  }
  end_row();
  if (!store.webhook["error"].as_string().empty()) text(fonts().small, pal().danger, store.webhook["error"].as_string());
  if (!panel.webhook_problem.empty()) text(fonts().small, pal().danger, panel.webhook_problem);
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##links", "BuffrX links");
  if (store.links.is_null()) {  // read once; link.changed keeps it current
    store.links = Json::object();
    store.refresh_links();
  }
  {
    const std::string name = store.config["share_sender_name"].as_string();
    begin_row("Your name on links",
              name.empty() ? "Left empty, a link says only that a friend sent it. Set it and the page shows \"Shared by\" and the name."
                           : "A link says \"Shared by " + name + "\". Anyone who has the link sees it.",
              panel.link_sender_problem.empty() ? pal().muted : pal().danger);
    if (panel.link_sender_text.empty() && !name.empty() && !ImGui::IsAnyItemActive()) panel.link_sender_text = name;
    text_field("##linksender", panel.link_sender_text, 230, "e.g. your name", 32);
    ImGui::SameLine();
    if (button("Save##linksender", Variant::normal, nullptr, panel.link_sender_text == name, 0, webhook_field_height)) {
      std::string typed = panel.link_sender_text;
      typed.erase(0, typed.find_first_not_of(" \t"));
      typed.erase(typed.find_last_not_of(" \t") + 1);
      if (typed.size() > 32) {
        panel.link_sender_problem = "Keep it to 32 characters";
      } else {
        panel.link_sender_problem.clear();
        set(env, "share_sender_name", Json(typed));
      }
    }
    end_row();
    if (!panel.link_sender_problem.empty()) text(fonts().small, pal().danger, panel.link_sender_problem);
  }
  begin_row("Link upload speed", "Unlimited sends a clip as fast as your connection allows. A cap keeps a share from using all of your upload.");
  {
    const int caps[5] = {0, 25000, 50000, 100000, 200000};
    const int current = static_cast<int>(store.config["share_upload_kbps"].as_int(0));
    std::vector<std::string> labels = {"Unlimited", "25 Mbit/s", "50 Mbit/s", "100 Mbit/s", "200 Mbit/s"};
    int selected = -1;
    for (int i = 0; i < 5; ++i) {
      if (caps[i] == current) selected = i;
    }
    if (selected < 0) {  // a cap set by hand in config.json
      labels.push_back(std::to_string(current / 1000) + " Mbit/s");
      selected = 5;
    }
    if (segmented("##uploadcap", labels, selected) && selected < 5) set(env, "share_upload_kbps", Json(caps[selected]));
  }
  end_row();
  {
    const auto& links = store.links["links"].items();
    if (links.empty()) {
      begin_row("Live links", "None. Make one from a clip's Share sheet.");
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (px(26) - fonts().body->LegacySize) / 2);
      text(fonts().body, pal().muted, "None");
      end_row();
    }
    for (const Json& link : links) {
      ImGui::PushID(link["id"].as_string().c_str());
      const int64_t left = link["expires"].as_int() - static_cast<int64_t>(std::time(nullptr));
      begin_row(link["name"].as_string(), std::to_string(link["viewers"].as_int()) + " downloads \xC2\xB7 " + link_expiry(left), pal().muted);
      if (button("Stop##live", Variant::ghost, "close", false)) {
        Json args = Json::object();
        args.set("id", link["id"]);
        store.attempt("link.stop", args, "The link did not stop");
      }
      end_row();
      ImGui::PopID();
    }
  }
  end_section();
  note("Nothing leaves this PC unless you share. The network is used only when you press it.");
}

// ---------------------------------------------------------------- system

// Every theme as a tile drawn in its own colours: its ground, a pane with a seam, its text and its
// accent. The chosen one has the 2 px border of the theme that is on now.
void theme_grid(ViewEnv& env) {
  const std::string chosen = theme_colors(env.store.theme()).id;
  const float avail = ImGui::GetContentRegionAvail().x;
  const float gap = px(8);
  const int columns = avail > px(600) ? 4 : avail > px(420) ? 3 : 2;
  const float w = std::floor((avail - gap * (columns - 1)) / columns), h = px(84);
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  auto color = [](uint32_t c) { return IM_COL32((c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff, 0xff); };
  const std::vector<ThemeColors>& all = themes();
  for (size_t i = 0; i < all.size(); ++i) {
    const ThemeColors& t = all[i];
    const ImVec2 min(origin.x + (i % columns) * (w + gap), origin.y + (i / columns) * (h + gap));
    const ImVec2 max(min.x + w, min.y + h);
    ImGui::SetCursorScreenPos(min);
    ImGui::PushID(t.id);
    const bool pressed = ImGui::InvisibleButton("theme", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();
    const bool on = chosen == t.id;
    draw->AddRectFilled(min, max, color(t.ground));
    // A small pane inside the tile, with the theme's accent as its focus border and a filled row.
    const ImVec2 pane_min(min.x + px(8), min.y + px(8)), pane_max(max.x - px(8), max.y - px(8));
    draw->AddRectFilled(pane_min, pane_max, color(t.tile));
    draw->AddRect(pane_min, pane_max, color(t.line));
    draw->AddRectFilled(ImVec2(pane_min.x + px(6), pane_max.y - px(12)), ImVec2(pane_min.x + px(34), pane_max.y - px(6)), color(t.acc));
    draw->AddRectFilled(ImVec2(pane_min.x + px(38), pane_max.y - px(12)), ImVec2(pane_min.x + px(52), pane_max.y - px(6)), color(t.raised));
    // The name, and the hint that tells the themes apart ("ember orange", "arcade yellow"), each in the
    // theme's own text colours.
    draw->AddText(fonts().strong, fonts().strong->LegacySize, ImVec2(pane_min.x + px(6), pane_min.y + px(4)), color(t.fg), t.name);
    // A hint too long for the tile breaks after its comma instead of running under the edge.
    std::string first = t.hint, second;
    if (text_width(fonts().label, first) > pane_max.x - pane_min.x - px(14)) {
      const size_t comma = first.find(", ");
      if (comma != std::string::npos) {
        second = first.substr(comma + 2);
        first.resize(comma + 1);
      }
    }
    draw->PushClipRect(pane_min, ImVec2(pane_max.x - px(4), pane_max.y), true);
    const float hint_y = pane_min.y + px(6) + fonts().strong->LegacySize;
    draw->AddText(fonts().label, fonts().label->LegacySize, ImVec2(pane_min.x + px(6), hint_y), color(t.muted), first.c_str());
    if (!second.empty()) {
      draw->AddText(fonts().label, fonts().label->LegacySize, ImVec2(pane_min.x + px(6), hint_y + fonts().label->LegacySize + px(1)),
                    color(t.muted), second.c_str());
    }
    draw->PopClipRect();
    const float border = on ? px(2) : 1.0f;
    draw->AddRect(ImVec2(min.x + border / 2, min.y + border / 2), ImVec2(max.x - border / 2, max.y - border / 2),
                  on ? pal().accent : hovered ? pal().muted : pal().line, 0, 0, border);
    // No tooltip: the tile already says its name and hint, and a tooltip follows the pointer across the next tile.
    if (pressed && !on) set(env, "theme", Json(t.id));
  }
  const int rows = static_cast<int>((all.size() + columns - 1) / columns);
  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (h + gap)));
  ImGui::Dummy(ImVec2(avail, 0));
  note("Clutch is the main theme. The editor and the notification card follow the one chosen here.");
}

// About is one sheet in two columns (picked by the owner from mocks, 2026-12-23): the left one says what this is and holds
// the ways out, the right one why it was built, with the update line at its foot. All sizes are design units: the panel
// never gets narrower than its design, it scales.
constexpr float kAboutAside = 176, kAboutPad = 20, kAboutLink = 40, kAboutBar = 56;

using StoryRuns = std::vector<std::pair<const char*, ImU32>>;

// A story paragraph in the reading face, wrapped by word, so one sentence can change colour inside it. Returns its
// height; with `draw` off it only measures.
float story_paragraph(const StoryRuns& runs, ImVec2 at, float width, bool draw) {
  ImFont* font = fonts().reading;
  const float size = font->LegacySize, line = std::round(size * 1.55f);
  const float space = font->CalcTextSizeA(size, FLT_MAX, 0, " ").x;
  float x = 0, y = 0;
  for (const auto& [words, color] : runs) {
    for (const char* word = words; *word;) {
      const char* end = std::strchr(word, ' ');
      if (!end) end = word + std::strlen(word);
      const float w = font->CalcTextSizeA(size, FLT_MAX, 0, word, end).x;
      if (x > 0 && x + w > width) x = 0, y += line;
      if (draw) ImGui::GetWindowDrawList()->AddText(font, size, ImVec2(at.x + x, at.y + y), color, word, end);
      x += w + space;
      word = *end ? end + 1 : end;
    }
  }
  return y + line;
}

// Why BuffrX was built, closed to its first paragraph or whole. The words are the owner's: change them only when asked.
float about_story(bool open, ImVec2 at, float width, bool draw) {
  const ImU32 ink = ImGui::GetColorU32(pal().ink), muted = ImGui::GetColorU32(pal().muted), accent = ImGui::GetColorU32(pal().accent);
  std::vector<StoryRuns> story = {
      {{"BuffrX began as a side project of mine. I wanted to record my games, but my choices were my GPU vendor's software, "
        "which only works with their cards, or a clipping app so bloated it got in the way of the game.", ink}}};
  if (open) {
    story.push_back({{"Neither felt right, and that is when the thought hit me:", ink},
                     {"why not one app that clips, records, edits and shares, whatever card you have?", accent},
                     {"Something light enough to leave running, and simple enough that you forget it is there until you need it.", ink}});
    story.push_back({{"So I started building it. At first it was only for me, and I kept adding the things I found myself missing. "
                      "The more I used it, the less sense it made to keep it to myself, which is why it is now free for everyone.", ink}});
    story.push_back({{"It comes with no accounts, no ads and no tracking, because I would not want any of those on my own PC "
                      "either. And since I use it myself, I keep working to make it better.", ink}});
    story.push_back({{"Thanks for being here.", muted}});
  }
  float y = 0;
  for (size_t i = 0; i < story.size(); ++i) {
    if (i) y += px(12);
    y += story_paragraph(story[i], ImVec2(at.x, at.y + y), width, draw);
  }
  return y;
}

void about_open(ViewEnv& env, const char* url) {
  Json args = Json::object();
  args.set("url", Json(url));
  env.store.attempt("app.open_url", args, "The link did not open");
}

// One way out, as a row of the left column.
void about_link(ViewEnv& env, const char* id, const char* icon, const char* name, const char* url, ImVec2 at, float width) {
  ImGui::SetCursorScreenPos(at);
  const float h = px(kAboutLink), glyph = px(15);
  if (ImGui::InvisibleButton(id, ImVec2(width, h), ImGuiButtonFlags_EnableNav)) about_open(env, url);
  const bool lit = ImGui::IsItemHovered() || ImGui::IsItemFocused();
  const ImU32 color = ImGui::GetColorU32(mix(pal().ink, pal().accent, anim_item(lit ? 1.0f : 0.0f, kRateHover)));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddLine(at, ImVec2(at.x + width, at.y), ImGui::GetColorU32(pal().line));
  draw_icon(draw, icon, ImVec2(at.x + px(16), at.y + (h - glyph) / 2), glyph, color);
  draw->AddText(fonts().strong, fonts().strong->LegacySize, ImVec2(at.x + px(40), at.y + (h - fonts().strong->LegacySize) / 2), color, name);
  draw_icon(draw, "external", ImVec2(at.x + width - px(28), at.y + (h - px(12)) / 2), px(12), lit ? color : ImGui::GetColorU32(pal().muted));
}

// The About page's play (ui_about_math.h has the timing). Everything is drawn over the finished sheet.
constexpr float kAboutMark = 112, kAboutMarkX = 66, kAboutMarkY = 60;

// White on a dark theme; on a light one the ink, or the comet would not be seen.
ImU32 about_hot() {
  const ImVec4 ground = ImGui::ColorConvertU32ToFloat4(pal().canvas);
  return ground.x + ground.y + ground.z > 1.5f ? pal().ink : IM_COL32(255, 255, 255, 255);
}

// A stroke with its glow: three wide faint ones under the line.
void glow_stroke(ImDrawList* draw, const std::vector<ImVec2>& points, ImU32 color, float width, float alpha) {
  if (points.size() < 2 || alpha <= 0) return;
  for (int i = 3; i >= 0; --i) {
    draw->AddPolyline(points.data(), static_cast<int>(points.size()), with_alpha(color, i ? alpha * 0.11f : alpha), 0,
                      width + px(3) * static_cast<float>(i));
    const float radius = (width + px(3) * static_cast<float>(i)) / 2;  // round ends, glow and all: a comet, not a bar
    draw->AddCircleFilled(points.front(), radius, with_alpha(color, i ? alpha * 0.11f : alpha));
    draw->AddCircleFilled(points.back(), radius, with_alpha(color, i ? alpha * 0.11f : alpha));
  }
}

void about_mark(ImDrawList* draw, ImVec2 center, const AboutFrame& f, float press) {
  const float size = px(kAboutMark), k = size / 360.0f;
  const ImU32 accent = pal().accent, hot = about_hot();
  std::vector<ImVec2> glow;  // the outline for the wide strokes; a mark at rest needs none
  if (f.heat > 0 || f.trace_line > 0) {
    glow.reserve(mark_outline().size());
    for (const MarkPoint& p : mark_outline()) glow.push_back(ImVec2(center.x + (p.x - 161.85f) * k, center.y + (p.y - 214.7f) * k));
    glow = loop_thinned(glow, px(3));
  }

  if (f.impact >= 0) {  // the burst behind the mark
    const float u = f.impact, strength = u < 0.2f ? u / 0.2f : 1 - (u - 0.2f) / 0.8f;
    for (int i = 1; i <= 4; ++i) {
      draw->AddCircleFilled(center, size * (0.4f + 1.1f * u) * static_cast<float>(i) / 4, with_alpha(accent, strength * 0.09f), 48);
    }
  }

  const int first = draw->VtxBuffer.Size;
  if (f.heat > 0) {  // it glows hotter the more it is pressed
    for (int i = 1; i <= 4; ++i) {
      draw->AddPolyline(glow.data(), static_cast<int>(glow.size()), with_alpha(accent, f.heat * 0.16f), ImDrawFlags_Closed,
                        px(6) * static_cast<float>(i) * f.heat);
    }
  }
  if (f.solid > 0) draw_mark(draw, center, size, with_alpha(mix(accent, hot, f.flash * 0.6f), f.solid));
  if (f.shades) {
    auto at = [&](float x, float y) { return ImVec2(center.x + (x - 161.85f) * k, center.y + (y - 214.7f) * k); };
    const ImVec2 rim[] = {at(8, 160),    at(320, 160), at(320, 178), at(306, 178), at(306, 222), at(198, 222),
                          at(198, 178),  at(168, 178), at(168, 222), at(60, 222),  at(60, 178),  at(8, 178)};
    const ImU32 lens = IM_COL32(11, 12, 13, 255), edge = IM_COL32(245, 243, 239, 255);
    draw->AddRectFilled(at(8, 160), at(320, 178), lens);
    draw->AddRectFilled(at(60, 178), at(168, 222), lens);
    draw->AddRectFilled(at(198, 178), at(306, 222), lens);
    draw->AddPolyline(rim, IM_ARRAYSIZE(rim), edge, ImDrawFlags_Closed, 6 * k);
    for (const ImVec4& glare : {ImVec4(76, 172, 102, 184), ImVec4(102, 184, 122, 196), ImVec4(184, 172, 210, 184),
                                ImVec4(210, 184, 230, 196)}) {
      draw->AddRectFilled(at(glare.x, glare.y), at(glare.z, glare.w), edge);
    }
  }
  scale_since(draw, first, center, f.scale * press);
  shift_since(draw, first, px(f.shake), 0);

  // The comet and the line it leaves, which widens away after the hit.
  if (f.trace_line > 0) glow_stroke(draw, loop_part(glow, 0, f.trace), accent, (18 + 42 * (1 - f.trace_line)) * k, f.trace_line);
  if (f.trace < 1) glow_stroke(draw, loop_part(glow, f.trace - 0.045f, f.trace), hot, 22 * k, 1);
  rotate_since(draw, first, center, f.angle * IM_PI / 180);
  shift_since(draw, first, 0, px(f.fall));

  if (f.impact >= 0) {  // square sparks, thrown by the hit
    static const ImVec2 sparks[] = {{-78, -44}, {-60, 52}, {-20, -74}, {26, 70}, {58, -62}, {80, -12}, {70, 46}, {-84, 8}};
    const float u = f.impact, gone = 1 - (1 - u) * (1 - u) * (1 - u), turn = gone * 160 * IM_PI / 180;
    for (int i = 0; i < IM_ARRAYSIZE(sparks); ++i) {
      const ImVec2 at(center.x + px(sparks[i].x) * gone, center.y + px(sparks[i].y) * gone);
      const float half = px(i % 2 ? 2.5f : 4), c = std::cos(turn) * half, s = std::sin(turn) * half;
      draw->AddQuadFilled(ImVec2(at.x - c + s, at.y - s - c), ImVec2(at.x + c + s, at.y + s - c), ImVec2(at.x + c - s, at.y + s + c),
                          ImVec2(at.x - c - s, at.y - s + c), with_alpha(i % 2 ? hot : accent, 1 - u));
    }
  }
}

// The sheet's 2 px border: dim while a light runs round it, then lit, with a flare. `min` and `max` are the sheet's own
// corners: the line is set so its outer edge lands on them, and no fill or seam shows past it at any scale.
void about_border(ImDrawList* draw, ImVec2 min, ImVec2 max, const AboutFrame& f) {
  const ImU32 accent = pal().accent;
  const float line = std::round(px(2)), inset = line / 2 - 0.5f;  // AddRect adds the half pixel itself
  min = ImVec2(min.x + inset, min.y + inset), max = ImVec2(max.x - inset, max.y - inset);
  draw->AddRect(min, max, f.border_lit ? accent : pal().line, 0, 0, line);
  if (f.trail <= 0 && f.flare <= 0) return;
  // The glow may reach just outside the page's own clip.
  const ImVec2 clip_min = draw->GetClipRectMin(), clip_max = draw->GetClipRectMax();
  const float room = px(14);
  draw->PushClipRect(ImVec2(clip_min.x - room, clip_min.y - room), ImVec2(clip_max.x + room, clip_max.y + room), false);
  if (f.trail > 0) {
    const std::vector<ImVec2> ring = {min, ImVec2(max.x, min.y), max, ImVec2(min.x, max.y)};
    glow_stroke(draw, loop_part(ring, 0, f.border), accent, px(3), f.trail);
    if (f.border < 1) glow_stroke(draw, loop_part(ring, f.border - 0.07f, f.border), about_hot(), px(4), 1);
  }
  for (int i = 1; i <= 8 && f.flare > 0; ++i) {
    const float away = px(3) * static_cast<float>(i), alpha = f.flare * 0.24f * (1 - static_cast<float>(i) / 9);
    draw->AddRect(ImVec2(min.x + away, min.y + away), ImVec2(max.x - away, max.y - away), with_alpha(accent, alpha), 0, 0, px(3));
    if (i <= 4) {
      draw->AddRect(ImVec2(min.x - away, min.y - away), ImVec2(max.x + away, max.y + away), with_alpha(accent, alpha), 0, 0, px(3));
    }
  }
  draw->PopClipRect();
}

// A press leaves a thin ring at the pointer, and a small number beside it counts toward the break.
void about_cursor(const AboutPlay& play, const AboutFrame& f) {
  ImDrawList* draw = ImGui::GetForegroundDrawList();
  const ImVec2 at(play.x, play.y);
  if (f.ripple >= 0) {
    const float u = f.ripple, out = 1 - (1 - u) * (1 - u) * (1 - u), reach = px(12 + 6 * f.heat + (f.count >= kAboutBreak ? 10.0f : 0.0f));
    draw->AddCircle(at, px(4) + reach * out, with_alpha(pal().ink, 0.7f * (1 - u)), 48, px(1));  // ink shows on the mark and beside it
  }
  if (f.count <= 0 || f.count_alpha <= 0) return;
  const std::string words = std::to_string(f.count) + "/" + std::to_string(kAboutBreak);
  ImFont* font = fonts().tiny;
  const ImVec2 text = font->CalcTextSizeA(font->LegacySize, FLT_MAX, 0, words.c_str());
  const ImVec2 min(at.x + px(10), at.y - px(10) - text.y);
  draw->AddRectFilled(ImVec2(min.x - px(4), min.y - px(1)), ImVec2(min.x + text.x + px(4), min.y + text.y + px(1)),
                      with_alpha(pal().canvas, 0.85f * f.count_alpha));
  draw->AddText(font, font->LegacySize, min, with_alpha(pal().ink, f.count_alpha), words.c_str());
}

// The easter egg's prize, at the right above `sheet_max`, or above the foot of what is on screen.
void about_toast(ImDrawList* draw, ImVec2 sheet_max, float risen) {
  const char* head = "Achievement unlocked";
  const char* name = "Professional logo bully";
  const std::string clicks = std::to_string(kAboutBreak) + " clicks. Clips saved by doing this: 0.";
  const char* line = clicks.c_str();
  ImFont* strong = fonts().strong;
  ImFont* tiny = fonts().tiny;
  const float pad = px(14), gap = px(4);
  const float width = std::max({text_width(tiny, head) + px(18), text_width(strong, name), text_width(tiny, line)}) + 2 * pad;
  const float height = 2 * px(11) + 2 * tiny->LegacySize + strong->LegacySize + 2 * gap;
  const ImVec2 max(sheet_max.x - px(14), std::min(sheet_max.y, draw->GetClipRectMax().y) - px(14));
  const ImVec2 min(max.x - width, max.y - height);
  const int first = draw->VtxBuffer.Size;
  for (int i = 4; i >= 1; --i) {
    const float away = px(3) * static_cast<float>(i);
    draw->AddRect(ImVec2(min.x - away, min.y - away), ImVec2(max.x + away, max.y + away),
                  with_alpha(pal().accent, 0.025f * static_cast<float>(5 - i)), 0, 0, px(3));
  }
  draw->AddRectFilled(min, max, pal().canvas);
  draw->AddRect(min, max, pal().accent, 0, 0, px(2));
  float y = min.y + px(11);
  draw_star(draw, ImVec2(min.x + pad + px(6), y + tiny->LegacySize / 2), px(12), pal().accent, true);
  draw->AddText(tiny, tiny->LegacySize, ImVec2(min.x + pad + px(18), y), pal().accent, head);
  y += tiny->LegacySize + gap;
  draw->AddText(strong, strong->LegacySize, ImVec2(min.x + pad, y), pal().ink, name);
  y += strong->LegacySize + gap;
  draw->AddText(tiny, tiny->LegacySize, ImVec2(min.x + pad, y), pal().muted, line);
  shift_since(draw, first, 0, px(24) * (1 - risen));
  fade_since(draw, first, risen);
}

void about_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  const Json& hello = env.store.hello;
  const std::string version = hello.is_null() ? std::string(BUFFRX_VERSION) : hello["engine"].as_string();

  // The update line: its words, its colour and the whole of it for the hover.
  const Json& update = env.store.status["update"];
  const std::string state = kAutoUpdate ? update["state"].as_string() : std::string();
  const std::string ready_version = update["version"].as_string();
  const std::string to = update_version_text(ready_version);
  const bool newer = !hello.is_null() && update_is_newer(panel.update_latest, version);
  const bool ready = state == "ready" && !ready_version.empty();
  std::string line;  // one row with two buttons beside it: about 24 characters show, the hover has the rest
  const char* brief = nullptr;  // what a failure says when its own words do not fit
  ImU32 dot = pal().muted;
  if (state == "downloading") {
    line = "Getting " + to + " \xC2\xB7 " + std::to_string(update["percent"].as_int(0)) + "%", dot = pal().accent;
  } else if (ready) {
    line = to + " is ready", dot = pal().accent;
  } else if (state == "installing") {
    line = "Installing " + to + "\xE2\x80\xA6", dot = pal().accent;
  } else if (state == "failed") {
    line = update["error"].as_string("The update did not download"), dot = pal().danger, brief = "Download failed";
  } else if (state == "manual" && !update["error"].as_string().empty()) {
    line = update["error"].as_string(), dot = pal().warn, brief = "Update by hand";
  } else if (panel.update_checking) {
    line = "Checking for updates\xE2\x80\xA6";
  } else if (!panel.update_error.empty()) {
    line = panel.update_error, dot = pal().danger, brief = "Could not check";
  } else if (newer) {
    line = "Update " + update_version_text(panel.update_latest) + " available", dot = pal().accent;
  } else if (!panel.update_latest.empty()) {
    line = "Up to date", dot = pal().ok;
  } else {
    line = "Not checked yet";
  }
  std::string full = line;
  if (!panel.update_checking && (state.empty() || state == "idle") && line != "Not checked yet" && panel.update_checked_ms > 0) {
    full += std::string(" \xC2\xB7 checked ") + format_ago(panel.update_checked_ms / 1000, static_cast<int64_t>(std::time(nullptr)));
  }

  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x;
  const float aside = px(kAboutAside), pad = px(kAboutPad), right = origin.x + aside, column = width - aside;
  ImFont* title = fonts().title;
  ImFont* strong = fonts().strong;
  ImFont* tiny = fonts().tiny;

  // Heights first: both columns' feet sit on the footer, whichever of them is taller.
  const float story_top = pad + title->LegacySize + px(10);
  const float story_h = about_story(panel.about_story, ImVec2(), column - 2 * pad, false);
  const float toggle_top = story_top + story_h + px(14);
  const float main_h = toggle_top + px(32) + pad + px(kAboutBar);
  const float name_top = px(114);
  const float love_top = name_top + fonts().display->LegacySize + px(6) + tiny->LegacySize + px(12);
  const float buttons_top = love_top + px(32 + 14);  // two lines are always kept, so what the mark says moves nothing
  const float aside_h = buttons_top + px(32 + 6 + 32 + 18) + 3 * px(kAboutLink);
  const float body = std::round(std::max(main_h, aside_h));
  const float height = body + px(12) + tiny->LegacySize + px(12);

  // Coming to the page plays it: nothing drew it on the last frame.
  int* seen = ImGui::GetStateStorage()->GetIntRef(ImGui::GetID("##about_seen"), -2);
  const double now = anim_detail::wall_seconds();
  if (appear_restart(*seen, ImGui::GetFrameCount())) about_enter(panel.about, now);
  *seen = ImGui::GetFrameCount();
  panel.about_drawn_at = env.now_ms;
  const ImVec2 mark_center(origin.x + px(kAboutMarkX), origin.y + px(kAboutMarkY));

  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImU32 ink = ImGui::GetColorU32(pal().ink), muted = ImGui::GetColorU32(pal().muted), seam = ImGui::GetColorU32(pal().line);
  const ImU32 accent = ImGui::GetColorU32(pal().accent), tile = ImGui::GetColorU32(pal().surface);
  const float bar_y = origin.y + body - px(kAboutBar);
  draw->AddRectFilled(origin, ImVec2(right, origin.y + body), tile);
  draw->AddRectFilled(ImVec2(right, bar_y), ImVec2(origin.x + width, origin.y + body), tile);
  draw->AddLine(ImVec2(right, origin.y), ImVec2(right, origin.y + body), seam);
  draw->AddLine(ImVec2(right, bar_y), ImVec2(origin.x + width, bar_y), seam);
  draw->AddLine(ImVec2(origin.x, origin.y + body), ImVec2(origin.x + width, origin.y + body), seam);

  // The left column. The mark is pressed here and drawn last, over everything, so it can fall across the page.
  ImGui::SetCursorScreenPos(ImVec2(mark_center.x - px(52), mark_center.y - px(42)));
  if (ImGui::InvisibleButton("##about_mark", ImVec2(px(104), px(84)), ImGuiButtonFlags_EnableNav)) {
    about_click(panel.about, now);
    const ImVec2 from = ImGui::IsItemHovered() ? ImGui::GetIO().MousePos : mark_center;  // a key press has no pointer
    panel.about.x = from.x, panel.about.y = from.y;
  }
  if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  const bool lit = ImGui::IsItemHovered() || ImGui::IsItemFocused();  // the keys reach it too
  const float press = 1 + 0.04f * anim_item(lit ? 1.0f : 0.0f, kRateHover) - 0.14f * press_t();
  const AboutFrame play = about_frame(panel.about, now, anim_enabled());
  if (play.moving) anim_touch();
  draw->AddText(fonts().display, fonts().display->LegacySize, ImVec2(origin.x + px(16), origin.y + name_top), ink, "BuffrX");
  const std::string version_line = hello.is_null() ? std::string("Connecting\xE2\x80\xA6") : "Version " + version;
  draw->AddText(tiny, tiny->LegacySize, ImVec2(origin.x + px(16), origin.y + name_top + fonts().display->LegacySize + px(6)), muted,
                version_line.c_str());
  const ImVec2 love(origin.x + px(16), origin.y + love_top);
  if (play.line) {
    float y = love.y;  // a break is in the words; its lines sit like the love line's
    for (const char* from = play.line; from;) {
      const char* end = std::strchr(from, '\n');
      draw->AddText(strong, tiny->LegacySize, ImVec2(love.x, y), accent, from, end);
      from = end ? end + 1 : nullptr;
      y += px(16);
    }
  } else {
    draw->AddText(strong, tiny->LegacySize, love, accent, "Made with love");
    const float words = strong->CalcTextSizeA(tiny->LegacySize, FLT_MAX, 0, "Made with love").x;
    draw_icon(draw, "heart", ImVec2(love.x + words + px(5), love.y), px(12), accent, 1.7f, true);
    draw->AddText(strong, tiny->LegacySize, ImVec2(love.x, love.y + px(16)), accent, "by one developer");
  }
  ImGui::SetCursorScreenPos(ImVec2(origin.x + px(16), origin.y + buttons_top));
  if (button("What's new##about", Variant::normal, "star", hello.is_null(), kAboutAside - 32, 32)) {
    panel.notes_preview_version.clear();
    panel.notes_preview_body.clear();
    panel.notes_open = true;
  }
  ImGui::SetCursorScreenPos(ImVec2(origin.x + px(16), origin.y + buttons_top + px(38)));
  if (button("View releases##about", Variant::normal, "external", false, kAboutAside - 32, 32)) about_open(env, kReleasesUrl);
  const float links = origin.y + body - 3 * px(kAboutLink);
  about_link(env, "##about_github", "github", "GitHub", kGithubUrl, ImVec2(origin.x, links), aside);
  about_link(env, "##about_discord", "discord", "Discord", kDiscordUrl, ImVec2(origin.x, links + px(kAboutLink)), aside);
  about_link(env, "##about_site", "globe", "Website", kSiteUrl, ImVec2(origin.x, links + 2 * px(kAboutLink)), aside);

  // Why it was built.
  const ImVec2 head(right + pad, origin.y + pad);
  draw->AddText(title, title->LegacySize, head, ink, "Why I built it");
  draw->AddText(title, title->LegacySize, ImVec2(head.x + text_width(title, "Why I built it "), head.y), accent, "//");
  about_story(panel.about_story, ImVec2(right + pad, origin.y + story_top), column - 2 * pad, true);
  ImGui::SetCursorScreenPos(ImVec2(right + pad, origin.y + toggle_top));
  if (button(panel.about_story ? "Show less##about_story" : "Read the full story##about_story",
             panel.about_story ? Variant::normal : Variant::primary, panel.about_story ? "chevronUp" : "chevronDown")) {
    panel.about_story = !panel.about_story;
  }

  // The update line, on one row: what it says, then the check and the restart.
  const float check_w = 144, restart_w = 150, gap = px(8), row_y = bar_y + (px(kAboutBar) - px(32)) / 2;
  const float restart_x = origin.x + width - pad - px(restart_w), check_x = restart_x - gap - px(check_w);
  bool offer_page = false;
#ifndef _WIN32
  // A package the updater only notices cannot install itself: its button opens the release page.
  offer_page = state == "manual" && newer;
#endif
  draw->AddRectFilled(ImVec2(right + pad, bar_y + px(kAboutBar) / 2 - px(4)), ImVec2(right + pad + px(8), bar_y + px(kAboutBar) / 2 + px(4)),
                      ImGui::GetColorU32(dot));
  const float words_x = right + pad + px(16);
  const float words_w = check_x - words_x - gap;
  ImGui::SetCursorScreenPos(ImVec2(words_x, row_y + (px(32) - strong->LegacySize) / 2));
  text_ellipsis(strong, pal().muted, brief && text_width(strong, line) > words_w ? std::string(brief) : line, words_w, false);
  tooltip_rect(ImVec2(words_x, row_y), ImVec2(words_x + words_w, row_y + px(32)), full);
  ImGui::SetCursorScreenPos(ImVec2(check_x, row_y));
  if (ready) {
    const bool recording = env.store.status["recording"].as_bool();
    if (button("Restart to update##update_restart_row", Variant::primary, "refresh", recording, check_w, 32)) env.shell.install_update();
  } else if (offer_page) {
    if (button("Release page##update_release_row", Variant::primary, "external", false, check_w, 32)) about_open(env, kReleasesUrl);
  } else if (button(panel.update_checking ? "Checking\xE2\x80\xA6##check" : "Check updates##check", Variant::normal, "refresh",
                    panel.update_checking, check_w, 32)) {
    env.shell.check_update(true);
  }
  ImGui::SetCursorScreenPos(ImVec2(restart_x, row_y));
  if (button(panel.restarting ? "Restarting\xE2\x80\xA6##restart" : "Restart engine##restart", Variant::normal, "refresh",
             panel.restarting, restart_w, 32)) {
    panel.restarting = true;
    env.store.bridge_call("engine.restart", Json::object(), [&panel, &store = env.store](bool ok, const Json&, const std::string& error) {
      panel.restarting = false;
      if (ok) store.toast(UiToast::success, "Engine restarted");
      else store.toast(UiToast::error, "The engine did not restart", error);
    });
  }

  // The small print: who, and under what.
  const float legal_y = origin.y + body + px(12);
  const char* owner = "\xC2\xA9 2026 BuffrX";
  draw->AddText(strong, tiny->LegacySize, ImVec2(origin.x + px(16), legal_y), ink, owner);
  draw->AddText(tiny, tiny->LegacySize,
                ImVec2(origin.x + px(16) + strong->CalcTextSizeA(tiny->LegacySize, FLT_MAX, 0, owner).x, legal_y), ink,
                " \xC2\xB7 Free and open source");
  const char* license = "GNU GPL v2.0 or later";
  const ImVec2 size = tiny->CalcTextSizeA(tiny->LegacySize, FLT_MAX, 0, license);
  const ImVec2 at(origin.x + width - px(32) - size.x, legal_y);
  ImGui::SetCursorScreenPos(at);
  if (ImGui::InvisibleButton("##about_license", ImVec2(size.x + px(16), size.y), ImGuiButtonFlags_EnableNav)) about_open(env, kLicenseUrl);
  draw->AddText(tiny, tiny->LegacySize, at, accent, license);
  draw_icon(draw, "external", ImVec2(at.x + size.x + px(5), at.y), px(11), accent);
  if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) {
    draw->AddLine(ImVec2(at.x, at.y + size.y + px(1)), ImVec2(at.x + size.x, at.y + size.y + px(1)), accent);
  }

  about_border(draw, origin, ImVec2(origin.x + width, origin.y + height), play);
  about_mark(draw, mark_center, play, press);
  if (play.toast >= 0) about_toast(draw, ImVec2(origin.x + width, bar_y), play.toast);  // above the update bar: never over a button
  about_cursor(panel.about, play);
  ImGui::SetCursorScreenPos(origin);
  ImGui::Dummy(ImVec2(width, height));
}

void theme_section(ViewEnv& env) {
  begin_section("##uiscale", "Interface size");
  begin_row("UI scale", "Changes the panel and quick panel. The panel scales down if needed to fit the screen.");
  int scale = static_cast<int>(env.store.config["ui_scale_percent"].as_int(100));
  if (slider_commit("##uiscale", scale, 75, 150, "%d%%", 220)) set(env, "ui_scale_percent", Json(scale));
  end_row();
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##themes", "themes");
  theme_grid(env);
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  sounds_section(env);
}

void system_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  const Json& config = env.store.config;
  begin_section("##notifications", "Notifications");
  const bool show_notifications = config["notifications"].as_bool();
  switch_row(env, "notifications", "Enable notifications",
             per_system("Turn off to silence notification sounds and hide desktop cards.",
                        "Turn off to silence notification sounds and hide desktop notifications."));
  switch_row(env, "hide_notification_cards", per_system("Hide notification cards", "Hide desktop notifications"),
             per_system("Hide all desktop cards, including warnings. Sounds follow the settings below.",
                        "Hide all desktop notifications, including warnings. Sounds follow the settings below."),
             !show_notifications);
  switch_row(env, "notify_over_fullscreen", "Show over fullscreen games",
             per_system("Off: no card over a fullscreen game, because a window on top of it can cost the game a frame. Warnings still show.",
                        "Your desktop decides whether notifications show over fullscreen games. Warnings still show."),
             !show_notifications || config["hide_notification_cards"].as_bool());
  switch_row(env, "notification_sound", "Notification sound",
             "A different chime for a clip saved, a recording started, a recording stopped and a problem.",
             !show_notifications);
  switch_row(env, "notify_sound_while_recording", "Sound while recording",
             "On: the chime is heard even while the buffer or a recording writes, and it ends up in the clip's audio. Off: the chime is silent while capturing.",
             !show_notifications);
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##startup", "Startup");
  switch_row(env, "launch_on_startup", per_system("Start with Windows", "Start when you sign in"), "BuffrX starts buffering when you sign in.");
  switch_row(env, "start_minimized", per_system("Start in the tray", "Start hidden"),
             per_system("No window at sign-in; the tray icon opens it.",
                        "No window at sign-in; launch BuffrX again or use the Panel hotkey to open it."));
  // Buffering at startup is separate from starting at all: someone who only wants the hotkeys and
  // the editor still wants BuffrX open, just not a ring filling the disk behind it.
  switch_row(env, "start_buffering", "Start buffering", "Off means the ring waits until you ask, from the tray or the panel.");
  // Nothing is written while the capture works (recovery_policy.h): this row only decides whether the RAM ring is
  // saved when the engine notices a fault that would otherwise lose it.
  switch_row(env, "crash_recovery", "Save the buffer if capture fails",
             "When the capture freezes or the recording stops by itself, save what the buffer still holds as a clip. "
             "Writes nothing while everything runs; a kill or a power cut loses the buffer either way.");
  // A running engine cannot change its own token. Report its actual token and any pending change. Capture on Linux does not
  // depend on rights, so there is nothing to ask for.
  if (kOnWindows) {
    const bool wants = config["run_as_admin"].as_bool();
    const bool now = env.store.status["is_elevated"].as_bool();
    const std::string hint = wants && now ? "BuffrX is running as administrator."
                             : wants ? "Quit BuffrX from the tray, then launch it again. Windows will ask for permission."
                             : now ? "BuffrX is running as administrator. Quit and launch it again to turn this off."
                                   : "Off \xE2\x80\x94 needed for anti-cheat games.";
    switch_row(env, "run_as_admin", "Run as administrator", hint, false, pal().muted);
  }
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##files", "Support");
  begin_row("Data folder", "Settings, profiles, the library and the logs live here.", pal().muted);
  if (button("Open##datadir", Variant::ghost, "folder", false, 0, 30)) {
    Json args = Json::object();
    args.set("kind", Json("data"));
    env.store.attempt("app.open_folder", args, "The folder did not open");
  }
  end_row();
  begin_row("Logs", "What the engine did.", pal().muted);
  if (button("Open##logsdir", Variant::ghost, "folder", false, 0, 30)) {
    Json args = Json::object();
    args.set("kind", Json("logs"));
    env.store.attempt("app.open_folder", args, "The folder did not open");
  }
  end_row();
  begin_row("Bug report file", "Your hardware, settings, recent problems and the log in one file. Nothing is sent.", pal().muted);
  if (button(panel.report_busy ? "Working##bundle" : "Copy file", Variant::ghost, "copy", panel.report_busy, 0, 30)) {
    panel.report_busy = true;
    Json args = Json::object();
    args.set("copy", Json(true));
    env.store.bridge_call("logs.bundle", args, [&store = env.store, &panel](bool ok, const Json& reply, const std::string& error) {
      panel.report_busy = false;
      if (!ok) {
        store.toast(UiToast::error, "The bundle could not be made", error);
        return;
      }
      if (reply["copied"].as_bool(false)) {
        store.toast(UiToast::success, "Bundle copied", "Paste it into your message with Ctrl+V.");
      } else {
        Json open = Json::object();
        open.set("kind", Json("data"));
        store.attempt("app.open_folder", open, "The folder did not open");
        store.toast(UiToast::success, "Bundle ready", "It is in the folder that opened.");
      }
    });
  }
  end_row();
  begin_row("GPU self-test",
            panel.selftest_busy ? "Testing every video encoder. This takes about a minute."
            : !panel.selftest_result.empty() ? panel.selftest_result
                                             : "Tests every video encoder on this PC, about a minute. Nothing is sent.",
            !panel.selftest_busy && !panel.selftest_passed ? pal().warn : pal().muted);
  const std::string percent = std::to_string(env.store.selftest_percent) + "%##selftest";
  if (button(panel.selftest_busy ? percent.c_str() : "Run", Variant::ghost, "copy", panel.selftest_busy, 0, 30)) {
    panel.selftest_busy = true;
    panel.selftest_result.clear();
    panel.selftest_passed = true;
    env.store.selftest_percent = 0;
    Json args = Json::object();
    args.set("copy", Json(true));
    env.store.bridge_call("diagnostics.selftest", args, [&store = env.store, &panel](bool ok, const Json& reply, const std::string& error) {
      panel.selftest_busy = false;
      if (!ok) {
        panel.selftest_passed = false;
        panel.selftest_result = "The self-test could not run: " + error;
        store.toast(UiToast::error, "The self-test could not run", error);
        return;
      }
      panel.selftest_passed = reply["passed"].as_bool(false);
      panel.selftest_result = reply["verdict"].as_string();
      const bool copied = reply["copied"].as_bool(false);
      panel.selftest_result += copied ? " Report copied: paste it with Ctrl+V." : " The report is in the data folder.";
      store.toast(panel.selftest_passed ? UiToast::success : UiToast::error, "Self-test finished", panel.selftest_result);
    });
  }
  end_row();
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##reset", "Reset");
  begin_row("Reset all settings", "Picture, audio, hotkeys, storage and sharing go back to their defaults. Files are untouched.");
  {
    // 0 is "not armed": the signed compare alone reads a machine up more than 24.8 days (now past
    // 2^31) as always armed, which would show the destructive button armed on first sight.
    const bool reset_armed = panel.reset_armed_until != 0 && static_cast<int32_t>(env.now_ms - panel.reset_armed_until) < 0;
    if (button(reset_armed ? "Reset everything?" : "Reset all", reset_armed ? Variant::danger : Variant::ghost, "undo", false, 0, 26)) {
      if (!reset_armed) {
        panel.reset_armed_until = env.now_ms + 4000;
      } else {
        panel.reset_armed_until = 0;
        env.store.attempt("config.reset", Json::object(), "The settings were not reset", [&store = env.store](const Json& data) {
          store.config = data;
          store.toast(UiToast::success, "Settings reset", "Clips, recordings, screenshots and profiles are untouched.");
        });
      }
    }
    tooltip(reset_armed ? "Press again to reset every setting. It cannot be undone."
                        : "Put every setting back to its default.");
  }
  end_row();
  end_section(4);
}

}  // namespace

void draw_settings(ViewEnv& env, float height) {
  PanelState& panel = env.panel;
  const Json& config = env.store.config;
  int at = 0;
  for (int i = 0; i < kSectionCount; ++i) {
    if (panel.settings == kSections[i].id) at = i;
  }
  // A view id this build does not know (a probe typo, a newer build's page) draws the first section and
  // says so in the state too, so the heading and the arrow keys cannot disagree.
  panel.settings = kSections[at].id;
  // Entering a section reads its lists again: a headset plugged in, a window opened, a folder that grew.
  if (panel.settings != panel.settings_loaded) {
    panel.settings_loaded = panel.settings;
    if (!panel.displays_loading) panel.displays = Json();
    if (!panel.windows_loading) panel.windows = Json();
    if (!panel.devices_loading) panel.devices = Json();
    if (!panel.storage_loading) panel.storage = Json();
    if (!panel.encoder_loading) panel.encoder = Json();
    panel.encoder_failed = false;
    panel.picking_window = false;  // reopening Settings never shows a stale picker
    panel.filename_format = env.store.config["filename_format"].as_string("%CCYY-%MM-%DD %hh-%mm-%ss");
  }
  // Up and down move through the sections when no field has focus (Rewind's keys).
  if (!ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) && !panel.popup_was_open) {
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) && at < kSectionCount - 1) panel.settings = kSections[at + 1].id;
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) && at > 0) panel.settings = kSections[at - 1].id;
    for (int i = 0; i < kSectionCount && i < 9; ++i) {
      if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(ImGuiKey_1 + i), false) && !ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt) {
        panel.settings = kSections[i].id;
      }
    }
  }
  // The spine: the sections as a launcher list in a pane, the chosen one filled with the accent, and what
  // is running in a pane of its own at the foot.
  const float gap = px(8);
  const float spine_w = px(216);
  const float row_top = ImGui::GetCursorPosY();
  ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + gap, row_top));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
  // The spine scrolls when the work area cannot show every section at once (150% on a 1366x768 laptop
  // leaves about 390 design units for 11 rows). Without the bar, Sharing, Theme and System were simply
  // cut off, and there was no way to reach them: a paned list has no line of its own to scroll.
  ImGui::BeginChild("##spine", ImVec2(spine_w, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollWithMouse);
  ImGui::Dummy(ImVec2(0, px(2)));
  {
    // What is running, measured first so the list above it knows its height. Performance mode is a layer over the
    // user's own settings, so while it is on the pane says only that: the encoder and the numbers behind it are not
    // the ones the person chose.
    const bool performance_on = env.store.status["performance"]["active"].as_bool(false);
    const std::string summary_title =
        performance_on ? "Performance mode on" : lower_ascii(encoder_name(env.store.status["encoder"].as_string()));
    std::string summary;
    if (!performance_on) {
      summary = "Reading settings\xE2\x80\xA6";
      if (config.is_object()) {
        // The encoder line above already names the codec.
        summary = lower_ascii(quality_label(config["quality"].as_string("high"))) + " quality \xC2\xB7 " +
                  std::to_string(config["capture_fps"].as_int()) + " fps \xC2\xB7 " + format_span(config["buffer_seconds"].as_double()) +
                  " buffer";
      }
    }
    const float summary_h = px(15) * 2 + fonts().strong->LegacySize + px(18) +
                            (summary.empty() ? 0.0f
                                             : fonts().small->CalcTextSizeA(fonts().small->LegacySize, FLT_MAX,
                                                                            spine_w - px(28), summary.c_str()).y);
    // The list never shrinks below the height its rows need, so a short window scrolls the spine rather
    // than squeezing the last sections out of the pane underneath it.
    const float rows_h = px(33) * (kSectionCount + 1) + px(9) + px(26);
    const float room = ImGui::GetContentRegionAvail().y - summary_h - gap - px(1);
    begin_pane("##sections", "settings", ImVec2(-1, std::max(rows_h, room)));
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float w = ImGui::GetContentRegionAvail().x, h = px(32);
    auto row = [&](const char* id, const char* icon, const std::string& name, const char* key, bool on) {
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
      const bool hovered = ImGui::IsItemHovered();
      // The accent moves between sections with a fade; a hovered one warms up.
      const float chosen = anim_item(on ? 1.0f : 0.0f, kRateState, 0x5ec7u);
      const float hover = anim_item(hovered ? 1.0f : 0.0f, kRateHover);
      if (hover > 0.0f && chosen < 1.0f) draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), with_alpha(pal().raised, hover * (1.0f - chosen)));
      if (chosen > 0.0f) draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), with_alpha(pal().accent, chosen));
      const ImU32 fg = mix(mix(pal().muted, pal().ink, hover), pal().on_accent, chosen);
      const float glyph = px(15);
      draw_icon(draw, icon, ImVec2(pos.x + px(8), pos.y + (h - glyph) / 2), glyph, fg);
      draw->AddText(on ? fonts().strong : fonts().body, fonts().body->LegacySize, ImVec2(pos.x + px(32), pos.y + (h - fonts().body->LegacySize) / 2),
                    on ? pal().on_accent : hovered ? pal().ink : pal().ink, name.c_str());
      if (key) {
        draw->AddText(fonts().label, fonts().label->LegacySize,
                      ImVec2(pos.x + w - px(8) - text_width(fonts().label, key), pos.y + (h - fonts().label->LegacySize) / 2), fg, key);
      }
      ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + h + px(1)));
      return pressed;
    };
    if (row("##back", "chevronLeft", "Panel", "esc", false)) panel.settings.clear();
    const ImVec2 rule = ImGui::GetCursorScreenPos();
    draw->AddLine(ImVec2(rule.x, rule.y + px(4)), ImVec2(rule.x + w, rule.y + px(4)), pal().line);
    ImGui::SetCursorScreenPos(ImVec2(rule.x, rule.y + px(9)));
    for (int i = 0; i < kSectionCount; ++i) {
      ImGui::PushID(i);
      // Each section shows the digit that jumps to it; Up and Down also move through them. About has no
      // digit: the keys reach the first nine, and the list ends on the page that is not a setting.
      char digit[3] = {0, 0, 0};
      if (i < 9) digit[0] = static_cast<char>('1' + i);
      if (row("##section", kSections[i].icon, kSections[i].label, i < 9 ? digit : nullptr, i == at)) panel.settings = kSections[i].id;
      ImGui::PopID();
    }
    end_pane();
    begin_pane("##running", "running", ImVec2(-1, 0));
    text_ellipsis(fonts().strong, pal().ink, summary_title, spine_w - px(28));
    if (!summary.empty()) {
      ImGui::Dummy(ImVec2(0, px(4) - ImGui::GetStyle().ItemSpacing.y));
      text_wrapped(fonts().small, pal().muted, summary, spine_w - px(28));
    }
    end_pane();
  }
  ImGui::EndChild();
  ImGui::PopStyleVar();
  ImGui::SameLine(0, 0);
  // The section, on the ground: its panes carry their own borders.
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(28), px(18)));
  ImGui::BeginChild("##section", ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollWithMouse);
  smooth_scroll(px(96));  // J2: a Settings page glides on the wheel like the library
  // V5: the section rises 8 px into place as it fades in: the heading by its draw list, the panes (child windows with draw lists of
  // their own) by the room above them. The list on the left keeps its place.
  const float section_arrived = appear(ImGui::GetID(kSections[at].id), kDurBase);
  const float section_lift = px(8) * (1.0f - section_arrived);
  // The page is as wide as its rows can use: a label and its control a few hundred pixels apart read as two
  // separate things. On a wide window the column is centred in what the section list leaves, so the
  // ground on its right is not a dead third (2026-11-02, from the UI review).
  const float max_width = px(700);
  const float avail = ImGui::GetContentRegionAvail().x;
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (avail - max_width) / 2));
  ImGui::BeginGroup();
  ImGui::PushItemWidth(std::min(avail, max_width));
  ImGui::Dummy(ImVec2(std::min(avail, max_width), 0));
  if (!config.is_object()) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + std::min(avail, max_width) / 2, pos.y + px(100)), px(10), pal().accent);
  } else {
    text(fonts().display, pal().ink, kSections[at].label);
    ImGui::Dummy(ImVec2(0, px(4) + section_lift));
    ImGui::BeginChild("##sectionbody", ImVec2(std::min(avail, max_width), 0), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
    kSections[at].draw(env);
    // A focused control draws its ring 2 px outside its box, and the page's last row sits flush with this
    // child's clip, which cut the ring's bottom edge off. A few pixels of room keep it whole.
    ImGui::Dummy(ImVec2(0, px(4)));
    ImGui::EndChild();
  }
  ImGui::PopItemWidth();
  ImGui::EndGroup();
  // Another section comes in from the ground. The page gliding in already carries the first one.
  shift_since(ImGui::GetWindowDrawList(), 0, 0.0f, section_lift);  // the heading
  {
    const ImVec2 at_min = ImGui::GetWindowPos();
    fade_in_from(ImGui::GetForegroundDrawList(), at_min, ImVec2(at_min.x + ImGui::GetWindowWidth(), at_min.y + ImGui::GetWindowHeight()),
                 pal().canvas, section_arrived);
  }
  ImGui::EndChild();
  ImGui::PopStyleVar();
}

}  // namespace bx::ui
