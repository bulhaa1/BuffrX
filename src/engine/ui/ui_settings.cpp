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
#include "ui_script.h"
#include "ui_audio_math.h"
#include "ui_display_math.h"
#include "ui_hdr_math.h"
#include "../encoder_settings.h"
#include "../game_watch.h"
#include "../themes.h"
#include "ui_parts.h"
#include "ui_pad_nav.h"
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
void language_section(ViewEnv& env);
void about_section(ViewEnv& env);
void system_section(ViewEnv& env);
// One row per page: the id it is opened by (`settings:<id>`), its label and icon in the spine, and the
// function that draws it. The page index and the switch that used to live in draw_settings cannot drift.
const Section kSections[] = {{"capture", N_("Capture"), "monitor", capture_section},   {"encoder", N_("Video"), "cpu", encoder_section},
                             {"audio", N_("Audio"), "speaker", audio_section},         {"profiles", N_("Profiles"), "layers", profiles_section},
                             {"storage", N_("Storage"), "hdd", storage_section},       {"hotkeys", N_("Hotkeys"), "keyboard", hotkeys_section},
                             {"sharing", N_("Sharing"), "share", sharing_section},     {"theme", N_("Theme"), "palette", theme_section},
                             {"system", N_("System"), "bell", system_section},         {"language", N_("Language"), "globe", language_section},
                             {"about", N_("About"), "info", about_section}};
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
    if (!ok && failure) store.toast(UiToast::error, failure, tr("Close BuffrX and open it again, then try once more."));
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
  const bool button_here = !recorded.empty() && status.tone == 1;
  const float button_w = button_here ? px(112) : 0.0f;
  const float text_w = w - px(34) - px(12) - (button_here ? button_w + px(10) : 0.0f);
  // The line under the headline takes a second row in a language that needs it.
  ImGui::PushFont(fonts().small);
  const float line_h = ImGui::GetFontSize();  // the size it is drawn at, which ImGui rounds
  ImGui::PopFont();
  const float h = px(52) + std::max(0.0f, text_size(fonts().small, line_h, text_w, status.detail.c_str()).y - text_size(fonts().small, line_h, 0.0f, "A").y);
  const ImVec2 min = ImGui::GetCursorScreenPos();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(min, ImVec2(min.x + w, min.y + h), pal().canvas);
  draw->AddRect(min, ImVec2(min.x + w, min.y + h), status.tone == 1 ? pal().accent_line : pal().line);
  const ImU32 dot = status.tone == 1 ? pal().accent : status.tone == 2 ? pal().warn : pal().faint;
  draw->AddCircleFilled(ImVec2(min.x + px(18), min.y + h / 2), px(5), dot);
  const float text_x = min.x + px(34);
  ImGui::SetCursorScreenPos(ImVec2(text_x, min.y + px(9)));
  text_ellipsis(fonts().strong, pal().ink, status.headline, text_w);
  ImGui::SetCursorScreenPos(ImVec2(text_x, min.y + px(28)));
  text_wrapped(fonts().small, pal().muted, status.detail, text_w);
  if (button_here) {
    ImGui::SetCursorScreenPos(ImVec2(min.x + w - px(12) - button_w, min.y + (h - px(28)) / 2));
    // The button takes its width in design units, like its height, and scales it itself: handed pixels it came out wider
    // than the card on a scaled monitor and ran over its edge.
    if (button(tr("Not a game"), Variant::normal, nullptr, false, 112, 28)) {
      Json list = Json::array();
      for (const Json& kept : env.store.config["game_exclusions"].items()) list.push(Json(kept.as_string()));
      list.push(Json(recorded));
      set(env, "game_exclusions", list);
    }
    tooltip(tr("Timeline took this for a game. If it is not one, it stops, and is never taken for one again."));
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
  begin_section("##timeline_capture", tr("Timeline"));
  timeline_status_card(env, timeline_status(state, recorded, everywhere, minutes), recorded);

  begin_row(tr("Keep the last"), timeline_disclosure());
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
  begin_row(tr("Records"), everywhere ? tr("Games and everything else on your screen: the desktop, browsers, any program. Only a long spell with no keyboard or mouse pauses it (below).")
                                  : tr("Only while a game is running. The rest of the time nothing is written."));
  {
    int where = everywhere ? 1 : 0;
    if (segmented("##timelinewhere", {tr("Games only"), tr("Everywhere")}, where)) set(env, "timeline_everywhere", Json(where == 1));
  }
  end_row();
  if (!on || everywhere) ImGui::BeginDisabled();
  switch_row(env, "timeline_windowed_games", tr("Windowed games"),
             everywhere ? tr("Not needed: everywhere records windowed games too.")
                        : per_system(tr("Also record when a windowed game is in front, not only a fullscreen one. A game is recognised by where it is installed (a Steam, Epic, GOG, Xbox, Riot or EA library), never by looking inside it, so a game kept elsewhere is not: pick that one under Source."),
                                     tr("Also record when a windowed game is in front, not only a fullscreen one. A game is recognised by its program name and known game clients (Steam, Lutris, Heroic, Bottles, Prism Launcher), never by looking inside it, so a game kept elsewhere is not: add that one under Games > Remembered games.")));
  if (!on || everywhere) ImGui::EndDisabled();
  if (!on || !everywhere) ImGui::BeginDisabled();
  begin_row(tr("Pause when idle"), tr("Stops writing the desktop after this long without keyboard or mouse, and writes again when you are back. A game is never paused for it: a controller does not count as input."));
  {
    int idle = static_cast<int>(config["timeline_idle_minutes"].as_int(0));
    if (int_select("##timelineidle", idle, timeline_idle_choices(), [](int v) { return timeline_idle_label(v); }, 160)) {
      set(env, "timeline_idle_minutes", Json(idle));
    }
  }
  end_row();
  if (!on || !everywhere) ImGui::EndDisabled();
  if (!on) ImGui::EndDisabled();
  note(tr("What is on the disk, Erase, and when old footage is deleted are under Storage."));
  end_section();
}

