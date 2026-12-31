#include "ui_script.h"
#include "ui_parts.h"


#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <unordered_map>

#include "../audio_routing.h"
#include "../config.h"
#include "../encoder_settings.h"
#include "../gamepad.h"
#include "../hotkey_chord.h"
#include "../platform.h"
#include "../public_links.h"
#include "../share_sites.h"
#include "../update_math.h"
#include "../update_notes.h"
#include "../update_policy.h"
#include "../whats_new.h"
#include "../../version.h"
#include "../../shared/log.h"
#include "audio_speaker.h"
#include "imgui_internal.h"
#include "misc/cpp/imgui_stdlib.h"
#include "ui_audio_math.h"
#include "ui_share_math.h"
#include "../../shared/fs.h"

namespace bx::ui::parts {

std::string hotkey_label(const std::string& action) {
  if (action == "save_replay") return tr("Save clip");
  if (action == "quick_clip") return tr("Save quick clip");
  if (action == "screenshot") return tr("Screenshot");
  if (action == "toggle_record") return tr("Start / stop recording");
  if (action == "toggle_ui") return tr("Show / hide BuffrX");
  if (action == "view_clip") return tr("Timeline");
  if (action == "add_marker") return tr("Add timeline marker");
  if (action == "expand_notification") return per_system(tr("Expand notification"), tr("Open notification"));
  return action;
}

// ---------------------------------------------------------------- audio programs

std::string lower_text(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

bool same_program(const std::string& left, const std::string& right) {
  return left.size() == right.size() && lower_text(left) == lower_text(right);
}

// The product's own processes (engine, launcher, share helper, a probe build) are never programs to record:
// their desktop loopback session shows a peak that belongs to the device, not to them.
bool own_audio_program(const std::string& exe) { return lower_text(exe).rfind("buffrx", 0) == 0; }

void browse_program(UiStore& store, const char* title, std::function<void(const std::string&)> chosen) {
  Json args = Json::object();
  args.set("title", Json(title));
  store.bridge_call("app.pick_file", args, [&store, chosen](bool ok, const Json& data, const std::string& error) {
    if (!ok) {
      store.toast(UiToast::error, tr("The file picker did not open"), error);
      return;
    }
    const std::string path = data["path"].as_string();
    if (!path.empty()) chosen(path);
  });
}

std::string program_name(const std::string& exe) {
  std::string name = exe;
  const std::string lower = lower_text(name);
  if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".exe") == 0) name.resize(name.size() - 4);
  return name.empty() ? std::string(tr("Application")) : name;
}

std::vector<Json> audio_program_choices(const Json& windows) {
  return audio_manual_picker_choices(windows);
}

// The measured peak of a program's sessions, -1 when no session exposes a meter. AudioSessionStateActive
// alone only means a stream is running, so "making sound" is never inferred from it.
float program_peak(const Json& sessions, const std::string& exe) {
  for (const Json& session : sessions["sessions"].items()) {
    if (same_program(session["exe"].as_string(), exe)) return static_cast<float>(session["peak"].as_double(-1.0));
  }
  return -1.0f;
}

bool program_sounding(const Json& sessions, const std::string& exe) {
  return program_peak(sessions, exe) >= kAudiblePeak;
}

// A speaker for a program's row: its measured peak, held for a moment through one silent sample so the
// 250-500 ms poll cannot blink the waves off between two loud ones. An unknown meter is not silence.
std::unordered_map<std::string, uint32_t>& audio_holds() {
  static std::unordered_map<std::string, uint32_t> holds;
  return holds;
}

AudioSpeakerState audio_speaker_state(const Json& sessions, const std::string& exe, uint32_t now_ms) {
  uint32_t& hold = audio_holds()[lower_text(exe)];
  return audio_speaker_sample(program_peak(sessions, exe), hold, now_ms);
}

// A picker refresh or a removed slot is a list change: a hold kept for a row that is gone would grow the map.
void audio_speaker_prune(const std::vector<std::string>& keep) {
  for (auto it = audio_holds().begin(); it != audio_holds().end();) {
    const bool kept = std::any_of(keep.begin(), keep.end(),
                                  [&](const std::string& exe) { return lower_text(exe) == it->first; });
    if (kept) ++it;
    else it = audio_holds().erase(it);
  }
}

// The speaker glyph whose waves move only while it sounds. With Windows' animations off it rests on the
// full speaker, and no frame is asked for: a still panel costs nothing.
bool draw_program_icon(ImageCache& images, const std::string& exe, ImVec2 at, float size, float alpha) {
  const ImTextureID texture = images.icon(exe, 32);
  if (!texture) return false;
  ImGui::GetWindowDrawList()->AddImage(texture, at, ImVec2(at.x + size, at.y + size), ImVec2(0, 0), ImVec2(1, 1),
                                       IM_COL32(255, 255, 255, static_cast<int>(255 * std::clamp(alpha, 0.0f, 1.0f))));
  return true;
}

void audio_speaker_icon(const Json& sessions, const std::string& exe, ImVec2 at, float size, uint32_t now_ms,
                        PanelState& panel, ImageCache* images) {
  ImDrawList* draw = ImGui::GetWindowDrawList();
  if (images && !exe.empty()) {
    // The program's own icon stands in for the speaker: full strength with an accent bar under it while it sounds, dimmed
    // while it is quiet. No icon (or none known): the speaker glyph below, as before.
    const AudioSpeakerState icon_state = audio_speaker_state(sessions, exe, now_ms);
    if (draw_program_icon(*images, exe, at, size, icon_state.sounding ? 1.0f : 0.6f)) {
      if (icon_state.sounding) {
        draw->AddRectFilled(ImVec2(at.x, at.y + size + px(1)), ImVec2(at.x + size, at.y + size + px(3)), pal().accent);
        const ImVec2 clip_min = draw->GetClipRectMin();
        const ImVec2 clip_max = draw->GetClipRectMax();
        if (audio_speaker_visible(at.x, at.y, size, clip_min.x, clip_min.y, clip_max.x, clip_max.y)) panel.audio_meter_until = now_ms + kAudioHoldMs;
      }
      return;
    }
  }
  // A row scrolled out of its list, or under a sheet, still draws (ImGui clips it) but must not ask the panel for
  // the next frame: the waves only move where someone can see them. The meter itself is still sampled, so the
  // reading is right the moment the row comes back.
  const ImVec2 clip_min = draw->GetClipRectMin();
  const ImVec2 clip_max = draw->GetClipRectMax();
  const bool seen = audio_speaker_visible(at.x, at.y, size, clip_min.x, clip_min.y, clip_max.x, clip_max.y);
  const AudioSpeakerState state = audio_speaker_state(sessions, exe, now_ms);
  const char* icon = "speakerBody";
  ImU32 color = state.peak < 0.0f ? pal().faint : pal().muted;
  if (state.sounding) {
    color = pal().accent;
    if (anim_enabled()) {
      icon = audio_speaker_frame(now_ms) ? "speakerWave1" : "speaker";
      if (seen) panel.audio_meter_until = now_ms + kAudioHoldMs;
    } else {
      icon = "speaker";
    }
  }
  draw_icon(draw, icon, at, size, color, 1.4f);
}

// How a selected slot really is (status.audio.slots): "Recording now" only when win-wasapi is hooked and a
// capture is running, "Waiting" for a program that is not running, and "Could not capture" only for a real
// failure. A connected source while the buffer is stopped is ready, not recording.
std::string audio_slot_hint(const Json& status, size_t index, bool game, const std::string& name) {
  const Json& audio = status["audio"];
  if (!audio["recorded"].as_bool(true)) {
    return status["performance"]["active"].as_bool() ? tr("Not recorded while Performance mode runs")
                                                     : tr("Saved; not recorded while Desktop audio is chosen");
  }
  Json slot = Json::object();
  const std::vector<Json>& slots = audio["slots"].items();
  if (index < slots.size()) slot = slots[index];
  const std::string state = slot["state"].as_string("waiting");
  const bool recording = status["buffering"].as_bool() || status["recording"].as_bool();
  if (state == "covered") {
    if (!recording) return tr("Ready with the selected app when recording starts");
    const std::string exe = slot["exe"].as_string();
    return exe.empty() ? tr("Recorded with a selected app (one capture)")
                       : trf("Recorded with {exe} (one capture)", {{"exe", program_name(exe)}});
  }
  if (state == "connected") return recording ? tr("Recording now") : tr("Ready when recording starts");
  if (state == "failed") return tr("Could not capture this app's audio");
  if (game) return slot["exe"].as_string().empty() ? tr("No game captured yet") : tr("Connecting to the game");
  return trf("Waiting for {name} to start", {{"name", name}});
}

// ---------------------------------------------------------------- actions

void toggle_buffer(ViewEnv& env) {
  const std::string state = env.store.status["buffer_state"].as_string();
  // In games only, waiting for a game is a buffer that is on: the switch turns it off.
  const bool on = state == "on" || state == "starting" || env.store.status["game_wait"].as_bool();
  if (on && (env.store.status["timeline"]["enabled"].as_bool() || env.store.config["timeline_minutes"].as_int(0) > 0)) {
    env.panel.buffer_stop_open = true;
    return;
  }
  env.store.attempt(on ? "buffer.stop" : "buffer.start", Json::object(),
                    on ? tr("The buffer did not stop") : tr("The buffer did not start"),
                    [&store = env.store](const Json& status) { store.status = status; });
}

void save_clip(ViewEnv& env) {
  if (env.panel.saving && env.now_ms < env.panel.saving_until) return;
  // A recording shares the ring's encoder, so clips keep working while one runs; if the engine had to give
  // the recording an encoder of its own it says so when the save is refused.
  if (!env.store.buffer_on()) {
    // The engine refuses a save in every state but "on" and says which one it is in. "Off" is only true of
    // off: a buffer still waiting for its first frame is starting, and being told it was off sent the
    // reader looking for a switch that was already on.
    const std::string state = env.store.status["buffer_state"].as_string("off");
    const char* why = env.store.status["game_wait"].as_bool()
                          ? tr("Waiting for a game. Choose its window in the buffer panel.")
                      : state == "starting"    ? tr("The buffer is still starting: its first frame has not arrived yet.")
                      : state == "stopping" ? tr("The buffer is still stopping. Try again in a moment.")
                                            : tr("The buffer is off. Start it and the last moments are kept.");
    env.store.toast(UiToast::error, tr("Clip not saved"), why);
    return;
  }
  env.panel.saving = true;
  env.panel.saving_until = env.now_ms + 800;
  env.store.attempt("buffer.save", Json::object(), tr("Clip not saved"));
}

bool draw_save_feedback(ViewEnv& env, ImDrawList* draw, ImVec2 icon, float size, ImU32 color) {
  if (!env.panel.saving) return false;
  const int32_t elapsed = static_cast<int32_t>(env.now_ms - env.panel.saving_until);
  if (elapsed < 0) {
    spinner(draw, ImVec2(icon.x + size / 2, icon.y + size / 2), px(6), color);
    anim_touch_slow();
    return true;
  }
  if (elapsed >= 900) return false;
  const float fade = elapsed < 500 ? 1.0f : 1.0f - ease_in((elapsed - 500) / 400.0f);
  draw_icon(draw, "check", icon, size, with_alpha(color, fade), 1.7f);
  anim_touch_slow();
  return true;
}

void quick_clip(ViewEnv& env) {
  // A quick clip is always a listed length no longer than the buffer. With a buffer shorter than every one there is
  // nothing to save: 0 would keep the whole buffer, which is Save clip's job, so say so instead of saving silently.
  const QuickClipPress press = quick_clip_press(static_cast<int>(env.store.config["quick_clip_seconds"].as_int(20)),
                                                static_cast<int>(env.store.config["buffer_seconds"].as_int(60)));
  if (press.seconds <= 0) {
    env.store.toast(UiToast::error, tr("Quick clip not saved"), press.refusal);
    return;
  }
  Json args = Json::object();
  args.set("seconds", Json(press.seconds));
  env.store.attempt("buffer.save", args, tr("Clip not saved"));
}

void screenshot(ViewEnv& env) {
  Json args = Json::object();
  args.set("format", Json("png"));
  env.store.attempt("screenshot.take", args, tr("Screenshot not taken"));
}

void toggle_recording(ViewEnv& env) {
  const bool recording = env.store.status["recording"].as_bool();
  env.store.attempt(recording ? "recording.stop" : "recording.start", Json::object(),
                    recording ? tr("The recording did not stop") : tr("The recording did not start"),
                    [&store = env.store](const Json& status) { store.status = status; });
}

void open_editor(ViewEnv& env, const std::vector<std::string>& files, bool preview) {
  // Asked before the panel steps aside: without the WebView2 runtime the editor dies a moment after it starts,
  // and hiding the panel first left a click that did nothing at all, with the reason only in the log. A card
  // rather than a message box: this runs in the frame the panel is drawing, and a modal box here would race
  // that frame's own window messages.
  if (!webview2_available()) {
    env.store.toast(UiToast::error, per_system(tr("The editor needs WebView2"), tr("The editor needs WebKitGTK 4.1")),
                    per_system(tr("This PC does not have Microsoft's WebView2 runtime. Everything else still works; install it and "
                               "open the editor again."),
                               tr("This system does not have it. Everything else still works; install it and open the editor again.")));
    return;
  }
  Json list = Json::array();
  for (const std::string& file : files) list.push(Json(file));
  Json args = Json::object();
  args.set("files", list);
  if (preview) args.set("preview", Json(true));
  env.store.attempt("editor.open", args, preview ? tr("The preview did not open") : tr("The editor did not open"));
}

void set(ViewEnv& env, const char* key, Json value) {
  Json patch = Json::object();
  patch.set(key, std::move(value));
  env.store.set_config(patch);
}

void timeline_action(ViewEnv& env) {
  // The preview is a process of its own, not a view of this window: same press as Alt+4 (timeline_pressed), which
  // opens it on playable footage, closes one that is open, and falls back to the saved-clip viewer when there is none.
  Json args = Json::object();
  args.set("view", Json("timeline"));
  env.store.attempt("ui.show", args, tr("The Timeline preview did not open"));
}

void timeline_notices(UiStore& store) {
  // Only a stop that needs the person earns a toast; the Timeline pane shows every other state. The first frame a window draws
  // knows the state it finds and says nothing about it. `timeline.changed` is already unread by the store, and a status frame carries it.
  static std::string last;
  if (!store.connected) return;
  const Json& timeline = store.status["timeline"];
  const std::string state = timeline["state"].as_string("off");
  if (state == last) return;
  const std::string before = last;
  last = state;
  if (before.empty()) return;  // what this window opened onto is not news
  if (state == "paused_disk") {
    store.toast(UiToast::error, tr("Timeline stopped"),
                tr("Free space on the clip drive is low. Erase Timeline footage in Settings, or free some space."));
  }
}

// ---------------------------------------------------------------- titlebar

bool bar_button(ViewEnv& env, const char* id, const char* icon, const std::string& tip, bool active) {
  const bool pressed = icon_button(id, icon, tip, active, 28, 15);
  env.shell.no_drag(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
  return pressed;
}

namespace {

// A short word in a filled block: where an update stands, or a section of the notes.
void chip(const std::string& word, ImU32 fill, ImU32 ink) {
  ImFont* font = fonts().label;
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const ImVec2 size(text_width(font, word) + px(16), font->LegacySize + px(8));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), fill);
  put_text(draw, font, font->LegacySize, ImVec2(at.x + px(8), at.y + px(4)), ink, word.c_str());
  ImGui::Dummy(size);
}

bool recording_now(const UiStore& store) {
  return store.status["recording"].as_bool() || store.status["recording_pending"].as_bool();
}

// What a restart would cost right now, in one line, and whether it is someone's loss. Empty when nothing.
std::pair<std::string, bool> restart_cost(const UiStore& store) {
  if (recording_now(store)) return {tr("Stop the recording first: a restart would cut the file."), true};
  for (const Json& receive : store.links["receives"].items()) {
    const std::string state = receive["state"].as_string();
    if (state != "failed" && state != "done") return {tr("A clip is still arriving. It goes on after the restart."), false};
  }
  for (const Json& link : store.links["links"].items()) {
    if (link["watching"].as_int(0) > 0) return {tr("A friend is still downloading. Restarting interrupts it."), true};
  }
  if (store.status["buffering"].as_bool()) return {tr("Restarting empties the replay buffer."), false};
  return {std::string(), false};
}

// The head of an update notice, the same in the badge's popup and the restart sheet: where it stands, the step
// from this version to that one, and one line.
void update_summary(const std::string& state, const std::string& from, const std::string& to, const std::string& line,
                    bool warn, float width) {
  chip(state, pal().accent, pal().on_accent);
  ImGui::Dummy(ImVec2(0, px(4)));
  ImFont* font = fonts().display;
  text(font, pal().faint, from);
  ImGui::SameLine(0, px(10));
  const ImVec2 at = ImGui::GetCursorScreenPos();
  draw_icon(ImGui::GetWindowDrawList(), "arrowRight", ImVec2(at.x, at.y + (font->LegacySize - px(16)) / 2), px(16),
            pal().accent);
  ImGui::Dummy(ImVec2(px(16), font->LegacySize));
  ImGui::SameLine(0, px(10));
  text(font, pal().ink, to);
  ImGui::Dummy(ImVec2(0, px(2)));
  text_wrapped(fonts().body, warn ? pal().warn : pal().muted, line, width);
}

// The release on offer brought notes of its own: they can be read before it is installed.
bool has_release_notes(const PanelState& panel, const std::string& version) {
  return update_version_text(panel.update_latest) == version && !note_rows(panel.update_notes, 1).empty();
}

// Previewing a release leaves the installed release's notes available in About.
void preview_release_notes(PanelState& panel, const std::string& version) {
  panel.notes_preview_version = version;
  panel.notes_preview_body = panel.update_notes;
  panel.notes_open = true;
}

}  // namespace

static int update_percent(const Json& update) {
  return static_cast<int>(std::clamp<int64_t>(update["percent"].as_int(0), 0, 100));
}

// The compact badge's download track starts at twelve o'clock and follows the rectangle clockwise.
static void badge_progress_outline(ImDrawList* draw, ImVec2 min, ImVec2 max, float done, ImU32 color) {
  const float center = (min.x + max.x) / 2.0f;
  const ImVec2 corners[] = {{center, min.y}, {max.x, min.y}, {max.x, max.y},
                            {min.x, max.y}, {min.x, min.y}, {center, min.y}};
  float left = 2 * (max.x - min.x + max.y - min.y) * done;
  if (left <= 0.0f) return;
  draw->PathLineTo(corners[0]);
  for (int i = 1; i < 6 && left > 0.0f; ++i) {
    const ImVec2 from = corners[i - 1], to = corners[i];
    const float dx = to.x - from.x, dy = to.y - from.y;
    const float length = std::abs(dx) + std::abs(dy);
    const float t = std::min(1.0f, left / length);
    draw->PathLineTo(ImVec2(from.x + dx * t, from.y + dy * t));
    left -= length;
  }
  draw->PathStroke(color, px(2));
}

std::string update_state_text(const ViewEnv& env) {
  const std::string running = env.store.hello.is_null() ? std::string(BUFFRX_VERSION) : env.store.hello["engine"].as_string();
  const Json& update = env.store.status["update"];
  const std::string state = kAutoUpdate ? update["state"].as_string() : std::string();
  const bool downloading = state == "downloading";
  const bool installing = state == "installing";
  const bool ready = state == "ready";
  const bool failed = state == "failed";
  const bool manual = state == "manual" && update_should_badge(update["version"].as_string(), running);
  if (!(update_should_badge(env.panel.update_latest, running) || downloading || installing || ready || failed || manual)) return {};
  if (ready) return tr("UPDATE READY");
  if (downloading) return trf("GETTING UPDATE {n}%", {{"n", std::to_string(update_percent(update))}});
  if (installing) return tr("INSTALLING UPDATE");
  if (failed) return tr("UPDATE FAILED");
  return tr("UPDATE AVAILABLE");
}