void change_remembered(UiStore& store, const std::string& exe, bool forget) {
  Json args = Json::object();
  args.set("exe", Json(exe));
  args.set("forget", Json(forget));
  store.attempt("game.remembered.set", std::move(args), forget ? tr("Could not forget game") : tr("Could not remember game"));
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

  begin_section("##source", tr("Source"));
  {
    // The method actually delivering the picture, not the mode the person picked: a game that fell back to its window
    // says so here, and a refused hook never reads as one (hook-plan item 8).
    const std::string method = env.store.status["stats"]["capture_method"].as_string();
    const std::string why = env.store.status["stats"]["fallback_reason"].as_string();
    if (!why.empty() || capture_delivers(method)) {
      begin_row(tr("Capture method"), why.empty() ? trf("The {method} source is delivering the picture.", {{"method", method}}) : why,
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
    begin_row(name, crashed ? tr("THE HOOK CRASHED THIS GAME; IT USES WINDOW CAPTURE") : tr("THE HOOK FAILED HERE; IT USES WINDOW CAPTURE"),
              pal().warn);
    if (button(crashed ? tr("Undo##hook_crash_clear") : tr("Try again##hook_retry"), Variant::normal, nullptr, false, 0, 28)) {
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
    env.store.attempt("capture.set", args, tr("Window not selected"), [&store = env.store](const Json&) { store.refresh_config(); });
  };
  // One description per choice, shown when the pointer is over that choice (and the chosen one's when it is not).
  const std::vector<std::string> source_hints = {
      tr("Your display, switching to a game on its own when one is fullscreen, and back when it closes."),
      tr("Only games. The buffer pauses when the game closes and starts on the next one. The desktop is never captured."),
      tr("Always the whole display. Games are not detected, but a clip is still filed under the game on screen."),
      tr("One window, wherever it is. Nothing else is captured.")};
  begin_row(tr("What to capture"), source_hints[static_cast<size_t>(source)]);
  int choice = source;
  if (segmented("##source", {tr("Games + display"), tr("Games only"), tr("Display"), tr("Window")}, choice, 0.0f, 28.0f, nullptr, 12.0f, source_hints)) {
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
        env.store.attempt("capture.set", args, tr("Display not selected"), [&store = env.store](const Json&) { store.refresh_config(); });
      }
      const bool hovered = ImGui::IsItemHovered();
      ImDrawList* draw = ImGui::GetWindowDrawList();
      draw->AddRectFilled(min, ImVec2(min.x + card_w, min.y + card_h), chosen ? pal().raised : pal().canvas);
      draw->AddRect(min, ImVec2(min.x + card_w, min.y + card_h), chosen ? pal().accent : (hovered ? pal().muted : pal().line), 0, 0, chosen ? px(2) : 1.0f);
      draw_icon(draw, "monitor", ImVec2(min.x + px(12), min.y + (card_h - px(20)) / 2), px(20), chosen ? pal().accent : pal().faint);
      const std::string name = display["primary"].as_bool() ? tr("Primary display") : trf("Display {n}", {{"n", std::to_string(id + 1)}});
      tooltip(display["name"].as_string() + "\n" + display["device"].as_string());
      // The name ends in an ellipsis at the card's edge, never under it.
      ImGui::SetCursorScreenPos(ImVec2(min.x + px(42), min.y + px(9)));
      text_ellipsis(fonts().strong, pal().ink, name, card_w - px(42) - px(10));
      const std::string size = std::to_string(display["width"].as_int()) + " \xC3\x97 " + std::to_string(display["height"].as_int());
      put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(min.x + px(42), min.y + px(28)), pal().faint, size.c_str());
      ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + px(layout.height) + gap));
    ImGui::Dummy(ImVec2(0, px(2)));
  }
  // The picker closes on the pick and this line says what is captured: standing open after a choice, the only answer to a
  // click was a thin border that was already there, so a pick looked like nothing happened. Change brings the list back.
  if (window_mode && !panel.picking_window) {
    std::string capturing = config["window_name"].as_string();
    if (desktop_picks) capturing = tr("The window you picked");
    if (capturing.empty()) capturing = env.store.status["capture"]["target"].as_string();
    // The line is a row like every other one, so its label and its Change box share one centre and one pair of
    // seams. Placed by hand it drifted off both, because the label and the box were measured separately. The box is
    // taller than a usual row, so the row is told its height (in window pixels) and the label centres on it.
    const float change_h = 34;  // design units, as every control height here
    const char* capturing_hint = desktop_picks
        ? tr("Your desktop's screen-sharing dialog chooses what is recorded. Change asks it again.")
        : tr("The window BuffrX records. Change picks another one.");
    begin_row(tr("Capturing"), capturing_hint, 0, px(change_h),
              capturing.empty() ? std::string(tr("one window")) : capturing);
    if (button(tr("Change##window"), Variant::normal, "window", false, px(124), change_h)) {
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
    begin_row(tr("Pick the window to capture"), tr("One window is recorded. Cancel keeps the one already chosen."), 0, px(34));
    if (button(tr("Cancel##windows"), Variant::ghost, "close", false, 0, 34)) panel.picking_window = false;
    ImGui::SameLine();
    if (button(tr("Refresh##windows"), Variant::ghost, "refresh", panel.windows_loading, 0, 34)) {
      panel.windows = Json();
      load(env, "sources.windows", panel.windows, panel.windows_loading);
    }
    end_row();
    if (panel.windows_loading || panel.windows.is_null()) {
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + ImGui::GetContentRegionAvail().x / 2, pos.y + px(24)), px(8), pal().accent);
      ImGui::Dummy(ImVec2(0, px(48)));
    } else if (panel.windows.items().empty()) {
      text(fonts().small, pal().faint, tr("No windows found. Open the app, then refresh."));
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
      ImGui::BeginChild("##windows", ImVec2(0, list_h), ImGuiChildFlags_NavFlattened);
      for (const Json& window : panel.windows.items()) {
        const std::string id = window["id"].as_string();
        ImGui::PushID(id.c_str());
        const ImVec2 min = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x, h = row_h;
        const bool chosen = config["capture_mode"].as_string() == "window" && config["window_id"].as_string() == id;
        if (ImGui::InvisibleButton("window", ImVec2(w, h), ImGuiButtonFlags_EnableNav)) {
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
          env.store.attempt("capture.set", args, tr("Window not selected"), [&store = env.store, &panel](const Json&) {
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
                (minimized ? std::string("\n") + tr("Minimized: restore it so the picture can be recorded.") : std::string()));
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
        put_text(draw, fonts().body, fonts().body->LegacySize, ImVec2(min.x + px(36), min.y + (h - fonts().body->LegacySize) / 2),
                      minimized ? pal().muted : pal().ink, window["name"].as_string().c_str());
        draw->PopClipRect();
        draw->PushClipRect(ImVec2(min.x + w - exe_w - px(10), min.y), ImVec2(min.x + w - px(10), min.y + h), true);
        put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(min.x + w - px(10) - text_width(fonts().small, exe), min.y + (h - fonts().small->LegacySize) / 2),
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
        N_("Fast copy, falling back to Windows' own capture."),
        N_("Fastest. Reads the picture from the graphics card."),
        N_("Asks Windows. Works where the fast copy fails.")};
    begin_row(tr("Screen capture method"), tr(what[current]));
    {
      int selected = current;
      if (select("##capturemethod", {tr("Automatic"), tr("Desktop duplication (DXGI)"), tr("Windows capture (WGC)")}, selected, 260,
                 false, {}, false, {}, false, {}, false)) {
        set(env, "display_method", Json(selected == 1 ? "dxgi" : selected == 2 ? "wgc" : "auto"));
      }
    }
    end_row();
  }
  begin_row(tr("Stretched resolutions"),
            tr("How a picture whose shape differs from the canvas is fitted. Stretch to fill records a 4:3 stretched-resolution game the way the monitor shows it, without black bars."));
  {
    const std::string modes[2] = {"fit", "stretch"};
    int selected = config["stretch_mode"].as_string("auto") == "stretch" ? 1 : 0;
    if (select("##stretch", {tr("Keep their shape"), tr("Stretch to fill")}, selected, 260,
               false, {}, false, {}, false, {}, false)) {
      set(env, "stretch_mode", Json(modes[selected]));
    }
  }
  end_row();
  if (source != 3) switch_row(env, "capture_all_displays", tr("Capture all displays side by side"),
                               tr("One wide picture of every connected display, left to right. Off records only the display chosen above; click a display card to capture just that screen."));
  switch_row(env, "capture_cursor", tr("Capture the cursor"));
  if (env.store.status["game"]["capturing_game"].as_bool()) {
    const std::string target = env.store.status["capture"]["target"].as_string();
    note(trf(config["game_only"].as_bool() ? N_("Game selected: {game}. The buffer waits for the next game when this one closes.")
                                           : N_("Game selected: {game}. Capture returns to the display when the game closes."),
             {{"game", target}}));
  }
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##buffer", tr("Buffer"));
  begin_row(tr("Buffer length"), tr("How far back a saved clip reaches. The buffer always keeps all of it; its memory is shown under Video."));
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
  begin_row(tr("Quick clip"), quick_any ? tr("A shorter save from the same buffer.")
                                    : trn("The buffer must be longer than {n} second for a quick clip.", "The buffer must be longer than {n} seconds for a quick clip.", quick.values.front()),
            quick_any ? 0 : pal().muted);
  {
    std::vector<std::string> labels;
    for (int value : quick.values) labels.push_back(trn("{n} second", "{n} seconds", value));
    int selected = quick.selected;
    if (select("##quickclip", labels, selected, 160, !quick_any, {}, false, {}, false, quick.unavailable)) {
      set(env, "quick_clip_seconds", Json(quick.values[static_cast<size_t>(selected)]));
    }
  }
  end_row();
  switch_row(env, "pause_on_lock", tr("Pause when the PC is locked"));
  switch_row(env, "pause_on_battery", tr("Pause on battery"));
  end_section();

  timeline_settings(env);

  ImGui::Dummy(ImVec2(0, px(6)));
  // What counts as a game. Rewind's denylist is carried over and already decides; what was missing was
  // that a person could not see it. Ours are shown read-only because deleting one only brings it back
  // at the next launch - the engine's list is the authority, not this page.
  begin_section("##games", tr("Games"));
#ifndef _WIN32
  // Linux game layer: off until asked; the engine installs or removes its files when this switches.
  begin_row(tr("Record games directly"), tr("Start a game with buffrx-game. In Steam: buffrx-game %command%"), 0, px(28));
  {
    const char* home_env = std::getenv("HOME");
    const char* path_env = std::getenv("PATH");
    if (button(tr("Copy##game_layer_copy"), Variant::normal, "copy", false, 0, 28)) {
      if (!copy_text_to_clipboard(game_layer_copy_command(home_env ? home_env : "", path_env ? path_env : ""))) {
        env.store.toast(UiToast::error, tr("Command not copied"), tr("The clipboard could not be set"));
      }
    }
    tooltip(tr("Some anti-cheat software may object."));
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
      begin_row(tr("Detected now"), "", 0, 28, detected);
      if (button(tr("Not a game##exclude_detected"), Variant::normal, nullptr, in_exclusions, 0, 28)) {
        Json list = Json::array();
        for (const Json& item : config["game_exclusions"].items()) list.push(Json(item.as_string()));
        list.push(Json(detected));
        set(env, "game_exclusions", list);
      }
      tooltip(in_exclusions ? tr("Already never treated as a game.") : tr("Never treat this app as a game."));
#ifdef _WIN32
      ImGui::SameLine(0, px(8));
      if (button(tr("Never inject##hookoff_detected"), Variant::normal, nullptr, in_hook_off, 0, 28)) {
        Json list = Json::array();
        for (const Json& item : off.items()) list.push(Json(item.as_string()));
        list.push(Json(detected));
        set(env, "hook_off_games", list);
        if (hook_builtin_game(detected)) panel.games_hook_builtins_open = true;
      }
      tooltip(in_hook_off ? tr("Already never injected into.") : tr("Still record this game, but capture its window and never inject the hook."));
#endif
      end_row();
    }

    const char* rule_labels[] = {tr("Not a game"), tr("Never inject"), tr("Remembered games")};
    const std::string rule_counts[] = {std::to_string(mine), std::to_string(off_count),
                                       std::to_string(included.items().size())};
    const std::vector<std::string> tab_hints = {
        tr("Apps that are never treated as games. Built-in exclusions stay read-only."),
        tr("Add games that crash or use anti-cheat. BuffrX records their window and never injects into them."),
        tr("Games BuffrX detects, you add by name, or you choose in the buffer are remembered here.")};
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
      if (item_focus_visible()) draw->AddRect(at, end, pal().accent);
      ImFont* font = fonts().small;
      const float y = at.y + (rule_height - font->LegacySize) / 2;
      put_text(draw, font, font->LegacySize, ImVec2(at.x + px(8), y),
                    selected ? pal().accent : pal().ink, rule_labels[i]);
      const float count_x = end.x - px(8) - text_width(font, rule_counts[i]);
      put_text(draw, font, font->LegacySize, ImVec2(count_x, y), pal().muted, rule_counts[i].c_str());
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
    const char* add_label = remembered ? tr("Remember") : tab == 0 ? tr("Add exclusion") : tr("Add game");
    // One action column for every tab: row buttons and the add button share its width and right edge. The list's
    // scrollbar lives in the gutter to the right of it, so the column stays put whether the list scrolls or not.
    const float box_pad = px(6);  // inside the list's frame, and room for a button's focus ring
    const float gutter = ImGui::GetStyle().ScrollbarSize + box_pad;  // the same inset left and right
    const float column_right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x - gutter;
    const float action_width =
        std::max(text_width(fonts().strong, tr("Add exclusion")), text_width(fonts().strong, tr("Allow hook"))) + px(24);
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
      if (list_row(label, pal().ink, remembered ? tr("Forget") : tr("Remove"),
                   remembered ? trf("Remove {label} from the list and stop remembering it automatically.", {{"label", label}})
                   : tab == 0 ? trf("Remove exclusion for {name}", {{"name", name}})
                              : trf("Remove {name} from your never-inject list.", {{"name", name}}))) {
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
      list_row(remembered ? tr("No games remembered yet.") : tab == 0 ? tr("No custom exclusions.") : tr("No games added yet."),
               pal().muted, nullptr, std::string());
    }
    if (tab == 0 && builtin > 0) {
      fold(trf("Built-in exclusions ({n})##builtintoggle", {{"n", std::to_string(builtin)}}), panel.games_builtins_open);
      if (panel.games_builtins_open) {
        for (const Json& entry : entries) {
          if (entry["builtin"].as_bool()) list_row(entry["name"].as_string(), pal().faint, nullptr, std::string());
        }
      }
    }
#ifdef _WIN32
    else if (tab == 1) {
      const std::vector<HookOffGame>& games = builtin_hook_off();
      fold(trf("Preselected anti-cheat games ({n})##hooktoggle", {{"n", std::to_string(games.size())}}), panel.games_hook_builtins_open);
      if (panel.games_hook_builtins_open) {
        for (const HookOffGame& game : games) {
          const bool blocked = hook_game_blocked(game, off_names, allowed_names);
          ImGui::PushID(game.title);
          if (list_row(blocked ? trf("{title} \xC2\xB7 blocked", {{"title", std::string(game.title)}}) : std::string(game.title), pal().ink,
                       blocked ? tr("Allow hook") : tr("Block hook"),
                       blocked ? trf("Use the game hook for {game}.", {{"game", game.title}})
                               : trf("Never inject into {game}.", {{"game", game.title}}))) {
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
      tooltip(per_system(tr("Enter the executable name, with or without .exe."), tr("Enter the program's file name. A Windows game keeps its own, with or without .exe.")));
      ImGui::SameLine(0, gap);
      if (button(tr("Browse##games_browse"), Variant::normal, "folder", !env.store.connected, unpx(browse_width),
                 unpx(field_height))) {
        browse_program(env.store, tr("Choose the game's executable"),
                       [&store = env.store, &panel, rule = panel.games_tab](const std::string& path) {
                         add_game_rule(store, panel, rule, path);
                       });
      }
      tooltip(per_system(tr("Pick the .exe in Explorer"), tr("Pick the program's file")));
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
        begin_row((trf("Hook missed \xC2\xB7 {anticheat}", {{"anticheat", anticheat}})).c_str(),
                  trf("Exclusive fullscreen: set {game} to Borderless Windowed. BuffrX did not inject.", {{"game", name.empty() ? tr("this game") : name}}), pal().warn);
        end_row();
      } else {
        begin_row((trf("Hook missed \xC2\xB7 {anticheat}", {{"anticheat", anticheat}})).c_str(),
                  trf("{name} was captured through its window. BuffrX did not change the game.", {{"name", name}}), pal().warn);
        if (!name.empty() && !game_hook_off(name, off_names, allowed_names) &&
            button(tr("Never inject this game##hook_miss"), Variant::normal, nullptr, false, 0, 28)) {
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
    else store.toast(UiToast::error, tr("The device list did not load"), tr("Close BuffrX and open it again, then try once more."));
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
    env.store.toast(UiToast::error, tr("Source not added"), block);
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
      text(fonts().strong, pal().ink, kind == "output" ? tr("ADD OUTPUT DEVICE") : tr("ADD MICROPHONE"));
      ImGui::SetCursorScreenPos(ImVec2(head.x + row_w - px(26), head.y));
      if (icon_button("##newsourcedevicerefresh", "refresh",
                      env.panel.devices_loading ? tr("Reading the devices\xE2\x80\xA6") : tr("Refresh the device list"),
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
          text(fonts().small, pal().faint, tr("Reading the devices\xE2\x80\xA6"));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::BeginChild("##newsourcelist", ImVec2(row_w, list_h), ImGuiChildFlags_None, ImGuiWindowFlags_None);
        for (size_t i = 1; i < choices.ids.size(); ++i) {
          const std::string reason = choices.unavailable[i] ? std::string(tr("This device is not connected"))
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
          const char* tag = taken ? (choices.unavailable[i] ? tr("offline") : tr("added")) : nullptr;
          const float tag_w = tag ? text_width(fonts().small, tag) + px(14) : 0.0f;
          // A long device name ends in an ellipsis; the whole of it is on hover.
          ImGui::SetCursorScreenPos(ImVec2(at.x + px(30), mid - fonts().strong->LegacySize / 2));
          text_ellipsis(fonts().strong, ink, choices.labels[i], item_w - px(30) - tag_w - px(8));
          ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + row_h));
          if (tag)
            put_text(rows, fonts().small, fonts().small->LegacySize,
                          ImVec2(at.x + item_w - tag_w + px(2), mid - fonts().small->LegacySize / 2), pal().faint, tag);
          if (hovered && !taken && text_width(fonts().strong, choices.labels[i]) > item_w - px(30) - tag_w - px(8))
            tooltip(choices.labels[i]);
          if (taken && hovered) tooltip(reason);
          ImGui::PopID();
          if (pressed && !taken) {
            const std::string& label = choices.labels[i];
            add_audio_source(env, kind, choices.ids[i], label == tr(kSystemDefaultDevice) ? std::string() : label);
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
  begin_row(keep ? tr("Keep apps listed") : replace ? tr("Change application") : tr("Add applications"),
            keep ? tr("Kept apps stay in the list, with their settings, even when closed. Open apps appear first.")
            : replace ? tr("One entry per running program. The chosen app keeps this source's ID, level, mute and routing.")
                    : tr("One entry per running program. Apps playing audio appear first."),
            0, px(34));
  if (button(tr("Cancel##appcancel"), Variant::ghost, "close", false, 0, 34)) {
    panel.audio_keep_pick = false;
    panel.picking_audio_app = false;
    panel.audio_replace_source.clear();
    panel.audio_picked.clear();
  }
  ImGui::SameLine();
  if (!replace) {
    const int picks = static_cast<int>(panel.audio_picked.size());
    const bool can_add = picks > 0 && static_cast<size_t>(picks) <= capacity && (keep || lock_reason.empty());
    if (button((picks > 1 ? trf("Add {n}##appadd", {{"n", std::to_string(picks)}}) : std::string(tr("Add##appadd"))).c_str(),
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
      if (button(tr("Browse##appbrowse"), Variant::ghost, "folder", false, 0, 34)) {
        browse_program(store, tr("Choose the program"), [&store, &panel](const std::string& path) {
          const std::string why = audio_browse_block_reason(path);
          if (!why.empty()) {
            store.toast(UiToast::error, tr("That program cannot be recorded"), why);
            return;
          }
          store.set_config(audio_pin_many_patch({path}));
          panel.audio_keep_pick = false;
          panel.picking_audio_app = false;
          panel.audio_picked.clear();
          store.dirty = true;
        });
      }
      tooltip(per_system(tr("Pick the program's .exe, even when it isn't open"), tr("Pick the program's file, even when it isn't open")));
    }
  }
  end_row();
  if (!lock_reason.empty()) note(lock_reason, true);
  begin_row(tr("Search"), per_system(tr("Filter by program name or executable. Windows audio components, virtual mixers and BuffrX are never listed."),
                                 tr("Filter by program name or executable. The sound system's own parts and BuffrX are never listed.")));
  if (text_field("##audiosearch", panel.audio_search, 220, tr("Search apps"), 64)) panel.audio_activity_at = env.now_ms;
  ImGui::SameLine(0, px(8));
  if (button(tr("Refresh##apprefresh"), Variant::ghost, "refresh", panel.audio_programs_loading, 0, 26)) {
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
      if (hovered || ticked || item_focus_visible() || ImGui::IsItemActive()) panel.audio_activity_at = env.now_ms;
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
      render_ellipsis(draw, name_min, ImVec2(name_right, name_min.y + fonts().strong->LegacySize), name_right, name);
      ImGui::PopStyleColor();
      ImGui::PopFont();
      if (ticked) {
        draw_icon(draw, "check", ImVec2(min.x + width - px(20), min.y + px(10)), px(13), pal().accent, 1.6f);
      } else if (in_use) {
        const std::string marker = keep ? tr("Kept") : tr("In use");
        const float marker_w = text_width(fonts().small, marker);
        put_text(draw, fonts().small, fonts().small->LegacySize,
                      ImVec2(min.x + width - px(12) - marker_w, min.y + (row_h - fonts().small->LegacySize) / 2),
                      pal().muted, marker.c_str());
      }
      if (hovered) {
        const float peak = program_peak(panel.audio_sessions, id);
        std::string tip = details;
        if (!selectable) tip = std::string(tr("Already selected in another source")) + (tip.empty() ? "" : "\n" + tip);
        else if (activity) {
          if (!tip.empty()) tip += "\n";
          tip += peak < 0.0f ? tr("Audio activity is unavailable")
               : peak >= kAudiblePeak ? tr("Making sound now")
                                      : tr("No sound right now");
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
          fields.set("name", Json(label.empty() ? audio_source_default_english("app", window["exe"].as_string()) : label));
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
           panel.audio_order.empty() ? per_system(tr("No application windows found. Open the app, then refresh."),
                                                  tr("No apps found. Play sound in an app, then refresh."))
                                     : tr("No app matches that search."));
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
  const std::string word = failed ? std::string(tr("Not recorded")) : audio_strip_label(state);
  const ImU32 word_color = failed ? pal().danger : state == StripState::recording ? pal().accent : pal().muted;
  ImGui::PushID(("app" + row.key).c_str());
  begin_row(row.name.empty() ? program_name(row.exe) : row.name, word, word_color);
  if (icon_button("##appremove", "close", tr("Don't record"), false, 28, 14, true)) store.set_config(audio_remove_patch(row.key));
  end_row();

  ImGui::Dummy(ImVec2(0, px(2)));
  ImGui::Indent(px(16));
  ImGui::PushID("track");
  const std::string holder = row.game ? std::string() : audio_own_holder(prefs, row.key);
  const std::string hint = !row.capturable ? (row.note.empty() ? std::string(tr("This app can't have a track of its own.")) : row.note)
                           : !holder.empty() ? trf("Shared track: heard with Desktop sounds.\nOwn track: alone in your clips, editable by itself. Only one app at a time; {holder} goes back to the shared track.", {{"holder", holder}})
                                             : std::string(tr("Shared track: heard with Desktop sounds.\nOwn track: alone in your clips, editable by itself."));
  begin_row(tr("Track"), hint);
  int pick = own ? 1 : 0;
  ImGui::BeginDisabled(!row.capturable && !own);
  if (segmented("##apptrack", {tr("Shared track"), row.game ? tr("Game track") : tr("Own track")}, pick, 0.0f, 26) && (pick == 1) != own) {
    if (pick == 1) store.set_config(audio_move_out_patch(store.config["audio_app_prefs"], row.key, row.game));
    else store.set_config(audio_move_back_patch(row.key, row.game));
  }
  ImGui::EndDisabled();
  end_row();
  ImGui::PopID();

  ImGui::PushID("volume");
  begin_row(tr("Volume"), tr("Applied when you let go."));
  int percent = static_cast<int>(std::lround(row.volume * 100.0));
  if (slider_commit("##appvolume", percent, 0, 100, "%d%%", kAudioControlW))
    store.set_config(audio_pref_patch(row.key, audio_volume_field(percent / 100.0)));
  end_row();
  ImGui::PopID();

  if (row.key != kWindowsSoundsKey) {
    ImGui::PushID("pin");
    begin_row(row.pinned ? tr("Added to list") : tr("Keep in list"),
              row.pinned ? tr("Stays listed after the app closes. Removing it only takes it off this list; it still shows while it plays sound.")
                         : tr("Stays in this list after the app closes, with its settings."));
    if (row.pinned) {
      if (button(tr("Remove from list##appunkeep"), Variant::normal, "trash", false, kAudioControlW, 26))
        store.set_config(audio_pin_patch(row.key, false));
    } else if (button(tr("Keep in list##appkeep"), Variant::normal, "plus", false, kAudioControlW, 26)) {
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
  begin_row(tr("Not recorded"), tr("Apps you chose not to record."), pal().muted);
  if (button(tr("Record all##recordall"), Variant::ghost, "undo", false, 0, 26))
    store.set_config(audio_restore_excluded_patch(store.config["audio_app_prefs"]));
  end_row();
  ImGui::Indent(px(16));
  for (const Json& item : removed.items()) {
    const std::string key = item["key"].as_string();
    const std::string name = item["name"].as_string();
    ImGui::PushID(key.c_str());
    begin_row(name.empty() ? key : name);
    if (icon_button("##bringback", "undo", tr("Record again"), false, 28, 14)) store.set_config(audio_bring_back_patch(key));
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
      if (!block.empty()) store.toast(UiToast::error, tr("Source not enabled"), block);
      else set_audio_sources(env, audio_sources_with_field(latest, sid, "enabled", Json(true)));
    }
  }
  tooltip(enabled ? tr("Turn this source off") : !enable_block.empty() ? enable_block : tr("Turn this source on"));
  audio_trail_slot();  // the switch ends where the rows below end
  end_row();

  ImGui::Dummy(ImVec2(0, px(2)));
  ImGui::Indent(px(16));
  ImGui::PushID("volume");
  begin_row(tr("Volume"), tr("Applied when you let go."));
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
          kind == "input" ? tr("Shared microphone track") : tr("Shared desktop track"),
          tr("Track 4 (Game)"), per_system(tr("Track 5 (App)"), tr("Track 5 (Separate app)")), tr("Track 6 (Backup)")};
      for (int extra = 7; extra <= kMixerLastDeviceTrack; ++extra) labels.push_back(trf("Track {n}", {{"n", std::to_string(extra)}}));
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
      begin_row(tr("Recording track"),
                tr("A device on its own track still feeds the mix. Game or a separate app goes through Desktop sounds "
                "while its slot is in use. Using track 6 turns off the backup copy."));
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
    begin_row(tr("Device"), kind == "output" ? tr("The speakers or headset you listen on. Changing it restarts capture.")
                                         : tr("The microphone to record. Changing it restarts capture."));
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
                    panel.devices_loading ? tr("Reading the devices\xE2\x80\xA6") : tr("Refresh audio devices"),
                    panel.devices_loading, kAudioTrailW, 13))
      refresh_audio_devices(env);
    end_row();
    ImGui::PopID();
  } else if (kind == "app") {
    ImGui::PushID("app");
    begin_row(tr("Application"), tr("Change this source to another running application. It keeps its level, mute and track."));
    if (button((program_name(source["exe"].as_string()) + "##sourceappchange").c_str(), Variant::normal, "edit",
               !source_lock.empty(), kAudioControlW, 26)) {
      panel.picking_audio_app = true;
      panel.audio_replace_source = sid;
      panel.audio_picked.clear();
      panel.audio_search.clear();
      panel.audio_programs_first = panel.audio_programs.is_null();
    }
    tooltip(source_lock.empty() ? tr("Pick another application") : source_lock);
    audio_trail_slot();
    end_row();
    ImGui::PopID();
  }

  if (kind == "input") {
    ImGui::PushID("threshold");
    const int threshold = audio_source_threshold_db(source);
    begin_row(tr("Noise cancelling"),tr("Cuts the quiet sounds around you, like fans and keys, while you are not talking. Higher cuts more."));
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
    begin_row(tr("Mic boost"), tr("Makes a quiet mic louder. Too much makes loud speech distort."));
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
    begin_row(tr("Mono microphone"), tr("On if the mic is only heard on the left, e.g. an XLR mic on an interface."));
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
      begin_row(tr("Noise suppression"), tr("Removes fans, keyboards and hum (RNNoise)."));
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
        const std::string title = audio_lane_other(lane) ? std::string(tr("Other audio")) : audio_lane_title(lane);
        if (lane["state"].as_string() == "failed") failed_apps.push_back(title);
        else found += (found.empty() ? "" : ", ") + title;
      }
    }
    const std::vector<std::string> excluded = audio_excluded(config["audio_app_prefs"]);
    if (!excluded.empty())
      found += (found.empty() ? "" : " \xC2\xB7 ") + trn("{n} excluded", "{n} excluded", static_cast<int64_t>(excluded.size()));
    ImGui::PushID("apps");
    begin_row(tr("Apps"), found.empty() ? audio_auto_line(auto_state) : found, pal().muted);
    end_row();
    ImGui::PopID();
    int line = 0;
    for (const std::string& title : failed_apps) {
      ImGui::PushID(++line);
      begin_row(title, tr("Not recorded \xC2\xB7 capture failed"), pal().danger);
      end_row();
      ImGui::PopID();
    }
    const std::vector<AutoWarning> uncaptured = audio_uncaptured_warnings(audio_status, 4);
    for (const AutoWarning& warning : uncaptured) {
      ImGui::PushID(++line);
      begin_row(warning.name, trf("Not recorded \xC2\xB7 {reason}", {{"reason", warning.reason}}), pal().danger);
      end_row();
      ImGui::PopID();
    }
    if (audio_uncaptured_total(audio_status) > uncaptured.size())
      note(trn("{n} more app is not recorded.", "{n} more apps are not recorded.", static_cast<int64_t>(audio_uncaptured_total(audio_status) - uncaptured.size())),
           true);
  }
  if (kind != "desktop") {
    ImGui::PushID("manage");
    begin_row(std::string());
    if (panel.audio_rename_id == sid) {
      // Renaming happens in this row, where the buttons were.
      const bool committed = text_field("##sourcerenametext", panel.audio_rename_text, kAudioControlW - 74, tr("Name"), 80);
      ImGui::SameLine(0, px(6));
      if (button(tr("Save##sourcerenamesave"), Variant::primary, nullptr, false, 68, 26) || committed) {
        const Json latest = audio_sources_of(store.config);
        set_audio_sources(env, audio_sources_with_field(latest, sid, "name", Json(panel.audio_rename_text)));
        panel.audio_rename_id.clear();
      }
      ImGui::SameLine(0, px(6));
      if (icon_button("##sourcerenamecancel", "close", tr("Cancel"), false, kAudioTrailW, 13)) panel.audio_rename_id.clear();
    } else {
      if (button(tr("Rename##sourcerename"), Variant::normal, nullptr, false, kAudioControlW / 2 - 3, 26)) {
        panel.audio_rename_id = sid;
        panel.audio_rename_text = name;
      }
      ImGui::SameLine(0, px(6));
      if (button(tr("Remove##sourceremove"), Variant::danger, nullptr, !source_lock.empty(), kAudioControlW / 2 - 3, 26)) {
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
    load(env, "devices.list", panel.devices, panel.devices_loading, Json::object(), tr("The device list did not load"));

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
  if (performance_mix) note(tr("Performance mode is on: it records one mixed track until it ends."));
  const auto seam_between_sources = [&](size_t index) {
    if (index == 0) return;
    // Between two sources: room, a full seam, room. Inside one, rows sit tight with no seam.
    ImGui::Dummy(ImVec2(0, px(5)));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(at, ImVec2(at.x + ImGui::GetContentRegionAvail().x, at.y), pal().line);
    ImGui::Dummy(ImVec2(0, px(6)));
  };

  if (panel.picking_audio_app) {
    begin_section("##audiopicker", tr("Applications"));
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
        put_text(draw, fonts().strong, font, ImVec2(x, mid - font / 2), fg, shown.c_str());
        if (tag) {
          const float tx = x + text_width(fonts().strong, shown) + px(8), tw = text_width(fonts().small, tag) + px(8);
          draw->AddRect(ImVec2(tx, mid - px(8)), ImVec2(tx + tw, mid + px(8)), picked ? pal().on_accent : pal().line);
          put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(tx + px(4), mid - fonts().small->LegacySize / 2),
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
      audio_caption("listinputs", tr("INPUTS"), list_w);
      bool outputs_started = false;
      for (const Json* source : listed) {
        const std::string kind = audio_source_kind(*source);
        if (kind != "input" && !outputs_started) {
          outputs_started = true;
          ImGui::Dummy(ImVec2(0, px(4)));
          audio_caption("listoutputs", tr("OUTPUTS"), list_w);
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
            if (pin_mark) tooltip(row.state == "closed" ? tr("Kept in the list\nNot open now") : tr("Kept in the list"));
            dot_pad = 0.0f; pin_mark = false;
          }
        if (!any) {
          const bool unsupported = audio_status["auto"]["unsupported"].as_bool();
          ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + px(30), ImGui::GetCursorScreenPos().y + px(2)));
          text(fonts().small, pal().faint, unsupported ? tr("Whole desktop only") : capturing ? tr("Apps show when they play") : tr("Apps show while recording"));
          if (unsupported) tooltip(audio_status["auto"]["error"].as_string());
          ImGui::SetCursorScreenPos(ImVec2(top.x, ImGui::GetCursorScreenPos().y + px(4)));
        }
      }
      bool any_separate = false;
      for (const GroupAppRow& row : rows) any_separate = any_separate || row.track != 3;
      if (any_separate) {
        ImGui::Dummy(ImVec2(0, px(6)));
        audio_caption("listapps", tr("SEPARATE TRACKS"), list_w, {}, false, "plus", tr("one each"));
        // Each gets its own accent bar, against Desktop's one shared tree line.
        for (const GroupAppRow& row : rows) {
          if (row.track == 3) continue;
          const ImVec2 at = ImGui::GetCursorScreenPos();
          pin_mark = row.pinned;
            dot_pad = pin_mark ? px(20) : 0.0f;
          pick("app:" + row.key, nullptr, app_label(row), app_ink(row), px(22), false, row.game ? "game" : nullptr);
          if (pin_mark) tooltip(row.state == "closed" ? tr("Kept in the list\nNot open now") : tr("Kept in the list"));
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
        pick("removed", "undo", trf("Not recorded ({n})", {{"n", std::to_string(removed.items().size())}}), pal().muted, 0.0f, false, nullptr);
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
        add_button(tr("+ In##addinput"), "input", top.x, tr("Add an input: a microphone or another device you speak into"));
        add_button(tr("+ Out##addoutput"), "output", top.x + half + gap,
                   tr("Add an output: record another speaker or headset"));
        ImGui::SetCursorScreenPos(ImVec2(top.x + (half + gap) * 2, foot_y));
        if (button(tr("+ App##addkeptapp"), Variant::normal, nullptr, false, unpx(half), 26)) {
          panel.audio_keep_pick = true;
          panel.picking_audio_app = true;
          panel.audio_replace_source.clear();
          panel.audio_picked.clear();
          panel.audio_search.clear();
          panel.audio_programs_first = panel.audio_programs.is_null();
        }
        tooltip(tr("Keep a program listed, even when it isn't open"));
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
      group("##audiovoice", tr("Voice"), 0, voices);
      group("##audiosound", tr("Sound"), voices, ordered.size());
      if (sources.items().empty()) note(tr("No audio sources yet. Add one to record sound."));

      // Add sits under the groups, the width of the page, as the mixer's own add tile does.
      bool can_add = false;
      for (const std::string& kind : audio_source_menu_kinds()) {
        if (source_lock.empty() && audio_source_add_block_reason(sources, kind).empty()) can_add = true;
      }
      ImGui::Dummy(ImVec2(0, px(6)));
      if (button(tr("Add source##addaudiosource"), Variant::normal, "plus", !can_add, unpx(ImGui::GetContentRegionAvail().x), 32)) {
        panel.audio_add_kind.clear();
        ImGui::OpenPopup("##audiosourceadd");
      }
      tooltip(source_lock.empty() ? (can_add ? tr("A microphone, an output device, an application, the current game or Automatic applications.")
                                             : tr("No more sources can be added. Remove or turn one off first."))
                                  : source_lock);
      draw_audio_source_add_popup(env, source_lock);
    }
  }

  ImGui::Dummy(ImVec2(0, px(6)));
  if (advanced("##audioadvanced", tr("Advanced"), panel.advanced.audio)) {
    begin_section("##audioadv", "");
    if (group_mode) {
      const std::string spare_word = audio_spare_word(audio_status["auto"]["spare"]);
      // The backup copy only shows when it is down: that is the one case with something to act on.
      if (spare_word == "Unavailable") {
        const std::string spare_error = audio_status["auto"]["spare"]["error"].as_string();
        begin_row(tr("Backup copy"), spare_error.empty() ? spare_word : spare_word + ": " + spare_error, pal().danger, 0, std::string());
        ImGui::Dummy(ImVec2(0, 0));
        end_row();
        ImGui::Dummy(ImVec2(0, px(6)));
      }
    } else if (!sources.items().empty()) {
      text(fonts().small, pal().muted, tr("Tracks"));
      text_wrapped(fonts().small, pal().faint, audio_tracks_note(), ImGui::GetContentRegionAvail().x);
      ImGui::Dummy(ImVec2(0, px(4)));
      for (const Json& source : sources.items()) {
        ImGui::PushID(audio_source_id(source).c_str());
        const AudioSourceState state = audio_source_state_for(audio_status, source);
        // The detail (why a source shares a track, what an output device already carries) waits on hover.
        const std::string detail =
            audio_source_routing_line(source, state, sources) + (state.warning.empty() ? "" : "\n\n" + state.warning);
        if (!audio_source_routing_supported(source)) {
          begin_row(audio_source_settings_name(source), detail, 0, 0, tr("Tracks 3-6, one per app"));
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
    begin_row(tr("Audio quality"), tr("Changing audio quality restarts the buffer. It cannot change while a recording runs."));
    {
      int bitrate = static_cast<int>(config["audio_bitrate_kbps"].as_int(160));
      if (int_select("##audiobitrate", bitrate, {96, 128, 160, 192, 256, 320}, [](int v) { return trf("{n} kbps", {{"n", std::to_string(v)}}); })) {
        set(env, "audio_bitrate_kbps", Json(bitrate));
      }
    }
    end_row();
    if (status["recording"].as_bool()) note(tr("A recording is running: audio quality changes after it ends."), true);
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
  tooltip(tr("Read Timeline storage again."));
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
  begin_row(tr("On disk"), tr("The Timeline's own store, listed under timeline in the panel. It has its own budget, separate from "
                       "clips and recordings, and a clip you save from it is a copy."));
  const float action_w = 132;  // Delete all keeps the same right seam as the bin-only session buttons
  if (has_sessions) {
    const bool all_armed = timeline_store_erase_all_asked &&
                           static_cast<int32_t>(env.now_ms - timeline_store_erase_all_asked_until) < 0;
    if (button(all_armed ? tr("Delete all?") : tr("Delete all"), all_armed ? Variant::danger : Variant::normal, "trash", false,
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
            store.toast(UiToast::error, tr("The footage was not erased"), error);
            return;
          }
          const std::vector<Json>& failed = reply["failed"].items();
          if (!failed.empty()) {
            store.toast(UiToast::error, tr("Some footage was not erased"), failed.front()["error"].as_string());
          }
        });
      }
    }
    tooltip(all_armed ? tr("Press again to erase every Timeline session from the disk. It cannot be undone.")
                      : tr("Erase every Timeline session from the disk."));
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
    text(fonts().small, pal().muted, tr("Nothing on the disk yet. Turn Timeline on under Capture and it starts recording."));
    return;
  }
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  for (const Json& session : sessions) {
    const std::string id = session["id"].as_string();
    ImGui::PushID(id.c_str());
    begin_row(format_when(session["started_at"].as_int(), now),
              format_bytes(session["bytes"].as_double()) + " \xC2\xB7 " +
                  trn("{n} chunk", "{n} chunks", session["published_chunks"].as_int()),
              pal().muted);
    const bool armed = timeline_store_erase_asked == id &&
                       static_cast<int32_t>(env.now_ms - timeline_store_erase_asked_until) < 0;
    if (icon_button("##erase_session", "trash",
                    armed ? tr("Press again to erase this session from the disk. It cannot be undone.")
                          : tr("Erase this session from the disk."),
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
        env.store.attempt("timeline.erase", args, tr("The footage was not erased"),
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
    if (value.is_bool()) return std::string(value.as_bool() ? tr("on") : tr("off"));
    if (!value.is_string()) return value.dump();
    const std::string text = value.as_string();
    if (std::strcmp(key, "preset") == 0 && family == "amf") {
      if (text == "speed") return std::string(tr("Fast"));
      if (text == "balanced") return std::string(tr("Balanced"));
      if (text == "quality") return std::string(tr("Sharper"));
      if (text == "highQuality") return std::string(tr("Sharpest"));
    }
    if (std::strcmp(key, "multipass") == 0) {
      if (text == "disabled") return std::string(tr("off"));
      if (text == "qres") return std::string(tr("quarter resolution"));
      if (text == "fullres") return std::string(tr("full resolution"));
    }
    return text;
  };
  return trf("{label} {value} instead of {chosen}", {{"label", std::string(label)}, {"value", words((*property)["value"])}, {"chosen", words(*chosen)}});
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
  static const char* const words[] = {N_("Fastest"), N_("Faster"), N_("Fast"), N_("Medium"), N_("Slow"), N_("Slower"), N_("Slowest")};
  if (value.size() == 2 && value[0] == 'p' && value[1] >= '1' && value[1] <= '7') {
    return std::string(tr(words[value[1] - '1'])) + " (" + value + ")";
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
  const std::string locked_hint = tr("Performance mode is on, so this is locked. Turn it off to change it.");
  // The Advanced rows belong to Custom. While a preset is chosen they are disabled, and each hint says why.
  bool advanced_rows = false;
  bool advanced_locked = false;
  // A disabled row still shows its hint (the row itself is hovered), so the reason is appended there instead of in a
  // second card over the same rows.
  const auto lock_hint = [&](std::string hint) {
    if (advanced_rows && advanced_locked) hint += std::string(" ") + tr("Pick Custom in Preset to change this.");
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
  note(tr("Changing the picture, the codec or the quality restarts the encoder and empties the buffer."));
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
  begin_section("##preset", tr("Quality"));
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
    begin_row(tr("Preset"), lock_hint(chosen == 4 ? tr("Your own bitrate and effort. Pick a preset to go back.")
                                     : tr("Quality, bitrate and encoder effort in one choice.")));
    if (segmented("##videopreset", {quality_label("low"), quality_label("standard"), quality_label("high"), quality_label("highest"), quality_label("custom")}, chosen, 0.0f, 28.0f, nullptr, 12.0f,
                  {tr("Smallest clips and the least memory."),
                   tr("Clean in most games, a little soft in fast motion."),
                   tr("The default: sharp in fast motion, at a sensible size."),
                   tr("For editing later: the finest detail and the largest clips."),
                   tr("Your own bitrate and effort.")})) {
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
      begin_row(tr("Bitrate"), lock_hint(tr("The most the encoder may spend on a busy scene. The picture runs at High.")));
      int mbps = std::max(1, static_cast<int>(std::lround(current_kbps / 1000.0)));
      if (slider_commit("##peakrate", mbps, 2, 200, trf("{n} Mbps", {{"n", "%d"}}).c_str(), 140)) {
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
      note(trf("BuffrX lowered quality to keep every frame. Your clips keep their resolution and length. Running at {n} fps now.", {{"n", std::to_string(running_fps)}}));
      if (button(tr("Try full quality again##resetstep"), Variant::normal, nullptr, false, 0, 32)) {
        Json patch = Json::object();
        patch.set("encoder_speed_step", Json(0));
        env.store.set_config(patch);
        panel.encoder = Json();
      }
    }
    if (const int fallback = static_cast<int>(status["encoder_control"]["fallback"].as_int(0)); fallback > 0) {
      note(fallback >= 3 ? tr("The encoder you chose kept failing, so BuffrX records on the processor.")
                         : tr("The encoder you chose kept failing, so BuffrX uses another one."));
      if (button(tr("Try my encoder again##resetladder"), Variant::normal, nullptr, false, 0, 32)) {
        Json patch = Json::object();
        patch.set("encoder_speed_step", Json(0));
        env.store.set_config(patch);
        panel.encoder = Json();
      }
    }
    // The encoder falling behind is the one thing here that makes clips stutter while the game is smooth.
    if (status["stats"]["encoder_behind"].as_bool(false)) {
      const int percent = static_cast<int>(std::lround(status["stats"]["encoder_ratio"].as_double(1.0) * 100.0));
      const std::string behind = trf("Only {n} of every 100 frames are reaching your clips, so they play too fast.", {{"n", std::to_string(percent)}});
      const int lower_fps = fps > 60 ? 60 : 30;
      auto use_lower_rate = [&] {
        if (button((trf("Use {n} fps##lowerrate", {{"n", std::to_string(lower_fps)}})).c_str(), Variant::primary, nullptr, false, 0, 32)) {
          set(env, "capture_fps", Json(lower_fps));
          panel.encoder = Json();
        }
      };
      if (speed_step < speed_levels) {
        note(behind + " " + tr("BuffrX is lowering quality by itself to fix it."), true);
      } else if (locked_by_performance) {
        note(behind + " " + tr("Performance mode already uses the lightest settings, so the frame rate is what is left."), true);
        if (fps > 30) use_lower_rate();
      } else {
        note(behind + " " + tr("Quality is already as low as it goes, so the frame rate is what is left."), true);
        if (fps > 30) use_lower_rate();
      }
    }
  }
  end_section();
  if (locked_by_performance) ImGui::EndDisabled();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##picture", tr("Picture"));
  if (locked_by_performance) ImGui::BeginDisabled();
  begin_row(tr("Resolution"), lock_hint(tr("Native keeps every pixel; lower sizes make smaller clips. The width follows your screen. Performance mode records at most 1080p.")));
  {
    // Performance mode owns the picture: the row shows what it runs, not the stored choice it is not using.
    const int out_height =
        locked_by_performance ? (status["performance"]["height"].as_int(1080) == 720 ? 720 : 1080) : config["output_width"].as_int() > 0 ? static_cast<int>(config["output_height"].as_int()) : 0;
    const int heights[4] = {0, 1440, 1080, 720};
    int selected = 0;
    for (int i = 0; i < 4; ++i) {
      if (heights[i] == out_height) selected = i;
    }
    if (select("##resolution", {tr("Native"), "1440p", "1080p", "720p"}, selected, 160)) {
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
  begin_row(tr("Frame rate"), lock_hint(tr("Higher is smoother and costs more of the encoder. Performance mode runs at most 60 fps.")));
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
  begin_row(tr("Codec"), lock_hint(tr("A preset's rate follows the codec. A custom rate is carried across at the same picture.")));
  {
    const char* codecs[3] = {"h264", "hevc", "av1"};
    int selected = 0;
    for (int i = 0; i < 3; ++i) {
      if (codec == codecs[i]) selected = i;
    }
    // A codec this PC has no hardware encoder for (H.264 always has the CPU one) is shown grey with the reason, never swapped silently.
    const Json& hardware = std::as_const(panel.encoder)["hardware"];
    std::vector<bool> unavailable(3, false);
    std::vector<std::string> codec_hints = {tr("Most compatible"), tr("Smaller files"), tr("Smallest files")};
    if (hardware["available_codecs"].is_array()) {
      const std::string label[3] = {"H.264", "HEVC", "AV1"};
      for (int i = 1; i < 3; ++i) {
        bool present = false;
        for (const Json& have : hardware["available_codecs"].items()) present = present || have.as_string() == codecs[i];
        unavailable[static_cast<size_t>(i)] = !present;
        if (!present) codec_hints[static_cast<size_t>(i)] = trf("This GPU has no {codec} encoder", {{"codec", label[i]}});
      }
    }
    if (const std::string locked = hardware["h264_locked"].as_string(); !locked.empty()) {
      unavailable[0] = true;
      codec_hints[0] = tr_message(locked);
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
      begin_row(tr("Dynamic range"));
      end_row();
      note(tr("This display does not support HDR."));
    } else {
      begin_row(tr("Dynamic range"), lock_hint(tr("Changing this restarts the buffer. If a 10-bit SDR game looks too bright "
                                           "with Windows HDR on, use Window capture for that game.")));
      int choice = hdr_choice_index(dynamic_range);
      if (segmented("##dynamicrange", {"SDR", tr("Auto"), "HDR"}, choice, 0.0f, 28.0f, nullptr, 12.0f,
                    {tr("Convert HDR highlights to SDR for sharing and playback on standard screens."),
                     per_system(tr("HDR when the screen you capture has Windows HDR on, SDR otherwise. A switch restarts the buffer."),
                                tr("HDR when the screen you capture is in HDR, SDR otherwise. A switch restarts the buffer.")),
                     per_system(tr("Keep HDR highlights in 10-bit HEVC or AV1. Turn on Windows HDR on the screen you capture."),
                                tr("Keep HDR highlights in 10-bit HEVC or AV1. Turn on HDR on the screen you capture."))})) {
        set(env, "dynamic_range", Json(hdr_choice_value(choice)));
        panel.encoder = Json();
      }
      end_row();
      const bool codec_note = hdr_needs_codec_note(dynamic_range, codec);
      if (codec_note) {
        note(tr("HDR needs HEVC or AV1. With H.264 BuffrX records SDR."), true);
        if (button(tr("Use HEVC##hdrcodec"), Variant::normal, nullptr, false, 0, 32)) {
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
    std::string state = trf(status["asleep"].as_bool() ? N_("Next: {encoder}") : N_("Running: {encoder}"), {{"encoder", encoder_name(shown_encoder)}});
    const Json& card = std::as_const(panel.encoder)["hardware"];
    if (card.is_object() && !card["gpu"].as_string().empty()) {
      std::string codecs_text;
      for (const Json& have : card["codecs"].items()) {
        const std::string id = have.as_string();
        codecs_text += (codecs_text.empty() ? "" : " \xC2\xB7 ") + std::string(id == "av1" ? "AV1" : id == "hevc" ? "HEVC" : "H.264");
      }
      if (codecs_text.empty()) codecs_text = tr("no hardware encoder");
      state += "\n" + card["gpu"].as_string() + ": " + codecs_text;
      for (const Json& note : card["driver_notes"].items()) {
        const std::string message = note["message"].as_string();
        if (!message.empty()) state += "\n" + tr_message(message);
      }
      // AMD lowers the preset at init when its driver says the card cannot keep up, and says so only in its own log block.
      const std::string asked = card["asked_preset"].as_string();
      const std::string reported = card["reported_preset"].as_string();
      if (std::as_const(panel.encoder)["family"].as_string() == "amf" && card["running_id"].as_string() == shown_encoder &&
          !asked.empty() && !reported.empty() && lower_ascii(asked) != lower_ascii(reported)) {
        state += "\n" + trf("Preset {reported} (the driver lowered it from {asked})", {{"reported", reported}, {"asked", asked}});
      }
    }
    begin_row(tr("Encoder"), state, pal().faint);
  }
  {
    // The engine's vendor names. AMD's own runtime is a Windows one: on Linux its cards encode through VA-API.
#ifdef _WIN32
    const char* encoders[5] = {"auto", "nvenc", "amf", "qsv", "software"};
    const char* second = "AMD AMF";
#else
    const char* encoders[5] = {"auto", "nvenc", "vaapi", "qsv", "software"};
    const char* second = tr("VA-API (AMD, Intel)");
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
        if (missing[static_cast<size_t>(i)]) vendor_hints[static_cast<size_t>(i)] = tr("Not detected on this PC");
      }
    }
    if (select("##encoderchoice", {tr("Automatic"), "NVIDIA NVENC", second, "Intel Quick Sync", tr("CPU (x264)")}, selected, 260, false,
               vendor_hints, false, {}, false, missing)) {
      set(env, "encoder", Json(encoders[selected]));
      panel.encoder = Json();
    }
    tooltip(lock_hint(tr("Automatic picks your GPU's encoder and falls back to the CPU if it cannot start.")));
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
  begin_section("##encoderadv", tr("Advanced"));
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
      begin_row(tr("Encoder effort"), lock_hint(tr("How hard the encoder works. The pointer picks a row's own line.")));
      if (segmented("##encodermode", {tr("Auto"), tr("Fast"), tr("Balanced"), tr("Maximum"), tr("Custom")}, selected, 0.0f, 28.0f, nullptr, 12.0f,
                    {steps_down ? tr("Follows your quality level, and steps down by itself if your GPU cannot keep up.")
                                 : tr("Follows your quality level."),
                     tr("Lightest on your GPU: a little softer, the most room for the game."),
                     tr("The usual balance of quality and GPU use."),
                     tr("The most effort, for GPUs with room to spare. A busy game can make it drop frames."),
                     tr("Your own settings below. Pick another effort to go back.")})) {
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
      note(tr("The encoder's own settings could not be read."), true);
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
        begin_row(tr("Speed"), lock_hint(tr("How hard the encoder works on each frame. Slower is a little sharper and uses more of the GPU.")));
        curated_list_row(env, shown, [&](const std::string& value) {
          if (family == "nvenc") return preset_words(value);
          if (value == "speed") return std::string(tr("Fast"));
          if (value == "balanced") return std::string(tr("Balanced"));
          if (value == "quality") return std::string(tr("Sharper"));
          if (value == "highQuality") return std::string(tr("Sharpest"));
          return std::string();
        });
        end_row();
      }
      const Json* multipass = encoder_property(panel, "multipass");
      const Json* multipass_choice = chosen_value(panel, "multipass");
      if (multipass && multipass_choice && (*multipass)["options"].is_array()) {
        Json shown = *multipass;
        shown.set("value", *multipass_choice);
        begin_row(tr("Multipass"), lock_hint(tr("A second look at each frame: a little sharper for a little more GPU.")));
        curated_list_row(env, shown, [](const std::string& value) {
          return value == "disabled" ? std::string(tr("Off")) : value == "qres" ? std::string(tr("Quarter resolution"))
                                     : value == "fullres" ? std::string(tr("Full resolution")) : std::string();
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
      choice_switch("lookahead", tr("Look-ahead"), lock_hint(tr("Looks ahead to spend bits where the motion is. Costs GPU and adds a little delay.")));
      choice_switch("adaptive_quantization", tr("Adaptive quantization"), lock_hint(tr("Gives the hard parts of the picture more bits. Costs a little GPU.")));
      // Where the encoder lists it (some AMD cards): extra GPU work per frame.
      choice_switch("pre_analysis", tr("Pre-analysis"), lock_hint(tr("Looks at each frame before encoding it, for a sharper picture. Costs extra GPU work.")));
      // The rows that the speed relief runs lighter than the person chose, said once in plain words. Changing a row starts
      // the relief from full speed again (commands.cpp), so this is what runs now, not a promise it keeps.
      const std::pair<const char*, const char*> relief_rows[] = {
          {"preset", tr("Speed")}, {"target_usage", tr("Speed")}, {"multipass", tr("Multipass")}, {"lookahead", tr("Look-ahead")},
          {"adaptive_quantization", tr("Adaptive quantization")}, {"pre_analysis", tr("Pre-analysis")}};
      std::string lighter;
      for (const auto& [key, label] : relief_rows) {
        const std::string difference = relief_difference(panel, key, label);
        if (!difference.empty()) lighter += (lighter.empty() ? "" : ", ") + difference;
      }
      if (!lighter.empty()) {
        note(trf("While the GPU is behind, BuffrX runs lighter than your settings: {lighter}. Your settings stay saved. Changing a row starts the relief again from your settings, and it steps down again if the GPU is still behind.", {{"lighter", lighter}}));
      }
      // No Tuning row: NVENC always runs its high-quality tune (obs_host.cpp). Ultra high quality is far heavier and the
      // low-latency tunes cost 5-55% more bits for the same picture, so there is nothing to choose.
    }
    begin_row(tr("File format"), lock_hint(tr("MP4 plays in Discord, browsers and phones. MKV survives a crash mid-recording.")));
    {
      int selected = config["container"].as_string("mp4") == "mkv" ? 1 : 0;
      if (segmented("##container", {"MP4", "MKV"}, selected)) set(env, "container", Json(selected ? "mkv" : "mp4"));
    }
    end_row();
    if (config["output_width"].as_int(0) > 0) {
      begin_row(tr("Scaling"), lock_hint(tr("How the picture is shrunk to a smaller size. Sharper costs a little more GPU.")));
      {
        const std::string filter = locked_by_performance ? PerformancePlan{}.scale_filter : config["scale_filter"].as_string("bicubic");
        int selected = filter == "lanczos" ? 0 : filter == "bilinear" ? 2 : 1;
        if (select("##scalefilter", {tr("Sharp (Lanczos)"), tr("Balanced (Bicubic)"), tr("Fast (Bilinear)")}, selected, 240)) {
          set(env, "scale_filter", Json(selected == 0 ? "lanczos" : selected == 2 ? "bilinear" : "bicubic"));
        }
      }
      end_row();
    }
    if (mode == "custom") {
      ImGui::Dummy(ImVec2(0, px(4)));
      if (button(tr("Back to Auto##resetencoder"), Variant::ghost, "undo", false, 0, 28)) {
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
  begin_pane("##performance", tr("Performance mode"), ImVec2(-1, 0), false, std::string(), 0, false, 13.0f, true);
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
  if (mode_games && !active) state.push_back(tr("Waiting for a listed game."));
  else if (active && reason == "always") state.push_back(tr("On in every game."));
  else if (active && !detected_name.empty()) state.push_back(trf("On now for {detected}.", {{"detected", detected_display}}));
  else if (active) state.push_back(tr("On now."));
  if (deferred) state.push_back(tr("Turns off when the recording ends."));
  if (mode_games && !auto_capture) state.push_back(tr("Automatic mode needs Games + display or Games only in Capture."));

  // Row 1 â€” When to use. The strip is the row's control; its seam hugs its own left edge. The pane's own
  // padding leaves less over the row than the gap under it, so one Dummy levels the two.
  ImGui::Dummy(ImVec2(0, px(9)));
  const float strip_pad = px(20), strip_h = px(30);
  float strip_w = 0.0f;
  for (const char* item : {tr("OFF"), tr("AUTO"), tr("ON")}) strip_w += text_width(fonts().strong, item) + strip_pad * 2;
  const float when_x = ImGui::GetCursorScreenPos().x;
  const float when_top = ImGui::GetCursorScreenPos().y;
  const float when_full = ImGui::GetContentRegionAvail().x;
  const float when_left = when_full - strip_w - px(24) - px(18);
  const float when_left_bottom =
      words(tr("When to use"), performance_mixes_down(config["mixer_enabled"].as_bool(), config["audio_capture_mode"].as_string("desktop"))
                               ? tr("Records at most 1080p at 60 fps with the lightest encoder settings and one mixed audio track.")
                               : tr("Records at most 1080p at 60 fps with the lightest encoder settings. Your audio tracks stay as you set them."), when_left, state);
  // Centred on the words beside it, so a shorter strip does not hang from the row's top.
  const float strip_y = when_top + std::max(0.0f, (when_left_bottom - when_top - strip_h) * 0.5f);
  ImGui::SetCursorScreenPos(ImVec2(when_x + when_full - strip_w, strip_y));
  int choice = perf_when == "games" ? 1 : perf_when == "always" ? 2 : 0;
  const bool mode_locked = !env.store.connected || rebuilding || recording;
  if (mode_locked) ImGui::BeginDisabled();
  if (segmented("##performance_when", {tr("OFF"), tr("AUTO"), tr("ON")}, choice, 0, 30, nullptr, 20,
                {tr("Never turns on by itself."), tr("On while a game in your list runs."), tr("On for every game.")})) {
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
    if (button((trf("ADD {detected}##performance_detected", {{"detected", detected_display}})).c_str(), Variant::normal, nullptr, false, 0, 28)) {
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
    browse_program(store, tr("Choose the game's executable"), add_by_path);
  };

  // Row 2 â€” the games. The count is the row's label and its description reads under it, as in row 1.
  const float games_full = ImGui::GetContentRegionAvail().x;
  words(trf("Games ({n})", {{"n", std::to_string(listed.size())}}),
        tr("Performance mode turns on automatically for these games."), games_full, {});
  ImGui::Dummy(ImVec2(0, px(19)));

  if (listed.empty()) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(14), px(14)));
    ImGui::BeginChild("##performance_empty", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    const float inner = ImGui::GetContentRegionAvail().x;
    const char* empty_title = tr("No games yet");
    const char* empty_hint = per_system(tr("Choose the game's .exe file in Explorer. It turns Performance mode on while that game runs."),
                                        tr("Choose the game's program file. It turns Performance mode on while that game runs."));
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
    if (button(tr("ADD GAME##performance_empty_add"), Variant::primary, nullptr, !env.store.connected, 178, 34)) {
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
                          (running ? text_width(fonts().small, tr("RUNNING")) + ImGui::GetStyle().ItemSpacing.x : 0.0f);
      text_ellipsis(fonts().body, pal().ink, display,
                    std::max(px(48), ImGui::GetContentRegionAvail().x - right));
      if (running) {
        ImGui::SameLine();
        text(fonts().small, pal().accent, tr("RUNNING"));
      }
      ImGui::SameLine();
      if (icon_button("##removeperf", "trash", trf("Stop using Performance mode for {display}", {{"display", display}}), false, row_h, row_h)) {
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
      words(tr("Add a game"), per_system(tr("Type its name, or browse to its .exe."), tr("Type its name, or browse to its file.")), add_left, {});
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
  if (button(tr("Browse##performance_browse"), Variant::normal, "folder", !env.store.connected, unpx(add_browse), 30)) pick_game();
  tooltip(per_system(tr("Pick the game's .exe in Explorer"), tr("Pick the game's program file")));
  ImGui::SameLine(0, px(10));
  const bool can_add = !typed.empty() && !duplicate;
  if (button(tr("ADD##performance_add_button"), Variant::normal, nullptr, !can_add, unpx(add_button), 30) &&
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
    note(tr("Already in the list."), true);
  }
  if (active) {
    ImGui::Dummy(ImVec2(0, px(6)));
    // In the words column, never across the seam: the line is short enough to stay under the description.
    ImGui::SetCursorScreenPos(ImVec2(add_x, ImGui::GetCursorScreenPos().y));
    text_wrapped(fonts().small, pal().muted, tr("Your own settings come back when it stops."), add_left);
  }
  ImGui::PopStyleVar();  // this pane's rows
  ImGui::PopStyleVar();  // begin_section's own, which this card replaced
  end_pane();

}

// ---------------------------------------------------------------- profiles

void profiles_section(ViewEnv& env) {
  UiStore& store = env.store;
  PanelState& panel = env.panel;
  const Palette& p = pal();
  note(tr("Switch profiles with 1-4 in the top bar, or LT / RT on a controller."));
  ImGui::Dummy(ImVec2(0, px(6)));
  auto reload = [&store](const Json&) {
    store.refresh_profiles();
    store.refresh_config();
  };
  const int active = static_cast<int>(store.config["active_profile"].as_int(-1));
  const float control_h = 26.0f;

  for (const UiProfile& profile : store.profiles) {
    ImGui::PushID(profile.index);
    const bool on = profile.index == active;
    const std::string digit = std::to_string(profile.index + 1);
    const std::string fallback_name = trf("Profile {digit}", {{"digit", digit}});
    std::string& draft = panel.profile_name_draft[profile.index];
    if (draft.empty() && !ImGui::IsAnyItemActive()) draft = profile.name.empty() ? fallback_name : profile.name;
    const std::string section_id = "##profile_card_" + digit;
    // Active profile wears BuffrX's 2 px Omarchy accent border and an "ACTIVE" tag in its top seam.
    // No top-left border title: the slot badge and inline profile name inside already identify it.
    begin_pane(section_id.c_str(), "", ImVec2(-1, 0), on, on ? std::string(tr("active")) : std::string(), 0, false, 9.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), px(4)));

    auto update_patch = [&](Json patch) {
      Json args = Json::object();
      args.set("index", Json(profile.index));
      args.set("patch", std::move(patch));
      store.attempt("profiles.update", args, tr("Not changed"), reload);
    };
    auto update_key = [&](const char* key, Json value) {
      Json patch = Json::object();
      patch.set(key, std::move(value));
      update_patch(std::move(patch));
    };

    const float card_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* draw = ImGui::GetWindowDrawList();

    // ---- Row 1: Slot badge + seamless inline title + flush-right actions ----
    const ImVec2 head_pos = ImGui::GetCursorScreenPos();
    const float side = px(control_h);
    const float action_btn_w = px(on ? 112.0f : 82.0f);
    const float action_total = action_btn_w + px(6) + side;
    const float name_x = head_pos.x + side + px(10);
    const float name_w = std::max(px(120), card_w - side - px(20) - action_total);

    // Slot badge
    draw->AddRectFilled(head_pos, ImVec2(head_pos.x + side, head_pos.y + side), on ? p.accent : p.raised);
    if (!on) draw->AddRect(head_pos, ImVec2(head_pos.x + side, head_pos.y + side), p.line_strong);
    put_text(draw, fonts().strong, fonts().strong->LegacySize,
                  ImVec2(head_pos.x + (side - text_width(fonts().strong, digit)) / 2,
                         head_pos.y + (side - fonts().strong->LegacySize) / 2),
                  on ? p.on_accent : p.muted, digit.c_str());

    // Flat inline editable profile title (blends into the card until hovered/active).
    ImGui::SetCursorScreenPos(ImVec2(name_x, head_pos.y));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        ImVec2(px(6), (side - fonts().strong->LegacySize) * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, with_alpha(p.canvas, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, with_alpha(p.raised, 0.65f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, p.canvas);
    ImGui::PushStyleColor(ImGuiCol_Border, with_alpha(p.line, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushFont(fonts().strong);
    ImGui::SetNextItemWidth(name_w);
    if (draft.size() > 32) draft.resize(32);
    const bool enter_name = ImGui::InputTextWithHint("##pname", fallback_name.c_str(), &draft, ImGuiInputTextFlags_EnterReturnsTrue);
    const bool name_active = ImGui::IsItemActive();
    const bool name_hovered = ImGui::IsItemHovered();
    const bool name_committed = enter_name || ImGui::IsItemDeactivatedAfterEdit();
    const ImVec2 nmin = ImGui::GetItemRectMin(), nmax = ImGui::GetItemRectMax();
    if (name_active) {
      draw->AddRect(nmin, nmax, p.accent, 0.0f, 0, px(1.5f));
    } else if (name_hovered) {
      draw->AddLine(ImVec2(nmin.x + px(4), nmax.y - 1), ImVec2(nmax.x - px(4), nmax.y - 1), p.line_strong);
    }
    ImGui::PopFont();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
    if (name_hovered && !name_active) tooltip(tr("Click to rename this profile"));
    if (name_committed) {
      std::string trimmed = draft;
      while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
      while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
      if (trimmed != profile.name) {
        Json args = Json::object();
        args.set("index", Json(profile.index));
        args.set("name", Json(trimmed));
        store.attempt("profiles.update", args, tr("Profile name not saved"), reload);
      }
    }

    // Flush-right actions: Save current / Apply + Remove.
    ImGui::SetCursorScreenPos(ImVec2(head_pos.x + card_w - action_total, head_pos.y));
    Json index_args = Json::object();
    index_args.set("index", Json(profile.index));
    if (on) {
      if (button(tr("Save current##profile"), Variant::normal, nullptr, false, unpx(action_btn_w), control_h)) {
        store.attempt("profiles.save", index_args, tr("Not saved"), reload);
      }
      tooltip(tr("Snapshot your current capture settings into this profile"));
    } else {
      if (button(tr("Apply##profile"), Variant::primary, nullptr, false, unpx(action_btn_w), control_h)) {
        store.attempt("profiles.apply", index_args, tr("Not applied"), reload);
      }
    }
    ImGui::SameLine(0, px(6));
    if (icon_button("##remove", "trash",
                    on ? tr("Switch to another profile before removing") : tr("Remove profile"),
                    false, control_h, 13, !on && store.profiles.size() > 1, false)) {
      if (!on && store.profiles.size() > 1) {
        panel.profile_name_draft.clear();
        store.attempt("profiles.remove", index_args, tr("Not removed"), reload);
      }
    }

    // ---- Row 2: Compact seamed 4-cell spec strip (tight height, pixel-aligned headings & selects) ----
    const ImVec2 strip_min(head_pos.x, head_pos.y + side + px(8));
    const float strip_h = px(36);
    const ImVec2 strip_max(strip_min.x + card_w, strip_min.y + strip_h);
    draw->AddRectFilled(strip_min, strip_max, p.canvas);
    const float cell_w = card_w / 4.0f;

    auto spec_cell = [&](int col, const char* heading, const std::function<void(float inner_w)>& draw_select) {
      const float x0 = std::floor(strip_min.x + col * cell_w);
      const float x1 = col == 3 ? strip_max.x : std::floor(strip_min.x + (col + 1) * cell_w);
      const float cw = x1 - x0;
      if (col > 0) draw->AddLine(ImVec2(x0, strip_min.y + px(5)), ImVec2(x0, strip_max.y - px(5)), p.line, 1.0f);
      put_text(draw, fonts().label, fonts().label->LegacySize, ImVec2(x0 + px(8), strip_min.y + px(4)), p.muted, heading);
      ImGui::SetCursorScreenPos(ImVec2(x0 + px(1), strip_min.y + px(16)));
      ImGui::PushFont(fonts().small);
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(7), px(1)));
      draw_select(cw - px(2));
      ImGui::PopStyleVar();
      ImGui::PopFont();
    };

    spec_cell(0, tr("buffer"), [&](float cw) {
      const std::vector<int> values = with_current({15, 30, 60, 90, 120, 180, 300, 600, 900, 1800}, profile.buffer_seconds);
      std::vector<std::string> labels;
      int selected = 0;
      for (size_t i = 0; i < values.size(); ++i) {
        labels.push_back(format_span(values[i]));
        if (values[i] == profile.buffer_seconds) selected = static_cast<int>(i);
      }
      if (select("##buffer", labels, selected, unpx(cw), false, {}, false, {}, false, {}, false, true)) {
        update_key("buffer_seconds", Json(values[static_cast<size_t>(selected)]));
      }
    });
    spec_cell(1, tr("frame rate"), [&](float cw) {
      const std::vector<int> values = with_current({30, 60, 120, 144}, profile.capture_fps);
      std::vector<std::string> labels;
      int selected = 0;
      for (size_t i = 0; i < values.size(); ++i) {
        labels.push_back(trf("{n} fps", {{"n", std::to_string(values[i])}}));
        if (values[i] == profile.capture_fps) selected = static_cast<int>(i);
      }
      if (select("##fps", labels, selected, unpx(cw), false, {}, false, {}, false, {}, false, true)) {
        update_key("capture_fps", Json(values[static_cast<size_t>(selected)]));
      }
    });
    spec_cell(2, tr("resolution"), [&](float cw) {
      const std::vector<std::pair<int, int>> sizes = {{0, 0}, {1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
      const std::vector<std::string> labels = {tr("Native"), "720p", "1080p", "1440p", "4K"};
      int chosen = 0;
      for (size_t i = 0; i < sizes.size(); ++i) {
        if (profile.output_height == sizes[i].second) chosen = static_cast<int>(i);
      }
      if (select("##res", labels, chosen, unpx(cw), false, {}, false, {}, false, {}, false, true)) {
        Json patch = Json::object();
        patch.set("output_width", Json(sizes[static_cast<size_t>(chosen)].first));
        patch.set("output_height", Json(sizes[static_cast<size_t>(chosen)].second));
        update_patch(std::move(patch));
      }
    });
    spec_cell(3, tr("quality"), [&](float cw) {
      const char* presets[5] = {"low", "standard", "high", "highest", "custom"};
      int preset = 2;
      for (int i = 0; i < 5; ++i) {
        if (profile.preset == presets[i]) preset = i;
      }
      if (select("##preset", {quality_label("low"), quality_label("standard"), quality_label("high"), quality_label("highest"), quality_label("custom")}, preset, unpx(cw), false, {}, false, {}, false, {}, false, true)) {
        Json patch = Json::object();
        patch.set("video_preset", Json(presets[preset]));
        if (preset != 4) {
          patch.set("quality", Json(presets[preset]));
          patch.set("peak_mode", Json("auto"));
        }
        update_patch(std::move(patch));
      }
    });
    draw->AddRect(strip_min, strip_max, p.line, 0.0f, 0, 1.0f);

    ImGui::SetCursorScreenPos(ImVec2(head_pos.x, strip_max.y));
    ImGui::Dummy(ImVec2(card_w, 0.0f));
    ImGui::PopStyleVar();
    end_pane(px(2));
    ImGui::Dummy(ImVec2(0, px(8)));
    ImGui::PopID();
  }

  // Full-width Omarchy dashed "+ NEW PROFILE" slot bar (matches Audio Mixer's ADD SOURCE aesthetic).
  if (store.profiles.size() < 4) {
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = px(36);
    const ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + h);
    const bool pressed = ImGui::InvisibleButton("##add_profile_slot", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = item_focus_visible();
    const float hover = anim_item(hovered || focused ? 1.0f : 0.0f, kRateHover);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (hover > 0.0f) draw->AddRectFilled(a, b, with_alpha(p.raised, hover));
    const ImU32 edge = mix(p.line_strong, p.accent, hover);
    const float dash = px(5);
    for (float t = a.x; t < b.x; t += dash * 2) {
      draw->AddLine(ImVec2(t, a.y + 0.5f), ImVec2(std::min(t + dash, b.x), a.y + 0.5f), edge);
      draw->AddLine(ImVec2(t, b.y - 0.5f), ImVec2(std::min(t + dash, b.x), b.y - 0.5f), edge);
    }
    for (float t = a.y; t < b.y; t += dash * 2) {
      draw->AddLine(ImVec2(a.x + 0.5f, t), ImVec2(a.x + 0.5f, std::min(t + dash, b.y)), edge);
      draw->AddLine(ImVec2(b.x - 0.5f, t), ImVec2(b.x - 0.5f, std::min(t + dash, b.y)), edge);
    }
    draw_focus_ring(draw, a, b, focused);
    const std::string add_text = trf("NEW PROFILE ({n} / 4)", {{"n", std::to_string(store.profiles.size())}});
    const float icon_s = px(13);
    const float content_w = icon_s + px(8) + text_width(fonts().strong, add_text);
    const float cx0 = a.x + (w - content_w) * 0.5f;
    const ImU32 ink = mix(p.muted, p.accent, hover);
    draw_icon(draw, "plus", ImVec2(cx0, a.y + (h - icon_s) * 0.5f), icon_s, ink);
    put_text(draw, fonts().strong, fonts().strong->LegacySize,
                  ImVec2(cx0 + icon_s + px(8), a.y + (h - fonts().strong->LegacySize) * 0.5f), ink, add_text.c_str());
    tooltip(tr("Create a new profile from your current capture settings"));
    if (pressed) {
      Json args = Json::object();
      args.set("name", Json("Profile " + std::to_string(store.profiles.size() + 1)));
      store.attempt("profiles.add", args, tr("Not added"), reload);
    }
  }
}

// ---------------------------------------------------------------- storage

// Clips from other apps (import_clips.h): the engine looks for them when this page opens and brings in the apps that are ticked. It
// goes on when the page is left; a notice says how it went.
void import_pane(ViewEnv& env) {
  PanelState& panel = env.panel;
  UiStore& store = env.store;
  const Json job = store.imports;  // a copy: an event can replace the store's between two lines of this frame
  const std::string state = job["state"].as_string();
  const auto look = [&] { store.attempt("import.scan", Json::object(), tr("The search did not start")); };
  if (!panel.import_asked) {
    panel.import_asked = true;
    panel.import_ticks.clear();
    // An import that ended while the page was closed and left something behind is still told, with its Try again.
    const bool unfinished = state == "done" && (job.has("error") || job["left"].as_int() > 0 || !job["problems"].items().empty());
    if (state != "importing" && !unfinished) look();
  }
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x, right = at.x + width, row_h = px(34);
  const float body_h = fonts().body->LegacySize, spacing = ImGui::GetStyle().ItemSpacing.x;
  // A line whose buttons end at the pane's right edge.
  const auto buttons_from = [&](float y, float w) { ImGui::SetCursorScreenPos(ImVec2(right - w, y)); };

  if (state == "importing") {
    const int total = static_cast<int>(job["total"].as_int()), done = static_cast<int>(job["done"].as_int());
    const float stop_w = px(70);
    text(fonts().strong, pal().ink, trf("Importing {n} of {total}", {{"n", std::to_string(std::min(done + 1, total))}, {"total", std::to_string(total)}}));
    if (job["total_bytes"].as_int() > 0) {
      const std::string size = trf("{done} of {total}", {{"done", format_bytes(import_progress(job) * job["total_bytes"].as_double())}, {"total", format_bytes(job["total_bytes"].as_double())}});
      put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(right - stop_w - px(16) - text_width(fonts().small, size), at.y + px(1)), pal().muted, size.c_str());
    }
    ImGui::Dummy(ImVec2(0, px(3)));
    level_bar(unpx(width - stop_w - px(16)), import_progress(job), 6);
    ImGui::Dummy(ImVec2(0, px(3)));
    text_ellipsis(fonts().small, pal().faint, job["file"].as_string(), width - stop_w - px(16));
    const float bottom = ImGui::GetCursorScreenPos().y;
    buttons_from(at.y, stop_w);
    if (button(tr("Stop##import"), Variant::ghost, nullptr, false, unpx(stop_w), 28)) store.attempt("import.cancel", Json::object(), tr("The import did not stop"));
    ImGui::SetCursorScreenPos(ImVec2(at.x, std::max(bottom, at.y + px(32))));
    ImGui::Dummy(ImVec2(0, 0));
    return;
  }

  if (state == "done") {
    const auto& games = job["games"].items();
    const auto& problems = job["problems"].items();
    const int left = static_cast<int>(job["left"].as_int());
    const bool trouble = job.has("error") || !problems.empty();
    const float ok_w = px(62), show_w = px(110), again_w = px(100);
    const float w = ok_w + (games.empty() ? 0 : show_w + spacing) + (left > 0 ? again_w + spacing : 0);
    const float room = width - w - px(12);
    text_ellipsis(fonts().strong, pal().ink, import_result_title(static_cast<int>(job["added"].as_int())), room);
    text_wrapped(fonts().small, trouble ? pal().warn : pal().muted, import_result_detail(job), room);
    // Each one that did not come in, with the reason: the first few, the count above is of all of them.
    constexpr size_t kNamed = 5;
    for (size_t i = 0; i < problems.size() && i < kNamed; ++i) {
      // A long name gives way, never the reason.
      const std::string reason = "  " + tr_message(problems[i]["reason"].as_string());
      const float reason_w = text_width(fonts().small, reason);
      text_ellipsis(fonts().small, pal().muted, problems[i]["name"].as_string(), std::max(px(60), (i == 0 ? room : width) - reason_w));
      ImGui::SameLine(0, 0);
      text(fonts().small, pal().muted, reason);
    }
    if (problems.size() > kNamed) text(fonts().small, pal().faint, trf("and {n} more", {{"n", std::to_string(problems.size() - kNamed)}}));
    const float bottom = ImGui::GetCursorScreenPos().y;
    buttons_from(at.y, w);
    if (left > 0) {  // the ones that were open or did not fit, and what a Stop left
      if (button((std::string(problems.empty() ? tr("Continue") : tr("Try again")) + "##import").c_str(), Variant::ghost, nullptr, false, unpx(again_w), 30)) {
        Json args = Json::object();
        args.set("retry", Json(true));
        store.attempt("import.start", args, tr("The import did not start"));
      }
      ImGui::SameLine();
    }
    if (button(tr("Done##import"), Variant::ghost, nullptr, false, unpx(ok_w), 30)) look();
    if (!games.empty()) {
      ImGui::SameLine();
      if (button(tr("Show clips##import"), Variant::normal, nullptr, false, unpx(show_w), 30)) {
        panel.settings.clear();
        panel.rail_tab = 0;
        panel.game = games.size() == 1 ? games[0]["name"].as_string() : std::string();
        panel.favorites_only = false;
        panel.clear_selection();
        store.library_query.clear();
        store.refresh_library(0);
      }
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x, std::max(bottom, at.y + px(34))));
    ImGui::Dummy(ImVec2(0, 0));
    return;
  }

  if (state != "ready") {
    spinner(draw, ImVec2(at.x + px(9), at.y + row_h / 2), px(7), pal().accent);
    put_text(draw, fonts().body, body_h, ImVec2(at.x + px(28), at.y + (row_h - body_h) / 2), pal().muted, tr("Looking for clips\xE2\x80\xA6"));
    ImGui::Dummy(ImVec2(width, row_h));
    return;
  }

  // One line for each app that has something new, and for a folder the person chose even when it has not.
  int picked = 0;
  int64_t copied = 0;
  bool any = false;
  Json keys = Json::array();
  for (const Json& app : job["apps"].items()) {
    int videos = 0, already = 0;
    int64_t bytes = 0, space = 0;
    for (const Json& group : app["groups"].items()) {
      videos += static_cast<int>(group["videos"].as_int());
      already += static_cast<int>(group["already"].as_int());
      bytes += group["bytes"].as_int();
      space += group["space"].as_int();
    }
    if (videos == 0 && !app["chosen"].as_bool()) continue;
    any = true;
    const std::string id = app["id"].as_string();
    // What no known app made can be anything, films too: that row waits for a tick.
    bool& on = panel.import_ticks.try_emplace(id, id != "videos").first->second;
    const ImVec2 row = ImGui::GetCursorScreenPos();
    ImGui::PushID(id.c_str());
    ImGui::BeginDisabled(videos == 0);
    if (ImGui::InvisibleButton("##app", ImVec2(width, row_h), ImGuiButtonFlags_EnableNav)) on = !on;
    ImGui::EndDisabled();
    ImGui::PopID();
    const bool lit = videos > 0 && (ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible));
    if (lit) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    std::string folders;
    for (const Json& folder : app["folders"].items()) folders += (folders.empty() ? "" : "\n") + folder.as_string();
    tooltip(folders);
    const bool ticked = on && videos > 0;
    const float side = px(18), text_y = row.y + (row_h - body_h) / 2;
    const ImVec2 box(row.x, row.y + (row_h - side) / 2), box_end(box.x + side, box.y + side);
    draw->AddRectFilled(box, box_end, ticked ? pal().accent : pal().canvas);
    draw->AddRect(box, box_end, ticked || lit ? pal().accent : videos > 0 ? pal().line_strong : pal().line);
    if (ticked) draw_icon(draw, "check", ImVec2(box.x + px(3), box.y + px(3)), px(12), pal().on_accent, 2.2f);
    const std::string count = videos > 0 ? std::to_string(videos) : std::string(), size = videos > 0 ? format_bytes(static_cast<double>(bytes)) : already > 0 ? tr("All imported") : tr("No videos");
    put_text(draw, fonts().body, body_h, ImVec2(right - text_width(fonts().body, size), text_y), pal().muted, size.c_str());
    put_text(draw, fonts().body, body_h, ImVec2(right - px(96) - text_width(fonts().body, count), text_y), ticked ? pal().ink : pal().muted, count.c_str());
    std::string name = app["id"].as_string() == "videos" ? std::string(tr("Other videos")) : app["name"].as_string();
    for (const Json& other : app["also"].items()) name += " + " + other.as_string();
    ImGui::SetCursorScreenPos(ImVec2(row.x + side + px(12), text_y));
    text_ellipsis(ticked ? fonts().strong : fonts().body, lit ? pal().accent : ticked ? pal().ink : pal().muted, name, width - side - px(12) - px(150));
    ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + row_h));
    if (!ticked) continue;
    picked += videos;
    copied += space;
    for (const Json& group : app["groups"].items()) if (group["videos"].as_int() > 0) keys.push(group["key"]);
  }
  if (!any) {
    text_wrapped(fonts().body, pal().muted, tr("No new clips found. Add the folder your clips are in."), width);
    ImGui::Dummy(ImVec2(0, px(4)));
  }
  const ImVec2 seam = ImGui::GetCursorScreenPos();
  draw->AddLine(ImVec2(at.x, seam.y + px(4)), ImVec2(right, seam.y + px(4)), pal().line);
  const float foot = seam.y + px(12), import_w = px(130);
  ImGui::SetCursorScreenPos(ImVec2(at.x, foot));
  if (button(tr("Add folder##import"), Variant::ghost, "plus", false, 0, 32)) {
    Json args = Json::object();
    args.set("app", Json("folder"));
    store.attempt("import.choose", args, tr("That folder cannot be used"));
  }
  // Said before the first copy, not after the drive is full. What fits still comes in.
  const int64_t room = job["room"].as_int(-1);
  if (picked > 0 && room >= 0 && copied > room) {
    const std::string full = trf("Needs {size}, {free} is free", {{"size", format_bytes(static_cast<double>(copied))}, {"free", format_bytes(static_cast<double>(room))}});
    put_text(draw, fonts().small, fonts().small->LegacySize,
                  ImVec2(right - import_w - px(14) - text_width(fonts().small, full), foot + (px(32) - fonts().small->LegacySize) / 2), pal().warn, full.c_str());
  }
  buttons_from(foot, import_w);
  if (button((picked ? trf("Import {n}##import", {{"n", std::to_string(picked)}}) : std::string(tr("Import##import"))).c_str(), Variant::primary, nullptr, picked == 0, unpx(import_w), 32)) {
    Json args = Json::object();
    args.set("scan", job["scan"]);
    args.set("groups", keys);
    store.attempt("import.start", args, tr("The import did not start"));
  }
  tooltip(picked == 0 ? tr("Tick an app first") : copied > 0 ? trf("Copies {size} to your clips drive", {{"size", format_bytes(static_cast<double>(copied))}}) : tr("Takes no extra space"));
}

void storage_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  const Json& config = env.store.config;
  if (panel.storage.is_null() && !panel.storage_loading) load(env, "storage.usage", panel.storage, panel.storage_loading);
  auto open_folder = [&](const char* kind) {
    Json args = Json::object();
    args.set("kind", Json(kind));
    env.store.attempt("app.open_folder", args, tr("The folder did not open"));
  };
  auto browse = [&](const std::string& title, const std::string& start, const char* key) {
    Json args = Json::object();
    args.set("title", Json(title));
    args.set("start", Json(start));
    env.store.bridge_call("app.pick_folder", args, [&store = env.store, &panel, key = std::string(key)](bool ok, const Json& data, const std::string& error) {
      if (!ok) {
        store.toast(UiToast::error, tr("The folder picker did not open"), error);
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
  begin_section("##where", tr("Where things are saved"));
  begin_row(tr("Clips"), short_path(config["clips_dir"].as_string(), 56), pal().muted);
  if (button(tr("Open##clipsfolder"), Variant::ghost, "folder", false, 0, 30)) open_folder("clips");
  ImGui::SameLine(0, px(4));
  if (button(tr("Browse\xE2\x80\xA6##clips"), Variant::normal, nullptr, false, 0, 30)) browse(tr("Save clips to"), config["clips_dir"].as_string(), "clips_dir");
  end_row();
  // An unset folder is stored as an empty string, not as a missing key.
  std::string recordings_dir = config["recordings_dir"].as_string();
  if (recordings_dir.empty()) recordings_dir = config["clips_dir"].as_string();
  begin_row(tr("Recordings"), short_path(recordings_dir, 56), pal().muted);
  if (button(tr("Open##recfolder"), Variant::ghost, "folder", false, 0, 30)) open_folder("recordings");
  ImGui::SameLine(0, px(4));
  if (button(tr("Browse\xE2\x80\xA6##rec"), Variant::normal, nullptr, false, 0, 30)) {
    browse(tr("Save recordings to"), recordings_dir, "recordings_dir");
  }
  end_row();
  begin_row(tr("Screenshots"), short_path(config["screenshots_dir"].as_string(), 56), pal().muted);
  if (button(tr("Open##shotsfolder"), Variant::ghost, "folder", false, 0, 30)) open_folder("screenshots");
  ImGui::SameLine(0, px(4));
  if (button(tr("Browse\xE2\x80\xA6##shots"), Variant::normal, nullptr, false, 0, 30)) {
    browse(tr("Save screenshots to"), config["screenshots_dir"].as_string(), "screenshots_dir");
  }
  end_row();
  begin_row(tr("Screenshot format"), tr("JPEG is smaller; PNG is exact."));
  {
    int chosen_format = config["screenshot_format"].as_string("png") == "jpg" ? 1 : 0;
    if (segmented("##shotformat", {"PNG", "JPEG"}, chosen_format)) {
      set(env, "screenshot_format", Json(chosen_format == 1 ? "jpg" : "png"));
    }
  }
  end_row();
  switch_row(env, "screenshot_clipboard", tr("Copy screenshot to clipboard"),
             tr("Also copies each screenshot you take, so Ctrl+V pastes it into a chat or a folder. It replaces what you "
             "copied before. The file is saved either way."));
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##import", tr("Clips from other apps"));
  import_pane(env);
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##usage", tr("Usage"));
  // Its own row: as the pane's aside the button lay over the first figure.
  begin_row(tr("Disk usage"), tr("Counted when this page opens."));
  if (button(tr("Refresh##usage"), Variant::ghost, "refresh", panel.storage_loading, 0, 26)) {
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
    const std::pair<const char*, const char*> rows[4] = {{tr("Clips"), "clips"}, {tr("Recordings"), "recordings"}, {tr("Screenshots"), "screenshots"}, {tr("Timeline"), "sessions"}};
    double used = 0;
    for (const auto& row : rows) {
      const double bytes = usage[std::string(row.second) + "_bytes"].as_double();
      used += bytes;
      begin_row(row.first);
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (px(26) - fonts().body->LegacySize) / 2);  // centred on the label beside it
      text(fonts().body, pal().muted, (std::string(row.second) == "sessions" ? trn("{n} session", "{n} sessions", usage["sessions_count"].as_int())
                                                                                   : trn("{n} file", "{n} files", usage[std::string(row.second) + "_count"].as_int())) +
                                       " \xC2\xB7 " + format_bytes(bytes));
      end_row();
    }
    begin_row(tr("Free space"), tr("On the drive holding your clips."));
    const double free_bytes = usage["free_bytes"].as_double();
    const float line_top = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(line_top + (px(26) - px(6)) / 2);
    level_bar(160, static_cast<float>(used / std::max(1.0, used + free_bytes)), 6);
    ImGui::SameLine(0, px(10));
    ImGui::SetCursorPosY(line_top + (px(26) - fonts().body->LegacySize) / 2);
    text(fonts().body, pal().muted, trf("{size} free", {{"size", format_bytes(free_bytes)}}));
    end_row();
  }
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##cleanup", tr("Clean-up"));
  begin_row(tr("Old recordings"), tr("The oldest recordings are deleted beyond this. 0 keeps everything."));
  {
    int budget = static_cast<int>(config["recordings_budget_gb"].as_int());
    if (int_select("##budget", budget, {0, 20, 50, 100, 200, 500}, [](int v) { return v ? trf("{n} GB", {{"n", std::to_string(v)}}) : std::string(tr("Unlimited")); })) {
      set(env, "recordings_budget_gb", Json(budget));
    }
  }
  end_row();
  note(tr("Clips and screenshots are never deleted automatically. Timeline footage expires on its own window (Capture > Timeline)."));
  end_section();

  // ---- Timeline footage on the disk. Its settings (how long, where it records, idle, old footage) are on the Capture page
  // with the rest of what is recorded; this is the store itself: what it holds, and Erase.
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##timeline", tr("Timeline footage"));
  begin_row(tr("Delete old footage"), tr("Footage left after Timeline is turned off deletes itself after this. Never keeps it until you erase it. While Timeline is on, its length under Capture decides."), 0, 28);
  {
    timeline_storage_refresh_button(env);
    ImGui::SameLine(0, px(8));
    int keep = static_cast<int>(config["timeline_keep_hours"].as_int(24));
    if (int_select("##keepfootage", keep, {0, 1, 6, 24, 168},
                   [](int v) {
                     if (v == 0) return std::string(tr("Never"));
                     if (v == 24) return std::string(tr("1 day"));
                     if (v == 168) return std::string(tr("7 days"));
                     return trf("{n} h", {{"n", std::to_string(v)}});
                   }, 160)) {
      set(env, "timeline_keep_hours", Json(keep));
    }
  }
  end_row();
  timeline_storage(env);
  note(tr("How long it keeps footage, and where it records, are set under Capture > Timeline."));
  end_section();

  ImGui::Dummy(ImVec2(0, px(6)));
  if (advanced("##storageadvanced", tr("Advanced"), panel.advanced.storage)) {
    begin_section("##storageadv", "");
    begin_row(tr("Keep free on the drive"), tr("Buffering and recording wait until this much space is free, so a full disk cannot break a capture."));
    {
      int minimum = static_cast<int>(config["min_free_gb"].as_int(2));
      if (int_select("##minfree", minimum, {1, 2, 5, 10, 20}, [](int v) { return trf("{n} GB", {{"n", std::to_string(v)}}); })) {
        set(env, "min_free_gb", Json(minimum));
      }
    }
    end_row();
    begin_row(tr("Clip file names"), tr("How a new clip, recording or screenshot is named. Tokens: %CCYY %YY %MM %DD %hh %mm %ss %#m %#s."));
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
// Draws a dashed polyline along a sequence of points (used for combo links and dashed buttons).
void draw_dashed_polyline(ImDrawList* draw, const std::vector<ImVec2>& pts, ImU32 color, float thickness,
                          float dash_len, float gap_len) {
  if (pts.size() < 2) return;
  float carry = 0.0f;
  bool drawing = true;
  for (size_t i = 1; i < pts.size(); ++i) {
    const ImVec2 a = pts[i - 1], b = pts[i];
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float seg = std::hypot(dx, dy);
    if (seg < 0.001f) continue;
    float pos = 0.0f;
    while (pos < seg) {
      const float step = (drawing ? dash_len : gap_len) - carry;
      const float next = std::min(seg, pos + step);
      if (drawing && next > pos) {
        const float t0 = pos / seg, t1 = next / seg;
        draw->AddLine(ImVec2(a.x + dx * t0, a.y + dy * t0), ImVec2(a.x + dx * t1, a.y + dy * t1), color, thickness);
      }
      carry += (next - pos);
      pos = next;
      const float limit = drawing ? dash_len : gap_len;
      if (carry >= limit - 0.001f) {
        carry = 0.0f;
        drawing = !drawing;
      }
    }
  }
}

void draw_dashed_quadratic(ImDrawList* draw, ImVec2 p0, ImVec2 p1, ImVec2 p2, ImU32 color, float thickness,
                           float dash_len, float gap_len, int steps = 22) {
  std::vector<ImVec2> pts;
  pts.reserve(static_cast<size_t>(steps + 1));
  for (int i = 0; i <= steps; ++i) {
    const float t = static_cast<float>(i) / static_cast<float>(steps);
    const float u = 1.0f - t;
    pts.emplace_back(u * u * p0.x + 2.0f * u * t * p1.x + t * t * p2.x,
                     u * u * p0.y + 2.0f * u * t * p1.y + t * t * p2.y);
  }
  draw_dashed_polyline(draw, pts, color, thickness, dash_len, gap_len);
}

void draw_dashed_cubic(ImDrawList* draw, ImVec2 p0, ImVec2 p1, ImVec2 p2, ImVec2 p3, ImU32 color, float thickness,
                       float dash_len, float gap_len, int steps = 26) {
  std::vector<ImVec2> pts;
  pts.reserve(static_cast<size_t>(steps + 1));
  for (int i = 0; i <= steps; ++i) {
    const float t = static_cast<float>(i) / static_cast<float>(steps);
    const float u = 1.0f - t;
    const float u2 = u * u, t2 = t * t;
    pts.emplace_back(u2 * u * p0.x + 3.0f * u2 * t * p1.x + 3.0f * u * t2 * p2.x + t2 * t * p3.x,
                     u2 * u * p0.y + 3.0f * u2 * t * p1.y + 3.0f * u * t2 * p2.y + t2 * t * p3.y);
  }
  draw_dashed_polyline(draw, pts, color, thickness, dash_len, gap_len);
}

std::string pad_action_summary(const std::string& action, const Json& config) {
  if (action == "save_replay") return trf("Keeps the whole replay buffer ({length})", {{"length", format_span(config["buffer_seconds"].as_double(60))}});
  if (action == "quick_clip") return trf("Keeps the last {length}", {{"length", format_span(config["quick_clip_seconds"].as_double(20))}});
  if (action == "screenshot") return tr("Captures a still screenshot of your game");
  if (action == "toggle_record") return tr("Starts or stops a full manual recording");
  if (action == "toggle_ui") return tr("Opens or hides the BuffrX window");
  if (action == "view_clip") return tr("Opens the Timeline preview over your game");
  if (action == "add_marker") return tr("Drops a timestamp marker on the Timeline");
  if (action == "expand_notification") return per_system(tr("Expands a save or marker notification card"), tr("Plays the clip of the notification on screen"));
  return tr("In-game controller shortcut");
}

}  // namespace

// Interactive X-ray Xbox Series X|S controller schematic: bound-only flanking callouts, live combo
// Full-detail Xbox Series X|S interactive controller map: clean distraction-free dark stage, sculpted
// ergonomic hardware layout, sleek borderless-at-rest callouts, live physical button highlighting,
// clean dashed combo arcs (for simultaneous in-game chords only, no "+" badge), and click-to-rebind.
void draw_controller_map(ViewEnv& env) {
  UiStore& store = env.store;
  const Palette& p = pal();
  const int controllers = static_cast<int>(store.hotkeys["controllers"].as_int(0));
  begin_section("##controller_map", tr("Controller"));

  // Header: mode segmented switch + right-aligned controller connection pill.
  const float header_avail = ImGui::GetContentRegionAvail().x;
  const ImVec2 header_pos = ImGui::GetCursorScreenPos();
  int mode = env.panel.hotkey_map_mode;
  if (segmented("##ctrlmapmode", {tr("In-game hotkeys"), tr("App navigation")}, mode, 0.0f, 24.0f, fonts().small, 12.0f)) {
    env.panel.hotkey_map_mode = mode;
    env.panel.hotkey_map_active.clear();
  }
  const std::string conn_label = controllers > 0
                                     ? trn("{n} controller connected", "{n} controllers connected", controllers)
                                     : std::string(tr("no controller connected"));
  const float pill_w = text_width(fonts().small, conn_label) + px(22);
  const float pill_h = px(22);
  const ImVec2 pill_min(header_pos.x + header_avail - pill_w, header_pos.y + (px(24) - pill_h) * 0.5f);
  const ImVec2 pill_max(pill_min.x + pill_w, pill_min.y + pill_h);
  ImDrawList* hdr_draw = ImGui::GetWindowDrawList();
  hdr_draw->AddRectFilled(pill_min, pill_max, controllers > 0 ? with_alpha(p.accent, 0.12f) : p.canvas);
  hdr_draw->AddRect(pill_min, pill_max, controllers > 0 ? with_alpha(p.accent, 0.6f) : p.line);
  hdr_draw->AddCircleFilled(ImVec2(pill_min.x + px(9), pill_min.y + pill_h * 0.5f), px(3),
                            controllers > 0 ? p.ok : p.faint, 12);
  put_text(hdr_draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(pill_min.x + px(18), pill_min.y + (pill_h - fonts().small->LegacySize) * 0.5f),
                    controllers > 0 ? p.ink : p.muted, conn_label.c_str());

  ImGui::Dummy(ImVec2(0, px(8)));

  constexpr uint32_t kDpadMask = pad_up | pad_down | pad_left | pad_right;

  // Hardware control geometry table in normalized controller units centered at (cx, cy).
  struct PadGeom {
    uint32_t mask;
    const char* name;
    float x, y, r;         // button center and highlight ring radius
    float ax, ay;          // leader anchor rim point
    float mid_x, mid_y;    // optional waypoint to steer around neighboring controls
    float elbow_x;         // elbow X before horizontal run into card
    bool right_side;
    bool vertical_drop;
    int sort_order;
  };
  const PadGeom kGeoms[] = {
      {pad_lt,    "LT",   -71.0f, -94.0f, 11.5f, -72.0f, -108.0f,  0.0f,  0.0f, -124.0f, false, false, 0},
      {pad_lb,    "LB",   -77.0f, -62.0f, 12.0f, -102.0f, -55.0f,  0.0f,  0.0f, -132.0f, false, false, 1},
      {pad_ls,    "LS",   -72.0f, -15.0f, 22.5f, -97.0f, -15.0f,   0.0f,  0.0f, -132.0f, false, false, 2},
      {kDpadMask, "DPAD", -43.0f,  30.0f, 20.5f, -65.0f,  30.0f,   0.0f,  0.0f, -132.0f, false, false, 3},
      {pad_view,  "VIEW", -19.0f, -13.0f,  9.5f, -19.0f,  -3.0f,   0.0f,  0.0f,  -19.0f, false, true,  4},
      {pad_menu,  "MENU",  19.0f, -13.0f,  9.5f,  19.0f,  -3.0f,   0.0f,  0.0f,   19.0f, false, true,  5},
      {pad_rt,    "RT",    71.0f, -94.0f, 11.5f,  72.0f, -108.0f,  0.0f,  0.0f,  124.0f, true,  false, 0},
      {pad_rb,    "RB",    77.0f, -62.0f, 12.0f, 102.0f, -55.0f,   0.0f,  0.0f,  132.0f, true,  false, 1},
      {pad_y,     "Y",     73.0f, -36.0f, 10.6f,  85.0f, -36.0f,   0.0f,  0.0f,  134.0f, true,  false, 2},
      {pad_b,     "B",     96.0f, -14.0f, 10.6f, 108.0f, -14.0f,   0.0f,  0.0f,  136.0f, true,  false, 3},
      {pad_a,     "A",     73.0f,   8.0f, 10.6f,  85.0f,   8.0f,   0.0f,  0.0f,  134.0f, true,  false, 4},
      {pad_x,     "X",     50.0f, -14.0f, 10.6f,  50.0f,  -2.0f,  64.0f, 22.0f,  130.0f, true,  false, 5},
      {pad_rs,    "RS",    43.0f,  30.0f, 22.5f,  58.0f,  49.0f,   0.0f,  0.0f,  118.0f, true,  false, 6},
  };
  auto geom_for = [&](uint32_t mask) -> const PadGeom* {
    if (mask & kDpadMask) mask = kDpadMask;
    for (const PadGeom& g : kGeoms) {
      if (g.mask == mask) return &g;
    }
    return nullptr;
  };
  auto mask_from_name = [&](const std::string& token) -> uint32_t {
    const std::string u = lower_ascii(token);
    if (u == "lt") return pad_lt;
    if (u == "rt") return pad_rt;
    if (u == "lb") return pad_lb;
    if (u == "rb") return pad_rb;
    if (u == "ls") return pad_ls;
    if (u == "rs") return pad_rs;
    if (u == "view") return pad_view;
    if (u == "menu") return pad_menu;
    if (u == "y") return pad_y;
    if (u == "b") return pad_b;
    if (u == "x") return pad_x;
    if (u == "a") return pad_a;
    if (u == "dpad" || u == "up" || u == "down" || u == "left" || u == "right") return kDpadMask;
    return 0;
  };

  // Build the flanking callout items for the active mode.
  struct MapCard {
    std::string id;
    std::string title;
    std::string desc;
    std::string action;  // non-empty in In-game hotkeys mode
    std::vector<std::string> caps;
    uint32_t combo_mask = 0;
    uint32_t primary_slot = 0;
    bool right_side = false;
    bool problem = false;
    bool is_chord = false;  // true for simultaneous chords ("+"), false for paired controls ("/")
    bool unbound = false;
    int sort_order = 0;
    ImVec2 bmin{}, bmax{};
    bool hovered = false;
    bool focused = false;
    bool pressed = false;
  };
  std::vector<MapCard> left_cards, right_cards;
  std::vector<const HotkeyDefault*> unbound_actions;
  uint32_t all_bound_mask = 0;

  if (mode == 0) {
    for (const HotkeyDefault& row : kHotkeyDefaults) {
      const std::string chord = store.chord(row.action, true);
      const std::string problem = store.hotkeys["pad_problems"][row.action].as_string();
      std::string parse_err;
      const auto parsed = parse_pad_chord(chord, parse_err);
      const uint32_t slot = (parsed && *parsed) ? pad_diagram_slot(*parsed) : 0;
      const PadGeom* g = slot ? geom_for(slot) : nullptr;
      if (g && parsed && *parsed) {
        MapCard c;
        c.id = row.action;
        c.action = row.action;
        c.title = hotkey_label(row.action);
        c.desc = problem.empty() ? pad_action_summary(row.action, store.config) : (trf("Not active: {problem}", {{"problem", tr_message(problem)}}));
        c.caps = split_pad_combo(chord);
        c.combo_mask = *parsed;
        c.primary_slot = g->mask;
        c.right_side = g->right_side;
        c.problem = !problem.empty();
        c.is_chord = c.caps.size() >= 2;
        c.sort_order = g->sort_order;
        all_bound_mask |= c.combo_mask;
        if (c.right_side) right_cards.push_back(std::move(c));
        else left_cards.push_back(std::move(c));
      } else {
        unbound_actions.push_back(&row);
      }
    }
    auto by_slot = [](const MapCard& a, const MapCard& b) { return a.sort_order < b.sort_order; };
    std::sort(left_cards.begin(), left_cards.end(), by_slot);
    std::sort(right_cards.begin(), right_cards.end(), by_slot);
    // Place any unbound actions neatly at the bottom of the shorter column so the map stays balanced
    // (4x4 with default bindings) with zero dangling bar underneath.
    for (const HotkeyDefault* row : unbound_actions) {
      MapCard c;
      c.id = row->action;
      c.action = row->action;
      c.title = hotkey_label(row->action);
      c.desc = pad_action_summary(row->action, store.config);
      c.unbound = true;
      const bool put_left = left_cards.size() <= right_cards.size();
      c.right_side = !put_left;
      if (put_left) left_cards.push_back(std::move(c));
      else right_cards.push_back(std::move(c));
    }
  } else {
    struct NavDef {
      const char* id;
      const char* title;
      const char* desc;
      std::vector<std::string> caps;
      uint32_t mask;
      uint32_t primary;
      bool right;
    };
    const NavDef navs[] = {
        {"n_prof", tr("Switch profile"),  tr("Cycle profiles 1-4 (or seek -5s / +5s in preview)"), {"LT", "RT"},    pad_lt | pad_rt,     pad_lt,    false},
        {"n_tabs", tr("Prev / next tab"), tr("Switch library tabs or Settings sections"),          {"LB", "RB"},    pad_lb | pad_rb,     pad_lb,    false},
        {"n_move", tr("Move focus"),      tr("Smooth 2D navigation across every pane"),            {"LS"},          pad_ls,              pad_ls,    false},
        {"n_step", tr("Step focus"),      tr("Precise one-item stepping and slider nudging"),      {"DPAD"},        kDpadMask,           kDpadMask, false},
        {"n_help", tr("Help / Settings"), tr("Tap VIEW for Help \xC2\xB7 press MENU for Settings"),{"VIEW", "MENU"},pad_view | pad_menu, pad_view,  false},
        {"n_menu", tr("Card menu"),       tr("Open share, rename, or delete menu for a clip"),     {"Y"},           pad_y,               pad_y,     true},
        {"n_back", tr("Back / cancel"),   tr("Close popups, stop preview, or step back"),          {"B"},           pad_b,               pad_b,     true},
        {"n_sel",  tr("Select / play"),   tr("Play clip, toggle switch, or confirm action"),       {"A"},           pad_a,               pad_a,     true},
        {"n_mult", tr("Multi-select"),    tr("Select clips for mass delete, or star a clip"),      {"X"},           pad_x,               pad_x,     true},
        {"n_scr",  tr("Scroll / pan"),    tr("Smooth right-stick scrolling in lists and Settings"),{"RS"},          pad_rs,              pad_rs,    true},
    };
    for (const NavDef& n : navs) {
      MapCard c;
      c.id = n.id;
      c.title = n.title;
      c.desc = n.desc;
      c.caps = n.caps;
      c.combo_mask = n.mask;
      c.primary_slot = n.primary;
      c.right_side = n.right;
      c.is_chord = false;
      all_bound_mask |= c.combo_mask;
      if (c.right_side) right_cards.push_back(std::move(c));
      else left_cards.push_back(std::move(c));
    }
  }

  // Ensure hotkey_map_active points to a valid visible card (defaults to Save Clip / first right card).
  auto find_card_id = [&](const std::string& id) -> bool {
    for (const MapCard& c : right_cards) if (c.id == id) return true;
    for (const MapCard& c : left_cards) if (c.id == id) return true;
    return false;
  };
  if (!find_card_id(env.panel.hotkey_map_active)) {
    if (!right_cards.empty()) env.panel.hotkey_map_active = right_cards.front().id;
    else if (!left_cards.empty()) env.panel.hotkey_map_active = left_cards.front().id;
  }

  // ---- Clean, Distraction-Free Controller Stage (zero dead vertical air) ----
  const float avail_w = ImGui::GetContentRegionAvail().x;
  const float top_h = px(6);
  const float readout_h = px(34);
  const float body_h = px(332);
  const float canvas_h = top_h + body_h + readout_h;
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const ImVec2 canvas_max(origin.x + avail_w, origin.y + canvas_h);
  ImDrawList* draw = ImGui::GetWindowDrawList();

  draw->AddRectFilled(origin, canvas_max, p.canvas);
  draw->AddRect(origin, canvas_max, p.line);

  // Quiet top-right live-input pill ONLY when a controller is connected or pressing buttons.
  const uint32_t live_mask = env.panel.pad_live_held;
  if (live_mask || controllers > 0) {
    const std::string live_hud = live_mask ? (trf("PRESSED: {combo}", {{"combo", format_pad_combo(format_pad_chord(live_mask))}}))
                                           : std::string(tr("LIVE TEST \xC2\xB7 PRESS ANY BUTTON"));
    const float lw = text_width(fonts().label, live_hud);
    const float pw = lw + px(14), ph = px(18);
    const ImVec2 pmin(canvas_max.x - px(12) - pw, origin.y + px(8));
    const ImVec2 pmax(pmin.x + pw, pmin.y + ph);
    draw->AddRectFilled(pmin, pmax, live_mask ? with_alpha(p.accent, 0.16f) : with_alpha(p.surface, 0.7f));
    draw->AddRect(pmin, pmax, live_mask ? p.accent : p.line);
    put_text(draw, fonts().label, fonts().label->LegacySize,
                  ImVec2(pmin.x + px(7), pmin.y + (ph - fonts().label->LegacySize) * 0.5f),
                  live_mask ? p.accent : p.muted, live_hud.c_str());
  }

  // Sleek flanking column sizing — maximizes central space for a larger, bolder full controller!
  const float side_margin = px(14);
  const float card_w = std::clamp(avail_w * 0.235f, px(162), px(204));
  const float left_x = origin.x + side_margin;
  const float right_x = canvas_max.x - side_margin - card_w;
  const float mid_w = std::max(px(220), right_x - (left_x + card_w));

  // Hero controller centered tightly inside the stage with balanced breathing room.
  const float cx = origin.x + avail_w * 0.5f;
  const float cy = origin.y + top_h + body_h * 0.50f;
  const float s = std::clamp(std::min(mid_w / px(292.0f), body_h / px(250.0f)), 0.82f, 1.48f) * px(1.0f);
  auto pt = [&](float dx, float dy) { return ImVec2(cx + dx * s, cy + dy * s); };

  // Place & register interactive hitboxes for flanking callouts FIRST so hover/focus updates active item immediately.
  const bool dense_cols = std::max(left_cards.size(), right_cards.size()) >= 5;
  const float card_h = dense_cols ? px(42) : px(48);
  const float col_top = origin.y + top_h + px(14);
  const float col_h = body_h - px(28);

  auto place_column = [&](std::vector<MapCard>& col, float x) {
    if (col.empty()) return;
    const size_t n = col.size();
    const float max_gap = dense_cols ? px(14) : px(20);
    const float total_cards = static_cast<float>(n) * card_h;
    const float gap = n > 1 ? std::min(max_gap, std::max(px(6), (col_h - total_cards) / static_cast<float>(n - 1))) : 0.0f;
    const float block_h = total_cards + gap * static_cast<float>(n > 1 ? n - 1 : 0);
    const float start_y = col_top + std::max(0.0f, (col_h - block_h) * 0.5f);
    for (size_t i = 0; i < n; ++i) {
      MapCard& c = col[i];
      const float y = start_y + static_cast<float>(i) * (card_h + gap);
      c.bmin = ImVec2(x, y);
      c.bmax = ImVec2(x + card_w, y + card_h);
      ImGui::SetCursorScreenPos(c.bmin);
      ImGui::PushID(c.id.c_str());
      c.pressed = ImGui::InvisibleButton("##padcard", ImVec2(card_w, card_h), ImGuiButtonFlags_EnableNav);
      c.hovered = ImGui::IsItemHovered();
      c.focused = item_focus_visible();
      if (c.hovered || c.focused) env.panel.hotkey_map_active = c.id;
      ImGui::PopID();
    }
  };
  place_column(left_cards, left_x);
  place_column(right_cards, right_x);

  // Invisible hit-targets directly on hardware controls so hovering/clicking the controller works!
  for (const PadGeom& g : kGeoms) {
    const ImVec2 c = pt(g.x, g.y);
    const float hr = std::max(px(12), g.r * s);
    ImGui::SetCursorScreenPos(ImVec2(c.x - hr, c.y - hr));
    ImGui::PushID(g.name);
    const bool hit_click = ImGui::InvisibleButton("##padhw", ImVec2(hr * 2.0f, hr * 2.0f));
    const bool hit_hover = ImGui::IsItemHovered();
    if (hit_hover || hit_click) {
      auto match_in = [&](const std::vector<MapCard>& col) -> const MapCard* {
        for (const MapCard& card : col) {
          if (card.primary_slot == g.mask) return &card;
        }
        for (const MapCard& card : col) {
          if ((card.combo_mask & g.mask) != 0 && (g.mask != pad_view || card.combo_mask == pad_view)) return &card;
        }
        return nullptr;
      };
      const MapCard* hit = match_in(right_cards);
      if (!hit) hit = match_in(left_cards);
      if (hit) {
        env.panel.hotkey_map_active = hit->id;
        if (hit_click && mode == 0 && !hit->action.empty()) {
          env.panel.recording = hit->action;
          env.panel.recorder_controller = true;
        }
      }
    }
    ImGui::PopID();
  }

  // Locate active card.
  const MapCard* active_card = nullptr;
  for (const MapCard& c : right_cards) if (c.id == env.panel.hotkey_map_active) active_card = &c;
  if (!active_card) {
    for (const MapCard& c : left_cards) if (c.id == env.panel.hotkey_map_active) active_card = &c;
  }
  const uint32_t active_mask = active_card ? active_card->combo_mask : 0;

  auto is_lit = [&](uint32_t mask) { return ((active_mask | live_mask) & mask) != 0; };
  auto is_bound = [&](uint32_t mask) { return (all_bound_mask & mask) != 0 || (mode == 0 && mask == pad_view); };

  // Smooth cubic-Bezier contour sampler for crisp hardware curves.
  auto append_cubic = [](std::vector<ImVec2>& out, ImVec2 p0, ImVec2 p1, ImVec2 p2, ImVec2 p3, int steps) {
    for (int i = 1; i <= steps; ++i) {
      const float t = static_cast<float>(i) / static_cast<float>(steps);
      const float u = 1.0f - t;
      out.push_back(ImVec2(
          u * u * u * p0.x + 3.0f * u * u * t * p1.x + 3.0f * u * t * t * p2.x + t * t * t * p3.x,
          u * u * u * p0.y + 3.0f * u * u * t * p1.y + 3.0f * u * t * t * p2.y + t * t * t * p3.y));
    }
  };

  // ---- SCULPTED TRIGGERS (LT / RT) — Raised well above LB/RB so labels NEVER touch ----
  auto draw_trigger = [&](uint32_t mask, const char* tag, float sign) {
    const bool lit = is_lit(mask);
    const bool bnd = is_bound(mask);
    const ImVec2 pts[] = {
        pt(sign * 52, -74), pt(sign * 56, -105), pt(sign * 63, -111),
        pt(sign * 80, -111), pt(sign * 86, -104), pt(sign * 90, -72),
    };
    const ImU32 fill = lit ? p.accent : bnd ? with_alpha(p.accent, 0.14f) : p.raised;
    const ImU32 edge = lit ? p.accent : bnd ? with_alpha(p.accent, 0.65f) : p.line_strong;
    draw->AddConvexPolyFilled(pts, 6, fill);
    draw->AddPolyline(pts, 6, edge, ImDrawFlags_Closed, px(lit ? 1.8f : 1.3f));
    // Sculpted upper trigger lip bevel.
    draw->AddLine(pt(sign * 61, -106), pt(sign * 81, -106),
                  lit ? with_alpha(p.on_accent, 0.45f) : with_alpha(p.ink, 0.12f), px(1.1f));
    const ImVec2 tc = pt(sign * 71, -93);
    const float tw = text_width(fonts().label, tag);
    put_text(draw, fonts().label, fonts().label->LegacySize * 0.88f,
                  ImVec2(tc.x - tw * 0.44f, tc.y - fonts().label->LegacySize * 0.44f),
                  lit ? p.on_accent : bnd ? p.accent : p.muted, tag);
  };
  draw_trigger(pad_lt, "LT", -1.0f);
  draw_trigger(pad_rt, "RT",  1.0f);

  // ---- FULL-DETAIL ERGONOMIC XBOX SERIES X|S SHELL (Smooth Curves, Zero X-Ray Clutter) ----
  auto build_half_contour = [&](float sign, std::vector<ImVec2>& shoulder, std::vector<ImVec2>& outer_grip,
                                std::vector<ImVec2>& grip_tip, std::vector<ImVec2>& inner_grip,
                                std::vector<ImVec2>& chin) {
    shoulder.push_back(pt(sign * 42, -64));
    append_cubic(shoulder, pt(sign * 42, -64), pt(sign * 82, -63), pt(sign * 108, -49), pt(sign * 119, -20), 8);
    outer_grip.push_back(pt(sign * 119, -20));
    append_cubic(outer_grip, pt(sign * 119, -20), pt(sign * 130, 12), pt(sign * 140, 56), pt(sign * 136, 90), 8);
    grip_tip.push_back(pt(sign * 136, 90));
    append_cubic(grip_tip, pt(sign * 136, 90), pt(sign * 133, 111), pt(sign * 115, 119), pt(sign * 99, 108), 8);
    inner_grip.push_back(pt(sign * 99, 108));
    append_cubic(inner_grip, pt(sign * 99, 108), pt(sign * 88, 93), pt(sign * 79, 75), pt(sign * 72, 58), 6);
    chin.push_back(pt(sign * 72, 58));
    append_cubic(chin, pt(sign * 72, 58), pt(sign * 48, 60), pt(sign * 22, 55), pt(0, 51), 6);
  };
  std::vector<ImVec2> r_sh, r_og, r_gt, r_ig, r_ch;
  std::vector<ImVec2> l_sh, l_og, l_gt, l_ig, l_ch;
  build_half_contour( 1.0f, r_sh, r_og, r_gt, r_ig, r_ch);
  build_half_contour(-1.0f, l_sh, l_og, l_gt, l_ig, l_ch);

  // Fill with 4 strictly-convex smooth pieces: draw both shadows first, then both body fills on top.
  auto fill_half = [&](float sign, const std::vector<ImVec2>& sh, const std::vector<ImVec2>& og,
                       const std::vector<ImVec2>& gt, const std::vector<ImVec2>& ig, const std::vector<ImVec2>& ch,
                       bool shadow_only) {
    std::vector<ImVec2> torso;
    torso.push_back(pt(0, -64));
    for (const ImVec2& v : sh) torso.push_back(v);
    torso.push_back(og[2]);
    torso.push_back(pt(sign * 72, 58));
    for (size_t i = 1; i < ch.size(); ++i) torso.push_back(ch[i]);
    if (sign < 0.0f) std::reverse(torso.begin(), torso.end());

    std::vector<ImVec2> grip;
    grip.push_back(pt(sign * 72, 58));
    for (const ImVec2& v : og) grip.push_back(v);
    for (size_t i = 1; i < gt.size(); ++i) grip.push_back(gt[i]);
    for (size_t i = 1; i + 1 < ig.size(); ++i) grip.push_back(ig[i]);
    if (sign < 0.0f) std::reverse(grip.begin(), grip.end());

    if (shadow_only) {
      auto offset_poly = [&](const std::vector<ImVec2>& src, float dy) {
        std::vector<ImVec2> out;
        out.reserve(src.size());
        for (const ImVec2& v : src) out.push_back(ImVec2(v.x, v.y + dy));
        return out;
      };
      const auto shadow_g = offset_poly(grip, px(5));
      const auto shadow_t = offset_poly(torso, px(5));
      draw->AddConvexPolyFilled(shadow_g.data(), static_cast<int>(shadow_g.size()), IM_COL32(0, 0, 0, 75));
      draw->AddConvexPolyFilled(shadow_t.data(), static_cast<int>(shadow_t.size()), IM_COL32(0, 0, 0, 75));
    } else {
      draw->AddConvexPolyFilled(grip.data(), static_cast<int>(grip.size()), p.surface);
      draw->AddConvexPolyFilled(torso.data(), static_cast<int>(torso.size()), p.surface);
    }
  };
  fill_half( 1.0f, r_sh, r_og, r_gt, r_ig, r_ch, true);
  fill_half(-1.0f, l_sh, l_og, l_gt, l_ig, l_ch, true);
  fill_half( 1.0f, r_sh, r_og, r_gt, r_ig, r_ch, false);
  fill_half(-1.0f, l_sh, l_og, l_gt, l_ig, l_ch, false);

  // Full continuous smooth outer contour.
  std::vector<ImVec2> silhouette;
  silhouette.push_back(pt(-42, -64));
  for (const ImVec2& v : r_sh) silhouette.push_back(v);
  for (size_t i = 1; i < r_og.size(); ++i) silhouette.push_back(r_og[i]);
  for (size_t i = 1; i < r_gt.size(); ++i) silhouette.push_back(r_gt[i]);
  for (size_t i = 1; i < r_ig.size(); ++i) silhouette.push_back(r_ig[i]);
  for (size_t i = 1; i < r_ch.size(); ++i) silhouette.push_back(r_ch[i]);
  for (int i = static_cast<int>(l_ch.size()) - 2; i >= 0; --i) silhouette.push_back(l_ch[static_cast<size_t>(i)]);
  for (int i = static_cast<int>(l_ig.size()) - 2; i >= 0; --i) silhouette.push_back(l_ig[static_cast<size_t>(i)]);
  for (int i = static_cast<int>(l_gt.size()) - 2; i >= 0; --i) silhouette.push_back(l_gt[static_cast<size_t>(i)]);
  for (int i = static_cast<int>(l_og.size()) - 2; i >= 0; --i) silhouette.push_back(l_og[static_cast<size_t>(i)]);
  for (int i = static_cast<int>(l_sh.size()) - 2; i >= 0; --i) silhouette.push_back(l_sh[static_cast<size_t>(i)]);
  draw->AddPolyline(silhouette.data(), static_cast<int>(silhouette.size()), p.line_strong, ImDrawFlags_Closed, px(1.8f));

  // Subtle exterior hardware sculpting: top specular lip, faceplate-to-grip seam lines, and outer palm grip lines.
  {
    const ImU32 seam_col = with_alpha(p.line_strong, 0.42f);
    const ImU32 hi_col = with_alpha(p.ink, 0.09f);
    // Top center bridge recess (around USB-C / sync deck).
    const ImVec2 top_deck[] = {pt(-34, -64), pt(-27, -56), pt(27, -56), pt(34, -64)};
    draw->AddPolyline(top_deck, 4, seam_col, ImDrawFlags_None, px(1.1f));
    draw->AddLine(pt(-26, -61), pt(26, -61), hi_col, px(1.0f));
    // Lower chin contour highlight.
    std::vector<ImVec2> chin_hi;
    chin_hi.push_back(pt(-64, 52));
    append_cubic(chin_hi, pt(-64, 52), pt(-32, 51), pt(32, 51), pt(64, 52), 10);
    draw->AddPolyline(chin_hi.data(), static_cast<int>(chin_hi.size()), with_alpha(p.line, 0.75f), ImDrawFlags_None, px(1.0f));
    // Symmetric molded grip-panel seams + subtle palm grip texture contour lines.
    for (float sign : {-1.0f, 1.0f}) {
      std::vector<ImVec2> seam;
      seam.push_back(pt(sign * 121, 6));
      append_cubic(seam, pt(sign * 121, 6), pt(sign * 104, 24), pt(sign * 92, 44), pt(sign * 82, 66), 8);
      draw->AddPolyline(seam.data(), static_cast<int>(seam.size()), seam_col, ImDrawFlags_None, px(1.15f));
      // Subtle matte grip contour streaks along outer handle.
      for (int g = 0; g < 3; ++g) {
        const float off = static_cast<float>(g) * 4.5f;
        std::vector<ImVec2> rib;
        rib.push_back(pt(sign * (124.0f - off), 42.0f + off * 1.4f));
        append_cubic(rib, pt(sign * (124.0f - off), 42.0f + off * 1.4f),
                     pt(sign * (127.0f - off), 64.0f + off * 0.8f),
                     pt(sign * (125.0f - off), 82.0f + off * 0.4f),
                     pt(sign * (117.0f - off), 96.0f), 6);
        draw->AddPolyline(rib.data(), static_cast<int>(rib.size()), with_alpha(p.line, 0.55f), ImDrawFlags_None, px(0.95f));
      }
    }
  }

  // ---- ERGONOMIC WRAP-AROUND BUMPERS (LB / RB) ----
  auto draw_bumper = [&](uint32_t mask, const char* tag, float sign) {
    const bool lit = is_lit(mask);
    const bool bnd = is_bound(mask);
    const ImVec2 pts[] = {
        pt(sign * 41, -63), pt(sign * 49, -73), pt(sign * 94, -66),
        pt(sign * 112, -43), pt(sign * 104, -37), pt(sign * 87, -54), pt(sign * 44, -56),
    };
    const ImVec2 p_in[] = {pts[0], pts[1], pts[2], pts[5], pts[6]};
    const ImVec2 p_out[] = {pts[2], pts[3], pts[4], pts[5]};
    const ImU32 fill = lit ? p.accent : bnd ? with_alpha(p.accent, 0.16f) : p.raised;
    const ImU32 edge = lit ? p.accent : bnd ? with_alpha(p.accent, 0.68f) : p.line_strong;
    draw->AddConvexPolyFilled(p_in, 5, fill);
    draw->AddConvexPolyFilled(p_out, 4, fill);
    draw->AddPolyline(pts, 7, edge, ImDrawFlags_Closed, px(lit ? 1.8f : 1.35f));
    // Subtle bumper top highlight ridge.
    draw->AddLine(pt(sign * 51, -69), pt(sign * 91, -63),
                  lit ? with_alpha(p.on_accent, 0.45f) : with_alpha(p.ink, 0.12f), px(1.0f));
    const ImVec2 tc = pt(sign * 76, -61);
    const float tw = text_width(fonts().label, tag);
    put_text(draw, fonts().label, fonts().label->LegacySize * 0.88f,
                  ImVec2(tc.x - tw * 0.44f, tc.y - fonts().label->LegacySize * 0.44f),
                  lit ? p.on_accent : bnd ? p.accent : p.muted, tag);
  };
  draw_bumper(pad_lb, "LB", -1.0f);
  draw_bumper(pad_rb, "RB",  1.0f);

  // ---- CENTER GUIDE BUTTON (Clean Circular Hardware Bezel + Crisp BuffrX Emblem) ----
  {
    const ImVec2 gc = pt(0, -36);
    draw->AddCircleFilled(gc, 15.8f * s, p.canvas, 36);
    draw->AddCircle(gc, 15.8f * s, p.line_strong, 36, px(1.2f));
    draw->AddCircleFilled(gc, 13.4f * s, p.raised, 36);
    draw->AddCircle(gc, 13.4f * s, with_alpha(p.accent, 0.72f), 36, px(1.4f));
    draw_app_icon(draw, gc, 18.0f * s, p.accent);
  }

  // ---- DETAILED CONCAVE THUMBSTICKS (LS / RS) ----
  auto draw_stick = [&](float sx, float sy, uint32_t mask, const char* tag) {
    const bool lit = is_lit(mask);
    const bool bnd = is_bound(mask);
    const ImVec2 c = pt(sx, sy);
    // Deep recessed gimbal well.
    draw->AddCircleFilled(c, 22.5f * s, p.canvas, 40);
    draw->AddCircle(c, 22.5f * s, lit ? p.accent : p.line_strong, 40, px(lit ? 1.8f : 1.25f));
    draw->AddCircle(c, 19.2f * s, with_alpha(p.line, 0.75f), 36, px(0.9f));
    // Sculpted thumb-cap outer collar + concave inner dish.
    draw->AddCircleFilled(c, 15.8f * s, lit ? p.accent : bnd ? with_alpha(p.accent, 0.16f) : p.raised, 36);
    draw->AddCircle(c, 15.8f * s, lit ? p.accent : bnd ? with_alpha(p.accent, 0.68f) : p.line_strong, 36, px(lit ? 1.8f : 1.4f));
    draw->AddCircle(c, 12.6f * s, lit ? with_alpha(p.on_accent, 0.35f) : with_alpha(p.ink, 0.12f), 32, px(1.1f));
    draw->AddCircleFilled(c, 11.2f * s, lit ? with_alpha(p.accent, 0.92f) : p.canvas, 32);
    draw->AddCircle(c, 11.2f * s, lit ? with_alpha(p.on_accent, 0.25f) : with_alpha(p.line_strong, 0.65f), 32, px(0.9f));
    const float tw = text_width(fonts().label, tag);
    put_text(draw, fonts().label, fonts().label->LegacySize,
                  ImVec2(c.x - tw * 0.5f, c.y - fonts().label->LegacySize * 0.5f),
                  lit ? p.on_accent : bnd ? p.ink : p.muted, tag);
  };
  draw_stick(-72.0f, -15.0f, pad_ls, "LS");
  draw_stick( 43.0f,  30.0f, pad_rs, "RS");

  // ---- DETAILED XBOX SERIES HYBRID FACETED D-PAD ----
  {
    const bool lit = is_lit(kDpadMask);
    const bool bnd = is_bound(kDpadMask);
    const ImVec2 c = pt(-43.0f, 30.0f);
    const float arm = 16.0f * s, th = 5.4f * s;
    const ImU32 fill = lit ? p.accent : bnd ? with_alpha(p.accent, 0.16f) : p.raised;
    const ImU32 edge = lit ? p.accent : bnd ? with_alpha(p.accent, 0.65f) : p.line_strong;
    // Recessed circular well + octagonal concave hybrid dish.
    draw->AddCircleFilled(c, 20.5f * s, p.canvas, 36);
    draw->AddCircle(c, 20.5f * s, lit ? p.accent : p.line_strong, 36, px(1.25f));
    const float dr = 17.8f * s, dc = 7.4f * s;
    const ImVec2 dish_oct[] = {
        ImVec2(c.x - dc, c.y - dr), ImVec2(c.x + dc, c.y - dr), ImVec2(c.x + dr, c.y - dc), ImVec2(c.x + dr, c.y + dc),
        ImVec2(c.x + dc, c.y + dr), ImVec2(c.x - dc, c.y + dr), ImVec2(c.x - dr, c.y + dc), ImVec2(c.x - dr, c.y - dc),
    };
    draw->AddConvexPolyFilled(dish_oct, 8, with_alpha(p.surface, 0.72f));
    draw->AddPolyline(dish_oct, 8, with_alpha(p.line_strong, 0.55f), ImDrawFlags_Closed, px(1.0f));
    // Clean single-contour 12-vertex raised cross.
    draw->AddRectFilled(ImVec2(c.x - arm, c.y - th), ImVec2(c.x + arm, c.y + th), fill);
    draw->AddRectFilled(ImVec2(c.x - th, c.y - arm), ImVec2(c.x + th, c.y + arm), fill);
    const ImVec2 cross[] = {
        ImVec2(c.x - th, c.y - arm), ImVec2(c.x + th, c.y - arm), ImVec2(c.x + th, c.y - th), ImVec2(c.x + arm, c.y - th),
        ImVec2(c.x + arm, c.y + th), ImVec2(c.x + th, c.y + th),  ImVec2(c.x + th, c.y + arm),ImVec2(c.x - th, c.y + arm),
        ImVec2(c.x - th, c.y + th),  ImVec2(c.x - arm, c.y + th), ImVec2(c.x - arm, c.y - th),ImVec2(c.x - th, c.y - th),
    };
    draw->AddPolyline(cross, 12, edge, ImDrawFlags_Closed, px(1.35f));
    draw->AddCircleFilled(c, 3.3f * s, p.canvas, 16);
    draw->AddCircle(c, 3.3f * s, edge, 16, px(0.95f));
    const ImU32 arr = lit ? p.on_accent : p.faint;
    draw->AddTriangleFilled(ImVec2(c.x, c.y - 13.2f * s), ImVec2(c.x - 2.1f * s, c.y - 10.2f * s), ImVec2(c.x + 2.1f * s, c.y - 10.2f * s), arr);
    draw->AddTriangleFilled(ImVec2(c.x, c.y + 13.2f * s), ImVec2(c.x - 2.1f * s, c.y + 10.2f * s), ImVec2(c.x + 2.1f * s, c.y + 10.2f * s), arr);
    draw->AddTriangleFilled(ImVec2(c.x - 13.2f * s, c.y), ImVec2(c.x - 10.2f * s, c.y - 2.1f * s), ImVec2(c.x - 10.2f * s, c.y + 2.1f * s), arr);
    draw->AddTriangleFilled(ImVec2(c.x + 13.2f * s, c.y), ImVec2(c.x + 10.2f * s, c.y - 2.1f * s), ImVec2(c.x + 10.2f * s, c.y + 2.1f * s), arr);
  }

  // ---- VIEW & MENU BUTTONS + Series X|S Share Pill ----
  auto draw_center_btn = [&](float bx, float by, uint32_t mask, bool is_menu) {
    const bool lit = is_lit(mask);
    const bool bnd = is_bound(mask);
    const ImVec2 c = pt(bx, by);
    const float r = 9.2f * s;
    draw->AddCircleFilled(c, r + 1.8f * s, p.canvas, 24);
    const ImU32 fill = lit ? p.accent : bnd ? with_alpha(p.accent, 0.22f) : p.raised;
    draw->AddCircleFilled(c, r, fill, 24);
    draw->AddCircle(c, r, lit ? p.accent : bnd ? with_alpha(p.accent, 0.72f) : p.line_strong, 24, px(lit ? 1.8f : 1.35f));
    const ImU32 fg = lit ? p.on_accent : bnd ? p.ink : p.muted;
    if (is_menu) {
      for (int i = -1; i <= 1; ++i)
        draw->AddLine(ImVec2(c.x - 3.6f * s, c.y + i * 2.5f * s), ImVec2(c.x + 3.6f * s, c.y + i * 2.5f * s), fg, px(1.35f));
    } else {
      draw->AddRect(ImVec2(c.x - 3.6f * s, c.y - 3.0f * s), ImVec2(c.x + 1.0f * s, c.y + 1.0f * s), fg, 0.0f, 0, px(1.15f));
      draw->AddRectFilled(ImVec2(c.x - 1.0f * s, c.y - 1.0f * s), ImVec2(c.x + 3.6f * s, c.y + 3.0f * s), fill);
      draw->AddRect(ImVec2(c.x - 1.0f * s, c.y - 1.0f * s), ImVec2(c.x + 3.6f * s, c.y + 3.0f * s), fg, 0.0f, 0, px(1.15f));
    }
  };
  draw_center_btn(-19.0f, -13.0f, pad_view, false);
  draw_center_btn( 19.0f, -13.0f, pad_menu, true);
  // Subtle Xbox Series Share pill ornament.
  draw->AddRectFilled(pt(-6.2f, 0.5f), pt(6.2f, 6.0f), p.canvas, px(3.0f));
  draw->AddRect(pt(-6.2f, 0.5f), pt(6.2f, 6.0f), p.line_strong, px(3.0f), 0, px(1.0f));

  // ---- SCULPTED FACE BUTTONS (Y, B, X, A) ----
  auto draw_face = [&](float fx, float fy, uint32_t mask, const char* letter) {
    const bool lit = is_lit(mask);
    const bool bnd = is_bound(mask);
    const ImVec2 c = pt(fx, fy);
    const float r = 10.6f * s;
    draw->AddCircleFilled(c, r + 1.8f * s, p.canvas, 28);
    draw->AddCircleFilled(c, r, lit ? p.accent : bnd ? with_alpha(p.accent, 0.16f) : p.raised, 28);
    draw->AddCircle(c, r, lit ? p.accent : bnd ? with_alpha(p.accent, 0.68f) : p.line_strong, 28, px(lit ? 1.8f : 1.4f));
    draw->AddCircle(c, 7.8f * s, lit ? with_alpha(p.on_accent, 0.28f) : with_alpha(p.ink, 0.10f), 24, px(0.9f));
    const float tw = text_width(fonts().strong, letter);
    put_text(draw, fonts().strong, fonts().small->LegacySize,
                  ImVec2(c.x - tw * 0.5f * fonts().small->LegacySize / fonts().strong->LegacySize,
                         c.y - fonts().small->LegacySize * 0.5f),
                  lit ? p.on_accent : bnd ? p.ink : p.muted, letter);
  };
  draw_face(73.0f, -36.0f, pad_y, "Y");
  draw_face(96.0f, -14.0f, pad_b, "B");
  draw_face(50.0f, -14.0f, pad_x, "X");
  draw_face(73.0f,   8.0f, pad_a, "A");

  // ---- ACTIVE HARDWARE HALOS & CLEAN DASHED COMBO BRIDGE (ONLY for simultaneous chords, NO "+" box) ----
  if (active_card) {
    std::vector<const PadGeom*> chain;
    for (const std::string& tok : active_card->caps) {
      if (const PadGeom* g = geom_for(mask_from_name(tok))) chain.push_back(g);
    }
    const ImU32 halo_col = with_alpha(p.accent, 0.62f);
    for (const PadGeom* g : chain) {
      draw->AddCircle(pt(g->x, g->y), (g->r + 4.0f) * s, halo_col, 32, px(1.5f));
    }
    if (active_card->is_chord && chain.size() >= 2) {
      for (size_t i = 0; i + 1 < chain.size(); ++i) {
        const PadGeom* g1 = chain[i];
        const PadGeom* g2 = chain[i + 1];
        const ImU32 wire_col = p.accent;
        const float dash = px(5.0f), gap = px(3.0f);
        if (g1->mask == pad_view && g2->mask == pad_rb) {
          draw_dashed_cubic(draw, pt(g1->x, g1->y - 10), pt(g1->x - 10, -78), pt(38, -82), pt(g2->x - 6, g2->y - 4),
                            wire_col, px(2.1f), dash, gap);
        } else if (g1->mask == pad_view && g2->mask == pad_y) {
          draw_dashed_cubic(draw, pt(g1->x, g1->y - 10), pt(g1->x + 2, -74), pt(44, -74), pt(g2->x - 4, g2->y - 8),
                            wire_col, px(2.1f), dash, gap);
        } else if (g1->mask == pad_view && g2->mask == pad_lb) {
          draw_dashed_quadratic(draw, pt(g1->x - 6, g1->y - 8), pt(-48, -60), pt(g2->x + 8, g2->y - 2),
                                wire_col, px(2.1f), dash, gap);
        } else if (g1->mask == pad_view && g2->mask == pad_ls) {
          draw_dashed_quadratic(draw, pt(g1->x - 9, g1->y + 2), pt(-46, 8), pt(g2->x + 16, g2->y + 4),
                                wire_col, px(2.1f), dash, gap);
        } else if (g1->mask == pad_view && (g2->mask == pad_menu || g2->mask == pad_x || g2->mask == pad_rs)) {
          const float drop_y = g2->mask == pad_rs ? 24.0f : 15.0f;
          const float end_y = g2->y + (g2->mask == pad_rs ? -14.0f : 9.0f);
          draw_dashed_quadratic(draw, pt(g1->x + 3, g1->y + 9), pt((g1->x + g2->x) * 0.5f, drop_y),
                                pt(g2->x - 4, end_y), wire_col, px(2.1f), dash, gap);
        } else {
          const float my = std::min(g1->y, g2->y) - 24.0f;
          draw_dashed_quadratic(draw, pt(g1->x, g1->y - 6), pt((g1->x + g2->x) * 0.5f, my),
                                pt(g2->x, g2->y - 6), wire_col, px(2.1f), dash, gap);
        }
      }
    }
  }

  // ---- Draw Sleek Flanking Callouts & Crisp Leader Traces ----
  auto draw_cards = [&](const std::vector<MapCard>& col) {
    for (const MapCard& c : col) {
      const PadGeom* g = geom_for(c.primary_slot);
      const bool is_act = active_card && active_card->id == c.id;
      const ImU32 line_col = c.problem ? p.warn : is_act ? p.accent : with_alpha(p.muted, 0.24f);
      const float line_w = is_act ? px(2.0f) : px(1.05f);
      if (g) {
        const ImVec2 anchor = pt(g->ax, g->ay);
        const ImVec2 box_edge(c.right_side ? c.bmin.x : c.bmax.x, (c.bmin.y + c.bmax.y) * 0.5f);
        auto stroke_path = [&](const std::vector<ImVec2>& pts) {
          if (is_act) {
            draw->AddPolyline(pts.data(), static_cast<int>(pts.size()), with_alpha(c.problem ? p.warn : p.accent, 0.18f),
                              ImDrawFlags_None, px(5.0f));
          }
          draw->AddPolyline(pts.data(), static_cast<int>(pts.size()), line_col, ImDrawFlags_None, line_w);
        };
        if (g->vertical_drop) {
          stroke_path({anchor, ImVec2(anchor.x, box_edge.y), box_edge});
        } else if (g->mid_x != 0.0f || g->mid_y != 0.0f) {
          const ImVec2 mid = pt(g->mid_x, g->mid_y);
          const ImVec2 knee(c.right_side ? std::min(box_edge.x - px(10), pt(g->elbow_x, 0).x)
                                         : std::max(box_edge.x + px(10), pt(g->elbow_x, 0).x),
                            box_edge.y);
          stroke_path({anchor, mid, knee, box_edge});
        } else {
          const ImVec2 knee(c.right_side ? std::min(box_edge.x - px(10), pt(g->elbow_x, 0).x)
                                         : std::max(box_edge.x + px(10), pt(g->elbow_x, 0).x),
                            box_edge.y);
          stroke_path({anchor, knee, box_edge});
        }
        draw->AddCircleFilled(anchor, px(is_act ? 3.5f : 2.1f),
                              c.problem ? p.warn : is_act ? p.accent : p.faint, 12);
      }

      // Sleek borderless-at-rest row (or subtle dashed tile for unbound actions) lighting up on hover/focus.
      if (is_act) {
        draw->AddRectFilled(c.bmin, c.bmax, p.raised);
        draw->AddRect(c.bmin, c.bmax, c.problem ? p.warn : p.accent, 0.0f, 0, px(1.5f));
        const float bar_x0 = c.right_side ? c.bmin.x : c.bmax.x - px(3);
        draw->AddRectFilled(ImVec2(bar_x0, c.bmin.y), ImVec2(bar_x0 + px(3), c.bmax.y), c.problem ? p.warn : p.accent);
      } else if (c.unbound) {
        draw->AddRectFilled(c.bmin, c.bmax, with_alpha(p.surface, 0.24f));
        draw_dashed_polyline(draw,
                             {c.bmin, ImVec2(c.bmax.x, c.bmin.y), c.bmax, ImVec2(c.bmin.x, c.bmax.y), c.bmin},
                             with_alpha(p.line_strong, 0.55f), 1.0f, px(5), px(4));
      } else {
        draw->AddRectFilled(c.bmin, c.bmax, with_alpha(p.surface, 0.48f));
        draw->AddLine(ImVec2(c.bmin.x, c.bmax.y), ImVec2(c.bmax.x, c.bmax.y), with_alpha(p.line, 0.55f), 1.0f);
        const float tick_x0 = c.right_side ? c.bmin.x : c.bmax.x - px(2);
        draw->AddRectFilled(ImVec2(tick_x0, c.bmin.y + px(8)), ImVec2(tick_x0 + px(2), c.bmax.y - px(8)),
                            c.problem ? p.warn : with_alpha(p.line_strong, 0.72f));
      }
      draw_focus_ring(draw, c.bmin, c.bmax, c.focused);

      // Line 1: full-width action title (never collides with REBIND / ASSIGN!).
      const float tx = c.bmin.x + px(10);
      const float title_y = c.bmin.y + px(dense_cols ? 4 : 6);
      ImGui::SetCursorScreenPos(ImVec2(tx, title_y));
      const float title_w = std::max(px(40), c.bmax.x - tx - px(10));
      text_ellipsis(text_width(fonts().small, c.title) + 1.0f > title_w ? fonts().tiny : fonts().small,
                    is_act ? p.ink : c.unbound ? p.muted : with_alpha(p.ink, 0.86f), c.title, title_w, false);

      // Line 2: compact keycaps on left (`[VIEW] + [RB]` or `+ UNBOUND`) + `REBIND`/`ASSIGN` on right when active.
      float cap_x = tx;
      const float cap_y = c.bmin.y + px(dense_cols ? 21 : 25);
      const float cap_h = px(16);
      const bool show_action = is_act && mode == 0;
      const char* action_tag = c.unbound ? tr("ASSIGN") : tr("REBIND");
      const float action_w = show_action ? std::min(text_width(fonts().label, action_tag), (c.bmax.x - tx) * 0.5f) + px(10) : 0.0f;
      if (c.unbound) {
        const char* none = tr("+ UNBOUND");
        const float none_w = std::min(text_width(fonts().label, none), std::max(px(20), c.bmax.x - action_w - px(8) - cap_x));
        put_fitted(draw, fonts().label, ImVec2(cap_x, cap_y), ImVec2(cap_x + none_w, cap_y + cap_h), is_act ? p.muted : p.faint, none);
      } else {
        const char* sep = c.is_chord ? "+" : "/";
        for (size_t i = 0; i < c.caps.size(); ++i) {
          if (i > 0) {
            put_text(draw, fonts().label, fonts().label->LegacySize,
                          ImVec2(cap_x + px(2), cap_y + (cap_h - fonts().label->LegacySize) * 0.5f), p.faint, sep);
            cap_x += text_width(fonts().label, sep) + px(6);
          }
          const float cw = std::max(px(22), text_width(fonts().label, c.caps[i]) + px(9));
          if (cap_x + cw > c.bmax.x - action_w - px(6)) break;
          const ImVec2 cmin(cap_x, cap_y), cmax(cap_x + cw, cap_y + cap_h);
          draw->AddRectFilled(cmin, cmax, is_act ? with_alpha(p.accent, 0.22f) : p.canvas);
          draw->AddRect(cmin, cmax, is_act ? p.accent : p.line_strong);
          const float lw = text_width(fonts().label, c.caps[i]);
          put_text(draw, fonts().label, fonts().label->LegacySize,
                        ImVec2(cmin.x + (cw - lw) * 0.5f, cmin.y + (cap_h - fonts().label->LegacySize) * 0.5f),
                        c.problem ? p.warn : is_act ? p.accent : with_alpha(p.accent, 0.85f), c.caps[i].c_str());
          cap_x += cw + px(3);
        }
      }
      if (show_action) {
        const float rx = c.bmax.x - text_width(fonts().label, action_tag) - px(10);
        put_text(draw, fonts().label, fonts().label->LegacySize,
                      ImVec2(rx, cap_y + (cap_h - fonts().label->LegacySize) * 0.5f), p.accent, action_tag);
      }

      if (c.pressed && mode == 0 && !c.action.empty()) {
        env.panel.recording = c.action;
        env.panel.recorder_controller = true;
      }
    }
  };
  draw_cards(left_cards);
  draw_cards(right_cards);

  // ---- Bottom Readout Bar inside the Stage ----
  {
    const float ry = origin.y + top_h + body_h;
    draw->AddLine(ImVec2(origin.x + px(12), ry), ImVec2(canvas_max.x - px(12), ry), p.line);
    const float mid_y = ry + readout_h * 0.5f;
    if (active_card) {
      std::string combo_txt;
      if (active_card->unbound) {
        combo_txt = tr("UNBOUND");
      } else {
        const char* sep_str = active_card->is_chord ? " + " : " / ";
        for (size_t i = 0; i < active_card->caps.size(); ++i) {
          if (i > 0) combo_txt += sep_str;
          combo_txt += active_card->caps[i];
        }
      }
      float rx = origin.x + px(14);
      const float cap_w = text_width(fonts().label, combo_txt) + px(12);
      const float cap_h = px(18);
      draw->AddRectFilled(ImVec2(rx, mid_y - cap_h * 0.5f), ImVec2(rx + cap_w, mid_y + cap_h * 0.5f),
                          active_card->unbound ? p.surface : with_alpha(p.accent, 0.14f));
      draw->AddRect(ImVec2(rx, mid_y - cap_h * 0.5f), ImVec2(rx + cap_w, mid_y + cap_h * 0.5f),
                    active_card->unbound ? p.line_strong : p.accent);
      put_text(draw, fonts().label, fonts().label->LegacySize,
                    ImVec2(rx + px(6), mid_y - fonts().label->LegacySize * 0.5f),
                    active_card->unbound ? p.muted : p.accent, combo_txt.c_str());
      rx += cap_w + px(8);

      const float legend_reserve = mode == 0 ? px(164) : px(14);
      const float title_w = text_width(fonts().small, active_card->title);
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(rx, mid_y - fonts().small->LegacySize * 0.5f), p.ink, active_card->title.c_str());
      rx += title_w + px(6);
      const float desc_avail = canvas_max.x - legend_reserve - rx;
      if (desc_avail > px(40)) {
        ImGui::SetCursorScreenPos(ImVec2(rx, mid_y - fonts().small->LegacySize * 0.5f));
        text_ellipsis(fonts().small, active_card->problem ? p.warn : p.muted,
                      "\xE2\x80\x94 " + active_card->desc, desc_avail, false);
      }
    }
    if (mode == 0) {
      float lx = canvas_max.x - px(14);
      const float l2_w = text_width(fonts().label, tr("COMBO LINK"));
      lx -= l2_w;
      put_text(draw, fonts().label, fonts().label->LegacySize,
                    ImVec2(lx, mid_y - fonts().label->LegacySize * 0.5f), p.faint, tr("COMBO LINK"));
      lx -= px(18);
      draw_dashed_polyline(draw, {ImVec2(lx, mid_y), ImVec2(lx + px(13), mid_y)}, p.accent, px(1.8f), px(4), px(2.5f));
      lx -= px(12);
      const float l1_w = text_width(fonts().label, tr("BINDING"));
      lx -= l1_w;
      put_text(draw, fonts().label, fonts().label->LegacySize,
                    ImVec2(lx, mid_y - fonts().label->LegacySize * 0.5f), p.faint, tr("BINDING"));
      lx -= px(18);
      draw->AddLine(ImVec2(lx, mid_y), ImVec2(lx + px(13), mid_y), p.accent, px(1.8f));
    }
  }

  ImGui::SetCursorScreenPos(ImVec2(origin.x, canvas_max.y));
  ImGui::Dummy(ImVec2(avail_w, 0.0f));
  end_section();
}

void hotkeys_section(ViewEnv& env) {
  UiStore& store = env.store;
  begin_section("##hotkeys", tr("Keyboard hotkeys"));
  const QuickClipRow quick_row = quick_clip_row(static_cast<int>(store.config["quick_clip_seconds"].as_int(20)),
                                                static_cast<int>(store.config["buffer_seconds"].as_int(60)));
  const std::string quick_hint =
      quick_row.selected >= 0
          ? trf("Keeps only the last {length}", {{"length", format_span(quick_row.values[static_cast<size_t>(quick_row.selected)])}})
          : trn("Does nothing: the buffer must be longer than {n} second", "Does nothing: the buffer must be longer than {n} seconds", kQuickClipChoices[0]);
  for (const HotkeyDefault& row : kHotkeyDefaults) {
    const char* action = row.action;
    const std::string problem = store.hotkeys["problems"][action].as_string();
    ImGui::PushID(action);
    const std::string what = std::string(action) == "save_replay" ? trf("Keeps the whole buffer, the last {length}", {{"length", format_span(store.config["buffer_seconds"].as_double(60))}})
                           : std::string(action) == "quick_clip" ? quick_hint
                           : std::string(action) == "screenshot" ? tr("A still of what is being captured")
                           : std::string(action) == "toggle_record" ? tr("A full recording, beside the buffer")
                           : std::string(action) == "toggle_ui" ? tr("Opens or hides this window")
                           : std::string(action) == "view_clip" ? tr("Opens the Timeline viewer over your game")
                           : std::string(action) == "add_marker" ? tr("Marks this moment on the Timeline")
                           : std::string(action) == "expand_notification" ? per_system(tr("Expand or collapse a save or marker card"), tr("Play the clip of the notification on screen"))
                                                                 : tr("Bound to this action");
    const std::string hint = !problem.empty() ? trf("Not active: {problem}", {{"problem", tr_message(problem)}}) : what;
    begin_row(hotkey_label(action), hint, problem.empty() ? 0 : pal().warn);
    // The command to give the desktop instead, in quotes: letters show as capitals here, and its case counts.
    const size_t opens = problem.find('"'), closes = problem.rfind('"');
    if (closes != opens) {
      if (icon_button("##command", "copy", tr("Copy the command"), false, 24, 13)) {
        if (copy_text_to_clipboard(problem.substr(opens + 1, closes - opens - 1)))
          store.toast(UiToast::success, tr("Command copied"), tr("Give it to a shortcut in your desktop's keyboard settings"));
        else
          store.toast(UiToast::error, tr("Command not copied"), tr("The clipboard could not be set"));
      }
      ImGui::SameLine(0, px(8));
    }
    if (chord_button("##chord", store.chord(action), trf("Change the keyboard hotkey: {action}", {{"action", hotkey_label(action)}}), true, 24)) {
      env.panel.recording = action;
      env.panel.recorder_controller = false;
    }
    end_row();
    ImGui::PopID();
  }
  end_section();
  note(per_system(tr("Keyboard hotkeys work everywhere, including fullscreen games. Click a shortcut to change it."),
                  tr("Keyboard hotkeys work everywhere, including fullscreen games. Click a shortcut to change it. On Wayland, your desktop may ask you to approve shortcuts; bind any it leaves unbound in your desktop's settings.")));
  ImGui::Dummy(ImVec2(0, px(6)));
  if (button(tr("View all keybinds##hotkeys"), Variant::normal, "keyboard", false, 0, 32)) env.panel.keybinds_open = true;
  ImGui::SameLine();
  if (button(tr("Reset to defaults##hotkeys"), Variant::ghost, "undo")) {
    // Reset together. A row-by-row reset fails when another action still holds its default.
    store.attempt("config.set", hotkey_config_json(Config{}), tr("Hotkeys were not reset"), [&store](const Json&) {
      store.toast(UiToast::success, tr("Hotkeys reset"), tr("Keyboard chords and controller buttons are back to their defaults"));
    });
  }
  ImGui::Dummy(ImVec2(0, px(10)));
  draw_controller_map(env);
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
  begin_section("##sharefit", tr("Fit for Discord"));
  begin_row(tr("Upload limit"), tr("20 MB fits Discord's free limit. A boosted server takes 50 or 100 MB, Nitro 500."));
  {
    const std::vector<int> limits = share_limit_choices();
    const int current = static_cast<int>(store.config["share_limit_mib"].as_int(20));
    std::vector<std::string> labels;
    for (int limit : limits) labels.push_back(trf("{n} MB", {{"n", std::to_string(limit)}}));
    int selected = -1;
    for (size_t i = 0; i < limits.size(); ++i) {
      if (limits[i] == current) selected = static_cast<int>(i);
    }
    if (selected < 0) {  // a limit set by hand in config.json
      labels.push_back(trf("{n} MB", {{"n", std::to_string(current)}}));
      selected = static_cast<int>(limits.size());
    }
    if (segmented("##sharelimit", labels, selected) && selected < static_cast<int>(limits.size())) {
      set(env, "share_limit_mib", Json(limits[selected]));
    }
  }
  end_row();
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##webhook", tr("Discord servers"));
  for (const Json& hook : store.webhook["webhooks"].items()) {
    const std::string id = hook["id"].as_string();
    ImGui::PushID(id.c_str());
    begin_row(hook["name"].as_string(), trf("{hint}. Posts go to the channel configured in Discord.", {{"hint", hook["hint"].as_string()}}), pal().muted);
    if (button(tr("Remove##webhook"), Variant::ghost, "trash", panel.webhook_busy)) {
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
  constexpr float webhook_width = 230.0f;
  const float webhook_add_width = std::max(44.0f, unpx(text_width(fonts().strong, tr("Add"))) + 20.0f);
  begin_row(tr("Server name"), tr("Enter a name to recognize this destination. It is only stored on this PC."));
  text_field("##webhookname", panel.webhook_name, webhook_width, tr("Server name"), 120);
  const float webhook_field_height = unpx(ImGui::GetItemRectSize().y);
  if (panel.webhook_name.find_first_not_of(" \t\r\n") != std::string::npos &&
      panel.webhook_problem == "Enter a server name first.") {
    panel.webhook_problem.clear();
  }
  ImGui::SameLine();
  ImGui::Dummy(ImVec2(px(webhook_add_width), px(webhook_field_height)));
  end_row();
  begin_row(tr("Webhook URL"), tr("In Discord: Server Settings, Integrations, Webhooks. Choose the channel, then copy its webhook URL."));
  text_field("##webhookurl", panel.webhook_text, webhook_width, tr("Paste the webhook URL"), 400, ImGuiInputTextFlags_Password);
  ImGui::SameLine();
  if (button(tr("Add##webhook"), Variant::primary, nullptr, panel.webhook_busy || panel.webhook_text.empty(),
             webhook_add_width, webhook_field_height)) {
    std::string url = panel.webhook_text, name = panel.webhook_name;
    url.erase(0, url.find_first_not_of(" \t\r\n"));
    url.erase(url.find_last_not_of(" \t\r\n") + 1);
    name.erase(0, name.find_first_not_of(" \t\r\n"));
    name.erase(name.find_last_not_of(" \t\r\n") + 1);
    if (name.empty()) {
      panel.webhook_problem = tr("Enter a server name first.");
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
          store.toast(UiToast::success, tr("Server saved"), tr("Choose it when posting a clip to Discord"));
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
  begin_section("##links", tr("BuffrX links"));
  if (store.links.is_null()) {  // read once; link.changed keeps it current
    store.links = Json::object();
    store.refresh_links();
  }
  {
    const std::string name = store.config["share_sender_name"].as_string();
    begin_row(tr("Your name on links"),
              name.empty() ? tr("Left empty, a link says only that a friend sent it. Set it and the page shows \"Shared by\" and the name.")
                           : trf("A link says \"Shared by {name}\". Anyone who has the link sees it.", {{"name", name}}),
              panel.link_sender_problem.empty() ? pal().muted : pal().danger);
    if (panel.link_sender_text.empty() && !name.empty() && !ImGui::IsAnyItemActive()) panel.link_sender_text = name;
    text_field("##linksender", panel.link_sender_text, 230, tr("e.g. your name"), 32);
    ImGui::SameLine();
    if (button(tr("Save##linksender"), Variant::normal, nullptr, panel.link_sender_text == name, 0, webhook_field_height)) {
      std::string typed = panel.link_sender_text;
      typed.erase(0, typed.find_first_not_of(" \t"));
      typed.erase(typed.find_last_not_of(" \t") + 1);
      if (typed.size() > 32) {
        panel.link_sender_problem = tr("Keep it to 32 characters");
      } else {
        panel.link_sender_problem.clear();
        set(env, "share_sender_name", Json(typed));
      }
    }
    end_row();
    if (!panel.link_sender_problem.empty()) text(fonts().small, pal().danger, panel.link_sender_problem);
  }
  begin_row(tr("Link upload speed"), tr("Unlimited sends a clip as fast as your connection allows. A cap keeps a share from using all of your upload."));
  {
    const int caps[5] = {0, 25000, 50000, 100000, 200000};
    const int current = static_cast<int>(store.config["share_upload_kbps"].as_int(0));
    std::vector<std::string> labels = {tr("Unlimited"), tr("25 Mbit/s"), tr("50 Mbit/s"), tr("100 Mbit/s"), tr("200 Mbit/s")};
    int selected = -1;
    for (int i = 0; i < 5; ++i) {
      if (caps[i] == current) selected = i;
    }
    if (selected < 0) {  // a cap set by hand in config.json
      labels.push_back(trf("{n} Mbit/s", {{"n", std::to_string(current / 1000)}}));
      selected = 5;
    }
    if (segmented("##uploadcap", labels, selected) && selected < 5) set(env, "share_upload_kbps", Json(caps[selected]));
  }
  end_row();
  {
    const auto& links = store.links["links"].items();
    if (links.empty()) {
      begin_row(tr("Live links"), tr("None. Make one from a clip's Share sheet."));
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (px(26) - fonts().body->LegacySize) / 2);
      text(fonts().body, pal().muted, tr("None"));
      end_row();
    }
    for (const Json& link : links) {
      ImGui::PushID(link["id"].as_string().c_str());
      const int64_t left = link["expires"].as_int() - static_cast<int64_t>(std::time(nullptr));
      begin_row(link["name"].as_string(), trn("{n} download", "{n} downloads", link["viewers"].as_int()) + " \xC2\xB7 " + link_expiry(left), pal().muted);
      if (button(tr("Stop##live"), Variant::ghost, "close", false)) {
        Json args = Json::object();
        args.set("id", link["id"]);
        store.attempt("link.stop", args, tr("The link did not stop"));
      }
      end_row();
      ImGui::PopID();
    }
  }
  end_section();
  note(tr("Nothing leaves this PC unless you share. The network is used only when you press it."));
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
    const bool pressed = ImGui::InvisibleButton("theme", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();
    ImGui::PopID();
    const bool on = chosen == t.id;
    draw->AddRectFilled(min, max, color(t.ground));
    draw_focus_ring(draw, min, max, focused);
    // A small pane inside the tile, with the theme's accent as its focus border and a filled row.
    const ImVec2 pane_min(min.x + px(8), min.y + px(8)), pane_max(max.x - px(8), max.y - px(8));
    draw->AddRectFilled(pane_min, pane_max, color(t.tile));
    draw->AddRect(pane_min, pane_max, color(t.line));
    draw->AddRectFilled(ImVec2(pane_min.x + px(6), pane_max.y - px(12)), ImVec2(pane_min.x + px(34), pane_max.y - px(6)), color(t.acc));
    draw->AddRectFilled(ImVec2(pane_min.x + px(38), pane_max.y - px(12)), ImVec2(pane_min.x + px(52), pane_max.y - px(6)), color(t.raised));
    // The name, and the hint that tells the themes apart ("ember orange", "arcade yellow"), each in the
    // theme's own text colours.
    put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(pane_min.x + px(6), pane_min.y + px(4)), color(t.fg), t.name);
    // A hint too long for the tile breaks after its comma instead of running under the edge.
    std::string first = tr(t.hint), second;
    const float hint_room = pane_max.x - pane_min.x - px(14);
    if (text_width(fonts().label, first) > hint_room) {
      const size_t comma = first.find(", ");
      if (comma != std::string::npos) {
        second = first.substr(comma + 2);
        first.resize(comma + 1);
      } else if (const std::vector<std::string> lines = text_lines(fonts().label, fonts().label->LegacySize, first, hint_room); lines.size() > 1) {
        first = lines[0];
        second = lines[1];
      }
    }
    draw->PushClipRect(pane_min, ImVec2(pane_max.x - px(4), pane_max.y), true);
    const float hint_y = pane_min.y + px(6) + fonts().strong->LegacySize;
    put_text(draw, fonts().label, fonts().label->LegacySize, ImVec2(pane_min.x + px(6), hint_y), color(t.muted), first.c_str());
    if (!second.empty()) {
      put_text(draw, fonts().label, fonts().label->LegacySize, ImVec2(pane_min.x + px(6), hint_y + fonts().label->LegacySize + px(1)),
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
  note(tr("Clutch is the main theme. The editor and the notification card follow the one chosen here."));
}

// The languages as tiles, each with its flag and its name in its own words, so a person finds theirs whatever is on now.
void language_section(ViewEnv& env) {
  begin_section("##languages", tr("Language"));
  const std::string chosen = env.store.config["language"].as_string("auto");
  const std::vector<l10n::Language>& all = l10n::languages();
  const std::string system = l10n::resolve(all, "auto", l10n::system_languages());
  const float avail = ImGui::GetContentRegionAvail().x, gap = px(8);
  const int columns = avail > px(600) ? 3 : 2;
  const float w = std::floor((avail - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns)), h = px(44);
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  for (size_t i = 0; i <= all.size(); ++i) {
    const bool automatic = i == 0;
    const l10n::Language* one = automatic ? nullptr : &all[i - 1];
    const std::string id = automatic ? "auto" : one->id;
    std::string name = automatic ? tr("System") : one->name, under = automatic ? std::string() : tr(one->english);
    for (const l10n::Language& other : all) {
      if (!automatic || other.id != system) continue;
      one = &other;
      under = other.name;
    }
    const size_t at = i;
    const ImVec2 min(origin.x + static_cast<float>(at % static_cast<size_t>(columns)) * (w + gap), origin.y + static_cast<float>(at / static_cast<size_t>(columns)) * (h + gap));
    const ImVec2 max(min.x + w, min.y + h);
    ImGui::SetCursorScreenPos(min);
    ImGui::PushID(id.c_str());
    const bool pressed = ImGui::InvisibleButton("language", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered(), focused = ImGui::IsItemFocused();
    ImGui::PopID();
    const bool on = chosen == id;
    draw->AddRectFilled(min, max, on ? pal().accent_soft : hovered ? pal().hover : pal().canvas);
    draw_focus_ring(draw, min, max, focused);
    const float border = on ? px(2) : 1.0f;
    draw->AddRect(ImVec2(min.x + border / 2, min.y + border / 2), ImVec2(max.x - border / 2, max.y - border / 2),
                  on ? pal().accent : hovered ? pal().muted : pal().line, 0, 0, border);
    const ImVec2 flag_min(min.x + px(12), min.y + (h - px(21)) / 2), flag_max(flag_min.x + px(28), flag_min.y + px(21));
    const ImTextureID flag = one ? env.images.get(l10n::folder() + fs::kSep + "flags" + fs::kSep + one->flag + ".png", 64) : 0;
    if (flag) draw->AddImage(flag, flag_min, flag_max);
    draw->AddRect(flag_min, flag_max, pal().line_strong);
    const float x = flag_max.x + px(12), room = max.x - px(8) - x;
    const bool twice = !under.empty() && under != name;
    ImGui::SetCursorScreenPos(ImVec2(x, twice ? min.y + px(6) : min.y + (h - fonts().strong->LegacySize) / 2));
    text_ellipsis(fonts().strong, pal().ink, name, room, false);
    if (twice) {
      ImGui::SetCursorScreenPos(ImVec2(x, min.y + px(24)));
      text_ellipsis(fonts().tiny, pal().muted, under, room, false);
    }
    if (pressed && !on) set(env, "language", Json(id));
  }
  const size_t rows = (all.size() + static_cast<size_t>(columns)) / static_cast<size_t>(columns);
  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + static_cast<float>(rows) * (h + gap)));
  ImGui::Dummy(ImVec2(avail, 0));
  note(tr("An open editor or Timeline changes its language the next time it opens."));
  end_section();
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
  const float space = text_size(font, size, 0, " ").x;
  const bool rtl = l10n::active() && l10n::active()->language.rtl;
  float x = 0, y = 0;
  for (const auto& [words, color] : runs) {
    for (const std::string& piece : breakable_pieces(words)) {
      const bool spaced = piece.back() == ' ';
      const std::string word = spaced ? piece.substr(0, piece.size() - 1) : piece;
      const float w = text_size(font, size, 0, word.c_str()).x;
      if (x > 0 && x + w > width) x = 0, y += line;
      if (draw) put_text(ImGui::GetWindowDrawList(), font, size, ImVec2(at.x + (rtl ? width - x - w : x), at.y + y), color, word.c_str());
      x += w + (spaced ? space : 0.0f);
    }
  }
  return y + line;
}

// Why BuffrX was built, closed to its first paragraph or whole. The words are the owner's: change them only when asked.
float about_story(bool open, ImVec2 at, float width, bool draw) {
  const ImU32 ink = ImGui::GetColorU32(pal().ink), muted = ImGui::GetColorU32(pal().muted), accent = ImGui::GetColorU32(pal().accent);
  std::vector<StoryRuns> story = {
      {{tr("BuffrX began as a side project of mine. I wanted to record my games, but my choices were my GPU vendor's software, "
        "which only works with their cards, or a clipping app so bloated it got in the way of the game."), ink}}};
  if (open) {
    story.push_back({{tr("Neither felt right, and that is when the thought hit me:"), ink},
                     {tr("why not one app that clips, records, edits and shares, whatever card you have?"), accent},
                     {tr("Something light enough to leave running, and simple enough that you forget it is there until you need it."), ink}});
    story.push_back({{tr("So I started building it. At first it was only for me, and I kept adding the things I found myself missing. "
                      "The more I used it, the less sense it made to keep it to myself, which is why it is now free for everyone."), ink}});
    story.push_back({{tr("It comes with no accounts, no ads and no tracking, because I would not want any of those on my own PC "
                      "either. And since I use it myself, I keep working to make it better."), ink}});
    story.push_back({{tr("Thanks for being here."), muted}});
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
  env.store.attempt("app.open_url", args, tr("The link did not open"));
}

// One way out, as a row of the left column.
void about_link(ViewEnv& env, const char* id, const char* icon, const char* name, const char* url, ImVec2 at, float width) {
  ImGui::SetCursorScreenPos(at);
  const float h = px(kAboutLink), glyph = px(15);
  if (ImGui::InvisibleButton(id, ImVec2(width, h), ImGuiButtonFlags_EnableNav)) about_open(env, url);
  const bool lit = ImGui::IsItemHovered() || item_focus_visible();
  const ImU32 color = ImGui::GetColorU32(mix(pal().ink, pal().accent, anim_item(lit ? 1.0f : 0.0f, kRateHover)));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddLine(at, ImVec2(at.x + width, at.y), ImGui::GetColorU32(pal().line));
  draw_icon(draw, icon, ImVec2(at.x + px(16), at.y + (h - glyph) / 2), glyph, color);
  put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(at.x + px(40), at.y + (h - fonts().strong->LegacySize) / 2), color, name);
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
  const ImVec2 text = text_size(font, font->LegacySize, 0, words.c_str());
  const ImVec2 min(at.x + px(10), at.y - px(10) - text.y);
  draw->AddRectFilled(ImVec2(min.x - px(4), min.y - px(1)), ImVec2(min.x + text.x + px(4), min.y + text.y + px(1)),
                      with_alpha(pal().canvas, 0.85f * f.count_alpha));
  put_text(draw, font, font->LegacySize, min, with_alpha(pal().ink, f.count_alpha), words.c_str());
}

// The easter egg's prize, at the right above `sheet_max`, or above the foot of what is on screen.
void about_toast(ImDrawList* draw, ImVec2 sheet_max, float risen) {
  const char* head = tr("Achievement unlocked");
  const char* name = tr("Professional logo bully");
  const std::string clicks = trf("{n} clicks. Clips saved by doing this: 0.", {{"n", std::to_string(kAboutBreak)}});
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
  put_text(draw, tiny, tiny->LegacySize, ImVec2(min.x + pad + px(18), y), pal().accent, head);
  y += tiny->LegacySize + gap;
  put_text(draw, strong, strong->LegacySize, ImVec2(min.x + pad, y), pal().ink, name);
  y += strong->LegacySize + gap;
  put_text(draw, tiny, tiny->LegacySize, ImVec2(min.x + pad, y), pal().muted, line);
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
    line = trf("Getting {version} \xC2\xB7 {n}%", {{"version", to}, {"n", std::to_string(update["percent"].as_int(0))}}), dot = pal().accent;
  } else if (ready) {
    line = trf("{version} is ready", {{"version", to}}), dot = pal().accent;
  } else if (state == "installing") {
    line = trf("Installing {version}\xE2\x80\xA6", {{"version", to}}), dot = pal().accent;
  } else if (state == "failed") {
    line = tr_message(update["error"].as_string("The update did not download")), dot = pal().danger, brief = tr("Download failed");
  } else if (state == "manual" && !update["error"].as_string().empty()) {
    line = tr_message(update["error"].as_string()), dot = pal().warn, brief = tr("Update by hand");
  } else if (panel.update_checking) {
    line = tr("Checking for updates\xE2\x80\xA6");
  } else if (!panel.update_error.empty()) {
    line = tr_message(panel.update_error), dot = pal().danger, brief = tr("Could not check");
  } else if (newer) {
    line = trf("Update {version} available", {{"version", update_version_text(panel.update_latest)}}), dot = pal().accent;
  } else if (!panel.update_latest.empty()) {
    line = tr("Up to date"), dot = pal().ok;
  } else {
    line = tr("Not checked yet");
  }
  std::string full = line;
  const bool checked = panel.update_checking || !panel.update_error.empty() || newer || !panel.update_latest.empty();
  if (!panel.update_checking && (state.empty() || state == "idle") && checked && panel.update_checked_ms > 0) {
    full += " \xC2\xB7 " + trf("checked {ago}", {{"ago", format_ago(panel.update_checked_ms / 1000, static_cast<int64_t>(std::time(nullptr)))}});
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
  const bool lit = ImGui::IsItemHovered() || item_focus_visible();  // the keys reach it too
  const float press = 1 + 0.04f * anim_item(lit ? 1.0f : 0.0f, kRateHover) - 0.14f * press_t();
  const AboutFrame play = about_frame(panel.about, now, anim_enabled());
  if (play.moving) anim_touch();
  put_text(draw, fonts().display, fonts().display->LegacySize, ImVec2(origin.x + px(16), origin.y + name_top), ink, "BuffrX");
  const std::string version_line = hello.is_null() ? std::string(tr("Connecting\xE2\x80\xA6")) : trf("Version {version}", {{"version", version}});
  put_text(draw, tiny, tiny->LegacySize, ImVec2(origin.x + px(16), origin.y + name_top + fonts().display->LegacySize + px(6)), muted,
                version_line.c_str());
  const ImVec2 love(origin.x + px(16), origin.y + love_top);
  if (play.line) {
    float y = love.y;  // a break is in the words; its lines sit like the love line's
    for (const char* from = play.line; from;) {
      const char* end = std::strchr(from, '\n');
      put_text(draw, strong, tiny->LegacySize, ImVec2(love.x, y), accent, from, end);
      from = end ? end + 1 : nullptr;
      y += px(16);
    }
  } else {
    put_text(draw, strong, tiny->LegacySize, love, accent, tr("Made with love"));
    const float words = text_size(strong, tiny->LegacySize, 0, tr("Made with love")).x;
    draw_icon(draw, "heart", ImVec2(love.x + words + px(5), love.y), px(12), accent, 1.7f, true);
    put_text(draw, strong, tiny->LegacySize, ImVec2(love.x, love.y + px(16)), accent, tr("by one developer"));
  }
  ImGui::SetCursorScreenPos(ImVec2(origin.x + px(16), origin.y + buttons_top));
  if (button(tr("What's new##about"), Variant::normal, "star", hello.is_null(), kAboutAside - 32, 32)) {
    panel.notes_preview_version.clear();
    panel.notes_preview_body.clear();
    panel.notes_open = true;
  }
  ImGui::SetCursorScreenPos(ImVec2(origin.x + px(16), origin.y + buttons_top + px(38)));
  if (button(tr("View releases##about"), Variant::normal, "external", false, kAboutAside - 32, 32)) about_open(env, kReleasesUrl);
  const float links = origin.y + body - 3 * px(kAboutLink);
  about_link(env, "##about_github", "github", "GitHub", kGithubUrl, ImVec2(origin.x, links), aside);
  about_link(env, "##about_discord", "discord", "Discord", kDiscordUrl, ImVec2(origin.x, links + px(kAboutLink)), aside);
  about_link(env, "##about_site", "globe", tr("Website"), kSiteUrl, ImVec2(origin.x, links + 2 * px(kAboutLink)), aside);

  // Why it was built.
  const ImVec2 head(right + pad, origin.y + pad);
  put_text(draw, title, title->LegacySize, head, ink, tr("Why I built it"));
  put_text(draw, title, title->LegacySize, ImVec2(head.x + text_width(title, tr("Why I built it")) + text_width(title, " "), head.y), accent, "//");
  about_story(panel.about_story, ImVec2(right + pad, origin.y + story_top), column - 2 * pad, true);
  ImGui::SetCursorScreenPos(ImVec2(right + pad, origin.y + toggle_top));
  if (button(panel.about_story ? tr("Show less##about_story") : tr("Read the full story##about_story"),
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
    if (button(tr("Restart to update##update_restart_row"), Variant::primary, "refresh", recording, check_w, 32)) env.shell.install_update();
  } else if (offer_page) {
    if (button(tr("Release page##update_release_row"), Variant::primary, "external", false, check_w, 32)) about_open(env, kReleasesUrl);
  } else if (button(panel.update_checking ? tr("Checking\xE2\x80\xA6##check") : tr("Check updates##check"), Variant::normal, "refresh",
                    panel.update_checking, check_w, 32)) {
    env.shell.check_update(true);
  }
  ImGui::SetCursorScreenPos(ImVec2(restart_x, row_y));
  if (button(panel.restarting ? tr("Restarting\xE2\x80\xA6##restart") : tr("Restart engine##restart"), Variant::normal, "refresh",
             panel.restarting, restart_w, 32)) {
    panel.restarting = true;
    env.store.bridge_call("engine.restart", Json::object(), [&panel, &store = env.store](bool ok, const Json&, const std::string& error) {
      panel.restarting = false;
      if (ok) store.toast(UiToast::success, tr("Engine restarted"));
      else store.toast(UiToast::error, tr("The engine did not restart"), error);
    });
  }

  // The small print: who, and under what.
  const float legal_y = origin.y + body + px(12);
  const char* owner = "\xC2\xA9 2026 BuffrX";
  put_text(draw, strong, tiny->LegacySize, ImVec2(origin.x + px(16), legal_y), ink, owner);
  const char* between = " \xC2\xB7 ";
  float after = origin.x + px(16) + text_size(strong, tiny->LegacySize, 0, owner).x;
  put_text(draw, tiny, tiny->LegacySize, ImVec2(after, legal_y), ink, between);
  after += text_size(tiny, tiny->LegacySize, 0, between).x;
  put_text(draw, tiny, tiny->LegacySize, ImVec2(after, legal_y), ink, tr("Free and open source"));
  const char* license = "GNU GPL v2.0 or later";
  const ImVec2 size = text_size(tiny, tiny->LegacySize, 0, license);
  const ImVec2 at(origin.x + width - px(32) - size.x, legal_y);
  ImGui::SetCursorScreenPos(at);
  if (ImGui::InvisibleButton("##about_license", ImVec2(size.x + px(16), size.y), ImGuiButtonFlags_EnableNav)) about_open(env, kLicenseUrl);
  put_text(draw, tiny, tiny->LegacySize, at, accent, license);
  draw_icon(draw, "external", ImVec2(at.x + size.x + px(5), at.y), px(11), accent);
  if (ImGui::IsItemHovered() || item_focus_visible()) {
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
  begin_section("##uiscale", tr("Interface size"));
  begin_row(tr("UI scale"), tr("Changes the panel and quick panel. The panel scales down if needed to fit the screen."));
  int scale = static_cast<int>(env.store.config["ui_scale_percent"].as_int(100));
  if (slider_commit("##uiscale", scale, 75, 150, "%d%%", 220)) set(env, "ui_scale_percent", Json(scale));
  end_row();
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##themes", tr("themes"));
  theme_grid(env);
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  sounds_section(env);
}

void system_section(ViewEnv& env) {
  PanelState& panel = env.panel;
  const Json& config = env.store.config;
  begin_section("##notifications", tr("Notifications"));
  const bool master_on = config["notifications"].as_bool(true);
  const bool hide_cards = config["hide_notification_cards"].as_bool(false);
  const bool sound_on = config["notification_sound"].as_bool(true);
  const bool cards = master_on && !hide_cards;
  const bool sounds = master_on && sound_on;
  // Every row in Notifications shares one exact 28 px control height so divider spacing is uniform.
  const float row_h = px(28);

  // Row 1: Unified notification mode with individual hover explainers per option.
  begin_row(tr("Mode"), "", 0, row_h);
  {
    int mode = !master_on ? 0 : hide_cards ? 1 : !sound_on ? 2 : 3;
    if (segmented("##notice_mode", {tr("Off"), tr("Sound"), tr("Cards"), tr("All")}, mode, 0.0f, 28, fonts().small, 12.0f,
                  {tr("Silences everything: no popup cards and no notification chimes."),
                   tr("Plays chimes for saves and markers without showing popup cards."),
                   tr("Shows popup notification cards silently without chimes."),
                   tr("Shows popup notification cards together with notification chimes.")})) {
      Json patch = Json::object();
      patch.set("notifications", Json(mode != 0));
      patch.set("hide_notification_cards", Json(mode == 1));
      patch.set("notification_sound", Json(mode == 1 || mode == 3));
      env.store.set_config(patch);
    }
  }
  end_row();

  // Row 2: One grouped event chip bar replacing four separate event toggle rows.
  ImGui::BeginDisabled(!master_on);
  begin_row(tr("Show for"), tr("Pick which events notify you."), 0, row_h);
  {
    struct EventChip {
      const char* key;
      const char* label;
      const char* tip;
      bool needs_cards;
    };
    const EventChip events[] = {
        {"notify_saves", tr("Saves"), tr("Clips, screenshots and finished recordings."), false},
        {"notify_marker", tr("Markers"), per_system(tr("Marker added card (expand to undo)."), tr("Marker added, with an undo button.")), true},
        {"notify_game", tr("Game"), tr("Silent card when a game is detected."), true},
        {"notify_session", tr("Recap"), per_system(tr("Expanded recap on game exit when you saved something."), tr("Recap on game exit when you saved something.")), true},
    };
    const float chip_h = px(28);
    const float chip_gap = px(4);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (int i = 0; i < 4; ++i) {
      if (i > 0) ImGui::SameLine(0, chip_gap);
      const EventChip& ev = events[i];
      const bool disabled_chip = !master_on || (ev.needs_cards && !cards);
      const bool active_chip = config[ev.key].as_bool(true);
      const float chip_w = text_width(fonts().small, ev.label) + px(18);
      ImGui::PushID(ev.key);
      ImGui::BeginDisabled(disabled_chip);
      const ImVec2 cmin = ImGui::GetCursorScreenPos();
      const ImVec2 cmax(cmin.x + chip_w, cmin.y + chip_h);
      const bool clicked = ImGui::InvisibleButton("##evchip", ImVec2(chip_w, chip_h), ImGuiButtonFlags_EnableNav);
      const bool hovered = ImGui::IsItemHovered();
      const bool focused = item_focus_visible();
      ImGui::EndDisabled();
      const bool lit = active_chip && !disabled_chip;
      draw->AddRectFilled(cmin, cmax, lit ? with_alpha(pal().accent, hovered || focused ? 0.24f : 0.14f) : pal().canvas);
      draw->AddRect(cmin, cmax, lit ? pal().accent : (hovered || focused ? pal().muted : pal().line), 0.0f, 0,
                    focused ? px(2) : 1.0f);
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(cmin.x + (chip_w - text_width(fonts().small, ev.label)) * 0.5f,
                           cmin.y + (chip_h - fonts().small->LegacySize) * 0.5f),
                    disabled_chip ? pal().faint : lit ? pal().accent : (hovered ? pal().ink : pal().muted),
                    ev.label);
      tooltip(ev.tip);
      if (clicked && !disabled_chip) set(env, ev.key, Json(!active_chip));
      ImGui::PopID();
    }
  }
  end_row();
  ImGui::EndDisabled();

  // Row 3: Card duration (vertically centered inside the exact same 28 px row height).
  ImGui::BeginDisabled(!cards);
  begin_row(tr("Card duration"), per_system(tr("How long a notification card stays on screen. Expanding pauses the timer."),
                                         tr("How long a notification stays on screen. Your desktop may show it for less time.")), 0, row_h);
  {
    const float y0 = ImGui::GetCursorPosY();
    const float slider_h = ImGui::GetFontSize() + px(6);
    const float pad_top = std::max(0.0f, (row_h - slider_h) * 0.5f);
    if (pad_top > 0.5f) ImGui::SetCursorPosY(y0 + pad_top);
    int seconds = static_cast<int>(config["notification_seconds"].as_int(5));
    if (slider_commit("##notice_duration", seconds, 1, 30, trf("{n} s", {{"n", "%d"}}).c_str(), 180)) set(env, "notification_seconds", Json(seconds));
  }
  end_row();
  ImGui::EndDisabled();

  // Row 4 & 5: Fullscreen display & recording chimes (native 28 px switch_row, exact bottom padding).
  switch_row(env, "notify_over_fullscreen", tr("Show over fullscreen games"),
             per_system(tr("Off hides popup cards over fullscreen games to protect frame pacing. Warnings still show."),
                        tr("Your desktop decides whether notifications show over fullscreen games. Warnings still show.")), !cards);
  switch_row(env, "notify_sound_while_recording", tr("Chimes while recording"),
             tr("Play notification chimes during a manual recording. Turn off to keep chimes out of your clip audio."), !sounds);
  end_section();
  note(per_system(tr("Change the expand shortcut in Settings > Hotkeys, and chime sounds in Settings > Theme."),
                  tr("Change the notification's shortcut in Settings > Hotkeys, and chime sounds in Settings > Theme.")));
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##startup", tr("Startup"));
  switch_row(env, "launch_on_startup", per_system(tr("Start with Windows"), tr("Start when you sign in")), tr("BuffrX starts buffering when you sign in."));
  switch_row(env, "start_minimized", per_system(tr("Start in the tray"), tr("Start hidden")),
             per_system(tr("No window at sign-in; the tray icon opens it."),
                        tr("No window at sign-in; launch BuffrX again or use the Panel hotkey to open it.")));
  // Buffering at startup is separate from starting at all: someone who only wants the hotkeys and
  // the editor still wants BuffrX open, just not a ring filling the disk behind it.
  switch_row(env, "start_buffering", tr("Start buffering"), tr("Off means the ring waits until you ask, from the tray or the panel."));
  // Nothing is written while the capture works (recovery_policy.h): this row only decides whether the RAM ring is
  // saved when the engine notices a fault that would otherwise lose it.
  switch_row(env, "crash_recovery", tr("Save the buffer if capture fails"),
             tr("When the capture freezes or the recording stops by itself, save what the buffer still holds as a clip. "
             "Writes nothing while everything runs; a kill or a power cut loses the buffer either way."));
  // A running engine cannot change its own token. Report its actual token and any pending change. Capture on Linux does not
  // depend on rights, so there is nothing to ask for.
  if (kOnWindows) {
    const bool wants = config["run_as_admin"].as_bool();
    const bool now = env.store.status["is_elevated"].as_bool();
    const std::string hint = wants && now ? tr("BuffrX is running as administrator.")
                             : wants ? tr("Quit BuffrX from the tray, then launch it again. Windows will ask for permission.")
                             : now ? tr("BuffrX is running as administrator. Quit and launch it again to turn this off.")
                                   : tr("Off \xE2\x80\x94 needed for anti-cheat games.");
    switch_row(env, "run_as_admin", tr("Run as administrator"), hint, false, pal().muted);
  }
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##files", tr("Support"));
  begin_row(tr("Data folder"), tr("Settings, profiles, the library and the logs live here."), pal().muted);
  if (button(tr("Open##datadir"), Variant::ghost, "folder", false, 0, 30)) {
    Json args = Json::object();
    args.set("kind", Json("data"));
    env.store.attempt("app.open_folder", args, tr("The folder did not open"));
  }
  end_row();
  begin_row(tr("Logs"), tr("What the engine did."), pal().muted);
  if (button(tr("Open##logsdir"), Variant::ghost, "folder", false, 0, 30)) {
    Json args = Json::object();
    args.set("kind", Json("logs"));
    env.store.attempt("app.open_folder", args, tr("The folder did not open"));
  }
  end_row();
  begin_row(tr("Bug report file"), tr("Your hardware, settings, recent problems and the log in one file. Nothing is sent."), pal().muted);
  if (button(panel.report_busy ? tr("Working##bundle") : tr("Copy file"), Variant::ghost, "copy", panel.report_busy, 0, 30)) {
    panel.report_busy = true;
    Json args = Json::object();
    args.set("copy", Json(true));
    env.store.bridge_call("logs.bundle", args, [&store = env.store, &panel](bool ok, const Json& reply, const std::string& error) {
      panel.report_busy = false;
      if (!ok) {
        store.toast(UiToast::error, tr("The bundle could not be made"), error);
        return;
      }
      if (reply["copied"].as_bool(false)) {
        store.toast(UiToast::success, tr("Bundle copied"), tr("Paste it into your message with Ctrl+V."));
      } else {
        Json open = Json::object();
        open.set("kind", Json("data"));
        store.attempt("app.open_folder", open, tr("The folder did not open"));
        store.toast(UiToast::success, tr("Bundle ready"), tr("It is in the folder that opened."));
      }
    });
  }
  end_row();
  begin_row(tr("GPU self-test"),
            panel.selftest_busy ? tr("Testing every video encoder. This takes about a minute.")
            : !panel.selftest_result.empty() ? panel.selftest_result
                                             : tr("Tests every video encoder on this PC, about a minute. Nothing is sent."),
            !panel.selftest_busy && !panel.selftest_passed ? pal().warn : pal().muted);
  const std::string percent = std::to_string(env.store.selftest_percent) + "%##selftest";
  if (button(panel.selftest_busy ? percent.c_str() : tr("Run"), Variant::ghost, "copy", panel.selftest_busy, 0, 30)) {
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
        panel.selftest_result = trf("The self-test could not run: {error}", {{"error", tr_message(error)}});
        store.toast(UiToast::error, tr("The self-test could not run"), error);
        return;
      }
      panel.selftest_passed = reply["passed"].as_bool(false);
      panel.selftest_result = tr_message(reply["verdict"].as_string());
      const bool copied = reply["copied"].as_bool(false);
      panel.selftest_result += std::string(" ") + (copied ? tr("Report copied: paste it with Ctrl+V.") : tr("The report is in the data folder."));
      store.toast(panel.selftest_passed ? UiToast::success : UiToast::error, tr("Self-test finished"), panel.selftest_result);
    });
  }
  end_row();
  end_section();
  ImGui::Dummy(ImVec2(0, px(6)));
  begin_section("##reset", tr("Reset"));
  begin_row(tr("Reset all settings"), tr("Picture, audio, hotkeys, storage and sharing go back to their defaults. Files are untouched."));
  {
    // 0 is "not armed": the signed compare alone reads a machine up more than 24.8 days (now past
    // 2^31) as always armed, which would show the destructive button armed on first sight.
    const bool reset_armed = panel.reset_armed_until != 0 && static_cast<int32_t>(env.now_ms - panel.reset_armed_until) < 0;
    if (button(reset_armed ? tr("Reset everything?") : tr("Reset all"), reset_armed ? Variant::danger : Variant::ghost, "undo", false, 0, 26)) {
      if (!reset_armed) {
        panel.reset_armed_until = env.now_ms + 4000;
      } else {
        panel.reset_armed_until = 0;
        env.store.attempt("config.reset", Json::object(), tr("The settings were not reset"), [&store = env.store](const Json& data) {
          store.config = data;
          store.toast(UiToast::success, tr("Settings reset"), tr("Clips, recordings, screenshots and profiles are untouched."));
        });
      }
    }
    tooltip(reset_armed ? tr("Press again to reset every setting. It cannot be undone.")
                        : tr("Put every setting back to its default."));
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
    panel.import_asked = false;
    if (!panel.encoder_loading) panel.encoder = Json();
    panel.encoder_failed = false;
    panel.picking_window = false;  // reopening Settings never shows a stale picker
    panel.filename_format = env.store.config["filename_format"].as_string("%CCYY-%MM-%DD %hh-%mm-%ss");
  }
  // LB/RB switch Settings sections cleanly on controller; on keyboard, digits 1-9 jump sections and
  // Up/Down switch sections only when no control inside the page is focused (so D-pad/stick navigates controls!).
  if (!ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) && !panel.popup_was_open) {
    if (panel.pad.rb && at < kSectionCount - 1) panel.settings = kSections[at + 1].id;
    if (panel.pad.lb && at > 0) panel.settings = kSections[at - 1].id;
    if (panel.pad.lb || panel.pad.rb) panel.nav_to = "section";
    if (!panel.pad_active && ImGui::GetFocusID() == 0) {
      if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) && at < kSectionCount - 1) panel.settings = kSections[at + 1].id;
      if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) && at > 0) panel.settings = kSections[at - 1].id;
    }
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
  begin_nav_column("##spine", ImVec2(spine_w, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollWithMouse);
  ImGui::Dummy(ImVec2(0, px(2)));
  {
    // What is running, measured first so the list above it knows its height. Performance mode is a layer over the
    // user's own settings, so while it is on the pane says only that: the encoder and the numbers behind it are not
    // the ones the person chose.
    const bool performance_on = env.store.status["performance"]["active"].as_bool(false);
    const std::string summary_title =
        performance_on ? tr("Performance mode on") : lower_ascii(encoder_name(env.store.status["encoder"].as_string()));
    std::string summary;
    if (!performance_on) {
      summary = tr("Reading settings\xE2\x80\xA6");
      if (config.is_object()) {
        // The encoder line above already names the codec.
        summary = trf("{quality} quality \xC2\xB7 {n} fps \xC2\xB7 {length} buffer", {{"quality", lower_ascii(quality_label(config["quality"].as_string("high")))}, {"n", std::to_string(config["capture_fps"].as_int())}, {"length", format_span(config["buffer_seconds"].as_double())}});
      }
    }
    const float summary_h = px(15) * 2 + fonts().strong->LegacySize + px(18) +
                            (summary.empty() ? 0.0f
                                             : text_size(fonts().small, fonts().small->LegacySize, spine_w - px(28), summary.c_str()).y);
    // The list never shrinks below the height its rows need, so a short window scrolls the spine rather
    // than squeezing the last sections out of the pane underneath it.
    const float rows_h = px(33) * (kSectionCount + 1) + px(9) + px(26);
    const float room = ImGui::GetContentRegionAvail().y - summary_h - gap - px(1);
    begin_pane("##sections", tr("settings"), ImVec2(-1, std::max(rows_h, room)));
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float w = ImGui::GetContentRegionAvail().x, h = px(32);
    auto row = [&](const char* id, const char* icon, const std::string& name, const char* key, bool on) {
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h), ImGuiButtonFlags_EnableNav);
      if (on && panel.nav_to == "section") ImGui::FocusItem();
      const bool hovered = ImGui::IsItemHovered();
      const bool focused = item_focus_visible();
      // The accent moves between sections with a fade; a hovered or focused one warms up.
      const float chosen = anim_item(on ? 1.0f : 0.0f, kRateState, 0x5ec7u);
      const float hover = anim_item(hovered || focused ? 1.0f : 0.0f, kRateHover);
      if (hover > 0.0f && chosen < 1.0f) draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), with_alpha(pal().raised, hover * (1.0f - chosen)));
      if (chosen > 0.0f) draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), with_alpha(pal().accent, chosen));
      draw_focus_ring(draw, pos, ImVec2(pos.x + w, pos.y + h), focused);
      const ImU32 fg = mix(mix(pal().muted, pal().ink, hover), pal().on_accent, chosen);
      const float glyph = px(15);
      draw_icon(draw, icon, ImVec2(pos.x + px(8), pos.y + (h - glyph) / 2), glyph, fg);
      put_text(draw, on ? fonts().strong : fonts().body, fonts().body->LegacySize, ImVec2(pos.x + px(32), pos.y + (h - fonts().body->LegacySize) / 2),
                    on ? pal().on_accent : hovered ? pal().ink : pal().ink, name.c_str());
      if (key) {
        put_text(draw, fonts().label, fonts().label->LegacySize,
                      ImVec2(pos.x + w - px(8) - text_width(fonts().label, key), pos.y + (h - fonts().label->LegacySize) / 2), fg, key);
      }
      ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + h + px(1)));
      return pressed;
    };
    if (row("##back", "chevronLeft", tr("Panel"), "esc", false)) panel.settings.clear();
    const ImVec2 rule = ImGui::GetCursorScreenPos();
    draw->AddLine(ImVec2(rule.x, rule.y + px(4)), ImVec2(rule.x + w, rule.y + px(4)), pal().line);
    ImGui::SetCursorScreenPos(ImVec2(rule.x, rule.y + px(9)));
    for (int i = 0; i < kSectionCount; ++i) {
      ImGui::PushID(i);
      // Each section shows the digit that jumps to it; Up and Down also move through them. About has no
      // digit: the keys reach the first nine, and the list ends on the page that is not a setting.
      char digit[3] = {0, 0, 0};
      if (i < 9) digit[0] = static_cast<char>('1' + i);
      if (row("##section", kSections[i].icon, tr(kSections[i].label), i < 9 ? digit : nullptr, i == at)) panel.settings = kSections[i].id;
      ImGui::PopID();
    }
    end_pane();
    begin_pane("##running", tr("running"), ImVec2(-1, 0));
    text_ellipsis(fonts().strong, pal().ink, summary_title, spine_w - px(28));
    if (!summary.empty()) {
      ImGui::Dummy(ImVec2(0, px(4) - ImGui::GetStyle().ItemSpacing.y));
      text_wrapped(fonts().small, pal().muted, summary, spine_w - px(28));
    }
    end_pane();
  }
  end_nav_column();
  ImGui::PopStyleVar();
  ImGui::SameLine(0, 0);
  // The section, on the ground: its panes carry their own borders.
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(28), px(18)));
  begin_nav_column("##section", ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollWithMouse);
  smooth_scroll(px(96));  // J2: a Settings page glides on the wheel like the library
  if (panel.pad.scroll_y != 0.0f && ImGui::GetScrollMaxY() > 0.0f &&
      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
    scroll_to_glide(ImGui::GetScrollY() - panel.pad.scroll_y * px(120));
  }
  if ((panel.pad.lt || panel.pad.rt) && ImGui::GetScrollMaxY() > 0.0f &&
      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
    scroll_to_glide(ImGui::GetScrollY() + (panel.pad.rt ? 1.0f : -1.0f) * ImGui::GetWindowHeight() * 0.6f);
  }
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
    text(fonts().display, pal().ink, tr(kSections[at].label));
    ImGui::Dummy(ImVec2(0, px(4) + section_lift));
    ImGui::BeginChild("##sectionbody", ImVec2(std::min(avail, max_width), 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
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
  end_nav_column();
  ImGui::PopStyleVar();
}

}  // namespace bx::ui