bool update_badge(ViewEnv& env, bool compact, bool with_label) {
  const std::string running = env.store.hello.is_null() ? std::string(BUFFRX_VERSION) : env.store.hello["engine"].as_string();
  const Json& update = env.store.status["update"];
  const std::string state = kAutoUpdate ? update["state"].as_string() : std::string();
  const bool downloading = state == "downloading";
  const bool installing = state == "installing";
  const bool ready = state == "ready";
  const bool failed = state == "failed";
  const std::string label = update_state_text(env);
  if (label.empty()) return false;
  const std::string tip = ready ? tr("Update ready: restart to install")
                                : downloading || installing || failed ? label : tr("A new update is available");
  const ImU32 accent = pal().accent;
  // In the titlebar the words and the icon are one button, filled once the update only waits for a restart.
  const float side = px(compact ? 22 : 28), tile = px(compact ? 17 : 22), glyph = px(compact ? 12 : 16);
  const float words = with_label ? text_width(fonts().label, downloading ? tr("GETTING UPDATE 100%") : label) + px(10) : 0.0f;
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const bool pressed = ImGui::InvisibleButton("##update", ImVec2(words + side, side), ImGuiButtonFlags_EnableNav);
  const bool visible = ImGui::IsItemVisible();
  const bool hovered = ImGui::IsItemHovered();
  const float hover = anim_item((hovered || item_focus_visible()) ? 1.0f : 0.0f, kRateHover);
  const float sink = px(1) * press_t();
  env.shell.no_drag(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
  tooltip(tip.c_str());
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float inset = (side - tile) / 2;
  const ImVec2 min(at.x + (with_label ? 0.0f : inset), at.y + inset);
  const ImVec2 max(at.x + words + side - inset, min.y + tile);
  if (ready) {
    draw->AddRectFilled(min, max, mix(accent, pal().ink, 0.15f * hover));
  } else {
    // An outline, not a filled block: the badge stays quiet in the titlebar until there is something to do.
    if (hover > 0.0f) draw->AddRectFilled(min, max, with_alpha(accent, 0.12f * hover));
    draw->AddRect(min, max, downloading && compact ? pal().line_strong : accent, 0, 0, px(1));
  }
  ImVec2 fill_end = min;
  if (downloading) {
    const float done = static_cast<float>(update_percent(update)) / 100.0f;
    if (compact) {
      const float edge = px(1);
      badge_progress_outline(draw, ImVec2(min.x + edge, min.y + edge), ImVec2(max.x - edge, max.y - edge), done, accent);
    } else {
      fill_end = ImVec2(min.x + (max.x - min.x) * done, max.y);
      if (done > 0.0f) draw->AddRectFilled(min, fill_end, accent);
    }
  }
  float lift = 0.0f;
  if (anim_enabled() && visible && !downloading && !installing && !failed) {
    const UpdateBadgeMotion motion = update_badge_motion(uptime_ms());
    env.update_badge_redraw_ms = motion.next_ms;
    lift = px(compact ? 4 : 6) * motion.lift;
  }
  const auto draw_content = [&](ImU32 ink) {
    if (with_label) {
      put_text(draw, fonts().label, fonts().label->LegacySize,
                    ImVec2(at.x + px(8), at.y + (side - fonts().label->LegacySize) / 2), ink, label.c_str());
    }
    draw_icon(draw, "update", ImVec2(at.x + words + (side - glyph) / 2 + sink, at.y + (side - glyph) / 2 + sink - lift),
              glyph, ink, compact ? 1.5f : 1.75f);
  };
  if (fill_end.x > min.x) {
    draw->PushClipRect(min, fill_end, true);
    draw_content(pal().on_accent);
    draw->PopClipRect();
    draw->PushClipRect(ImVec2(fill_end.x, min.y), max, true);
    draw_content(accent);
    draw->PopClipRect();
  } else {
    draw_content(ready ? pal().on_accent : accent);
  }
  if (pressed) ImGui::OpenPopup("##update_ready");
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(16), px(16)));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), px(6)));
  ImGui::SetNextWindowSizeConstraints(ImVec2(px(320), 0), ImVec2(px(320), FLT_MAX));
  if (ImGui::BeginPopup("##update_ready")) {
    const float content = ImGui::GetContentRegionAvail().x;
    const float secondary = 96, primary = unpx(content - px(8)) - secondary;
    const bool focus_ring = ImGui::GetIO().NavVisible;
    const std::string to = update_version_text(
        ready || downloading || installing || failed || state == "manual" ? update["version"].as_string(env.panel.update_latest)
                                                                : env.panel.update_latest);
    const auto later = [&env] {
      env.panel.update_offered = env.panel.update_latest;
      env.shell.save_layout();
      ImGui::CloseCurrentPopup();
    };
    const auto releases = [&env] {
      Json args = Json::object();
      args.set("url", Json(kReleasesUrl));
      env.store.attempt("app.open_url", args, tr("The page did not open"));
      ImGui::CloseCurrentPopup();
    };
    if (ready) {
      const auto [cost, serious] = restart_cost(env.store);
      update_summary(tr("Ready to install"), running, to, cost.empty() ? tr("BuffrX restarts and installs it.") : cost, serious,
                     content);
      ImGui::Dummy(ImVec2(0, px(8)));
      if (button(tr("Restart now##restart_now"), Variant::primary, "refresh", recording_now(env.store), primary, 30, focus_ring)) {
        env.shell.install_update();
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine(0, px(8));
      if (button(tr("Later##later"), Variant::normal, nullptr, false, secondary, 30, focus_ring)) {
        env.panel.update_prompted = update["version"].as_string();
        env.panel.update_restart_open = false;
        later();
      }
    } else if (downloading) {
      const int percent = update_percent(update);
      update_summary(trf("Downloading {n}%", {{"n", std::to_string(percent)}}), running, to, tr("Keep playing. BuffrX says when it is ready."),
                     false, content);
      ImGui::Dummy(ImVec2(0, px(4)));
      ImGui::PushStyleColor(ImGuiCol_PlotHistogram, pal().accent);
      ImGui::ProgressBar(static_cast<float>(percent) / 100.0f, ImVec2(content, px(6)), "");
      ImGui::PopStyleColor();
      ImGui::Dummy(ImVec2(0, px(4)));
      if (button(tr("Hide##later"), Variant::normal, nullptr, false, unpx(content), 30, focus_ring)) later();
    } else if (installing) {
      update_summary(tr("Installing"), running, to, tr("BuffrX will reopen when Setup finishes."), false, content);
    } else if (failed) {
      const std::string why = update["error"].as_string();
      update_summary(tr("Did not finish"), running, to, why.empty() ? tr("Try again in a moment.") : why, true, content);
      ImGui::Dummy(ImVec2(0, px(8)));
      const float half = unpx((content - px(8)) / 2);
      if (button(tr("Try again##retry"), Variant::primary, "refresh", false, half, 30, focus_ring)) {
        env.shell.check_update(true);
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine(0, px(8));
      if (button(tr("Release page##rel"), Variant::normal, "external", false, half, 30, focus_ring)) releases();
    } else {
      // "manual": this build will not run it (no digest, or three installs that did not take), and says why.
      const std::string why = state == "manual" ? update["error"].as_string() : std::string();
      update_summary(tr("New version"), running, to, why.empty() ? tr("Get it from the release page.") : why, !why.empty(), content);
      ImGui::Dummy(ImVec2(0, px(8)));
      if (button(tr("Release page##now"), Variant::primary, "external", false, primary, 30, focus_ring)) releases();
      ImGui::SameLine(0, px(8));
      if (button(tr("Later##later"), Variant::normal, nullptr, false, secondary, 30, focus_ring)) later();
    }
    if (has_release_notes(env.panel, to)) {
      if (button((trf("What's new in {to}##badge_notes", {{"to", to}})).c_str(), Variant::ghost, "star", false, unpx(content), 30,
                 focus_ring)) {
        preview_release_notes(env.panel, to);
        ImGui::CloseCurrentPopup();
      }
    }
    ImGui::EndPopup();
  }
  ImGui::PopStyleVar(2);
  return true;
}

void apply_profile(ViewEnv& env, int index) {
  Json args = Json::object();
  args.set("index", Json(index));
  env.store.attempt("profiles.apply", args, tr("Profile not applied"), [&store = env.store](const Json&) {
    store.refresh_profiles();
    store.refresh_config();
  });
}

namespace {

// A bar module: a small framed box on the ground with an optional square dot, a bold value and muted words.
struct Module {
  ImU32 dot = 0;
  std::string strong, rest;
};

float module_width(const Module& m) {
  float w = px(18);
  if (m.dot) w += px(13);
  if (!m.strong.empty()) w += text_width(fonts().strong, m.strong);
  if (!m.strong.empty() && !m.rest.empty()) w += px(6);
  if (!m.rest.empty()) w += text_width(fonts().small, m.rest);
  return w;
}

void draw_module(ImDrawList* draw, ImVec2 min, float height, const Module& m) {
  const Palette& p = pal();
  const float w = module_width(m);
  draw->AddRectFilled(min, ImVec2(min.x + w, min.y + height), p.surface);
  draw->AddRect(min, ImVec2(min.x + w, min.y + height), p.line);
  float x = min.x + px(9);
  const float cy = min.y + height / 2;
  if (m.dot) {
    draw->AddRectFilled(ImVec2(x, cy - px(3.5f)), ImVec2(x + px(7), cy + px(3.5f)), m.dot);
    x += px(13);
  }
  if (!m.strong.empty()) {
    put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(x, cy - fonts().strong->LegacySize / 2), p.ink, m.strong.c_str());
    x += text_width(fonts().strong, m.strong) + px(6);
  }
  if (!m.rest.empty()) {
    put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(x, cy - fonts().small->LegacySize / 2), p.muted, m.rest.c_str());
  }
}

}  // namespace

void titlebar(ViewEnv& env, const std::string& title, const std::function<void()>& buttons) {
  // A status bar, the way a tiling desktop's bar is built: the logo's place, the four profiles as
  // workspaces, the profile's module, then the window's own buttons at the right. It lies on the
  // ground, not on a pane.
  const Palette& p = pal();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x, height = px(36);
  draw->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height), p.canvas);
  draw->AddLine(ImVec2(origin.x, origin.y + height - 1), ImVec2(origin.x + width, origin.y + height - 1), p.line_strong);
  env.shell.drag_area(origin, ImVec2(origin.x + width, origin.y + height));
  const float box = px(22), top = origin.y + (height - box) / 2;
  draw_app_icon(draw, ImVec2(origin.x + px(19), origin.y + height / 2), px(15));
  float x = origin.x + px(42);

  // The profiles as workspaces: the applied one filled; a click applies one, as the deck's chips do.
  const int active = static_cast<int>(env.store.config["active_profile"].as_int(-1));
  for (int index = 0; index < 4; ++index) {
    const UiProfile* profile = index < static_cast<int>(env.store.profiles.size()) ? &env.store.profiles[index] : nullptr;
    const ImVec2 min(x + index * box, top), max(min.x + box, top + box);
    ImGui::SetCursorScreenPos(min);
    ImGui::PushID(index);
    ImGui::BeginDisabled(!profile);
    const bool pressed = ImGui::InvisibleButton("##workspace", ImVec2(box, box), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = item_focus_visible() && profile != nullptr;
    ImGui::EndDisabled();
    ImGui::PopID();
    env.shell.no_drag(min, max);
    const bool on = index == active;
    if (on) draw->AddRectFilled(min, max, p.accent);
    else if (hovered || focused) draw->AddRectFilled(min, max, p.raised);
    draw_focus_ring(draw, min, max, focused);
    // B3: applying a profile pulses its chip once (a flash of the ink that settles on the base token; the appear slot restarts each
    // time the chip stops being the applied one).
    if (on) {
      ImGui::PushID(index);
      const float settled = appear(ImGui::GetID("##pulse"), kDurBase);
      ImGui::PopID();
      if (settled < 1.0f) draw->AddRectFilled(min, max, with_alpha(p.ink, 0.4f * (1.0f - settled)));
    }
    const std::string digit = std::to_string(index + 1);
    const float digit_size = px(15);  // the same glyph size as the view buttons beside the window keys
    const float tw = text_width(fonts().strong, digit);
    put_text(draw, fonts().strong, digit_size, ImVec2(min.x + (box - tw) / 2, min.y + (box - digit_size) / 2),
                  on ? p.on_accent : (profile ? (hovered ? p.ink : p.muted) : with_alpha(p.muted, 0.4f)), digit.c_str());
    if (profile) {
      const std::string pname = profile->name.empty() ? (trf("Profile {digit}", {{"digit", digit}})) : (digit + " \xC2\xB7 " + profile->name);
      const std::string res = profile->output_height > 0 ? (" \xC2\xB7 " + std::to_string(profile->output_height) + "p") : std::string();
      tooltip(pname + " \xC2\xB7 " + format_span(profile->buffer_seconds) + " \xC2\xB7 " +
              trf("{n} fps", {{"n", std::to_string(profile->capture_fps)}}) + res);
    }
    if (pressed && profile && !on) apply_profile(env, index);
  }
  draw->AddRect(ImVec2(x, top), ImVec2(x + box * 4, top + box), p.line);
  x += box * 4 + px(6);
  // Settings names itself; numbered profiles do not need a second label.
  Module where;
  where.strong = title;
  if (!where.strong.empty()) {
    draw_module(draw, ImVec2(x, top), box, where);
  }

  // The middle of the bar is the capture's own line, held by a slash each side: while the buffer runs, what is captured
  // and at what size and rate; while it is off, a Start button. Parts drop out, the name first, when the room is short.
  if (title.empty()) {
    const Json& capture = env.store.status["capture"];
    // While Performance mode runs, the bar says only that: the picture it encodes is not the one the capture source
    // reports, and the numbers behind it are not the person's own settings.
    const bool perf = env.store.status["performance"]["active"].as_bool(false);
    const std::string state = !env.store.connected ? "disconnected" : env.store.status["buffer_state"].as_string("off");
    const bool on = state == "on" && capture["width"].as_int() > 0;
    // Games only says what the buffer waits for instead of "buffer off", which read as a switch that had been left off.
    const buffrx::GameOnlyShow games = game_only_state(env.store.status, env.store.config);
    const std::string idle_word = games == buffrx::GameOnlyShow::waiting ? tr("waiting for a game")
                                  : games == buffrx::GameOnlyShow::armed ? tr("games only \xC2\xB7 buffer off")
                                  : state == "off"                       ? tr("buffer off")
                                  : state == "starting"                  ? tr("starting")
                                                                         : tr("connecting");
    ImFont* small = fonts().small;
    const float size = small->LegacySize, pad = px(12), tail = px(18);
    const float y = origin.y + (height - size) / 2;
    const float extra = ImGui::GetStateStorage()->GetFloat(ImGui::GetID("##bar_extra_width"), 0);
    const float region_l = x + px(8) + tail, region_r = origin.x + width - px(6) - 2 * (px(28) + px(2)) - px(13) - extra - px(10) - tail;
    const float room = region_r - region_l;
    float total = 0.0f;
    std::string target, resolution, rate;
    const std::string perf_label = tr("performance mode on");
    bool with_name = false, with_rate = false;
    if (on && perf) {
      total = text_width(fonts().strong, perf_label);
    } else if (on) {
      target = capture["target"].as_string();
      resolution = std::to_string(capture["width"].as_int()) + " x " + std::to_string(capture["height"].as_int());
      rate = trf("{n} FPS", {{"n", std::to_string(capture["fps"].as_int())}});
      const float res_w = text_width(small, resolution), fps_w = text_width(small, rate), name_w = target.empty() ? 0.0f : text_width(fonts().strong, target);
      with_rate = res_w + pad * 2 + 1 + fps_w <= room;
      with_name = !target.empty() && name_w + pad * 2 + 1 + res_w + (with_rate ? pad * 2 + 1 + fps_w : 0.0f) <= room;
      total = (with_name ? name_w + pad * 2 + 1 : 0.0f) + res_w + (with_rate ? pad * 2 + 1 + fps_w : 0.0f);
    } else {
      total = text_width(small, idle_word);
    }
    if (total > 0.0f && total <= room) {
      float left = std::floor(origin.x + (width - total) / 2);
      left = std::clamp(left, region_l, region_r - total);
      auto divider = [&](float at) {
        draw->AddLine(ImVec2(at, origin.y + px(11)), ImVec2(at, origin.y + height - px(11)), p.line_strong);
      };
      float cursor = left;
      if (on && perf) {
        put_text(draw, fonts().strong, fonts().strong->LegacySize,
                      ImVec2(cursor, origin.y + (height - fonts().strong->LegacySize) / 2), p.accent, perf_label.c_str());
      } else if (on) {
        if (with_name) {
          put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(cursor, origin.y + (height - fonts().strong->LegacySize) / 2), p.ink, target.c_str());
          cursor += text_width(fonts().strong, target) + pad;
          divider(cursor);
          cursor += pad + 1;
        }
        put_text(draw, small, size, ImVec2(cursor, y), p.ink, resolution.c_str());
        cursor += text_width(small, resolution);
        if (with_rate) {
          cursor += pad;
          divider(cursor);
          put_text(draw, small, size, ImVec2(cursor + pad + 1, y), p.muted, rate.c_str());
        }
      } else {
        // Waiting for a game is a live state, not an off one: it is lit in the accent like the buffer's own switch.
        put_text(draw, small, size, ImVec2(cursor, y), games == buffrx::GameOnlyShow::waiting ? p.accent : p.muted, idle_word.c_str());
      }
      for (const float edge : {left - tail, left + total + tail})
        draw->AddLine(ImVec2(edge - px(5), origin.y + height - px(10)), ImVec2(edge + px(5), origin.y + px(10)), p.accent, px(2));
    }
  }

  // The buttons sit at the right: measure by drawing them right-to-left into a group placed there.
  const float button = px(28), gap = px(2);
  const int fixed = 2;
  ImGuiStorage* storage = ImGui::GetStateStorage();
  const ImGuiID extra_id = ImGui::GetID("##bar_extra_width");
  const float extra = storage->GetFloat(extra_id, 0);
  const float right = origin.x + width - px(6);
  const float start = right - fixed * (button + gap) - px(13) - extra;
  ImGui::SetCursorScreenPos(ImVec2(start, origin.y + (height - button) / 2));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, 0));
  ImGui::BeginGroup();
  const float group_x = ImGui::GetCursorScreenPos().x;
  if (buttons) buttons();
  const float measured = ImGui::GetItemRectMax().x - group_x;
  if (buttons) storage->SetFloat(extra_id, std::max(0.0f, measured + gap));
  if (buttons) ImGui::SameLine();
  const ImVec2 separator = ImGui::GetCursorScreenPos();
  draw->AddLine(ImVec2(separator.x + px(6), origin.y + px(10)), ImVec2(separator.x + px(6), origin.y + height - px(10)), p.line);
  ImGui::Dummy(ImVec2(px(13), button));
  ImGui::SameLine();
  if (bar_button(env, "##min", "minus", tr("Minimise"))) env.shell.minimise();
  ImGui::SameLine();
  if (icon_button("##close", "close", tr("Close"), false, 28, 15, true)) env.shell.close_window();
  env.shell.no_drag(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
  ImGui::EndGroup();
  ImGui::PopStyleVar();
  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
}

ImU32 tone_color(Tone tone) {
  switch (tone) {
    case Tone::ok: return pal().ok;
    case Tone::bad: return pal().danger;
    case Tone::busy: return pal().warn;
    default: return pal().faint;
  }
}

// A sheet or a menu that is closed keeps its place for the exit token and fades out first (V7, C9). `close_sheet` replaces
// ImGui::CloseCurrentPopup in them: it only marks the popup, and the owner (begin_dialog, or a menu through sheet_leaving) closes it when the
// fade is over, so a caller keeps drawing its content for those 90 ms and nothing it pressed can be pressed twice (the content is disabled).
namespace {
std::unordered_map<ImGuiID, double>& sheet_closings() {
  static std::unordered_map<ImGuiID, double> closings;
  return closings;
}
ImGuiID current_popup_id() {
  ImGuiWindow* window = ImGui::GetCurrentWindowRead();
  while (window && !(window->Flags & ImGuiWindowFlags_Popup)) window = window->ParentWindow;
  return window ? window->PopupId : 0;
}
}  // namespace

void close_sheet() {
  if (!anim_enabled()) {
    ImGui::CloseCurrentPopup();
    return;
  }
  const ImGuiID id = current_popup_id();
  if (id == 0) {
    ImGui::CloseCurrentPopup();
    return;
  }
  sheet_closings().emplace(id, anim_detail::wall_seconds());
  anim_touch();
}

// 0 while the popup stays, up to 1 as it leaves; the popup is closed at 1. Call inside the popup.
float sheet_leaving_of(ImGuiID popup) {
  const auto it = sheet_closings().find(popup);
  if (it == sheet_closings().end()) return 0.0f;
  const float t = progress(anim_detail::wall_seconds() - it->second, kDurFast);
  anim_touch();
  if (t >= 1.0f) {
    sheet_closings().erase(it);
    ImGui::CloseCurrentPopup();
  }
  return std::max(t, 0.001f);
}
float sheet_leaving() { return sheet_leaving_of(current_popup_id()); }

// ---------------------------------------------------------------- media

void thumbnail(ViewEnv& env, const UiMedia& item, ImVec2 min, ImVec2 size, float rounding, float zoom) {
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 max(min.x + size.x, min.y + size.y);
  draw->AddRectFilled(min, max, pal().canvas, rounding);
  if (!ImGui::IsRectVisible(min, max)) return;  // only what is on screen is ever decoded
  // The listing no longer decodes the whole library (library_annotate takes a budget), so a card that
  // has been scrolled to asks for its own. One command, one clip, off the tick - which is the point:
  // the cost lands on the card being looked at, not on the list that happens to contain it.
  if (item.thumbnail.empty() && item.clip) {
    const std::string file = item.file;
    env.store.attempt_once("clips.thumbnail:" + file, [file] {
      Json args = Json::object();
      args.set("file", Json(file));
      return args;
    }, [&store = env.store, &panel = env.panel, file](const Json& data) {
      // The reply carries the thumbnail for this one clip; it goes into the item so the card stops
      // asking and the next frame has something to draw.
      //
      // The store, never `env`: the reply runs frames later, and the ViewEnv is the frame's own stack
      // object. Capturing it read a dead frame's memory and took the engine down with an access
      // violation whenever a thumbnail came back - the acceptance harness caught it.
      const std::string thumbnail = data["thumbnail"].as_string();
      if (thumbnail.empty()) return;
      // The share sheet keeps its own copy of the clip (it may not be in the library list at all).
      if (panel.sharing.file == file) panel.sharing.thumbnail = thumbnail;
      bool updated = false;
      for (UiMedia& clip : store.clips) {
        if (clip.file == file) {
          clip.thumbnail = thumbnail;
          updated = true;
        }
      }
      for (UiMedia& clip : store.recordings) {
        if (clip.file == file) {
          clip.thumbnail = thumbnail;
          updated = true;
        }
      }
      if (updated) ++store.library_version;  // the rail's Shared tab keeps a copy: its card takes the picture too
    });
  }
  // An engine thumbnail; a screenshot without one shows the image itself.
  const std::string source = !item.thumbnail.empty() ? item.thumbnail : (item.clip ? std::string() : item.file);
  picture(env, source, item.clip ? "film" : "image", min, size, rounding, zoom);
}

void picture(ViewEnv& env, const std::string& path, const char* icon, ImVec2 min, ImVec2 size, float rounding, float zoom) {
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 max(min.x + size.x, min.y + size.y);
  draw->AddRectFilled(min, max, pal().canvas, rounding);
  ImVec2 image_size;
  bool failed = false;
  const ImTextureID texture = env.images.get(path, 480, &image_size, &failed);
  if (texture && image_size.x > 0 && image_size.y > 0) {
    // Cover the box, cropping the overflow (object-fit: cover).
    const float box_ratio = size.x / size.y, image_ratio = image_size.x / image_size.y;
    ImVec2 uv0(0, 0), uv1(1, 1);
    if (image_ratio > box_ratio) {
      const float keep = box_ratio / image_ratio;
      uv0.x = (1 - keep) / 2;
      uv1.x = 1 - uv0.x;
    } else {
      const float keep = image_ratio / box_ratio;
      uv0.y = (1 - keep) / 2;
      uv1.y = 1 - uv0.y;
    }
    // The zoom shows the centre 1/zoom of the cropped picture: the same texture, a tighter window (no new texture).
    const float cut = (1.0f - 1.0f / std::max(1.0f, zoom)) / 2.0f;
    const ImVec2 span(uv1.x - uv0.x, uv1.y - uv0.y);
    uv0 = ImVec2(uv0.x + span.x * cut, uv0.y + span.y * cut);
    uv1 = ImVec2(uv1.x - span.x * cut, uv1.y - span.y * cut);
    // A picture eases in from its surface the first frame it is drawn (C5): a texture that arrives no longer pops in.
    // No fade-in: a card scrolled into view shows its picture at once (a fade per card read as a flicker while the list scrolls).
    const ImU32 tint = IM_COL32_WHITE;
    draw->AddImageRounded(texture, min, max, uv0, uv1, tint, rounding);
  } else {
    const float glyph = std::min(px(26), size.y * 0.5f);
    draw_icon(draw, icon, ImVec2(min.x + (size.x - glyph) / 2, min.y + (size.y - glyph) / 2), glyph, pal().line_strong);
  }
}

void hdr_mark(ImDrawList* draw, ImVec2 at) {
  const char* text = "HDR";
  const float w = text_width(fonts().small, text) + px(10);
  const float h = fonts().small->LegacySize + px(6);
  const ImVec2 max(at.x + w, at.y + h);
  draw->AddRectFilled(at, max, with_alpha(pal().canvas, 0.92f));
  draw->AddRect(at, max, with_alpha(pal().accent, 0.9f));
  put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(at.x + px(5), at.y + px(3)), pal().ink, text);
}

const UiMedia* find_media(const ViewEnv& env, const std::string& file) {
  for (const UiMedia& item : env.store.clips) {
    if (item.file == file) return &item;
  }
  for (const UiMedia& item : env.store.recordings) {
    if (item.file == file) return &item;
  }
  for (const UiMedia& item : env.store.screenshots) {
    if (item.file == file) return &item;
  }
  return nullptr;
}

bool toggle_favorite(ViewEnv& env, const UiMedia& item) {
  const bool on = favorite_toggle(env.store.favorites, item.file);
  env.store.dirty = true;
  env.shell.save_layout();
  return on;
}

void favorite_button(ViewEnv& env, const char* id, const std::string& file, float size, float glyph) {
  const bool on = favorite_has(env.store.favorites, file);
  const float side = px(size);
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  ImGui::PushID(id);
  const bool pressed = ImGui::InvisibleButton("##fav", ImVec2(side, side), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered();
  ImGui::PopID();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float hover = anim_item(hovered ? 1.0f : 0.0f, kRateHover);
  if (hover > 0.0f) draw->AddRectFilled(pos, ImVec2(pos.x + side, pos.y + side), with_alpha(pal().raised, hover));
  const ImU32 color = on ? pal().accent : mix(pal().muted, pal().ink, hover);
  draw_star(draw, ImVec2(pos.x + side / 2, pos.y + side / 2), px(glyph), color, on);
  tooltip(on ? tr("Remove from favorites") : tr("Add to favorites"));
  if (pressed) toggle_favorite(env, UiMedia{file});
}

std::vector<LinkView> link_views(const Json& state) {
  std::vector<LinkView> links;
  const Json& list = state["links"];
  if (!list.is_array()) return links;
  for (const Json& item : list.items()) {
    LinkView link;
    link.id = item["id"].as_string();
    link.file = item["file"].as_string();
    link.name = item["name"].as_string();
    link.url = item["url"].as_string();
    link.expires = item["expires"].as_int();
    link.created = item["created"].as_int(0);
    link.viewers = static_cast<int>(item["viewers"].as_int());
    link.watching = static_cast<int>(item["watching"].as_int());
    if (!link.id.empty()) links.push_back(std::move(link));
  }
  return links;
}

void copy_link(UiStore& store, const std::string& url) {
  store.copied_link = url;  // set first: the clipboard watcher must not offer this PC its own link
  if (url.empty() || !copy_text_to_clipboard(url)) {
    store.toast(UiToast::error, tr("Link not copied"), tr("The clipboard could not be set"));
    return;
  }
  const bool page_set = store.links["page_set"].as_bool();
  store.toast(UiToast::success, tr("Link copied"),
              page_set ? tr("Paste it anywhere - it opens in your friend's BuffrX")
                       : tr("Your friend copies it and opens BuffrX, which offers to open the clip"));
}

void link_stop_button(ViewEnv& env, const char* id, const LinkView& link, float size, float icon_size, bool framed) {
  const bool armed = link_stop_armed(env.panel.link_stop, link.id, env.now_ms);
  const float side = px(size);
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  if (framed) {
    ImGui::GetWindowDrawList()->AddRect(pos, ImVec2(pos.x + side, pos.y + side), armed ? pal().danger : pal().line, 0, 0,
                                        px(1));
  }
  if (!icon_button(id, "stop", armed ? tr("Press again to stop the link") : tr("Stop link"), armed, size, icon_size, true, armed)) {
    return;
  }
  if (!link_stop_confirm(env.panel.link_stop, link.id, env.now_ms)) return;
  Json args = Json::object();
  args.set("id", link.id);
  env.store.attempt("link.stop", args, tr("The link did not stop"));
}

void open_preview(ViewEnv& env, const UiMedia& item, const std::vector<UiMedia>& list) {
  if (item.clip && !env.shell.plays_clips()) return open_editor(env, {item.file}, true);
  // A clip and a screenshot open the same way: in the panel's own preview, the picture where the library was.
  env.panel.preview_files.clear();
  int index = 0;
  for (size_t i = 0; i < list.size(); ++i) {
    env.panel.preview_files.push_back(list[i].file);
    if (list[i].file == item.file) index = static_cast<int>(i);
  }
  env.panel.preview_index = index;
  env.panel.preview_zoom = false;
  env.panel.preview_from_compact = false;
  env.panel.preview_fullscreen = false;
  env.panel.preview_open = true;
}

void run_media_action(ViewEnv& env, const std::string& action, const UiMedia& item, const std::vector<UiMedia>& list) {
  Json args = Json::object();
  args.set("file", Json(item.file));
  if (action == "preview") {
    open_preview(env, item, list);
  } else if (action == "favorite") {
    toggle_favorite(env, item);
  } else if (action == "edit") {
    open_editor(env, {item.file});
  } else if (action == "copy") {
    Json files = Json::array();
    files.push(Json(item.file));
    Json copy = Json::object();
    copy.set("files", files);
    const bool clip = item.clip;
    env.store.attempt("clips.copy", copy, tr("Not copied"), [&store = env.store, clip](const Json&) {
      store.toast(UiToast::success, clip ? tr("Clip copied") : tr("Image copied"), tr("Paste it into Discord, a chat or a folder"));
    });
  } else if (action == "share") {
    open_share(env, item);
  } else if (action == "reveal") {
    env.store.attempt(item.clip ? "clips.reveal" : "screenshots.reveal", args, tr("The folder did not open"));
  } else if (action == "open") {
    env.store.attempt("clips.open", args, tr("The file did not open"));
  } else if (action == "rename") {
    env.panel.renaming = item;
    env.panel.rename_text = file_stem(item.file);
    env.panel.rename_problem_text.clear();
    env.panel.rename_open = true;
  } else if (action == "select") {
    env.panel.select_mode = true;
    selection_toggle(env.panel.selected_files, item.file);
    env.panel.select_anchor = item.file;
  } else if (action == "delete") {
    env.panel.removing = item;
    env.panel.remove_open = true;
  }
}

void media_menu(ViewEnv& env, const char* popup_id, const UiMedia& item, const std::vector<UiMedia>& list) {
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(4), px(4)));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(4), px(2)));
  if (ImGui::BeginPopup(popup_id)) {
    const float leaving = sheet_leaving();  // C9: a chosen entry closes the menu on the exit token (the popup closes at 1)
    const float pop_t = appear(ImGui::GetID("##pop"), kDurBase) * (1.0f - ease_in(leaving));  // the menu fades in under the pointer
    ImGui::BeginDisabled(leaving > 0.0f);
    const int pop_v = ImGui::GetWindowDrawList()->VtxBuffer.Size;
    struct Entry {
      const char* id;
      const char* label;
      const char* icon;
      bool danger;
      bool lead;  // the action a clip is made for: lit at rest, so it reads without a hover
    };
    const bool favorite = favorite_has(env.store.favorites, item.file);
    const std::string favorite_label = favorite ? tr("Remove from favorites") : tr("Add to favorites");
    const Entry entries[] = {
        {"share", tr("Share\xE2\x80\xA6"), "share", false, true},
        {"favorite", favorite_label.c_str(), "star", false, false},
        {"edit", item.clip ? tr("Trim in editor") : tr("Edit in editor"), "scissors", false, false},
        {"copy", item.clip ? (item.recording ? tr("Copy recording") : tr("Copy clip")) : tr("Copy image"), "copy", false, false},
        {"reveal", tr("Show in folder"), "folder", false, false},
        {"open", tr("Open file"), "external", false, false},
        {"rename", tr("Rename"), "edit", false, false},
        {"select", tr("Select multiple"), "checklist", false, false},
        {"delete", per_system(tr("Delete"), tr("Move to Trash")), "trash", true, false},
    };
    float menu_width = px(150);
    for (const Entry& entry : entries) {
      menu_width = std::max(menu_width, text_width(fonts().body, entry.label) + px(28) + px(12));
    }
    for (const Entry& entry : entries) {
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      const float w = menu_width, h = px(23);
      if (ImGui::InvisibleButton(entry.id, ImVec2(w, h), ImGuiButtonFlags_EnableNav)) {
        run_media_action(env, entry.id, item, list);
        close_sheet();
      }
      const bool hovered = ImGui::IsItemHovered();
      const bool focused = item_focus_visible();
      const float hover = anim_item(hovered || focused ? 1.0f : 0.0f, kRateHover);
      ImDrawList* draw = ImGui::GetWindowDrawList();
      if (hover > 0.0f) draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), with_alpha(pal().raised, hover));
      draw_focus_ring(draw, pos, ImVec2(pos.x + w, pos.y + h), focused);
      // The lead row: an accent bar on its left edge and a seam under it, in the gap the rows leave between them.
      if (entry.lead) {
        draw->AddRectFilled(pos, ImVec2(pos.x + px(2), pos.y + h), pal().accent);
        draw->AddLine(ImVec2(pos.x, pos.y + h + px(1)), ImVec2(pos.x + w, pos.y + h + px(1)), pal().line);
      }
      const bool star = std::string(entry.icon) == "star";
      const ImU32 color = entry.danger ? pal().danger : entry.lead ? pal().accent : pal().ink;
      const ImU32 glyph = entry.danger ? pal().danger : entry.lead || (star && favorite) ? pal().accent : pal().muted;
      if (star) {
        draw_star(draw, ImVec2(pos.x + px(14), pos.y + h / 2), px(13), glyph, favorite);
      } else {
        draw_icon(draw, entry.icon, ImVec2(pos.x + px(8), pos.y + (h - px(13)) / 2), px(13), glyph);
      }
      put_text(draw, fonts().body, fonts().body->LegacySize, ImVec2(pos.x + px(28), pos.y + (h - fonts().body->LegacySize) / 2), color,
                    entry.label);
    }
    ImGui::EndDisabled();
    shift_since(ImGui::GetWindowDrawList(), pop_v, 0.0f, px(6) * (1.0f - pop_t));  // C9: the menu rises 6 px as it fades in
    fade_since(ImGui::GetWindowDrawList(), pop_v, pop_t);
    ImGui::EndPopup();
  }
  ImGui::PopStyleVar(2);
}

// A Timeline card's menu. Its entries are what makes sense for footage nobody saved: it still plays, a clip can be cut
// out of it, and it can be erased - which cannot be undone, so the same entry asks a second time instead of a dialog.
void session_menu(ViewEnv& env, const char* popup_id, bool armed, const std::function<void(const char* action)>& run) {
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(4), px(4)));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(4), px(2)));
  if (ImGui::BeginPopup(popup_id)) {
    const float leaving = sheet_leaving();  // C9: a chosen entry closes the menu on the exit token (the popup closes at 1)
    const float pop_t = appear(ImGui::GetID("##pop"), kDurBase) * (1.0f - ease_in(leaving));  // the menu fades in under the pointer
    ImGui::BeginDisabled(leaving > 0.0f);
    const int pop_v = ImGui::GetWindowDrawList()->VtxBuffer.Size;
    struct Entry {
      const char* id;
      const char* label;
      const char* icon;
      bool danger;
    };
    const Entry entries[] = {
        {"preview", tr("Preview"), "play", false},
        {"trim", tr("Trim in editor"), "scissors", false},
        {armed ? "erase" : "arm", armed ? tr("Erase now - it cannot be undone") : tr("Erase the footage\xE2\x80\xA6"), "trash", true},
        {"folder", tr("Show in folder"), "folder", false},
    };
    float menu_width = px(armed ? 215 : 150);
    for (const Entry& entry : entries) {
      menu_width = std::max(menu_width, text_width(fonts().body, entry.label) + px(28) + px(12));
    }
    for (const Entry& entry : entries) {
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      const float w = menu_width, h = px(23);
      if (ImGui::InvisibleButton(entry.id, ImVec2(w, h), ImGuiButtonFlags_EnableNav)) {
        run(entry.id);
        // Arming keeps the menu open, so the same row reads "Erase now" on the next frame. Closing on the first
        // press looked like nothing had happened.
        if (std::string(entry.id) != "arm") close_sheet();
      }
      const bool hovered = ImGui::IsItemHovered();
      const bool focused = item_focus_visible();
      const float hover = anim_item(hovered || focused ? 1.0f : 0.0f, kRateHover);
      ImDrawList* draw = ImGui::GetWindowDrawList();
      if (hover > 0.0f) draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), with_alpha(pal().raised, hover));
      draw_focus_ring(draw, pos, ImVec2(pos.x + w, pos.y + h), focused);
      draw_icon(draw, entry.icon, ImVec2(pos.x + px(8), pos.y + (h - px(13)) / 2), px(13),
                entry.danger ? pal().danger : pal().muted);
      put_text(draw, fonts().body, fonts().body->LegacySize, ImVec2(pos.x + px(28), pos.y + (h - fonts().body->LegacySize) / 2),
                    entry.danger ? pal().danger : pal().ink, entry.label);
    }
    ImGui::EndDisabled();
    shift_since(ImGui::GetWindowDrawList(), pop_v, 0.0f, px(6) * (1.0f - pop_t));  // C9: the menu rises 6 px as it fades in
    fade_since(ImGui::GetWindowDrawList(), pop_v, pop_t);
    ImGui::EndPopup();
  }
  ImGui::PopStyleVar(2);
}

// ---------------------------------------------------------------- dialogs
namespace {

std::vector<std::string>& dialog_titles() {
  static std::vector<std::string> titles;
  return titles;
}

// The most a sheet may take of the work area, in design units. The title sits half outside the top
// border and a capped sheet keeps a margin at both ends, so its buttons never leave the screen.
float dialog_cap() { return std::max(180.0f, unpx(ImGui::GetIO().DisplaySize.y) - 48.0f); }

// The keyboard's place in a dialog is ImGui's own navigation: Tab moves it and Enter presses the button
// it is on, once. The ring is drawn from the item's focus, in the palette's accent.
float& dialog_arrival() {  // how far the open dialog has come in, 0..1 (one open at a time)
  static float t = 1.0f;
  return t;
}

bool& dialog_leaving() {  // the open dialog is on its exit fade and its content is disabled
  static bool on = false;
  return on;
}

bool& dialog_scroll_open() {
  static bool open = false;
  return open;
}

// A dialog's button: `button`, plus the ring and Enter.
bool dialog_button(const char* label, Variant variant = Variant::normal, const char* icon = nullptr, bool disabled = false,
                   float width = 0, float height = 32) {
  bool pressed = button(label, variant, icon, disabled, width, height);
  if (!disabled && ImGui::IsItemFocused()) {
    // ImGui presses the focused item only after an arrow or Tab has shown its cursor. The ring is here from the start.
    if (!ImGui::GetIO().NavVisible && !dialog_leaving()) {
      pressed |= ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
    }
    const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
    ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x - px(2), min.y - px(2)), ImVec2(max.x + px(2), max.y + px(2)), pal().accent, 0, 0,
                                        px(2));
  }
  return pressed;
}

// A centred modal with a title and the caller's body; true while it is open. `height` (design units) is
// the height a sheet asks for when its body can grow: the body then scrolls and the buttons stay at the
// foot. Nothing is ever taller than the work area.
bool begin_dialog(const char* id, const std::string& title, bool& open, float width = 420, float height = 0, float footer = 46,
                  float fixed_height = -1) {
  // V7: a sheet that was asked to close (close_sheet) stays open on the exit token: its owner still sees it open, it fades and sinks, and
  // it is closed when the fade is over.
  const ImGuiID popup_id = ImGui::GetID(id);
  if (!ImGui::IsPopupOpen(id)) sheet_closings().erase(popup_id);  // a mark left by a close that had already finished
  const bool leaving_now = sheet_closings().count(popup_id) != 0 && ImGui::IsPopupOpen(id);
  if (leaving_now) open = true;
  if (open && !ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  // A sheet rises 8 px into place as it fades in (V7).
  float arrived = ImGui::IsPopupOpen(id) ? appear(ImGui::GetID(id), kDurBase) : 1.0f;
  if (leaving_now) {
    const auto it = sheet_closings().find(popup_id);
    arrived = std::min(arrived, 1.0f - ease_in(progress(anim_detail::wall_seconds() - it->second, kDurFast)));
  }
  dialog_arrival() = arrived;
  const float cap = px(dialog_cap());
  // A 780-unit sheet is wider than a 1366-pixel work area at 200%: it takes the window's width instead.
  const float dialog_w = std::min(px(width), display.x - px(24));
  ImGui::SetNextWindowPos(ImVec2(display.x / 2, display.y / 2 + (1.0f - arrived) * px(8)), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(dialog_w, 0), ImVec2(dialog_w, cap));
  // `fixed_height` is measured on screen by its caller, so it is already in pixels: scaling it again made a folded
  // sheet taller than its content by the display scale.
  ImGui::SetNextWindowSize(ImVec2(dialog_w, fixed_height > 0 ? std::min(fixed_height, cap) : height > 0 ? std::min(px(height), cap) : 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(20), px(18)));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().surface);
  const bool shown = ImGui::BeginPopupModal(id, nullptr,
                                            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                                ImGuiWindowFlags_NoSavedSettings);
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);
  if (shown) {
    dialog_leaving() = leaving_now;
    if (leaving_now) {
      ImGui::BeginDisabled(true);
      if (sheet_leaving_of(popup_id) >= 1.0f) open = false;  // done: the popup was closed inside, and the owner may stop drawing it
    }
    dialog_titles().push_back(lower_ascii(title));
    ImGui::Dummy(ImVec2(0, px(2)));
    if (height > 0) {
      // The body scrolls inside the sheet (wheel included); the button row is drawn outside it, at the foot.
      ImGui::BeginChild("##dialogbody", ImVec2(0, -px(footer)), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollWithMouse);
      // J2: a sheet's body glides on the wheel like the library (only while the pointer is over it).
      smooth_scroll(px(96));
      dialog_scroll_open() = true;
    }
  }
  return shown;
}

// A dialog is the focused pane: a 2 px accent frame with its title set into the top border. Drawn on the dialog's own
// list, with a clip that reaches above the window for the title, so a popup opened from the dialog covers it.
void end_dialog() {
  if (dialog_scroll_open()) {  // a sheet that returned before its button row, or one with no row
    ImGui::EndChild();
    dialog_scroll_open() = false;
  }
  if (dialog_leaving()) {
    ImGui::EndDisabled();
    dialog_leaving() = false;
  }
  const ImVec2 min = ImGui::GetWindowPos();
  const ImVec2 max(min.x + ImGui::GetWindowSize().x, min.y + ImGui::GetWindowSize().y);
  const std::string title = dialog_titles().empty() ? std::string() : dialog_titles().back();
  if (!dialog_titles().empty()) dialog_titles().pop_back();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float border = px(2);
  draw->PushClipRect(ImVec2(min.x - px(8), min.y - fonts().strong->LegacySize - px(6)),
                     ImVec2(max.x + px(8), max.y + px(8)), false);
  draw->AddRect(ImVec2(min.x + border / 2, min.y + border / 2), ImVec2(max.x - border / 2, max.y - border / 2), pal().accent, 0, 0, border);
  if (!title.empty()) {
    ImFont* font = fonts().strong;
    const float x = min.x + px(16), w = text_width(font, title);
    const bool share = title == lower_ascii(tr("Share clip")) || title == lower_ascii(tr("Share image"));
    const float mark = share ? text_width(font, " //") : 0;
    draw->AddRectFilled(ImVec2(x - px(6), min.y - font->LegacySize / 2), ImVec2(x + w + mark + px(6), min.y + border + 1), pal().surface);
    const float y = std::floor(min.y - font->LegacySize / 2 - px(1));
    put_text(draw, font, font->LegacySize, ImVec2(x, y), pal().accent, title.c_str());
    if (share) put_text(draw, font, font->LegacySize, ImVec2(x + w, y), pal().accent, " //");
  }
  draw->PopClipRect();
  fade_in_from(ImGui::GetForegroundDrawList(), min, max, pal().surface, dialog_arrival());  // the sheet's body and frame come in from its own ground
  ImGui::EndPopup();
}

// Buttons right-aligned at the foot of a dialog.
void align_right(float width) {
  if (dialog_scroll_open()) {  // a scrolling body ends here: the button row is never inside it
    ImGui::EndChild();
    dialog_scroll_open() = false;
  }
  ImGui::Dummy(ImVec2(0, px(6)));
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - width));
}

enum class DeleteAnswer { none, keep, remove };

// The two buttons under a delete question. The highlight starts on the second, so Enter (a controller's A) deletes until it is
// moved to the first; then it keeps.
DeleteAnswer delete_answer(const char* keep_label, const std::string& remove_label) {
  const auto width = [](const std::string& label) { return text_width(fonts().strong, label.substr(0, label.find("##"))) + px(24); };
  align_right(width(keep_label) + ImGui::GetStyle().ItemSpacing.x + width(remove_label));
  const bool keep = dialog_button(keep_label, Variant::ghost);
  ImGui::SameLine();
  const bool remove = dialog_button(remove_label.c_str(), Variant::danger);
  ImGui::SetItemDefaultFocus();
  if (keep || cancel_pressed()) return DeleteAnswer::keep;
  return remove ? DeleteAnswer::remove : DeleteAnswer::none;
}

}  // namespace

void hotkey_recorder(ViewEnv& env) {
  PanelState& panel = env.panel;
  // Formats a stored chord ("Pad:RB+VIEW" or "Alt+1") into spaced human text ("VIEW + RB" / "ALT + 1"),
  // keeping VIEW first for controller combos so they always read consistently.
  auto format_combo = [](const std::string& chord, bool pad) -> std::string {
    const std::string rest = (pad && chord.rfind("Pad:", 0) == 0) ? chord.substr(4) : chord;
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= rest.size()) {
      size_t plus = rest.find('+', start);
      if (plus == std::string::npos) plus = rest.size();
      if (plus > start) parts.push_back(rest.substr(start, plus - start));
      if (plus == rest.size()) break;
      start = plus + 1;
    }
    if (pad) {
      std::stable_partition(parts.begin(), parts.end(), [](const std::string& s) {
        return s == "VIEW" || s == "View" || s == "view";
      });
    }
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
      if (i > 0) out += " + ";
      out += parts[i];
    }
    return out;
  };
  auto begin_input = [&](bool controller) {
    panel.recorded_chord.clear();
    panel.recorded_problem.clear();
    panel.recorder_preview.clear();
    panel.recorder_press = RecorderPress::none;
    panel.recorder_ready = false;
    env.store.pad_captures.clear();
    if (controller) {
      Json args = Json::object();
      args.set("on", Json(true));
      env.store.attempt("hotkeys.capture", args, tr("Controller buttons stayed on their actions"));
    } else {
      env.shell.capture_keys(true);
    }
  };
  auto end_input = [&](bool controller) {
    env.shell.capture_keys(false);
    env.store.pad_captures.clear();
    if (controller) {
      Json args = Json::object();
      args.set("on", Json(false));
      env.store.attempt("hotkeys.capture", args, tr("Controller buttons did not go back to their actions"));
    }
  };
  bool open = !panel.recording.empty();
  if (open && !panel.recorder_open) {
    begin_input(panel.recorder_controller);
    Json args = Json::object();
    args.set("suspended", Json(true));
    env.store.attempt("hotkeys.suspend", args, tr("Hotkeys stayed on while recording"));
  }
  panel.recorder_open = open;
  if (!open) return;
  auto close = [&] {
    panel.recording.clear();
    panel.recorder_preview.clear();
    end_input(panel.recorder_controller);
    Json args = Json::object();
    args.set("suspended", Json(false));
    env.store.attempt("hotkeys.suspend", args, tr("Hotkeys did not come back on"));
    panel.recorder_open = false;
    close_sheet();
  };
  if (panel.settings != "hotkeys") {
    close();
    return;
  }
  const std::string label = hotkey_label(panel.recording);
  const bool controller = panel.recorder_controller;
  if (begin_dialog("##recorder", label, open, 404)) {
    // Allow Esc on keyboard to dismiss cleanly in both keyboard and controller modes.
    if (!panel.recorder_saving && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
      close();
      end_dialog();
      return;
    }
    if (controller) {
      for (const std::string& live : std::exchange(env.store.pad_captures, {})) {
        if (panel.recorder_saving) break;
        const RecorderPress press = recorder_press(panel.recorder_press, live, panel.recorder_ready);
        panel.recorder_press = press;
        if (press == RecorderPress::save_now) break;
        if (press == RecorderPress::cancel_now) {
          close();
          end_dialog();
          return;
        }
        if (press != RecorderPress::chord || live == panel.recorded_chord) continue;
        panel.recorded_chord = live;
        panel.recorded_problem.clear();
        parse_pad_chord(live, panel.recorded_problem);
        panel.recorder_ready = false;  // until the clash check below has seen it
      }
    } else {
      bool ctrl, alt, shift, win, down;
      unsigned key;
      while (!panel.recorder_saving && env.shell.take_key(ctrl, alt, shift, win, key, down)) {
        if (!down) {
          if (panel.recorded_chord.empty()) panel.recorder_preview = chord_preview(ctrl, alt, shift, win);
          continue;
        }
        if (key == key::escape && !ctrl && !alt) {
          close();
          end_dialog();
          return;
        }
        const ChordCapture capture = capture_chord(ctrl, alt, shift, win, key);
        if (capture.waiting) {
          panel.recorder_preview = chord_preview(ctrl, alt, shift, win);
          continue;
        }
        panel.recorded_chord = capture.chord;
        panel.recorded_problem = capture.problem;
        panel.recorder_preview.clear();
      }
    }

    // Live conflict check against every other action so mistakes are caught before pressing Save.
    std::string conflict_msg;
    if (!panel.recorded_chord.empty() && panel.recorded_problem.empty()) {
      if (controller) {
        std::string pe;
        if (const auto ours = parse_pad_chord(panel.recorded_chord, pe); ours && *ours) {
          for (const HotkeyDefault& other : kHotkeyDefaults) {
            if (panel.recording == other.action) continue;
            const std::string oc = env.store.chord(other.action, true);
            std::string oe;
            if (const auto theirs = parse_pad_chord(oc, oe); theirs && *theirs && pad_chords_conflict(*ours, *theirs)) {
              conflict_msg = trf("Conflicts with {action} ({combo})", {{"action", hotkey_label(other.action)}, {"combo", format_pad_combo(oc)}});
              break;
            }
          }
        }
      } else {
        const std::string lower_ours = lower_ascii(panel.recorded_chord);
        for (const HotkeyDefault& other : kHotkeyDefaults) {
          if (panel.recording == other.action) continue;
          const std::string oc = env.store.chord(other.action, false);
          if (!oc.empty() && lower_ascii(oc) == lower_ours) {
            conflict_msg = trf("Already used by {action}", {{"action", hotkey_label(other.action)}});
            break;
          }
        }
      }
    }

    const Palette& p = pal();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 top_pos = ImGui::GetCursorScreenPos();

    // ---- Flush 2-Column Top Tab Bar (KEYBOARD | CONTROLLER) with 2 px bottom accent indicator ----
    const float tab_h = px(32);
    const float half_w = avail_w * 0.5f;
    draw->AddRectFilled(top_pos, ImVec2(top_pos.x + avail_w, top_pos.y + tab_h), p.canvas);
    draw->AddRect(top_pos, ImVec2(top_pos.x + avail_w, top_pos.y + tab_h), p.line);
    draw->AddLine(ImVec2(top_pos.x + half_w, top_pos.y), ImVec2(top_pos.x + half_w, top_pos.y + tab_h), p.line);
    for (int i = 0; i < 2; ++i) {
      const bool on = (i == 1) == panel.recorder_controller;
      const ImVec2 tmin(top_pos.x + i * half_w, top_pos.y);
      const ImVec2 tmax(tmin.x + half_w, top_pos.y + tab_h);
      ImGui::SetCursorScreenPos(tmin);
      ImGui::PushID(i == 0 ? "##rec_kb" : "##rec_pad");
      const bool clicked = ImGui::InvisibleButton("##rectab", ImVec2(half_w, tab_h), ImGuiButtonFlags_EnableNav);
      const bool hov = ImGui::IsItemHovered();
      const bool foc = ImGui::IsItemFocused();
      ImGui::PopID();
      if (on) {
        draw->AddRectFilled(ImVec2(tmin.x + 1, tmin.y + 1), ImVec2(tmax.x - 1, tmax.y - 1), p.surface);
        draw->AddRectFilled(ImVec2(tmin.x + 1, tmax.y - px(2)), ImVec2(tmax.x - 1, tmax.y), p.accent);
      } else if (hov) {
        draw->AddRectFilled(ImVec2(tmin.x + 1, tmin.y + 1), ImVec2(tmax.x - 1, tmax.y - 1), with_alpha(p.raised, 0.7f));
      }
      draw_focus_ring(draw, tmin, tmax, foc);
      const char* tlbl = i == 0 ? tr("Keyboard") : tr("Controller");
      const float lw = text_width(fonts().strong, tlbl);
      put_text(draw, fonts().strong, fonts().strong->LegacySize,
                    ImVec2(tmin.x + (half_w - lw) * 0.5f, tmin.y + (tab_h - fonts().strong->LegacySize) * 0.5f),
                    on ? p.ink : hov ? p.ink : p.muted, tlbl);
      if (clicked && !on) {
        const bool next = i == 1;
        end_input(panel.recorder_controller);
        panel.recorder_controller = next;
        begin_input(next);
      }
    }
    ImGui::SetCursorScreenPos(ImVec2(top_pos.x, top_pos.y + tab_h + px(16)));

    // ---- Centered Current Binding Kicker ----
    const std::string current = env.store.chord(panel.recording, controller);
    const std::string nice_current = current.empty() ? std::string(tr("Not set"))
                                                     : (controller ? format_pad_combo(current) : format_combo(current, false));
    const std::string cur_line = trf("CURRENT  \xC2\xB7  {keys}", {{"keys", nice_current}});
    const float cur_w = text_width(fonts().label, cur_line);
    const ImVec2 cur_pos = ImGui::GetCursorScreenPos();
    put_text(draw, fonts().label, fonts().label->LegacySize,
                  ImVec2(cur_pos.x + (avail_w - cur_w) * 0.5f, cur_pos.y), p.muted, cur_line.c_str());
    ImGui::Dummy(ImVec2(avail_w, fonts().label->LegacySize + px(14)));

    // ---- Centered Floating Viewfinder Corner-Bracket Capture Stage (Option C) ----
    const bool has_error = !panel.recorded_problem.empty() || !conflict_msg.empty();
    const bool captured = !panel.recorded_chord.empty() && !has_error;
    panel.recorder_ready = captured;
    const ImU32 brk_col = has_error ? p.warn : captured ? p.ok : p.accent;
    const float stage_h = px(68);
    const float stage_w = std::min(avail_w - px(24), px(252));
    const ImVec2 stage_row = ImGui::GetCursorScreenPos();
    const ImVec2 bmin(stage_row.x + (avail_w - stage_w) * 0.5f, stage_row.y);
    const ImVec2 bmax(bmin.x + stage_w, bmin.y + stage_h);
    const float arm = px(11), thick = px(2.0f);
    // 4 crisp viewfinder L-brackets (zero heavy outer box).
    draw->AddLine(bmin, ImVec2(bmin.x + arm, bmin.y), brk_col, thick);
    draw->AddLine(bmin, ImVec2(bmin.x, bmin.y + arm), brk_col, thick);
    draw->AddLine(ImVec2(bmax.x - arm, bmin.y), ImVec2(bmax.x, bmin.y), brk_col, thick);
    draw->AddLine(ImVec2(bmax.x, bmin.y), ImVec2(bmax.x, bmin.y + arm), brk_col, thick);
    draw->AddLine(ImVec2(bmin.x, bmax.y - arm), ImVec2(bmin.x, bmax.y), brk_col, thick);
    draw->AddLine(ImVec2(bmin.x, bmax.y), ImVec2(bmin.x + arm, bmax.y), brk_col, thick);
    draw->AddLine(ImVec2(bmax.x - arm, bmax.y), bmax, brk_col, thick);
    draw->AddLine(ImVec2(bmax.x, bmax.y - arm), bmax, brk_col, thick);

    const std::string value = panel.recorded_chord.empty() && !controller ? panel.recorder_preview : panel.recorded_chord;
    const float mid_y = bmin.y + stage_h * 0.5f;
    if (value.empty()) {
      const char* prompt = controller ? tr("Press buttons\xE2\x80\xA6") : tr("Press keys\xE2\x80\xA6");
      const float pw = text_width(fonts().body, prompt);
      put_text(draw, fonts().body, fonts().body->LegacySize,
                    ImVec2(bmin.x + (stage_w - pw) * 0.5f, mid_y - fonts().body->LegacySize * 0.5f), p.muted, prompt);
      ImGui::Dummy(ImVec2(avail_w, stage_h));
    } else {
      ImGui::Dummy(ImVec2(avail_w, stage_h));
      const ImVec2 after = ImGui::GetCursorScreenPos();
      std::vector<std::string> parts = controller ? split_pad_combo(value) : keycaps(value);
      if (controller && parts.size() > kPadMaxChordButtons) parts.resize(kPadMaxChordButtons);
      const float cap_h = px(30);
      const float sep_w = text_width(fonts().label, "+") + px(10);
      float total_w = 0.0f;
      std::vector<float> widths;
      widths.reserve(parts.size());
      for (size_t i = 0; i < parts.size(); ++i) {
        const float cw = std::max(px(34), text_width(fonts().strong, parts[i]) + px(18));
        widths.push_back(cw);
        total_w += cw;
        if (i > 0) total_w += sep_w;
      }
      const int caps_v = draw->VtxBuffer.Size;
      float cx = bmin.x + (stage_w - total_w) * 0.5f;
      const ImU32 cap_fill = has_error ? with_alpha(p.warn, 0.16f)
                             : captured ? with_alpha(p.ok, 0.15f)
                                        : p.raised;
      const ImU32 cap_edge = has_error ? p.warn : captured ? p.ok : p.accent;
      const ImU32 cap_fg = has_error ? p.warn : captured ? p.ok : p.ink;
      for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
          const float sw = text_width(fonts().label, "+");
          put_text(draw, fonts().label, fonts().label->LegacySize,
                        ImVec2(cx + (sep_w - sw) * 0.5f, mid_y - fonts().label->LegacySize * 0.5f), p.faint, "+");
          cx += sep_w;
        }
        const ImVec2 cmin(cx, mid_y - cap_h * 0.5f), cmax(cx + widths[i], mid_y + cap_h * 0.5f);
        draw->AddRectFilled(cmin, cmax, cap_fill);
        draw->AddRect(cmin, cmax, cap_edge, 0.0f, 0, px(1.4f));
        const float lw = text_width(fonts().strong, parts[i]);
        put_text(draw, fonts().strong, fonts().strong->LegacySize,
                      ImVec2(cmin.x + (widths[i] - lw) * 0.5f, mid_y - fonts().strong->LegacySize * 0.5f),
                      cap_fg, parts[i].c_str());
        cx += widths[i];
      }
      const ImVec2 caps_center(bmin.x + stage_w * 0.5f, mid_y);
      scale_since(draw, caps_v, caps_center, 0.96f + 0.04f * appear(ImGui::GetID(("##cap" + value).c_str()), kDurFast));
      if (has_error) {
        const std::string err_key = !panel.recorded_problem.empty() ? panel.recorded_problem : conflict_msg;
        const float shake = appear(ImGui::GetID(("##shake" + err_key).c_str()), 0.16f);
        shift_since(draw, caps_v, std::sin(shake * 4.0f * IM_PI) * px(4) * (1.0f - shake), 0.0f);
      }
      ImGui::SetCursorScreenPos(after);
    }

    // ---- Single Centered Status Line ----
    ImGui::Dummy(ImVec2(0, px(12)));
    const std::string status_txt = !panel.recorded_problem.empty() ? panel.recorded_problem
                                   : !conflict_msg.empty()         ? conflict_msg
                                   : captured && controller        ? std::string(tr("A save \xC2\xB7 B cancel"))
                                   : captured                      ? std::string(tr("Ready to save"))
                                   : controller                    ? std::string(tr("Hold buttons together \xC2\xB7 B cancel"))
                                                                   : std::string(tr("Press key combination \xC2\xB7 Esc cancel"));
    const ImU32 status_col = has_error ? p.warn : captured ? p.ok : p.muted;
    const float st_w = text_width(fonts().small, status_txt);
    const ImVec2 st_pos = ImGui::GetCursorScreenPos();
    if (st_w <= avail_w) {
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(st_pos.x + (avail_w - st_w) * 0.5f, st_pos.y), status_col, status_txt.c_str());
      ImGui::Dummy(ImVec2(avail_w, fonts().small->LegacySize));
    } else {
      text_wrapped(fonts().small, status_col, status_txt, avail_w);
    }

    uint32_t lone_modifiers = 0, lone_key = 0;
    std::string lone_problem;
    const bool lone = !controller && !panel.recorded_chord.empty() && !has_error &&
                      parse_chord(panel.recorded_chord, lone_modifiers, lone_key, lone_problem) &&
                      (lone_modifiers & ~mod::no_repeat) == 0;
    if (lone) {
      ImGui::Dummy(ImVec2(0, px(4)));
      text_wrapped(fonts().small, p.warn, lone_key_warning(lone_key), avail_w);
    }

    // Balanced footer: crisp rule, Default/Clear on left, Cancel/Save on right.
    ImGui::Dummy(ImVec2(0, px(14)));
    const ImVec2 foot_line = ImGui::GetCursorScreenPos();
    draw->AddLine(foot_line, ImVec2(foot_line.x + avail_w, foot_line.y), p.line);
    ImGui::Dummy(ImVec2(0, px(10)));
    const float foot_y = ImGui::GetCursorScreenPos().y;
    if (dialog_button(tr("Default##recorder"), Variant::ghost, nullptr, panel.recorder_saving)) {
      const std::string shipped = default_hotkey(panel.recording, controller);
      panel.recorder_saving = true;
      Json args = Json::object();
      args.set("action", Json(panel.recording));
      args.set("chord", Json(shipped));
      if (controller) args.set("input", Json("controller"));
      env.store.bridge_call("hotkeys.set", args, [&panel = env.panel, &store = env.store](bool ok, const Json& data, const std::string& error) {
        panel.recorder_saving = false;
        if (!ok) {
          panel.recorded_problem = error;
          return;
        }
        store.hotkeys = data;
      });
      panel.recorded_chord = shipped;
      panel.recorder_preview.clear();
      panel.recorded_problem.clear();
      env.store.pad_captures.clear();
    }
    ImGui::SameLine();
    if (dialog_button(tr("Clear##recorder"), Variant::ghost, nullptr, panel.recorder_saving)) {
      if (!current.empty()) {
        panel.recorder_saving = true;
        Json args = Json::object();
        args.set("action", Json(panel.recording));
        args.set("chord", Json(std::string()));
        if (controller) args.set("input", Json("controller"));
        env.store.bridge_call("hotkeys.set", args, [&panel = env.panel, &store = env.store](bool ok, const Json& data, const std::string& error) {
          panel.recorder_saving = false;
          if (!ok) {
            panel.recorded_problem = error;
            return;
          }
          store.hotkeys = data;
        });
      }
      panel.recorded_chord.clear();
      panel.recorder_preview.clear();
      panel.recorded_problem.clear();
      env.store.pad_captures.clear();
    }
    const float right_w = px(78) + ImGui::GetStyle().ItemSpacing.x + px(78);
    ImGui::SetCursorScreenPos(ImVec2(foot_line.x + avail_w - right_w, foot_y));
    if (dialog_button(tr("Cancel##recorder"), Variant::normal, nullptr, false, 78)) {
      close();
    } else {
      ImGui::SameLine();
      const bool pad_save = captured && panel.recorder_press == RecorderPress::save_now;  // opening it again starts over
      if (dialog_button(tr("Save##recorder"), Variant::primary, nullptr,
                        panel.recorded_chord.empty() || has_error || panel.recorder_saving, 78) || pad_save) {
        panel.recorder_saving = true;
        Json args = Json::object();
        args.set("action", Json(panel.recording));
        args.set("chord", Json(panel.recorded_chord));
        if (controller) args.set("input", Json("controller"));
        const std::string action = panel.recording;
        env.store.bridge_call("hotkeys.set", args, [&panel = env.panel, &store = env.store, action](bool ok, const Json& data, const std::string& error) {
          panel.recorder_saving = false;
          if (!ok) {
            // Save already closed the recorder, so an inline error would be invisible.
            store.toast(UiToast::error, tr("Hotkey was not changed"), error);
            return;
          }
          store.hotkeys = data;
          panel.check_hotkey = action;
          panel.check_hotkey_version = store.hotkeys_version;
        });
        close();
      }
    }
    end_dialog();
  } else if (!open) {
    close();
  }
}

// ---------------------------------------------------------------- share sheet

namespace {

void share_request(UiStore& store, const char* command, const std::string& id) {
  Json args = Json::object();
  args.set("id", Json(id));
  store.bridge_call(command, args, {});
}

}  // namespace

// The sheet closes: the engine cancels the job, and keeps its file only if it was copied or posted
// (the clipboard may still point at it).
void close_share(UiStore& store, PanelState& panel) {
  const std::string id = store.share["id"].as_string();
  if (!id.empty()) share_request(store, "share.cancel", id);
  store.share = Json::object();
  panel.share_open = false;
  panel.share_playing = false;
  panel.share_message.clear();
  panel.share_webhook_id.clear();
  panel.share_action.clear();
  panel.share_fit = panel.share_site_copy = false;
}

namespace {

void share_sheet(ViewEnv& env) {
  PanelState& panel = env.panel;
  UiStore& store = env.store;
  // The sheet is as tall as its content; a short window shrinks the preview instead of scrolling.
  const bool hook = store.webhook["set"].as_bool();
  if (!begin_dialog("##share", panel.sharing.clip ? tr("Share clip") : tr("Share image"), panel.share_open, 380, 0, 46)) return;
  if (!panel.share_open) {
    close_sheet();
    end_dialog();
    return;
  }
  const Json job = store.share;  // a copy: a reply can replace the store's between two lines of this frame
  const std::string state = job["state"].as_string();
  const bool working = state == "preparing" || state == "fitting";
  const bool posting = state == "posting";
  const bool ready = state == "ready" || state == "posted";
  const auto& hooks = store.webhook["webhooks"].items();
  int chosen_hook = 0;
  std::vector<std::string> hook_names;
  for (size_t i = 0; i < hooks.size(); ++i) {
    hook_names.push_back(hooks[i]["name"].as_string());
    if (hooks[i]["id"].as_string() == panel.share_webhook_id) chosen_hook = static_cast<int>(i);
  }
  if (!hooks.empty() && !posting) panel.share_webhook_id = hooks[chosen_hook]["id"].as_string();
  const int64_t source_bytes = panel.sharing.size > 0 ? panel.sharing.size : job["source_bytes"].as_int();
  const auto need_of = [&](const std::string& action) {
    const ShareSite* site = share_site(action);
    return share_need(action, panel.sharing.clip, source_bytes, panel.share_size, static_cast<int>(store.config["share_limit_mib"].as_int(20)),
                      site && site->original);
  };
  // A press names what is wanted. The file is prepared for it when the one at hand is not right, and it runs once that is ready.
  const auto press = [&](const char* action) {
    const ShareNeed need = need_of(action);
    panel.share_action = action;
    if (state != "failed" && share_serves(need, panel.share_fit, panel.share_site_copy, panel.share_limit)) return;
    panel.share_fit = need.fit;
    panel.share_site_copy = need.site;
    open_share(env, panel.sharing, need.limit_mib);
  };
  bool leave = false;
  std::string note;
  ImU32 note_color = pal().faint;
  if (state == "failed") panel.share_action.clear();
  if (ready && !panel.share_action.empty() &&
      share_serves(need_of(panel.share_action), panel.share_fit, panel.share_site_copy, panel.share_limit)) {
    const std::string action = panel.share_action;
    panel.share_action.clear();
    Json args = Json::object();
    args.set("id", job["id"]);
    if (action == "copy") {
      const bool fits = job["fits_limit"].as_bool(true);
      store.bridge_call("share.copy", args, [&store, &panel, fits](bool ok, const Json&, const std::string& error) {
        if (!ok) {
          store.toast(UiToast::error, tr("Not copied"), error);
          return;
        }
        store.toast(UiToast::success, tr("Ready to paste"),
                    fits ? tr("Ctrl+V in a Discord chat - it fits the upload limit") : tr("Ctrl+V into a chat or a folder"));
        close_share(store, panel);
      });
    } else if (action == "post" && hook) {
      args.set("message", Json(panel.share_message));
      args.set("webhook_id", Json(panel.share_webhook_id));
      Json posting_now = job;
      posting_now.set("state", Json("posting"));
      posting_now.set("progress", Json(0.0));
      posting_now.set("destination", Json(hook_names[chosen_hook]));
      store.share = posting_now;  // no second press before the worker replies
      const std::string id = job["id"].as_string();
      store.bridge_call("share.discord", args, [&store, id, job](bool ok, const Json& data, const std::string& error) {
        if (store.share["id"].as_string() != id || store.share["state"].as_string() != "posting") return;
        if (ok) {
          // An upload event can beat this reply; never replace newer progress with its initial zero.
          if (store.share["progress"].as_double() <= data["progress"].as_double()) store.share = data;
        } else {
          Json failed = job;
          failed.set("state", Json("ready"));
          failed.set("error", Json(error));
          store.share = failed;
        }
      });
    } else if (const ShareSite* site = share_site(action)) {
      args.set("site", Json(site->id));
      const std::string name = site->name, hint = site->hint;
      store.attempt("share.site", args, trf("{name} did not open", {{"name", name}}), [&store, name, hint](const Json&) {
        store.toast(UiToast::success, trf("{name} opened", {{"name", name}}), hint);
      });
    }
  }

  // One column that holds from the quick panel's 320 wide to the big window, with nothing to scroll: the clip playing
  // across the top (the sheet's one large thing), one line of facts, then a row for each place it can go.
  const float width = ImGui::GetContentRegionAvail().x;
  if (panel.share_frames_for != panel.sharing.file) {
    panel.share_frames_for = panel.sharing.file;
    panel.share_frames.clear();
    Json args = Json::object();
    args.set("file", Json(panel.sharing.file));
    store.bridge_call("clips.frames", args, [&store, &panel, file = panel.sharing.file](bool ok, const Json& data, const std::string&) {
      if (!ok || panel.share_frames_for != file) return;
      for (const Json& frame : data["frames"].items()) panel.share_frames.push_back(frame.as_string());
      store.dirty = true;
    });
  }
  ImDrawList* draw = ImGui::GetWindowDrawList();
  // The preview plays on its own: the stills spread across the clip, three a second, round and round. Its height gives
  // way first in a short window, so the sheet never needs a scroll bar.
  const float rest = hook ? 390.0f : 350.0f;  // design units the sheet needs besides the picture
  const float preview_h = std::max(px(64), std::min(std::round(width * 9.0f / 16.0f), px(std::min(200.0f, dialog_cap() - rest))));
  const float preview_w = std::min(width, std::round(preview_h * 16.0f / 9.0f));
  const ImVec2 column = ImGui::GetCursorScreenPos();
  const ImVec2 top(column.x + (width - preview_w) / 2, column.y);
  const ImVec2 bottom(top.x + preview_w, top.y + preview_h);
  const size_t frames = panel.share_frames.size();
  // Every still is asked for at once and the loop starts only when all of them are textures, so it never stops on a
  // picture that is still loading; until then the thumbnail stands in.
  std::vector<ImTextureID> stills;
  std::vector<ImVec2> still_sizes;
  for (size_t i = 0; i < frames && panel.sharing.clip; ++i) {
    ImVec2 size;
    const ImTextureID texture = env.images.get(panel.share_frames[i], 480, &size);
    if (!texture || size.x <= 0 || size.y <= 0) break;
    stills.push_back(texture);
    still_sizes.push_back(size);
  }
  panel.share_playing = frames > 1 && stills.size() == frames;
  ImGui::SetCursorScreenPos(top);
  const bool can_play = panel.sharing.clip && (ready || posting);
  ImGui::InvisibleButton("##sharepreview", ImVec2(preview_w, preview_h));
  const bool over = can_play && ImGui::IsItemHovered();
  const bool play = can_play && ImGui::IsItemClicked();
  if (panel.share_playing) {
    // One still a second; the second half of each dissolves into the next, so the loop reads as motion, not as steps.
    const double t = ImGui::GetTime() / 1.0;
    const size_t index = static_cast<size_t>(t) % frames, next = (index + 1) % frames;
    const float blend = ease_out(std::clamp(static_cast<float>((t - std::floor(t) - 0.5) / 0.5), 0.0f, 1.0f));
    const auto cover = [&](size_t i, float alpha) {
      const float box_ratio = preview_w / preview_h, image_ratio = still_sizes[i].x / still_sizes[i].y;
      ImVec2 uv0(0, 0), uv1(1, 1);
      if (image_ratio > box_ratio) {
        uv0.x = (1 - box_ratio / image_ratio) / 2;
        uv1.x = 1 - uv0.x;
      } else {
        uv0.y = (1 - image_ratio / box_ratio) / 2;
        uv1.y = 1 - uv0.y;
      }
      draw->AddImage(stills[i], top, bottom, uv0, uv1, IM_COL32(255, 255, 255, static_cast<int>(alpha * 255.0f)));
    };
    draw->AddRectFilled(top, bottom, pal().canvas);
    cover(index, 1.0f);
    if (blend > 0.0f) cover(next, blend);
  } else {
    UiMedia shown = panel.sharing;
    if (shown.thumbnail.empty() && frames > 0) shown.thumbnail = panel.share_frames[frames / 2];
    thumbnail(env, shown, top, ImVec2(preview_w, preview_h), 0);
  }
  if (panel.sharing.clip) {
    const std::string length = format_duration(panel.sharing.duration > 0 ? panel.sharing.duration : job["duration"].as_double());
    const float lw = text_width(fonts().strong, length) + px(12), lh = fonts().strong->LegacySize + px(4);
    draw->AddRectFilled(ImVec2(top.x, bottom.y - lh), ImVec2(top.x + lw, bottom.y), with_alpha(pal().canvas, 0.92f));
    put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(top.x + px(6), bottom.y - lh + px(2)), pal().ink, length.c_str());
  }
  if (panel.sharing.clip && panel.sharing.hdr) hdr_mark(draw, ImVec2(top.x + px(6), top.y + px(6)));
  if (working) {
    // What the engine is doing to it, across the picture's foot.
    const float progress = state == "preparing" ? 0.0f : static_cast<float>(job["progress"].as_double());
    // V9: the bar eases to the engine's figure rather than jumping between its reports.
    const float shown = anim_to(ImGui::GetID("##shareprogress"), progress, kRateState);
    draw->AddRectFilled(ImVec2(top.x, bottom.y - px(3)), ImVec2(top.x + preview_w * shown, bottom.y), pal().accent);
  }
  if (over) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    const ImVec2 c((top.x + bottom.x) / 2, (top.y + bottom.y) / 2);
    draw->AddRectFilled(ImVec2(c.x - px(16), c.y - px(16)), ImVec2(c.x + px(16), c.y + px(16)), pal().accent);
    draw_icon(draw, "play", ImVec2(c.x - px(7.5f), c.y - px(7.5f)), px(15), pal().on_accent, 1.7f, true);
  }
  draw->AddRect(top, bottom, over ? pal().accent : pal().line_strong, 0, 0, over ? px(2) : 1.0f);
  if (play) open_editor(env, {job["path"].as_string()}, true);
  ImGui::SetCursorScreenPos(ImVec2(column.x, bottom.y + px(10)));

  // The facts on one line: the name, and its size at the right (or what the engine is doing, while it works).
  {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const double size = panel.sharing.size > 0 ? static_cast<double>(panel.sharing.size) : job["source_bytes"].as_double();
    std::string facts = format_bytes(size);
    ImU32 facts_color = pal().muted;
    if (state == "preparing") {
      facts = tr("Looking\xE2\x80\xA6");
    } else if (state == "fitting") {
      facts = trf("Fitting {n}%", {{"n", std::to_string(static_cast<int>(job["progress"].as_double() * 100))}});
    } else if (state == "failed") {
      facts = tr("Not prepared");
      facts_color = pal().danger;
    } else if (const std::string made = format_bytes(job["bytes"].as_double()); !job["copy"].as_bool() && job["bytes"].as_double() > 0 && made != facts) {
      facts = trf("{size} to {made}", {{"size", facts}, {"made", made}});
    }
    const float facts_w = text_width(fonts().small, facts);
    text_ellipsis(fonts().strong, pal().ink, file_stem(panel.sharing.file), std::max(px(40), width - facts_w - px(12)));
    put_text(draw, fonts().small, fonts().small->LegacySize,
                  ImVec2(at.x + width - facts_w, at.y + (fonts().strong->LegacySize - fonts().small->LegacySize) / 2), facts_color,
                  facts.c_str());
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + fonts().strong->LegacySize + px(12)));
  }
  // Where it goes: one press each, no tab and no second button. A row's own setting sits at its right end.
  Json live;
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  for (const Json& link : store.links["links"].items()) {
    if (link["file"].as_string() == panel.sharing.file && link["expires"].as_int(0) > now) live = link;
  }
  const bool is_live = !live["id"].as_string().empty();
  const std::string percent = std::to_string(static_cast<int>(job["progress"].as_double() * 100)) + "%";
  const std::string& pending = panel.share_action;
  const bool fits_limit = source_bytes <= static_cast<int64_t>(panel.share_limit) * 1024 * 1024;
  const bool too_long = panel.sharing.clip && !fits_limit && !job["plan_possible"].as_bool(true);
  const std::string limit_text = trf("{n} MB", {{"n", std::to_string(panel.share_limit)}});

  const float row_h = px(46), tile = px(28);
  const ImVec2 list_at = ImGui::GetCursorScreenPos();
  int row = 0;
  // Draws one row and leaves the cursor at its control, `control` wide. True when the row was pressed.
  const auto place = [&](const char* id, const char* icon, const char* title, const std::string& detail, ImU32 detail_color, float control,
                         bool strong, bool disabled) {
    const ImVec2 at(list_at.x, list_at.y + row * row_h), end(at.x + width, at.y + row_h);
    ImGui::SetCursorScreenPos(at);
    ImGui::BeginDisabled(disabled);
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(width - control, row_h), ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered() && !disabled;
    const bool focused = (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
    const float hover = anim_to(ImGui::GetID((std::string(id) + "hover").c_str()), hovered || focused ? 1.0f : 0.0f, kRateHover);
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (hover > 0.0f) draw->AddRectFilled(at, ImVec2(end.x - control, end.y), with_alpha(pal().raised, hover));
    if (row > 0) draw->AddLine(at, ImVec2(end.x, at.y), pal().line, 1.0f);
    const float ink = disabled ? 0.45f : 1.0f;
    const ImVec2 box(at.x + px(10), at.y + (row_h - tile) / 2);
    draw->AddRectFilled(box, ImVec2(box.x + tile, box.y + tile), with_alpha(strong ? pal().accent : pal().raised, ink));
    draw_icon(draw, icon, ImVec2(box.x + px(6), box.y + px(6)), px(16), with_alpha(strong ? pal().on_accent : pal().ink, ink), 1.7f);
    const float text_x = box.x + tile + px(12), room = end.x - control - px(8) - text_x;
    const float lines = fonts().strong->LegacySize + px(2) + fonts().small->LegacySize;
    ImGui::SetCursorScreenPos(ImVec2(text_x, at.y + (row_h - lines) / 2));
    text_ellipsis(fonts().strong, with_alpha(pal().ink, ink), title, room);
    ImGui::SetCursorScreenPos(ImVec2(text_x, at.y + (row_h - lines) / 2 + fonts().strong->LegacySize + px(2)));
    text_ellipsis(fonts().small, with_alpha(detail_color, ink), detail, room);
    ImGui::SetCursorScreenPos(ImVec2(end.x - control, at.y + (row_h - px(28)) / 2));
    ++row;
    return pressed && !disabled;
  };
  const auto picker = [&](const char* id, const std::vector<std::string>& labels, int& selected, float w, bool disabled) {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(8), (px(28) - fonts().body->LegacySize) * 0.5f));
    const bool changed = select(id, labels, selected, w, disabled);
    ImGui::PopStyleVar();
    return changed;
  };

  // Copy: the clip as it is, or made to fit an upload limit first.
  {
    std::string detail = tr("Paste it anywhere");
    ImU32 color = pal().faint;
    if (pending == "copy" && working) {
      detail = state == "fitting" ? trf("Shrinking {percent}", {{"percent", percent}}) : tr("Getting it ready\xE2\x80\xA6");
      color = pal().accent;
    } else if (panel.share_size > 0) {
      if (state == "preparing") detail = tr("Checking the size\xE2\x80\xA6");
      else if (fits_limit) detail = trf("Fits {limit} as it is", {{"limit", limit_text}});
      else if (too_long) detail = trf("Too long for {limit}. Trim it first", {{"limit", limit_text}}), color = pal().warn;
      else if (job["plan_height"].as_int() > 0) detail = trf("Shrinks to {n}p", {{"n", std::to_string(job["plan_height"].as_int())}});
    }
    const float control = panel.sharing.clip ? px(118) : 0.0f;
    if (place("##copyrow", "copy", panel.sharing.clip ? tr("Copy clip") : tr("Copy image"), detail, color, control, true,
              posting || (panel.share_size > 0 && too_long))) {
      press("copy");
    }
    if (panel.sharing.clip) {
      std::vector<int> sizes = {0};
      for (int limit : share_limit_choices()) sizes.push_back(limit);
      std::vector<std::string> labels;
      int selected = 0;
      for (size_t i = 0; i < sizes.size(); ++i) {
        labels.push_back(sizes[i] ? trf("{n} MB", {{"n", std::to_string(sizes[i])}}) : tr("Original"));
        if (sizes[i] == panel.share_size) selected = static_cast<int>(i);
      }
      if (picker("##sharesize", labels, selected, 108, posting)) {
        panel.share_size = sizes[selected];
        panel.share_action.clear();
        panel.share_fit = panel.share_site_copy = false;
        open_share(env, panel.sharing, panel.share_size);  // what this size would make of it
      }
      tooltip(tr("Discord takes 20 MB for free, 50 or 100 MB on boosted servers, 500 MB with Nitro."));
    }
  }

  // A BuffrX link: made and copied in one press; a live one is copied again.
  {
    std::string detail = tr("For friends with BuffrX");
    ImU32 color = pal().faint;
    if (panel.link_busy) detail = tr("Making it\xE2\x80\xA6"), color = pal().accent;
    if (is_live) {
      const int64_t watching = live["watching"].as_int();
      detail = link_activity(static_cast<int>(watching), static_cast<int>(live["viewers"].as_int())) + ", " + link_expiry(live["expires"].as_int() - now);
      color = pal().ok;
      // The one thing the sharer can act on: a cap they set, or a relay that is why the send is slow.
      const std::string advice = link_advice(watching > 0, live["via"].as_string(), store.config["share_upload_kbps"].as_int(0));
      if (!advice.empty()) note = advice, note_color = live["via"].as_string() == "relay" ? pal().warn : pal().faint;
    }
    if (place("##linkrow", "link", is_live ? tr("Copy link again") : tr("BuffrX link"), detail, color, is_live ? px(76) : px(88), false, panel.link_busy)) {
      if (is_live) {
        copy_link(store, live["url"].as_string());
        leave = true;  // the sheet's one job is done; the link stays live
      } else {
        panel.link_busy = true;
        Json args = Json::object();
        args.set("file", Json(panel.sharing.file));
        args.set("minutes", Json(panel.link_minutes));
        store.bridge_call("link.share", args, [&store, &panel](bool ok, const Json& data, const std::string& error) {
          panel.link_busy = false;
          if (!ok) {
            store.toast(UiToast::error, tr("No link made"), error);
            return;
          }
          copy_link(store, data["url"].as_string());
          // A short link is an improvement on the long one, never a prerequisite: when the service did
          // not answer, the sheet says so instead of pretending the short link was used.
          const std::string note = data["note"].as_string();
          if (!note.empty()) store.toast(UiToast::info, tr("Long link used"), note);
          store.refresh_links();
          close_share(store, panel);  // a copied link leaves the sheet; the link itself keeps serving
        });
      }
    }
    if (is_live) {
      if (dialog_button(tr("Stop##link"), Variant::normal, nullptr, false, 66, 28)) {
        Json args = Json::object();
        args.set("id", live["id"]);
        store.attempt("link.stop", args, tr("The link did not stop"));
      }
    } else {
      const int windows[4] = {60, 240, 720, 1440};
      int choice = 0;
      for (int i = 0; i < 4; ++i) {
        if (panel.link_minutes == windows[i]) choice = i;
      }
      if (picker("##linkminutes", {trf("{n} h", {{"n", "1"}}), trf("{n} h", {{"n", "4"}}), trf("{n} h", {{"n", "12"}}), trf("{n} h", {{"n", "24"}})}, choice, 78, panel.link_busy)) panel.link_minutes = windows[choice];
      tooltip(tr("How long the link works."));
    }
  }

  // Discord: posted by a server's webhook, made to fit first when it is over the limit.
  {
    const bool choose = hook_names.size() > 1;  // the picker beside it names the server
    std::string detail = !hook ? tr("Add a server first") : choose ? tr("Posts it for you") : trf("Posts to {server}", {{"server", hook_names[chosen_hook]}});
    ImU32 color = hook ? pal().faint : pal().accent;
    const bool ours = pending == "post" && working;
    const bool posted = state == "posted";
    if (ours) detail = state == "fitting" ? trf("Shrinking {percent}", {{"percent", percent}}) : tr("Getting it ready\xE2\x80\xA6"), color = pal().accent;
    else if (posting) detail = job["progress"].as_double() >= 1.0 ? tr("Waiting for Discord") : trf("Uploading {percent}", {{"percent", percent}}), color = pal().accent;
    else if (posted) detail = trf("Posted to {server}", {{"server", job["destination"].as_string()}}), color = pal().ok;
    else if (hook && too_long) detail = trf("Too long for {limit}. Trim it first", {{"limit", limit_text}}), color = pal().warn;
    else if (hook && !fits_limit && !panel.sharing.clip) detail = trf("Over {limit}", {{"limit", limit_text}}), color = pal().warn;
    else if (hook && !fits_limit) detail = trf("Shrinks to {limit}", {{"limit", limit_text}});
    const bool blocked = hook && (posting || (!fits_limit && (too_long || !panel.sharing.clip)));
    if (place("##discordrow", "discord", posted ? tr("Post again") : "Discord", detail, color, choose ? px(130) : px(36), false, blocked)) {
      if (hook) {
        press("post");
      } else {
        panel.preview_open = false;
        panel.settings = "sharing";
        leave = true;
      }
    }
    if (choose) {
      if (picker("##sharedestination", hook_names, chosen_hook, 120, posting)) panel.share_webhook_id = hooks[chosen_hook]["id"].as_string();
    } else {
      const ImVec2 at = ImGui::GetCursorScreenPos();
      draw_icon(draw, hook ? "share" : "chevronRight", ImVec2(at.x + px(8), at.y + px(7)), px(14), pal().muted);
    }
  }
  const float list_h = row * row_h;
  draw->AddRect(list_at, ImVec2(list_at.x + width, list_at.y + list_h), pal().line_strong);
  ImGui::SetCursorScreenPos(ImVec2(list_at.x, list_at.y + list_h + px(8)));
  if (hook) {
    text_field("##sharemessage", panel.share_message, unpx(width), tr("Discord message (optional)"), 300);
    ImGui::SetCursorScreenPos(ImVec2(list_at.x, list_at.y + list_h + px(8) + ImGui::GetItemRectSize().y + px(8)));
  }

  // The sites: BuffrX opens the page and shows the file; nothing is uploaded and no account is kept.
  {
    std::vector<const ShareSite*> sites;
    for (const ShareSite& site : kShareSites) {
      if (panel.sharing.clip || site.images) sites.push_back(&site);
    }
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float gap = px(6), h = px(40), w = (width - gap * (sites.size() - 1)) / sites.size();
    for (size_t i = 0; i < sites.size(); ++i) {
      const ShareSite& site = *sites[i];
      const ImVec2 min(std::round(at.x + i * (w + gap)), at.y), max(std::round(at.x + i * (w + gap) + w), min.y + h);
      ImGui::SetCursorScreenPos(min);
      ImGui::PushID(site.id);
      ImGui::BeginDisabled(posting);
      const bool pressed = ImGui::InvisibleButton("##site", ImVec2(max.x - min.x, h), ImGuiButtonFlags_EnableNav);
      ImGui::EndDisabled();
      const bool lit = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
      const float hover = anim_to(ImGui::GetID("##hover"), lit ? 1.0f : 0.0f, kRateHover);
      ImGui::PopID();
      const bool waiting = working && pending == site.id;
      draw->AddRectFilled(min, max, with_alpha(pal().raised, hover));
      draw->AddRect(min, max, waiting ? pal().accent : mix(pal().line, pal().muted, hover), 0, 0, waiting ? px(2) : 1.0f);
      draw_icon(draw, site.id, ImVec2((min.x + max.x) / 2 - px(10), (min.y + max.y) / 2 - px(10)), px(20), pal().ink);
      if (lit && note.empty()) note = std::string(site.name) + ": " + tr(site.hint);
      if (pressed) press(site.id);
      if (waiting) note = state == "fitting" ? trf("Making a copy for {site} {percent}", {{"site", site.name}, {"percent", percent}}) : trf("Making a copy for {site}\xE2\x80\xA6", {{"site", site.name}}), note_color = pal().accent;
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + h + px(8)));
  }
  // One line for whatever is worth saying now, so the sheet never changes height under the pointer.
  if (state == "failed") note = tr_message(job["error"].as_string("It could not be prepared")), note_color = pal().danger;
  else if (state == "ready" && job.has("error")) note = trf("Not posted: {error}", {{"error", tr_message(job["error"].as_string())}}), note_color = pal().warn;
  if (note.empty()) note = tr("A site opens in your browser. Drag the file in.");
  text_wrapped(fonts().small, note_color, note, width);

  align_right(px(90));
  if (dialog_button(tr("Close##share"), Variant::ghost, nullptr, false, 90, 32) || cancel_pressed() || leave) {
    close_share(store, panel);
    close_sheet();
  }
  end_dialog();
}

// A BuffrX link a friend sent, found on the clipboard: one question, and nothing happens without a yes.
void link_offer_sheet(ViewEnv& env) {
  PanelState& panel = env.panel;
  bool open = !panel.link_offer.empty();
  if (!begin_dialog("##linkoffer", tr("Open the clip a friend sent?"), open, 440)) return;
  if (!open) {
    close_sheet();
    end_dialog();
    return;
  }
  const int64_t left = panel.link_offer_expires - static_cast<int64_t>(std::time(nullptr));
  const float width = ImGui::GetContentRegionAvail().x;
  if (left <= 0) {
    text_wrapped(fonts().body, pal().muted, tr("You copied a BuffrX link, but it has expired. Ask your friend for a new one."), width);
    align_right(px(90));
    if (dialog_button(tr("OK##linkoffer"), Variant::primary, nullptr, false, 90) || cancel_pressed()) {
      panel.link_offer.clear();
      close_sheet();
    }
    end_dialog();
    return;
  }
  text_wrapped(fonts().body, pal().muted,
               trf("You copied a BuffrX link. The clip comes straight from your friend's PC while it is on ({expiry}).", {{"expiry", link_expiry(left)}}),
               width);
  align_right(px(90) + px(120) + ImGui::GetStyle().ItemSpacing.x);
  if (dialog_button(tr("Not now##linkoffer"), Variant::ghost, nullptr, false, 90) || cancel_pressed()) {
    panel.link_offer.clear();
    close_sheet();
  } else {
    ImGui::SameLine();
    if (dialog_button(tr("Open clip##linkoffer"), Variant::primary, "play", false, 120)) {
      Json args = Json::object();
      args.set("url", Json(panel.link_offer));
      env.store.attempt("link.open", args, tr("The link did not open"));
      panel.link_offer.clear();
      close_sheet();
    }
  }
  end_dialog();
}

// The failing reasons that are the engine's own (link.cpp), in words. Everything else the sheet knows
// is link_failure()'s.
std::string receive_failure_text(const std::string& reason) {
  if (reason == "unresponsive") return tr("Your friend's PC stopped responding, so the clip did not arrive. Try again.");
  if (reason == "incomplete") return tr("The clip did not arrive whole. Try again.");
  if (reason == "corrupt") return tr("The clip arrived damaged, so it was thrown away. Try again.");
  if (reason == "helper") return tr("Sharing stopped unexpectedly. Try again.");
  return link_failure(reason);
}

// A clip arriving from a friend's link: one under way first, else the last one that failed. A finished
// one leaves by itself (it plays in the preview); a failed one stays until it is read or tried again.
void receive_sheet(ViewEnv& env) {
  UiStore& store = env.store;
  Json shown;
  for (const Json& receive : store.links["receives"].items()) {
    const std::string state = receive["state"].as_string();
    if (state == "connecting" || state == "receiving" || state == "asking" || state == "retrying") {
      shown = receive;
      break;
    }
    if (state == "failed") shown = receive;
  }
  // A question and a failure are always said. A download only being waited for can be put away: the strip at the
  // bottom carries it, and brings the sheet back.
  const bool under_way = shown["state"].as_string() != "asking" && shown["state"].as_string() != "failed";
  bool open = !shown["id"].as_string().empty() && !(under_way && env.panel.receive_hidden == shown["id"].as_string());
  if (!begin_dialog("##receive", tr("Incoming clip"), open, 440)) return;
  if (!open) {
    close_sheet();
    end_dialog();
    return;
  }
  const std::string id = shown["id"].as_string();
  const std::string state = shown["state"].as_string();
  const std::string name = shown["name"].as_string();
  const double size = shown["size"].as_double();
  const float width = ImGui::GetContentRegionAvail().x;
  auto command = [&store, id](const char* name, bool accept, bool with_answer) {
    Json args = Json::object();
    args.set("id", Json(id));
    if (with_answer) args.set("accept", Json(accept));
    store.attempt(name, args, std::string(name) == "link.cancel" ? tr("The clip could not be cancelled") : tr("The answer was not sent"));
  };
  // Hide and Cancel, the same pair for every step of a download.
  const auto hide_or_cancel = [&] {
    align_right(px(90) + px(90) + ImGui::GetStyle().ItemSpacing.x);
    if (dialog_button(tr("Cancel##receive"), Variant::ghost, nullptr, false, 90)) command("link.cancel", false, false);
    ImGui::SameLine();
    if (dialog_button(tr("Hide##receive"), Variant::ghost, nullptr, false, 90) || cancel_pressed()) {
      env.panel.receive_hidden = id;
    }
    ImGui::SetItemDefaultFocus();  // Enter puts the sheet away; it must not throw away what has arrived
  };
  if (!name.empty()) text_ellipsis(fonts().strong, pal().ink, name, width);
  // What is coming, before it is here: the first frame of the file while it is still arriving.
  const std::string poster = shown["thumbnail"].as_string();
  if (!poster.empty()) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float height = std::floor(width * 9.0f / 16.0f);
    picture(env, poster, "film", at, ImVec2(width, height), 0.0f, 1.0f);
    ImGui::Dummy(ImVec2(width, height));
    ImGui::Dummy(ImVec2(0, px(10)));
  }
  if (state == "connecting" || state == "retrying") {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    spinner(ImGui::GetWindowDrawList(), ImVec2(at.x + px(7), at.y + fonts().body->LegacySize / 2), px(6), pal().accent);
    ImGui::SetCursorScreenPos(ImVec2(at.x + px(20), at.y));
    text(fonts().body, pal().muted, receive_line(shown));
    if (shown["waiting"].as_bool()) {
      text_wrapped(fonts().small, pal().faint, tr("It may be off or asleep. The clip comes when it is back."), width);
    }
    hide_or_cancel();
  } else if (state == "asking") {
    text_wrapped(fonts().body, pal().muted, trf("This clip is {size}. Download it to your clips?", {{"size", format_bytes(size)}}), width);
    align_right(px(90) + px(110) + ImGui::GetStyle().ItemSpacing.x);
    if (dialog_button(tr("Not now##receive"), Variant::ghost, nullptr, false, 90)) command("link.answer", false, true);
    ImGui::SameLine();
    if (dialog_button(tr("Download##receive"), Variant::primary, nullptr, false, 110)) command("link.answer", true, true);
  } else if (state == "receiving") {
    const double bytes = shown["bytes"].as_double();
    const std::string phase = shown["phase"].as_string();
    level_bar(unpx(width), size > 0 ? static_cast<float>(bytes / size) : 0.0f);
    // The route is worth saying when it is the slow one: a relay carries a fraction of a direct path.
    const std::string via = shown["via"].as_string();
    const double rate = shown["rate"].as_double();
    if (phase == "verifying" || phase == "saving") {
      text(fonts().small, pal().faint, receive_line(shown));
    } else {
      text(fonts().small, pal().faint, trf("{done} of {total}", {{"done", format_bytes(bytes)}, {"total", format_bytes(size)}}) + link_speed(rate, size - bytes));
    }
    if (via == "relay" && phase.empty()) {
      const std::string hint = shown["network_hint"].as_string();
      const char* slow_text = hint == "udp_blocked"
                                  ? tr("Slow route: your network blocks direct connections (firewall or proxy).")
                                  : hint == "strict_nat"
                                        ? tr("Slow route: strict routers blocked a direct connection.")
                                        : tr("Slow route: your networks block a direct connection.");
      text_wrapped(fonts().small, pal().warn, slow_text, width);
    }
    hide_or_cancel();
  } else {
    std::string words = receive_failure_text(shown["error"].as_string());
    if (shown["bytes"].as_double() > 0 && size > 0) {
      words += " " + trf("{n}% is here and is kept.", {{"n", std::to_string(static_cast<int>(shown["bytes"].as_double() * 100 / size))}});
    }
    text_wrapped(fonts().body, pal().muted, words, width);
    // The ticket the engine kept for this receive: the same link, dialled again, and the failed entry
    // goes first so the retry is the one card on screen.
    const std::string url = shown["url"].as_string();
    if (!url.empty()) {
      align_right(px(100) + px(90) + ImGui::GetStyle().ItemSpacing.x);
      if (dialog_button(tr("Close##receive"), Variant::ghost, nullptr, false, 90) || cancel_pressed()) {
        command("link.cancel", false, false);
      }
      ImGui::SameLine();
      if (dialog_button(shown["bytes"].as_double() > 0 ? tr("Continue##receive") : tr("Try again##receive"), Variant::primary, "share", false, 100)) {
        // The engine goes on with this entry and what it already has.
        Json args = Json::object();
        args.set("url", Json(url));
        store.attempt("link.open", args, tr("The link did not open"));
      }
    } else {
      align_right(px(90));
      if (dialog_button(tr("OK##receive"), Variant::primary, nullptr, false, 90) || cancel_pressed()) {
        command("link.cancel", false, false);  // a finished entry leaves the list
      }
    }
  }
  end_dialog();
}

}  // namespace

void open_share(UiStore& store, PanelState& panel, const UiMedia& item, int limit_mib) {
  const std::string previous = store.share["id"].as_string();
  if (!previous.empty()) share_request(store, "share.cancel", previous);
  // A fresh sheet starts from the remembered choice; a switch or a limit change inside it keeps its own.
  // The size starts at Original on every new sheet (asked for 2026-11-02): the clip goes as it is unless this sheet asks otherwise.
  if (!panel.share_open || panel.sharing.file != item.file) {
    panel.share_fit = panel.share_site_copy = false;
    panel.share_size = 0;
    panel.share_action.clear();
  }
  panel.sharing = item;
  panel.share_open = true;
  panel.share_limit = limit_mib > 0 ? limit_mib : static_cast<int>(store.config["share_limit_mib"].as_int(20));
  // Each request has its own token: a reply for a sheet that has since moved to another limit is
  // recognised as stale even though it names the same file.
  static int64_t requests = 0;
  const int64_t request = ++requests;
  Json pending = Json::object();
  pending.set("state", Json("preparing"));
  pending.set("file", Json(item.file));
  pending.set("request", Json(request));
  store.share = pending;
  Json args = Json::object();
  args.set("file", Json(item.file));
  args.set("limit_mib", Json(panel.share_limit));
  args.set("fit", Json(panel.share_fit));
  args.set("site", Json(panel.share_site_copy));
  const std::string file = item.file;
  store.bridge_call("share.prepare", args, [&store, file, request](bool ok, const Json& data, const std::string& error) {
    // The sheet closed, or moved on to another clip or limit, while the engine looked at the file: this
    // job is nobody's, so it goes.
    if (store.share["request"].as_int() != request || store.share["state"].as_string() != "preparing") {
      if (ok) share_request(store, "share.cancel", data["id"].as_string());
      return;
    }
    if (!ok) {
      Json failed = Json::object();
      failed.set("state", Json("failed"));
      failed.set("file", Json(file));
      failed.set("error", Json(error));
      store.share = failed;
      return;
    }
    store.share = data;
    // A short clip can finish fitting before this reply is read; ask once more so the sheet never
    // waits on a "fitting" that is already over.
    Json again = Json::object();
    again.set("id", data["id"]);
    store.bridge_call("share.get", again, [&store](bool ok, const Json& data, const std::string&) {
      const std::string current = store.share["state"].as_string();
      if (ok && data["id"].as_string() == store.share["id"].as_string() && (current == "ready" || current == "fitting")) store.share = data;
    });
  });
  store.bridge_call("share.webhook.get", Json::object(), [&store](bool ok, const Json& data, const std::string&) {
    if (ok) store.webhook = data;
  });
  store.refresh_links();
}

// The guide every new user needs. One section at a time: what the part does, numbered steps, then tips. F1 or ? opens
// it; Esc or the button closes it.
void keys_sheet(ViewEnv& env) {
  PanelState& panel = env.panel;
  if (!begin_dialog("##keys", tr("Help"), panel.keys_open, 760, 0, 46, panel.help_height)) return;
  struct Step {
    const char* title;
    const char* body;
  };
  struct Guide {
    const char* title;
    const char* icon;
    const char* subtitle;
    const char* overview;
    const Step* steps;
    int step_count;
    const char* tips;
  };
  static const Step capture_steps[] = {
      {N_("Set the buffer length."),
       N_("Use the BUFFER LIMIT chips in OPTIONS, or open Settings > Capture for the exact length.")},
      {N_("Turn the buffer on."),
       N_("Press START in the BUFFER pane. ON means it is buffering, and the pane says how much play it keeps.")},
      {N_("Save a moment."),
       N_("Press Alt+1 (or View+RB on a controller). A notification card appears and the clip lands in the library.")},
      {per_system(N_("Expand notification cards."), N_("Use the notification.")),
       per_system(N_("Press Alt+C (or View+LB) while a save card is up to preview, star, copy or share without leaving your game."),
                  N_("Share, copy or star a clip from its notification. Click it, or press Alt+C (or View+LB), to play the clip in BuffrX."))},
  };
  static const Step timeline_steps[] = {
      {N_("Set the length."),
       N_("In the TIMELINE pane choose OFF, 30M, 1H or 2H. Timeline writes only while a game is detected.")},
      {N_("Open the timeline."),
       N_("Press Alt+4 (or View+X on a controller) or the TIMELINE button to scrub recent play over your game.")},
      {N_("Find the moment."),
       N_("Drag the bar, wheel to zoom, and click to seek. I and O set start and end; , and . step one frame.")},
      {N_("Save or mark moments."),
       N_("Press Enter to save, E to save and edit, or Alt+5 (View+LS) while playing to drop a marker.")},
  };
  static const Step library_steps[] = {
      {N_("Open the panel."),
       per_system(N_("Use Alt+X (or View+Y on a controller) or the tray icon. Tabs hold CLIPS, RECORDINGS, SCREENSHOTS, TIMELINE and SHARED."),
                  N_("Use Alt+X (or View+Y on a controller), the tray icon if your desktop has one, or your app menu. Tabs hold CLIPS, RECORDINGS, SCREENSHOTS, TIMELINE and SHARED."))},
      {N_("Preview and favorite."),
       N_("Click a card or press Enter / A to play clips and view screenshots here. Click the star to filter Favorites.")},
      {N_("Select & mass delete."),
       per_system(N_("Click the Select button, Ctrl+Click cards, Shift+Click a range, or press Ctrl+A (X on a controller) to select multiple items and move them to the Recycle Bin at once."),
                  N_("Click the Select button, Ctrl+Click cards, Shift+Click a range, or press Ctrl+A (X on a controller) to select multiple items and move them to the Trash at once."))},
      {N_("Quick actions."),
       N_("E edits, S shares, C copies, F shows the file, F2 renames and Del deletes. Right-click or press Y on a controller for the card menu.")},
  };
  static const Step editor_steps[] = {
      {N_("Open the editor."),
       N_("Press E on a clip, click Edit in the preview, or use Trim in a card's menu.")},
      {N_("Add clips."),
       N_("Drop clips from the library rail onto the sequence, or use Import for videos from OBS and other apps. The same rail opens screenshots in the image "
       "editor.")},
      {N_("Trim and arrange."),
       N_("Drag a clip's edge to trim, split at the playhead, and drag clips along the sequence to reorder. Edit, Color, Speed and Export are the tabs.")},
      {N_("Export."),
       N_("Open Export, choose the size and quality, then Save. The finished file is added to the library.")},
  };
  static const Step share_steps[] = {
      {N_("Pick the clip."),
       per_system(N_("Share directly from an expanded notification card, a library card's menu, the preview bar, or the quick panel."),
                  N_("Share from a notification, a library card's menu, the preview bar, or the quick panel."))},
      {N_("Make a BuffrX link."),
       N_("BuffrX link creates an encrypted, expiring app-to-app link with no cloud upload. Stop ends it early.")},
      {N_("Post to Discord."),
       N_("Add a server once in Settings > Sharing. Then press Discord: a clip over the upload limit is made smaller first.")},
      {N_("Receive a link."),
       N_("Open a buffrx:// link and accept the clip. It is verified and lands in Shared.")},
  };
  static const Step settings_steps[] = {
      {N_("Open Settings."), N_("Press , (or Menu on a controller) or click the gear. LB/RB or 1-9 switch sections, Esc / B returns.")},
      {N_("Capture, Audio & Video."),
       N_("Pick your capture source, buffer length, per-app audio mixer, codec (H.264/HEVC/AV1), HDR and quality preset.")},
      {N_("Named Profiles."),
       N_("Settings > Profiles holds up to four named presets (buffer, frame rate, resolution, quality) you can switch anytime with 1-4 or LT/RT.")},
      {N_("Simplified Notifications."),
       N_("Settings > System > Notifications lets you pick Off, Sound, Cards or All in one switch and toggle which events notify you.")},
  };
  static const Step controller_steps[] = {
      {N_("Non-gaming global chords."),
       per_system(N_("Every shipped pad shortcut pairs VIEW (Back/Select) with another button so it never collides with gameplay: View+RB saves, View+LB expands notices, View+RS screenshots, View+Menu records."),
                  N_("Every shipped pad shortcut pairs VIEW (Back/Select) with another button so it never collides with gameplay: View+RB saves, View+LB opens notices, View+RS screenshots, View+Menu records."))},
      {per_system(N_("Save, expand & watch."), N_("Save & watch.")),
       per_system(N_("Press View+RB to save a clip, tap View+LB to expand the notification over your game, then press A to watch, X to star, Y to share or B to return to the game."),
                  N_("Press View+RB to save a clip, then View+LB to play it in BuffrX: X stars it, Y shares it and B goes back."))},
      {N_("Navigate inside BuffrX."),
       N_("Left stick or D-pad moves, right stick scrolls, A opens/plays, B goes back, X selects clips, Y opens the card menu or deletes selected items, LB/RB switch tabs and sections.")},
      {N_("Shortcuts inside Preview & Settings."),
       N_("In Preview: A pauses/plays, LT/RT seek 5s, LB/RB step clips, X stars, Y shares, Menu edits. In the panel: LT/RT cycle profiles, Menu opens Settings, tap View for Help.")},
  };
  static const Step keys_steps[] = {
      {N_("Change any binding."), N_("Open Settings > Hotkeys. Keyboard shortcuts sit at the top, and every controller hotkey lives on the interactive Controller map below.")},
      {N_("Record a chord."),
       N_("Click any keyboard shortcut or controller callout to rebind it. The recorder checks for conflicts before saving.")},
      {N_("Keyboard defaults."),
       per_system("Alt+1 save, Ctrl+Alt+1 quick clip, Alt+2 screenshot, Alt+3 record, Alt+X panel, Alt+4 timeline, Alt+5 marker, Alt+C expand notification.",
                  "Alt+1 save, Ctrl+Alt+1 quick clip, Alt+2 screenshot, Alt+3 record, Alt+X panel, Alt+4 timeline, Alt+5 marker, Alt+C open notification.")},
      {N_("Controller defaults."),
       per_system(N_("View+RB save, View+LB expand notification, View+RS screenshot, View+Menu record, View+Y panel, View+X timeline, View+LS marker."),
                  N_("View+RB save, View+LB open notification, View+RS screenshot, View+Menu record, View+Y panel, View+X timeline, View+LS marker."))},
  };
  static const Guide guides[] = {
      {N_("capture"), "record", N_("Save moments or record."),
       per_system(N_("BuffrX buffers a rolling stretch of play in memory. Save it after something great happens, expand the notification card right over your game, or record from start to stop."),
                  N_("BuffrX buffers a rolling stretch of play in memory. Save it after something great happens, or record from start to stop.")),
       capture_steps, 4, N_("Quick clip (Ctrl+Alt+1) saves the shorter quick length. Alt+2 (View+RS) takes a screenshot and Alt+3 (View+Menu) toggles manual recording.")},
      {N_("timeline"), "history", N_("Save moments from play."),
       N_("Timeline keeps your recent play ready on disk so you can go back further than the buffer and clip any moment. Only clips you save join the library."),
       timeline_steps, 4,
       per_system(N_("The default clip is 30 seconds before the playhead. Drop a marker with Alt+5 (View+LS) and expand its card to undo if needed."),
                  N_("The default clip is 30 seconds before the playhead. Drop a marker with Alt+5 (View+LS). Its notification has an Undo button."))},
      {N_("library"), "film", N_("View, select and manage saves."),
       N_("Every clip, recording and screenshot BuffrX saved lives here, organized by game. Filter by Favorites, search, sort, or select multiple items to mass delete."),
       library_steps, 4, per_system(N_("Use Ctrl+A or the Select button to pick multiple clips and move them to the Recycle Bin in one step. Settings > Storage brings in videos from NVIDIA App, OBS, Medal and others."),
                                    N_("Use Ctrl+A or the Select button to pick multiple clips and move them to the Trash in one step. Settings > Storage brings in videos from OBS and other recorders."))},
      {N_("editor"), "scissors", N_("Trim, crop and export."),
       N_("The one-screen editor trims, splits, crops, stitches and exports clips and edits screenshots. It opens on demand and closes cleanly when you finish."),
       editor_steps, 4,
       N_("Color and crop apply across the sequence. Speed and volume are set per clip.")},
      {N_("share"), "share", N_("Share clips with no server."),
       N_("Share sends clips directly without cloud storage: encrypted peer-to-peer BuffrX links or direct Discord webhook posts. "
       "The logos open YouTube, TikTok and other sites and show your file, ready to drag in."),
       share_steps, 4,
       N_("Links carry no IP address and expire automatically. The LIVE LINK pane shows active downloads and lets you stop a link early.")},
      {N_("settings"), "settings", N_("Profiles, notifications, controls."),
       N_("Settings holds the engine's real controls: capture, audio, video, named profiles, storage, hotkeys, sharing, themes and system."),
       settings_steps, 4,
       per_system(N_("Change the Expand notification hotkey in Settings > Hotkeys, and pick custom notification sounds in Settings > Theme."),
                  N_("Change the Open notification hotkey in Settings > Hotkeys, and pick custom notification sounds in Settings > Theme."))},
      {N_("controller"), "game", N_("Native gamepad support."),
       per_system(N_("BuffrX is built to feel native on a controller: non-conflicting VIEW chords while gaming, full navigation inside the app, and controller playback right inside expanded notifications."),
                  N_("BuffrX is built to feel native on a controller: non-conflicting VIEW chords while gaming, and full navigation and playback inside the app.")),
       controller_steps, 4,
       N_("Right stick scrolls long lists and Settings pages. Pressing any controller button switches on-screen hints to gamepad prompts automatically.")},
      {N_("keybindings"), "keyboard", N_("Shortcuts and rebinding."),
       N_("Every action has a keyboard shortcut and a controller chord. Customize or clear either in Settings > Hotkeys."),
       keys_steps, 4,
       N_("F1, ? or a View tap opens Help anywhere in the panel. Settings > Hotkeys > View all keybinds shows every shortcut on one sheet.")},
  };
  constexpr int guide_count = static_cast<int>(sizeof(guides) / sizeof(guides[0]));
  // A real control for every step: the same icon the panel draws for that action, in the order of the steps above.
  static const char* step_icons[guide_count][4] = {
      {"settings", "power", "save", "expand"},
      {"sliders", "history", "play", "save"},
      {"expand", "play", "check", "dots"},
      {"scissors", "plus", "edit", "save"},
      {"share", "external", "external", "folder"},
      {"settings", "mic", "layers", "info"},
      {"game", "play", "sliders", "settings"},
      {"keyboard", "record", "keyboard", "game"},
  };

  const float body_w = ImGui::GetContentRegionAvail().x;
  const ImVec2 start = ImGui::GetCursorScreenPos();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const Palette& p = pal();

  auto put = [&](ImFont* font, ImU32 color, ImVec2 at, const char* value, float wrap) {
    put_text(draw, font, font->LegacySize, at, color, value, nullptr, wrap);
    return text_size(font, font->LegacySize, wrap, value).y;
  };

  const float nav_w = px(222);
  // The seam sits halfway across `gap`. Twice the dialog's 20-unit padding gives the list the same space on its
  // right as the sheet's left edge gives it.
  const float gap = px(40);
  const float detail_w = body_w - nav_w - gap;
  const float nav_gap = px(4);

  auto heading = [&](const char* value, ImVec2 at, float width, ImU32 color) {
    put_text(draw, fonts().label, fonts().label->LegacySize, at, color, value);
    const float text_w = text_width(fonts().label, value);
    const float line_y = at.y + fonts().label->LegacySize * 0.5f;
    draw->AddLine(ImVec2(at.x + text_w + px(10), line_y), ImVec2(at.x + width, line_y), p.line, 1.0f);
  };

  // The sheet's own name and promise, in the section column, as a guide's cover. The right side starts at the same
  // height so the two columns read across.
  float nav_y = start.y;
  put_text(draw, fonts().title, fonts().title->LegacySize, ImVec2(start.x, nav_y), p.ink, tr("buffrx help"));
  nav_y += fonts().title->LegacySize + px(4);
  // Two lines even where one is enough: the guide's cover beside it takes its height from here.
  nav_y += std::max(put(fonts().small, p.muted, ImVec2(start.x, nav_y), tr("Quick guides for every part of BuffrX."), nav_w), 2 * fonts().small->LegacySize);
  nav_y += px(13);
  draw->AddLine(ImVec2(start.x, nav_y), ImVec2(start.x + nav_w, nav_y), p.line, 1.0f);
  const float underline_y = nav_y;  // the cover card ends on this line, not below it
  nav_y += px(14);
  heading(tr("sections"), ImVec2(start.x, nav_y), nav_w, p.muted);
  const float top = nav_y + px(20);

  if (panel.pad.lb) panel.help_section = (panel.help_section + guide_count - 1) % guide_count;
  if (panel.pad.rb) panel.help_section = (panel.help_section + 1) % guide_count;
  panel.help_section = std::clamp(panel.help_section, 0, guide_count - 1);
  const Guide& g = guides[panel.help_section];
  const float dx = start.x + nav_w + gap;
  float y = start.y;

  // The guide's cover: a bordered card with its icon, name and promise. Its foot matches the section column's rule, so
  // the two columns start on one line.
  const float cover_h = underline_y - start.y;
  draw->AddRectFilled(ImVec2(dx, y), ImVec2(dx + detail_w, y + cover_h), p.canvas);
  draw->AddRect(ImVec2(dx, y), ImVec2(dx + detail_w, y + cover_h), p.line, 0, 0, 1.0f);
  // One inset on every side: the tile takes the same 14 units from the left, top and bottom, and the text block is
  // centred vertically beside it instead of hanging from two hand-set offsets.
  const float cover_pad = px(14);
  const float tile_sz = std::max(px(32), cover_h - cover_pad * 2);
  draw->AddRectFilled(ImVec2(dx + cover_pad, y + cover_pad), ImVec2(dx + cover_pad + tile_sz, y + cover_pad + tile_sz),
                      with_alpha(p.accent, 0.14f));
  draw_icon(draw, g.icon,
            ImVec2(dx + cover_pad + (tile_sz - px(22)) * 0.5f, y + cover_pad + (tile_sz - px(22)) * 0.5f), px(22),
            p.accent);
  const float text_x = dx + cover_pad + tile_sz + px(14);
  const float title_h = fonts().display->LegacySize;
  const float text_h = title_h + px(4) + fonts().small->LegacySize;
  const float text_y = y + (cover_h - text_h) * 0.5f;
  put_text(draw, fonts().display, title_h, ImVec2(text_x, text_y), p.ink, tr(g.title));
  put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(text_x, text_y + title_h + px(4)), p.muted,
                tr(g.subtitle), nullptr, detail_w - (text_x - dx) - cover_pad);
  y += cover_h + px(12);

  // A section header opens and closes its body. The chevron and the cursor are the only states it needs.
  auto section = [&](int index, const char* icon, const char* title) {
    const ImVec2 at(dx, y);
    ImGui::SetCursorScreenPos(at);
    ImGui::PushID(index + 100);
    if (ImGui::InvisibleButton("##help-section", ImVec2(detail_w, px(32)), ImGuiButtonFlags_EnableNav)) {
      panel.help_open[index] = !panel.help_open[index];
    }
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();
    const bool open = panel.help_open[index];
    draw->AddRectFilled(at, ImVec2(dx + detail_w, y + px(32)),
                        hovered ? p.raised : with_alpha(p.surface, 0.72f));
    draw->AddRect(at, ImVec2(dx + detail_w, y + px(32)), p.line, 0, 0, 1.0f);
    draw_icon(draw, icon, ImVec2(dx + px(12), y + px(9)), px(14), p.accent);
    put_text(draw, fonts().label, fonts().label->LegacySize,
                  ImVec2(dx + px(34), y + (px(32) - fonts().label->LegacySize) * 0.5f), p.muted, title);
    draw_icon(draw, open ? "chevronUp" : "chevronDown", ImVec2(dx + detail_w - px(22), y + px(9)), px(14),
              hovered ? p.ink : p.muted, 1.4f);
    y += px(32);
    return open;
  };

  if (section(0, "layers", tr("overview"))) {
    const float inner_w = detail_w - px(24);
    const float text_h = text_size(fonts().small, fonts().small->LegacySize, inner_w, tr(g.overview)).y;
    const float box_h = text_h + px(24);
    draw->AddRectFilled(ImVec2(dx, y), ImVec2(dx + detail_w, y + box_h), p.canvas);
    draw->AddRect(ImVec2(dx, y), ImVec2(dx + detail_w, y + box_h), p.line, 0, 0, 1.0f);
    put(fonts().small, p.muted, ImVec2(dx + px(12), y + px(12)), tr(g.overview), inner_w);
    y += box_h + px(10);
  } else {
    y += px(10);
  }

  if (section(1, "sliders", tr("steps"))) {
    const float tile_sz = px(38);
    const float text_x = dx + px(12) + tile_sz + px(12);
    const float text_w = detail_w - (text_x - dx) - px(12);
    for (int i = 0; i < g.step_count; ++i) {
      const Step& step = g.steps[i];
      const float title_h = fonts().strong->LegacySize;
      const float body_h = text_size(fonts().small, fonts().small->LegacySize, text_w, tr(step.body)).y;
      const float card_h = std::max(tile_sz, title_h + px(6) + body_h) + px(24);
      draw->AddRectFilled(ImVec2(dx, y), ImVec2(dx + detail_w, y + card_h), p.canvas);
      draw->AddRect(ImVec2(dx, y), ImVec2(dx + detail_w, y + card_h), p.line, 0, 0, 1.0f);
      const ImVec2 tile(dx + px(12), y + (card_h - tile_sz) * 0.5f);
      draw->AddRectFilled(tile, ImVec2(tile.x + tile_sz, tile.y + tile_sz), with_alpha(p.accent, 0.10f));
      draw_icon(draw, step_icons[panel.help_section][i], ImVec2(tile.x + px(10), tile.y + px(10)), px(18), p.accent);
      put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(text_x, y + px(12)), p.ink, tr(step.title));
      put(fonts().small, p.muted, ImVec2(text_x, y + px(12) + title_h + px(6)), tr(step.body), text_w);
      y += card_h + px(8);
    }
    y += px(2);
  } else {
    y += px(10);
  }

  if (section(2, "info", tr("tips"))) {
    const float text_x = dx + px(28);
    const float inner_w = detail_w - px(40);
    const float text_h = text_size(fonts().small, fonts().small->LegacySize, inner_w, tr(g.tips)).y;
    const float box_h = text_h + px(24);
    draw->AddRectFilled(ImVec2(dx, y), ImVec2(dx + detail_w, y + box_h), p.canvas);
    draw->AddRect(ImVec2(dx, y), ImVec2(dx + detail_w, y + box_h), p.line, 0, 0, 1.0f);
    draw->AddRectFilled(ImVec2(dx + px(14), y + px(17)), ImVec2(dx + px(19), y + px(22)), p.accent);
    put(fonts().small, p.muted, ImVec2(text_x, y + px(12)), tr(g.tips), inner_w);
    y += box_h + px(10);
  }

  // The list follows the guide's measured height, so folding a section shortens both columns together rather than
  // leaving a hole under the list. 46 is the readable floor and 68 the tallest a row should read as a control.
  const float nav_row_h =
      std::clamp((y - top - (guide_count - 1) * nav_gap) / guide_count, px(46), px(68));
  for (int i = 0; i < guide_count; ++i) {
    const float row_y = top + i * (nav_row_h + nav_gap);
    ImGui::SetCursorScreenPos(ImVec2(start.x, row_y));
    ImGui::PushID(i);
    // EnableNav: without it the rows are invisible to the keyboard, and the first button in the sheet (Replay) takes
    // the focus ring on open.
    if (ImGui::InvisibleButton("##help-nav", ImVec2(nav_w, nav_row_h), ImGuiButtonFlags_EnableNav)) panel.help_section = i;
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = item_focus_visible();
    const bool selected = panel.help_section == i;
    // Open on the chosen section rather than on the first control ImGui finds.
    if (selected && ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
    ImGui::PopID();
    const ImVec2 a(start.x, row_y), b(start.x + nav_w, row_y + nav_row_h);
    draw->AddRectFilled(a, b, selected ? with_alpha(p.accent, 0.10f) : (hovered || focused) ? with_alpha(p.raised, 0.7f) : p.canvas);
    draw->AddRect(a, b, selected ? p.accent : p.line, 0, 0, selected ? 1.5f : 1.0f);
    draw_focus_ring(draw, a, b, focused);
    const ImVec2 tile(start.x + px(10), row_y + (nav_row_h - px(34)) * 0.5f);
    draw->AddRectFilled(tile, ImVec2(tile.x + px(34), tile.y + px(34)),
                        selected ? with_alpha(p.accent, 0.16f) : p.raised);
    draw_icon(draw, guides[i].icon, ImVec2(tile.x + px(8), tile.y + px(8)), px(18),
              selected ? p.accent : p.muted);
    put_text(draw, fonts().strong, fonts().strong->LegacySize,
                  ImVec2(tile.x + px(46), row_y + (nav_row_h - fonts().strong->LegacySize) * 0.5f),
                  selected ? p.accent : p.ink, tr(guides[i].title));
    if (selected || hovered) {
      draw_icon(draw, "chevronRight", ImVec2(start.x + nav_w - px(18), row_y + (nav_row_h - px(12)) * 0.5f), px(12),
                selected ? p.accent : p.muted, 1.4f);
    }
  }
  const float nav_bottom = top + guide_count * (nav_row_h + nav_gap) - nav_gap;

  // The foot is its own band: a rule across the sheet, then the secondary action at the left and the one primary
  // action at the right. In the column, Replay looked like an eighth section.
  const float footer_y = std::max(nav_bottom, y) + px(16);
  // A seam between the list and the guide: the two columns are a split, not one long card.
  const float seam_x = start.x + nav_w + gap * 0.5f;
  draw->AddLine(ImVec2(seam_x, top), ImVec2(seam_x, footer_y), p.line, 1.0f);
  draw->AddLine(ImVec2(start.x, footer_y), ImVec2(start.x + body_w, footer_y), p.line, 1.0f);
  // Both actions sit on one line: align_right adds its own top gap, which put Close lower than Replay.
  const float buttons_y = footer_y + px(12);
  ImGui::SetCursorScreenPos(ImVec2(start.x, buttons_y));
  // The foot has room to spare: a longer language gets a wider button before smaller letters.
  const auto fitted = [](const std::string& label, float least, float most) {
    return std::clamp(unpx(text_width(fonts().strong, label.substr(0, label.find("##")))) + 40.0f, least, most);
  };
  const float replay_w = fitted(tr("Show first-launch guide##keys"), 196, 290), binds_w = fitted(tr("View all keybinds##keys"), 168, 230);
  if (dialog_button(tr("Show first-launch guide##keys"), Variant::normal, "refresh", false, replay_w)) {
    panel.welcomed = false;
    panel.guide_step = 0;
    panel.guide_replay = true;
    panel.deck_pad = 0;
    panel.deck_pad_seen = -1;
    panel.deck_fill_ready = false;
    panel.keys_open = false;
    env.shell.save_layout();
    close_sheet();
  }
  ImGui::SetCursorScreenPos(ImVec2(start.x + px(replay_w + 8), buttons_y));
  if (dialog_button(tr("View all keybinds##keys"), Variant::normal, "keyboard", false, binds_w)) {
    panel.keys_open = false;
    panel.keybinds_open = true;
    close_sheet();
  }
  ImGui::SetCursorScreenPos(ImVec2(start.x + body_w - px(90), buttons_y));
  if (dialog_button(tr("Close##keys"), Variant::primary, nullptr, false, 90) || cancel_pressed()) {
    panel.keys_open = false;
    close_sheet();
  }
  // An open guide sizes itself to its content. Once a section folds, the popup would keep its old height, so measure
  // the foot and let the next frame open at that size instead.
  const bool folded = !panel.help_open[0] || !panel.help_open[1] || !panel.help_open[2];
  panel.help_height = folded ? footer_y + px(12) + px(32) + px(12) - ImGui::GetWindowPos().y : 0;
  end_dialog();
}

// Clean, scannable keybinds reference sheet: split into Keyboard and Controller tabs so controls are
// never mashed together, rendered with crisp right-aligned keycap badges inside quiet category cards.
void keybinds_sheet(ViewEnv& env) {
  struct Row {
    const char* action;
    std::vector<std::string> caps;
    const char* sep;  // "+" for combos, "/" for alternatives, " " for sequential
  };

  PanelState& panel = env.panel;
  if (!panel.keybinds_open) {
    panel.keybinds_tab = -1;
    return;
  }
  if (panel.keybinds_tab < 0) panel.keybinds_tab = panel.pad_active ? 1 : 0;
  if (!begin_dialog("##keybinds", tr("Keybinds"), panel.keybinds_open, 840)) return;

  if (panel.pad.lb || panel.pad.rb) panel.keybinds_tab = 1 - panel.keybinds_tab;

  ImDrawList* draw = ImGui::GetWindowDrawList();
  const Palette& p = pal();
  const ImVec2 start = ImGui::GetCursorScreenPos();
  const float body_w = ImGui::GetContentRegionAvail().x;

  // Header bar: clean Keyboard | Controller segmented tab on left, short subtitle on right.
  int tab = panel.keybinds_tab;
  if (segmented("##keybindstab", {tr("Keyboard"), tr("Controller")}, tab, px(110), 26.0f, fonts().small, 12.0f)) {
    panel.keybinds_tab = tab;
  }
  const char* sub = tab == 0 ? tr("Global hotkeys and keyboard navigation across BuffrX.")
                             : tr("In-game VIEW combos and native controller navigation.");
  const float sub_w = text_width(fonts().small, sub);
  put_text(draw, fonts().small, fonts().small->LegacySize,
                ImVec2(start.x + body_w - sub_w, start.y + (px(26) - fonts().small->LegacySize) * 0.5f),
                p.muted, sub);

  ImGui::Dummy(ImVec2(0, px(12)));
  const float top_y = ImGui::GetCursorScreenPos().y;
  const float col_gap = px(18);
  const float col_w = (body_w - col_gap) * 0.5f;
  const float left_x = start.x;
  const float right_x = start.x + col_w + col_gap;
  const float row_h = px(32);

  // Draws crisp right-aligned framed keycap chips inside a card row.
  auto draw_caps_right = [&](float right_edge, float mid_y, const std::vector<std::string>& caps, const char* sep,
                             bool accent_tint) {
    if (caps.empty()) {
      const char* none = tr("Not set");
      const float nw = text_width(fonts().label, none);
      put_text(draw, fonts().label, fonts().label->LegacySize,
                    ImVec2(right_edge - nw, mid_y - fonts().label->LegacySize * 0.5f), p.faint, none);
      return;
    }
    const float cap_h = px(20);
    const float sep_w = sep && sep[0] ? text_width(fonts().label, sep) + px(8) : px(5);
    float total_w = 0.0f;
    std::vector<float> widths;
    widths.reserve(caps.size());
    for (size_t i = 0; i < caps.size(); ++i) {
      const float cw = std::max(px(24), text_width(fonts().label, caps[i]) + px(12));
      widths.push_back(cw);
      total_w += cw;
      if (i > 0) total_w += sep_w;
    }
    float x = right_edge - total_w;
    for (size_t i = 0; i < caps.size(); ++i) {
      if (i > 0) {
        if (sep && sep[0]) {
          const float sw = text_width(fonts().label, sep);
          put_text(draw, fonts().label, fonts().label->LegacySize,
                        ImVec2(x + (sep_w - sw) * 0.5f, mid_y - fonts().label->LegacySize * 0.5f), p.faint, sep);
        }
        x += sep_w;
      }
      const ImVec2 cmin(x, mid_y - cap_h * 0.5f), cmax(x + widths[i], mid_y + cap_h * 0.5f);
      draw->AddRectFilled(cmin, cmax, accent_tint ? with_alpha(p.accent, 0.14f) : p.surface);
      draw->AddRect(cmin, cmax, accent_tint ? with_alpha(p.accent, 0.55f) : p.line_strong);
      const float lw = text_width(fonts().label, caps[i]);
      put_text(draw, fonts().label, fonts().label->LegacySize,
                    ImVec2(cmin.x + (widths[i] - lw) * 0.5f, mid_y - fonts().label->LegacySize * 0.5f),
                    accent_tint ? p.accent : p.ink, caps[i].c_str());
      x += widths[i];
    }
  };

  auto draw_card = [&](const char* title, const std::vector<Row>& rows, float x, float& y, bool accent_caps) {
    const float head_h = px(28);
    const float card_h = head_h + static_cast<float>(rows.size()) * row_h + px(6);
    const ImVec2 cmin(x, y), cmax(x + col_w, y + card_h);
    draw->AddRectFilled(cmin, cmax, p.canvas);
    draw->AddRect(cmin, cmax, p.line);
    // Subtle header band inside the card.
    draw->AddRectFilled(cmin, ImVec2(cmax.x, cmin.y + head_h), with_alpha(p.surface, 0.72f));
    draw->AddLine(ImVec2(cmin.x, cmin.y + head_h), ImVec2(cmax.x, cmin.y + head_h), p.line);
    put_text(draw, fonts().label, fonts().label->LegacySize,
                  ImVec2(cmin.x + px(14), cmin.y + (head_h - fonts().label->LegacySize) * 0.5f), p.muted, title);
    float ry = cmin.y + head_h + px(3);
    for (size_t i = 0; i < rows.size(); ++i) {
      if (i > 0) {
        draw->AddLine(ImVec2(cmin.x + px(12), ry), ImVec2(cmax.x - px(12), ry), with_alpha(p.line, 0.45f));
      }
      const float mid_y = ry + row_h * 0.5f;
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(cmin.x + px(14), mid_y - fonts().small->LegacySize * 0.5f), p.ink, rows[i].action);
      draw_caps_right(cmax.x - px(14), mid_y, rows[i].caps, rows[i].sep, accent_caps);
      ry += row_h;
    }
    y += card_h + px(14);
  };

  // Build In-Game Hotkeys from live config (formatted cleanly, never raw "PAD:").
  std::vector<Row> hotkey_rows;
  std::vector<std::string> owned_labels;
  owned_labels.reserve(8);
  for (const HotkeyDefault& def : kHotkeyDefaults) {
    owned_labels.push_back(hotkey_label(def.action));
  }
  for (size_t i = 0; i < owned_labels.size(); ++i) {
    const std::string chord = env.store.chord(kHotkeyDefaults[i].action, tab == 1);
    std::vector<std::string> caps = chord.empty() ? std::vector<std::string>{}
                                                  : (tab == 1 ? split_pad_combo(chord) : keycaps(chord));
    hotkey_rows.push_back({owned_labels[i].c_str(), std::move(caps), "+"});
  }

  float ly = top_y;
  float ry = top_y;

  if (tab == 0) {
    // ---- KEYBOARD TAB ----
    draw_card(tr("In-game hotkeys"), hotkey_rows, left_x, ly, true);
    draw_card(tr("Panel & Settings"),
              {
                  {tr("Switch library tab"), {"[", "]"}, "/"},
                  {tr("Switch profile"), {"1 - 4"}, ""},
                  {tr("Move focus"), {"TAB", tr("ARROWS")}, "/"},
                  {tr("Open Settings"), {","}, ""},
                  {tr("Open Help"), {"F1"}, ""},
                  {tr("Back or close"), {"ESC"}, ""},
              },
              left_x, ly, false);

    draw_card(tr("Library"),
              {
                  {tr("Play or select clip"), {"ENTER"}, ""},
                  {tr("Select for mass delete"), {"SPACE"}, ""},
                  {tr("Select all visible"), {"CTRL", "A"}, "+"},
                  {tr("Search library"), {"/"}, ""},
                  {tr("Edit / Share / Copy"), {"E", "S", "C"}, "/"},
                  {tr("Rename / Delete"), {"F2", "DEL"}, "/"},
              },
              right_x, ry, false);
    draw_card(tr("Buffer & Audio"),
              {
                  {tr("Toggle buffer"), {"B"}, ""},
                  {tr("Mute microphone"), {"M"}, ""},
                  {per_system(tr("Expand notification"), tr("Open notification")), {"ALT", "C"}, "+"},
                  {tr("Close notification"), {"ESC"}, ""},
              },
              right_x, ry, false);
  } else {
    // ---- CONTROLLER TAB ----
    draw_card(tr("In-game hotkeys (Hold VIEW)"), hotkey_rows, left_x, ly, true);
    draw_card(tr("Panel & Settings"),
              {
                  {tr("Move focus"), {"LS", "DPAD"}, "/"},
                  {tr("Scroll lists & pages"), {"RS"}, ""},
                  {tr("Switch tab or section"), {"LB", "RB"}, "/"},
                  {tr("Switch profile (1-4)"), {"LT", "RT"}, "/"},
                  {tr("Open Settings"), {"MENU"}, ""},
                  {tr("Open Help"), {"VIEW"}, ""},
                  {tr("On PlayStation, VIEW is"), {"CREATE"}, ""},
                  {tr("and MENU is"), {"OPTIONS"}, ""},
              },
              left_x, ly, false);

    draw_card(tr("Library & Clips"),
              {
                  {tr("Play or activate"), {"A"}, ""},
                  {tr("Back or cancel"), {"B"}, ""},
                  {tr("Select for mass delete"), {"X"}, ""},
                  {tr("Clip menu / Delete selected"), {"Y"}, ""},
              },
              right_x, ry, false);
    draw_card(per_system(tr("Expanded Notifications & Preview"), tr("Preview")),
              {
                  {tr("Play or pause preview"), {"A"}, ""},
                  {tr("Seek -5s / +5s"), {"LT", "RT"}, "/"},
                  {tr("Star clip"), {"X"}, ""},
                  {tr("Share clip"), {"Y"}, ""},
                  {tr("Close card or preview"), {"B"}, ""},
              },
              right_x, ry, false);
  }

  // Footer band: clean rule, hint on left, primary Close button on right.
  const float footer_y = std::max(ly, ry);
  draw->AddLine(ImVec2(start.x, footer_y), ImVec2(start.x + body_w, footer_y), p.line);
  const float btn_y = footer_y + px(12);
  put_text(draw, fonts().small, fonts().small->LegacySize,
                ImVec2(start.x, btn_y + (px(30) - fonts().small->LegacySize) * 0.5f), p.muted,
                tr("Change any shortcut in Settings > Hotkeys."));
  ImGui::SetCursorScreenPos(ImVec2(start.x + body_w - px(92), btn_y));
  if (dialog_button(tr("Close##keybinds"), Variant::primary, nullptr, false, 92) ||
      cancel_pressed()) {
    panel.keybinds_open = false;
    close_sheet();
  }
  end_dialog();
}

void media_dialogs(ViewEnv& env) {
  env.store.import_watched = env.panel.settings == "storage";
  keys_sheet(env);
  keybinds_sheet(env);
  share_sheet(env);
  receive_sheet(env);
  link_offer_sheet(env);
  PanelState& panel = env.panel;
  if (begin_dialog("##stopbuffer", tr("Stop buffer?"), panel.buffer_stop_open, 560)) {
    text_wrapped(fonts().body, pal().muted,
                 tr("Stopping the buffer also ends this Timeline session. Footage already recorded stays in Timeline and can still be saved."),
                 ImGui::GetContentRegionAvail().x);
    // The compact panel is narrower than the two buttons together: there they take the sheet's width and stack,
    // so neither label is cut off at the border.
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float avail = std::floor(ImGui::GetContentRegionAvail().x);
    const bool stacked = avail < px(150) + gap + px(270);
    const float keep_w = stacked ? avail : px(150);
    const float stop_w = stacked ? avail : px(270);
    align_right(stacked ? keep_w : keep_w + gap + stop_w);
    if (dialog_button(tr("Keep buffer on##stopbuffer"), Variant::ghost, nullptr, false, unpx(keep_w)) ||
        cancel_pressed()) {
      panel.buffer_stop_open = false;
      close_sheet();
    } else {
      if (!stacked) ImGui::SameLine();
      if (dialog_button(tr("Stop buffer and end Timeline##stopbuffer"), Variant::danger, nullptr, false, unpx(stop_w))) {
        panel.buffer_stop_open = false;
        close_sheet();
        env.store.attempt("buffer.stop", Json::object(), tr("The buffer did not stop"),
                          [&store = env.store](const Json& status) { store.status = status; });
      }
    }
    end_dialog();
  }
  if (begin_dialog("##rename", panel.renaming.recording ? tr("Rename recording") : panel.renaming.clip ? tr("Rename clip") : tr("Rename screenshot"), panel.rename_open)) {
    const std::string name = file_name(panel.renaming.file);
    const std::string extension = name.substr(file_stem(panel.renaming.file).size());
    static bool was_away = false;  // coming back from another window goes on typing where it stopped
    const bool away = ImGui::GetIO().AppFocusLost;
    if (ImGui::IsWindowAppearing() || (was_away && !away)) ImGui::SetKeyboardFocusHere();
    was_away = away;
    const float field = ImGui::GetContentRegionAvail().x - text_width(fonts().body, extension) - px(10);
    ImGui::PushFont(fonts().body);
    ImGui::SetNextItemWidth(field);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, pal().canvas);
    const bool enter = ImGui::InputText("##name", &panel.rename_text, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (ImGui::IsItemEdited()) panel.rename_problem_text = rename_problem(panel.rename_text);
    ImGui::SameLine();
    text(fonts().body, pal().faint, extension);
    if (!panel.rename_problem_text.empty()) text(fonts().small, pal().danger, panel.rename_problem_text);
    align_right(px(180));
    if (dialog_button(tr("Cancel##rename"), Variant::ghost) || cancel_pressed()) {
      panel.rename_open = false;
      close_sheet();
    } else {
      ImGui::SameLine();
      const std::string problem = rename_problem(panel.rename_text);
      if ((dialog_button(panel.rename_busy ? tr("Saving\xE2\x80\xA6##rename") : tr("Rename##rename"), Variant::primary, nullptr,
                         panel.rename_busy || !problem.empty()) ||
           (enter && problem.empty())) && !panel.rename_busy) {
        panel.rename_busy = true;
        std::string trimmed = panel.rename_text;
        trimmed.erase(0, trimmed.find_first_not_of(" \t"));
        trimmed.erase(trimmed.find_last_not_of(" \t") + 1);
        Json args = Json::object();
        args.set("file", Json(panel.renaming.file));
        args.set("name", Json(trimmed));
        env.store.bridge_call(panel.renaming.clip ? "clips.rename" : "screenshots.rename", args,
                              [&panel = env.panel, &store = env.store, shell = &env.shell](bool ok, const Json& reply, const std::string&) {
                                panel.rename_busy = false;
                                if (!ok) {
                                  panel.rename_problem_text = tr("That name is taken, or the file is in use");
                                  return;
                                }
                                // The same file under a new name: every place holding its path follows it, so an open preview
                                // keeps its picture instead of taking the old path for a file that is gone.
                                const std::string renamed = reply["file"].as_string();
                                // The lists are replaced only when the new listing lands; until then the entry moves with the file, or
                                // the open preview looks the new path up in a list that still holds the old one and closes.
                                const auto follow = [&](std::vector<UiMedia>& list) {
                                  for (UiMedia& media : list) {
                                    if (media.file != panel.renaming.file) continue;
                                    media.file = renamed;
                                    media.name = file_stem(renamed);
                                  }
                                };
                                follow(store.clips);
                                follow(store.recordings);
                                follow(store.screenshots);
                                favorite_rename(store.favorites, panel.renaming.file, renamed);
                                shell->save_layout();
                                for (std::string& file : panel.preview_files) {
                                  if (file == panel.renaming.file) file = renamed;
                                }
                                if (store.newest == panel.renaming.file) store.newest = renamed;
                                panel.renaming.file = renamed;
                                panel.rename_text = file_stem(renamed);
                                panel.rename_open = false;
                                store.refresh_library(0);
                              });
      }
    }
    // The popup closes when the state says so. `IsPopupOpen("##rename")` answered false here: a popup
  // name resolves against the current ID stack, so the check never matched and the dialog stayed on
  // screen (and kept every panel key to itself) after the rename had already been saved.
  if (!panel.rename_open) close_sheet();
    end_dialog();
  }

  if (begin_dialog("##delete", per_system(tr("Delete"), tr("Move to Trash")), panel.remove_open)) {
    text_wrapped(fonts().body, pal().muted, trf(per_system(N_("{file} moves to the Recycle Bin."), N_("{file} moves to the Trash.")), {{"file", file_name(panel.removing.file)}}),
                 ImGui::GetContentRegionAvail().x);
    const DeleteAnswer answer = delete_answer(tr("Keep it##delete"), std::string(per_system(tr("Delete"), tr("Move to Trash"))) + "##delete");
    if (answer != DeleteAnswer::none) {
      panel.remove_open = false;
      close_sheet();
      if (answer == DeleteAnswer::remove) {
        Json args = Json::object();
        args.set("file", Json(panel.removing.file));
        const std::string file = panel.removing.file;
        env.store.attempt(panel.removing.clip ? "clips.trash" : "screenshots.trash", args, tr("Not deleted"),
                          [&store = env.store, shell = &env.shell, file](const Json&) {
                            favorite_remove(store.favorites, file);
                            shell->save_layout();
                            store.refresh_library(0);
                          });
        // A deleted screenshot leaves the preview too.
        if (panel.preview_open) {
          auto& files = panel.preview_files;
          const auto at = std::find(files.begin(), files.end(), file);
          if (at != files.end()) {
            const int removed = static_cast<int>(at - files.begin());
            files.erase(at);
            if (removed < panel.preview_index) --panel.preview_index;  // keep the picture being looked at
          }
          if (files.empty()) {
            panel.preview_open = false;
            panel.preview_fullscreen = false;
          } else panel.preview_index = std::clamp(panel.preview_index, 0, static_cast<int>(files.size()) - 1);
        }
      }
    }
    end_dialog();
  }

  if (begin_dialog("##delete_batch", per_system(tr("Delete selected"), tr("Move selected to Trash")), panel.remove_batch_open)) {
    const size_t count = panel.removing_batch.size();
    int64_t total_bytes = 0;
    for (const UiMedia& item : panel.removing_batch) total_bytes += item.size;
    text_wrapped(fonts().body, pal().muted,
                 trn(per_system(N_("{n} item ({size}) moves to the Recycle Bin."), N_("{n} item ({size}) moves to the Trash.")),
                     per_system(N_("{n} items ({size}) move to the Recycle Bin."), N_("{n} items ({size}) move to the Trash.")),
                     static_cast<int64_t>(count), {{"size", format_bytes(static_cast<double>(total_bytes))}}),
                 ImGui::GetContentRegionAvail().x);
    const DeleteAnswer answer = delete_answer(count == 1 ? tr("Keep it##delbatch") : tr("Keep them##delbatch"), trf("Delete {n}##delbatch", {{"n", std::to_string(count)}}));
    if (answer != DeleteAnswer::none) {
      panel.remove_batch_open = false;
      close_sheet();
      if (answer == DeleteAnswer::remove) {
        Json files = Json::array();
        for (const UiMedia& item : panel.removing_batch) files.push(Json(item.file));
        Json args = Json::object();
        args.set("files", std::move(files));
        env.store.attempt(
            panel.removing_batch.front().clip ? "clips.trash" : "screenshots.trash", args, tr("Nothing was deleted"),
            [&store = env.store, &panel = env.panel, shell = &env.shell](const Json& reply) {
              // What could not be moved (open in another app) stays picked, so it can be tried again.
              const size_t moved = reply["trashed"].items().size();
              for (const Json& path : reply["trashed"].items()) {
                favorite_remove(store.favorites, path.as_string());
                panel.selected_files.erase(path.as_string());
              }
              const int64_t failed = reply["failed"].as_int(0);
              if (failed == 0) panel.clear_selection();
              shell->save_layout();
              store.refresh_library(0);
              store.toast(failed > 0 ? UiToast::error : UiToast::success,
                          trn("Deleted {n} item", "Deleted {n} items", static_cast<int64_t>(moved)),
                          failed > 0 ? trn("{n} could not be moved. Close the app that uses it and try again.", "{n} could not be moved. Close the app that uses them and try again.", failed)
                                     : std::string(per_system(tr("Moved to the Recycle Bin"), tr("Moved to the Trash"))));
            });
      }
    }
    end_dialog();
  }
}

constexpr float kNotesLine = 1.6f;  // line pitch, in font sizes
constexpr float kNotesRowGap = 11.0f;
constexpr float kNotesDetailGap = 2.0f;
constexpr float kNotesTagGap = 18.0f;
constexpr float kNotesSectionGap = 24.0f;
constexpr float kNotesSectionPadding = 8.0f;
constexpr float kNotesHeadingGap = 14.0f;
constexpr float kNotesIndent = 18.0f;

bool notes_heading_has_body(const std::vector<NoteRow>& rows, size_t index) {
  return index + 1 < rows.size() && rows[index + 1].kind != NoteKind::heading;
}

// Wrapped text with air between its lines; returns its height. With `draw` off it only measures.
float notes_text(ImFont* font, ImU32 color, const std::string& words, ImVec2 at, float width, bool draw) {
  const float size = font->LegacySize;
  const bool rtl = l10n::active() && l10n::active()->language.rtl && has_rtl(words);
  float height = 0.0f;
  for (const std::string& line : text_lines(font, size, words, width)) {
    const float x = rtl ? width - text_width(font, line) : 0.0f;
    if (draw) put_text(ImGui::GetWindowDrawList(), font, size, ImVec2(at.x + x, at.y + height), ImGui::GetColorU32(color), line.c_str());
    height += size * kNotesLine;
  }
  return height;
}

// The sheet's body from `origin`: section headings, then New, Improved and Fixed said once over their items.
// Returns its height; with `draw` off it only measures, so the sheet's size and its drawing cannot drift apart.
float notes_body(const std::vector<NoteRow>& rows, ImVec2 origin, float width, bool draw) {
  ImDrawList* list = draw ? ImGui::GetWindowDrawList() : nullptr;
  ImFont* strong = fonts().strong;
  ImFont* reading = fonts().reading;
  const float indent = px(kNotesIndent);
  float y = 0.0f;
  std::string group;
  for (size_t i = 0; i < rows.size(); ++i) {
    const NoteRow& row = rows[i];
    if (row.kind == NoteKind::heading) {
      // A heading with nothing under it (a release body that opens with its own title) is left out.
      if (!notes_heading_has_body(rows, i)) continue;
      group.clear();
      if (y > 0.0f) y += px(kNotesSectionGap) - px(kNotesRowGap);
      const float height = fonts().title->LegacySize + 2 * px(kNotesSectionPadding);
      if (draw) {
        const ImVec2 at(origin.x, origin.y + y);
        list->AddRectFilled(at, ImVec2(at.x + width, at.y + height), ImGui::GetColorU32(pal().raised));
        list->AddRectFilled(at, ImVec2(at.x + px(2), at.y + height), ImGui::GetColorU32(pal().accent));
        put_text(list, fonts().title, fonts().title->LegacySize, ImVec2(at.x + px(12), at.y + px(kNotesSectionPadding)),
                      ImGui::GetColorU32(pal().ink),
                      row.text == "Highlights" ? tr_as("Highlights", N_("Main changes")) : tr(row.text.c_str()));  // alone it is the bright part of a picture
      }
      y += height + px(kNotesHeadingGap);
    } else if (row.kind == NoteKind::bullet) {
      const auto [tag, words] = note_tag(row);
      if (!tag.empty() && tag != group) {
        if (!group.empty()) y += px(kNotesTagGap) - px(kNotesRowGap);
        if (draw) {
          const ImU32 color = ImGui::GetColorU32(tag == "New" ? pal().accent : pal().muted);
          const float line = origin.y + y + strong->LegacySize / 2;
          put_text(list, strong, strong->LegacySize, ImVec2(origin.x, origin.y + y), color, tr(tag.c_str()));
          list->AddLine(ImVec2(origin.x + text_width(strong, tr(tag)) + px(10), line), ImVec2(origin.x + width, line),
                        ImGui::GetColorU32(pal().line), px(1));
        }
        y += strong->LegacySize + px(kNotesRowGap);
      }
      group = tag;
      if (draw) {
        const float middle = origin.y + y + reading->LegacySize / 2;
        const ImU32 marker = tag.empty() || tag == "New" ? pal().accent : pal().muted;
        list->AddRectFilled(ImVec2(origin.x + px(2), middle - px(2)), ImVec2(origin.x + px(6), middle + px(2)),
                            ImGui::GetColorU32(marker));
      }
      // Notes written before the tags open some items with a bold lead: it keeps its own line.
      const auto [lead, rest] = tag.empty() ? note_lead(row) : std::make_pair(std::string(), words);
      if (!lead.empty()) {
        y += notes_text(strong, pal().ink, tr(lead), ImVec2(origin.x + indent, origin.y + y), width - indent, draw) +
             px(kNotesDetailGap);
      }
      y += notes_text(reading, lead.empty() ? pal().ink : pal().muted, tr(rest), ImVec2(origin.x + indent, origin.y + y),
                      width - indent, draw);
      y += px(kNotesRowGap);
    } else {
      y += notes_text(reading, pal().muted, tr(row.text), ImVec2(origin.x, origin.y + y), width, draw) + px(kNotesRowGap);
    }
  }
  return y;
}

void update_restart_dialog(ViewEnv& env) {
  if (!kAutoUpdate) return;
  PanelState& panel = env.panel;
  const Json& update = env.store.status["update"];
  if (update["state"].as_string() != "ready") {
    panel.update_restart_open = false;
    return;
  }
  const std::string version = update["version"].as_string();
  if (version.empty()) return;
  if (!panel.update_restart_open) {
    const std::string running = env.store.hello["engine"].as_string();
    if (!update_should_prompt(version, panel.update_prompted, running)) return;
    panel.update_prompted = version;
    panel.update_restart_open = true;
  }
  if (!begin_dialog("##update_restart", tr("BuffrX update"), panel.update_restart_open, 420)) return;
  const float width = ImGui::GetContentRegionAvail().x;
  const std::string to = update_version_text(version);
  const auto [cost, serious] = restart_cost(env.store);
  update_summary(tr("Ready to install"), env.store.hello["engine"].as_string(), to,
                 cost.empty() ? tr("BuffrX restarts and installs it.") : cost, serious, width);
  ImGui::Dummy(ImVec2(0, px(8)));
  align_right(width);
  if (has_release_notes(panel, to)) {
    if (dialog_button(tr("What's new##update_notes"), Variant::ghost, nullptr, false, 116)) {
      panel.update_restart_open = false;
      preview_release_notes(panel, to);
    }
    ImGui::SameLine(0, 0);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(px(8), ImGui::GetContentRegionAvail().x - px(140 + 8 + 80)));
  } else {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, width - px(140 + 8 + 80)));
  }
  if (dialog_button(tr("Restart now##update_restart"), Variant::primary, "refresh", recording_now(env.store), 140)) {
    panel.update_restart_open = false;
    env.shell.install_update();
  }
  ImGui::SameLine(0, px(8));
  if (dialog_button(tr("Later##update_later"), Variant::normal, nullptr, false, 80) ||
      cancel_pressed()) {
    panel.update_restart_open = false;
    panel.update_offered = version;
    env.shell.save_layout();
  }
  ImGui::SetItemDefaultFocus();
  end_dialog();
}

void whats_new(ViewEnv& env) {
  PanelState& panel = env.panel;
  const std::string running = env.store.hello.is_null() ? std::string() : env.store.hello["engine"].as_string();
  if (running.empty()) return;  // no hello yet: the next frame that has one decides
  if (!panel.notes_checked) {
    panel.notes_checked = true;
    if (update_notes_stale(panel.pending_version, running)) {
      panel.pending_version.clear();
      panel.pending_notes.clear();
      env.shell.save_layout();
    }
    if (panel.version_seen.empty() && panel.pending_version.empty()) {
      // A fresh install has no earlier version to compare with, so there is nothing to announce.
      panel.version_seen = running;
      env.shell.save_layout();
    } else if (panel.pending_version.empty() && panel.version_seen != running) {
      // A silent install leaves the new version running before the app ever saw it.
      panel.pending_version = running;
      const Version latest = parse_version(panel.update_latest), current = parse_version(running);
      const bool have_notes = latest.valid && current.valid && compare_versions(latest, current) == 0;
      panel.pending_notes = have_notes ? panel.update_notes : std::string();
      env.shell.save_layout();
    }
    panel.notes_open = update_should_open_notes(running, panel.version_seen, panel.pending_version);
  }
  if (!panel.notes_open) return;

  const bool preview = !panel.notes_preview_version.empty();
  const std::string& version = preview ? panel.notes_preview_version : running;
  // GitHub's notes when an update brought them; otherwise the ones built in, so About can replay them offline.
  std::vector<NoteRow> rows = note_rows(preview ? panel.notes_preview_body : panel.pending_notes);
  if (rows.empty()) rows = note_rows(kWhatsNew);
  // Notes read before the install, with the installer already here: the sheet can restart into it.
  const Json& update = env.store.status["update"];
  const bool upcoming = kAutoUpdate && version != running && update["state"].as_string() == "ready" &&
                        update_version_text(update["version"].as_string()) == version;
  const float dialog_width = std::min(px(640), ImGui::GetIO().DisplaySize.x - px(24));
  const float body_width = std::max(1.0f, dialog_width - 2 * px(20) - ImGui::GetStyle().ScrollbarSize);
  const float notes = fonts().display->LegacySize + px(12) + 2 * ImGui::GetStyle().ItemSpacing.y + notes_body(rows, ImVec2(), body_width, false);
  const float height = std::clamp(unpx(notes + ImGui::GetStyle().ItemSpacing.y) + 96.0f, 220.0f, 680.0f);
  if (!begin_dialog("##whats_new", tr("What's new"), panel.notes_open, 640, height, 54)) return;
  if (!panel.notes_open) {  // the sheet is on its exit fade; its owner has stopped drawing it
    close_sheet();
    end_dialog();
    return;
  }

  const float width = ImGui::GetContentRegionAvail().x;
  if (ImGui::IsWindowAppearing()) ImGui::SetScrollY(0);  // a replay starts at the top, not where it was left

  text(fonts().display, pal().ink, "BuffrX " + version);
  ImGui::Dummy(ImVec2(0, px(12)));
  ImGui::Dummy(ImVec2(width, notes_body(rows, ImGui::GetCursorScreenPos(), width, true)));

  align_right(px(10000));  // ends the scrolling body and leaves the cursor at the left of the foot
  const float foot = ImGui::GetContentRegionAvail().x;
  const ImVec2 rule = ImGui::GetCursorScreenPos();
  ImGui::GetWindowDrawList()->AddLine(ImVec2(rule.x, rule.y - px(5)), ImVec2(rule.x + foot, rule.y - px(5)), pal().line,
                                      px(1));
  const float right = upcoming ? px(140 + 8 + 80) : px(96);
  if (foot >= px(140 + 8) + right) {  // the quick panel is too narrow for all three
    if (dialog_button(tr("Release page##notes"), Variant::ghost, "external", false, 140)) {
      Json args = Json::object();
      args.set("url", Json(kReleasesUrl));
      env.store.attempt("app.open_url", args, tr("The page did not open"));
    }
    ImGui::SameLine(0, 0);
  }
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - right));
  if (upcoming) {
    if (dialog_button(tr("Restart now##notes_restart"), Variant::primary, "refresh", recording_now(env.store), 140)) {
      env.shell.install_update();
    }
    ImGui::SameLine(0, px(8));
  }
  const bool close = dialog_button(tr("Close##notes"), upcoming ? Variant::normal : Variant::primary,
                                   upcoming ? nullptr : "check", false, upcoming ? 80 : 96);
  ImGui::SetItemDefaultFocus();
  if (close || cancel_pressed()) {
    if (!preview) panel.version_seen = running;
    panel.notes_preview_version.clear();
    panel.notes_preview_body.clear();
    panel.notes_open = false;      // begin_dialog keeps the sheet up for its exit fade
    env.shell.save_layout();
    close_sheet();
    end_dialog();
    return;
  }
  end_dialog();
}

}  // namespace bx::ui::parts

