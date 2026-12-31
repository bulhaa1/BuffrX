// The deck's lower half: a compact live timeline of the Timeline session being written - its filmstrip to scrub, a range to
// choose and save as a clip - and the recent actions under it. Every action is the protocol's own command (timeline.get,
// timeline.thumbs, timeline.save, timeline.preview, timeline.open). Nothing is read while the panel is hidden, the session is
// read every 2 s while it shows, and only a slot that came into view asks for a picture (ui_live_math.h).

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <functional>
#include <iterator>
#include <set>

#include "../audio_routing.h"
#include "ui_audio_math.h"
#include "ui_parts.h"
#include "ui_window_math.h"
#include "../../shared/fs.h"

namespace bx::ui {

namespace {

using namespace parts;

constexpr int64_t kShortest = 1000;  // the shortest range Save keeps
constexpr int64_t kJoin = 1000;      // chunks this close are one stretch of footage; a wider hole shows as a gap
// How many times a moment is asked for before its cell is left empty. A reply that made no picture may
// give an attempt back, but a moment no reply ever makes (a damaged chunk) must not be asked for for ever.
constexpr int kThumbTries = 3;

// All audio modes share the same channel geometry and popup spacing.
constexpr float kMixerStripWidth = 76.0f;
constexpr float kMixerStripHeight = 198.0f;
constexpr float kMixerGap = 8.0f;
constexpr float kMixerChannelGap = 16.0f;
constexpr float kMixerPaddingX = 12.0f;
constexpr float kMixerPaddingY = 10.0f;
constexpr float kMixerBodyTop = 42.0f;

// How often a moment was asked for, without adding it to the map: reading a slot that has no picture must not grow the
// strip's state for the whole session (B19).
int asked_count(const LiveStrip& strip, int64_t moment) {
  const auto found = strip.asked.find(moment);
  return found == strip.asked.end() ? 0 : found->second;
}

// Forgets the pictures far from what is on screen: the view, the range being saved and one screen either side stay. A
// session an hour long would otherwise keep every slot it ever showed, and an asked count for every one of them (B19).
void prune_thumbs(LiveStrip& strip, const LiveRange& view) {
  const int64_t margin = view.end_ms - view.start_ms;
  const int64_t lo = std::min(view.start_ms, strip.range.start_ms) - margin;
  const int64_t hi = std::max(view.end_ms, strip.range.end_ms) + margin;
  for (auto it = strip.thumbs.begin(); it != strip.thumbs.end();)
    it = it->first < lo || it->first > hi ? strip.thumbs.erase(it) : std::next(it);
  for (auto it = strip.asked.begin(); it != strip.asked.end();)
    it = it->first < lo || it->first > hi ? strip.asked.erase(it) : std::next(it);
  for (auto it = strip.missed.begin(); it != strip.missed.end();)
    it = it->first < lo || it->first > hi ? strip.missed.erase(it) : std::next(it);
}

int64_t unix_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// "4:17": the session's own clock, as the Timeline page and the editor say it.
std::string at_label(int64_t ms) { return format_duration(static_cast<double>(std::max<int64_t>(0, ms) / 1000)); }

void session_command(ViewEnv& env, const char* command, const char* failure) {
  Json args = Json::object();
  args.set("session", Json(env.panel.live.session));
  env.store.attempt(command, args, failure);
}

// One timeline.get. The list (every session's index) is read for the first read, after the writer's state changed and every
// eighth time; otherwise only the session shown is read.
void read_strip(ViewEnv& env) {
  LiveStrip& strip = env.panel.live;
  const bool listed = strip.list_next || strip.session.empty() || strip.reads % 8 == 0;
  Json args = Json::object();
  if (!listed) {
    args.set("session", Json(strip.session));
    args.set("list", Json(false));
  }
  ++strip.reads;
  strip.list_next = false;
  strip.reading = true;
  // The panel's state, never `env`: the reply runs frames later.
  env.store.bridge_call("timeline.get", args, [&strip, listed](bool ok, const Json& data, const std::string&) {
    strip.reading = false;
    strip.read_due = tick_ms() + (ok ? 2000 : 4000);
    if (!ok) {
      strip.list_next = true;  // the session was erased, most likely: find the next one
      return;
    }
    const std::string id = data["session"].as_string();
    if (id != strip.session) {
      // Another session: its pictures, range and view are its own.
      strip.session = id;
      strip.started_at = 0;
      strip.thumbs.clear();
      strip.asked.clear();
      strip.missed.clear();
      strip.thumbs_retry = 0;
      strip.range_set = false;
      strip.follow = true;
      strip.view_follow = true;
      strip.drag = 0;
    }
    if (listed) {
      for (const Json& session : data["sessions"].items()) {
        if (session["id"].as_string() == id) strip.started_at = session["started_at"].as_int();
      }
    }
    const std::string current = data["current_session"].as_string();
    strip.state = data["state"].as_string();
    strip.live = !id.empty() && current == id;
    if (!current.empty() && current != id) {
      // A new session began: show it now, not at the next read, so the one that stopped is not on screen inside it.
      strip.list_next = true;
      strip.read_due = tick_ms();
    }
    strip.lo = data["available_start_ms"].as_int();
    strip.hi = data["available_end_ms"].as_int();
    strip.spans.clear();
    for (const Json& chunk : data["chunks"].items()) {
      const int64_t start = chunk["start_ms"].as_int(), end = chunk["end_ms"].as_int();
      if (end <= start) continue;
      if (!strip.spans.empty() && start - strip.spans.back().end_ms <= kJoin) strip.spans.back().end_ms = std::max(strip.spans.back().end_ms, end);
      else strip.spans.push_back({start, end});
    }
  });
}

// The pictures the strip is missing, at most 24 a call and one call at a time (the engine draws six new ones a call).
void ask_thumbs(ViewEnv& env, const std::vector<int64_t>& want) {
  LiveStrip& strip = env.panel.live;
  if (strip.thumbs_reading || strip.saving || want.empty()) return;
  // 0 is "nothing pending": the signed compare alone would read a machine whose uptime is over 24.8 days
  // (GetTickCount past 2^31) as always waiting, and the strip would never ask for a picture at all.
  if (strip.thumbs_retry != 0 && static_cast<int32_t>(tick_ms() - strip.thumbs_retry) < 0) return;
  Json times = Json::array();
  std::vector<int64_t> requested;
  int count = 0;
  for (const int64_t t : want) {
    if (count == 24) break;
    times.push(Json(t));
    requested.push_back(t);
    ++strip.asked[t];
    ++count;
  }
  Json args = Json::object();
  args.set("session", Json(strip.session));
  args.set("times_ms", times);
  strip.thumbs_reading = true;
  const std::string session = strip.session;
  env.store.bridge_call("timeline.thumbs", args, [&strip, session, requested](bool ok, const Json& data, const std::string&) {
    strip.thumbs_reading = false;
    if (!ok || session != strip.session) return;
    std::set<int64_t> made;
    for (const Json& thumb : data["thumbs"].items()) {
      const int64_t at = thumb["at_ms"].as_int();
      strip.thumbs[at] = thumb["file"].as_string();
      made.insert(at);
    }
    // An empty reply is the media lock busy (or the one moment a damaged chunk cannot make): the
    // two-second backoff below bounds that, and its attempts are never spent, so the strip recovers
    // after a save. A partial reply is the engine's six-a-call fill: its leftovers are refunded three
    // times, so a slot no reply ever makes stops being asked for.
    const bool whole_reply_empty = made.empty();
    for (const int64_t at : requested) {
      if (made.count(at)) {
        strip.missed.erase(at);
        continue;
      }
      auto asked = strip.asked.find(at);
      if (asked == strip.asked.end() || asked->second <= 0) continue;
      if (whole_reply_empty || ++strip.missed[at] <= kThumbTries) --asked->second;
    }
    strip.thumbs_retry = made.empty() ? tick_ms() + 2000 : 0;
  });
}

void save_range(ViewEnv& env) {
  LiveStrip& strip = env.panel.live;
  if (strip.saving || strip.session.empty()) return;
  strip.saving = true;
  Json args = Json::object();
  args.set("session", Json(strip.session));
  args.set("start_ms", Json(strip.range.start_ms));
  args.set("end_ms", Json(strip.range.end_ms));
  args.set("notify", Json(true));
  UiStore& store = env.store;
  // A range that reaches the live edge waits for the open chunk to close (up to 10 s): the spinner says so.
  store.bridge_call("timeline.save", args, [&strip, &store](bool ok, const Json&, const std::string&) {
    strip.saving = false;
    if (ok) store.refresh_library(0);  // The engine card reports success or failure.
  });
}

// A framed square for the strip's tools: an icon, or a glyph ("[", "]") when there is no icon for it.
bool tool(const char* id, const char* icon, const char* glyph, const std::string& tip, bool disabled = false) {
  const float side = px(24);
  const ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + side, a.y + side);
  ImGui::BeginDisabled(disabled);
  const bool pressed = ImGui::InvisibleButton(id, ImVec2(side, side), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered() && !disabled;
  const bool focused = item_focus_visible() && !disabled;
  ImGui::EndDisabled();
  const float hover = anim_item(hovered || focused ? 1.0f : 0.0f, kRateHover);
  tooltip(tip);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  if (hover > 0.0f) draw->AddRectFilled(a, b, with_alpha(pal().raised, hover));
  draw->AddRect(a, b, mix(pal().line, pal().accent, hover), 0.0f, 0, 1.0f);
  draw_focus_ring(draw, a, b, focused);
  const ImU32 fg = disabled ? pal().faint : mix(pal().muted, pal().ink, hover);
  if (icon) {
    const bool solid = std::string(icon) == "play" || std::string(icon) == "pause";  // drawn filled, like the transport's
    draw_icon(draw, icon, ImVec2(a.x + (side - px(13)) / 2, a.y + (side - px(13)) / 2), px(13), fg, 1.7f, solid);
  } else {
    ImFont* font = fonts().strong;
    put_text(draw, font, font->LegacySize, ImVec2(a.x + (side - text_width(font, glyph)) / 2, a.y + (side - font->LegacySize) / 2), fg, glyph);
  }
  return pressed && !disabled;
}

// The filled Save chip: the strip's one primary action. A spinner while the save runs.
bool save_chip(float width, bool busy) {
  const float h = px(24);
  const ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + width, a.y + h);
  ImGui::BeginDisabled(busy);
  const bool pressed = ImGui::InvisibleButton("##livesave", ImVec2(width, h), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered() && !busy;
  const bool focused = item_focus_visible() && !busy;
  ImGui::EndDisabled();
  const float hover = anim_item(hovered || focused ? 1.0f : 0.0f, kRateHover);
  tooltip(tr("Save the chosen range as a clip"));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(a, b, mix(pal().accent, mix(pal().accent, pal().ink, 0.22f), hover));
  draw_focus_ring(draw, a, b, focused);
  const float icon = px(13);
  // B9: while it works a light sweeps the chip's foot; when it is done the icon pops as a check for a moment.
  static bool was_busy = false;
  static double saved_at = -10.0;
  const double now_s = anim_detail::wall_seconds();
  if (was_busy && !busy) saved_at = now_s;
  was_busy = busy;
  const bool just_saved = !busy && now_s - saved_at < 0.9;
  if (busy) {
    const float t = static_cast<float>(std::fmod(now_s * 1.4, 1.0));
    const float bar = width * 0.35f;
    draw->PushClipRect(a, b, true);
    draw->AddRectFilled(ImVec2(a.x - bar + (width + bar) * t, b.y - px(2)), ImVec2(a.x + (width + bar) * t, b.y), with_alpha(pal().on_accent, 0.8f));
    draw->PopClipRect();
    anim_touch_slow();
  }
  if (busy) {
    spinner(draw, ImVec2(a.x + px(8) + icon / 2, a.y + h / 2), px(5), pal().on_accent);
  } else if (just_saved) {
    const float pop = ease_out(progress(now_s - saved_at, kDurBase));
    const int v0 = draw->VtxBuffer.Size;
    draw_icon(draw, "check", ImVec2(a.x + px(8), a.y + (h - icon) / 2), icon, pal().on_accent, 1.7f);
    scale_since(draw, v0, ImVec2(a.x + px(8) + icon / 2, a.y + h / 2), 0.6f + 0.4f * pop);
    anim_touch_slow();
  } else {
    draw_icon(draw, "save", ImVec2(a.x + px(8), a.y + (h - icon) / 2), icon, pal().on_accent, 1.7f);
  }
  put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(a.x + px(8) + icon + px(6), a.y + (h - fonts().strong->LegacySize) / 2),
                pal().on_accent, just_saved ? tr("saved") : tr("save"));
  return pressed && !busy;
}

// The moment a time on the strip shows a picture of: inside the published stretch that holds it, or -1 in a gap.
int64_t picture_moment(const LiveStrip& strip, int64_t t) {
  for (const LiveRange& span : strip.spans) {
    if (t >= span.start_ms && t < span.end_ms) return t;
  }
  return -1;
}

}  // namespace

void draw_live_timeline(ViewEnv& env) {
  UiStore& store = env.store;
  LiveStrip& strip = env.panel.live;
  strip.tick_ms = 0;
  strip.drawn_at = env.now_ms;
  const bool enabled = store.config["timeline_minutes"].as_int(0) > 0;
  const std::string state = store.status["timeline"]["state"].as_string("off");
  if (enabled && store.connected) {
    if (state != strip.seen) {
      strip.seen = state;
      strip.list_next = true;
      strip.read_due = env.now_ms;
    }
    if (!strip.reading && static_cast<int32_t>(env.now_ms - strip.read_due) >= 0) read_strip(env);
  }
  const bool writing = strip.live && state == "writing";
  const int64_t edge = writing && strip.started_at > 0 ? live_edge_ms(unix_ms(), strip.started_at, strip.hi) : strip.hi;
  const bool footage = enabled && !strip.session.empty() && edge - strip.lo >= kShortest;
  // The range: the last quick clip's length at first, its end riding the live edge until it is moved. Kept before the pane
  // opens, so the pane's title can say it.
  if (footage) {
    if (!strip.range_set) {
      // The last quick clip's length. A buffer too short for any of them starts the range at the whole buffer instead
      // of a one-second sliver, since 0 is not a length.
      const QuickClipRow quick = quick_clip_row(static_cast<int>(store.config["quick_clip_seconds"].as_int(20)),
                                                static_cast<int>(store.config["buffer_seconds"].as_int(60)));
      strip.want = (quick.selected >= 0 ? quick.values[static_cast<size_t>(quick.selected)]
                                        : static_cast<int>(store.config["buffer_seconds"].as_int(60))) * 1000;
      strip.range_set = true;
      strip.follow = true;
    }
    // Riding the live edge, the range keeps the chosen length, or all the footage while there is less of it.
    if (strip.follow && strip.drag == 0) strip.range = {edge - strip.want, edge};
    strip.range = clamp_range(strip.range.start_ms, strip.range.end_ms, strip.lo, edge, kShortest);
  }
  std::string aside;
  if (footage) {
    aside = at_label(strip.range.start_ms) + " - " + at_label(strip.range.end_ms) + " (" +
            format_span(static_cast<double>(strip.range.end_ms - strip.range.start_ms) / 1000.0) + ")";
    if (!writing) aside += std::string(" ") + (strip.live ? tr("paused") : tr("ended"));
  }
  if (state == "paused_no_game") aside = tr("waiting for a game");
  if (state == "paused_idle") aside = tr("idle");
  const float row_h = px(24), strip_h = px(46), ruler_h = px(18), gap = px(8);
  // One row holds the length chips and, while there is footage, the strip's tools; the strip opens under it when the
  // Timeline is on and folds away when it is off, the pane's height following and what it reveals fading in with it.
  const float open = anim_to(ImGui::GetID("##livestrip_open"), enabled ? 1.0f : 0.0f, kRateLayout);
  const float body_h = gap + strip_h + ruler_h;
  begin_pane("livestrip", tr("timeline"), ImVec2(-1, std::round(row_h + body_h * open) + px(26)), false, aside);
  const float w = ImGui::GetContentRegionAvail().x;
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  // How long the Timeline keeps footage on the disk, in the buffer limit's own words (OFF, 30M, 1H, 2H).
  const std::vector<std::string> lengths = {tr("off"), tr("30m"), tr("1h"), tr("2h")};
  int chosen = timeline_length_index(static_cast<int>(store.config["timeline_minutes"].as_int(0)));
  if (segmented("##timelinelength", lengths, chosen, 38.0f, 24, fonts().small)) {
    Json patch = Json::object();
    patch.set("timeline_minutes", Json(timeline_length_minutes(chosen)));
    store.set_config(patch);
  }
  tooltip(timeline_hover(), 220);
  const float chips_end = ImGui::GetItemRectMax().x;
  if (!footage) {
    // What the strip would show, at the row's right.
    const std::string note = !enabled ? tr("nothing kept") : state == "paused_no_game" ? tr("waiting for a game") : state == "paused_idle" ? tr("idle") : !store.buffer_on() && strip.session.empty() ? tr("start the buffer") : tr("waiting for footage");
    const float note_w = text_width(fonts().small, note);
    if (note != aside && origin.x + w - note_w > chips_end + px(12)) {
      put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(origin.x + w - note_w, origin.y + (row_h - fonts().small->LegacySize) / 2),
                    pal().muted, note.c_str());
    }
  }
  if (open < 0.01f) {
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + row_h));
    end_pane();
    return;
  }
  const int body_v = draw->VtxBuffer.Size;
  const ImVec2 s0(origin.x, origin.y + row_h + gap), s1(origin.x + w, s0.y + strip_h);

  if (!footage) {
    // An empty filmstrip in the strip's place while the first seconds arrive.
    draw->AddRectFilled(s0, s1, pal().canvas);
    const float tile = strip_h * 16.0f / 9.0f;
    for (float x = s0.x + tile; x < s1.x; x += tile) draw->AddLine(ImVec2(x, s0.y), ImVec2(x, s1.y), pal().line, 1.0f);
    draw->AddRect(s0, s1, pal().line, 0.0f, 0, 1.0f);
    ImGui::SetCursorScreenPos(ImVec2(origin.x, s1.y + ruler_h));
    fade_since(draw, body_v, open);
    end_pane();
    return;
  }

  if (strip.view_follow) strip.view_end = edge;
  // B8: the span on screen eases to its goal (fast token); a wheel zoom keeps the moment under the pointer where it is while it does.
  if (strip.shown_span <= 0.0) strip.shown_span = static_cast<double>(strip.span);
  {
    const double goal = static_cast<double>(strip.span);
    if (strip.shown_span != goal) {
      if (!anim_enabled()) {
        strip.shown_span = goal;
      } else {
        const double k = 1.0 - std::exp(-static_cast<double>(kRateHover) * std::min<double>(ImGui::GetIO().DeltaTime, 0.05));
        strip.shown_span += (goal - strip.shown_span) * k;
        if (std::fabs(goal - strip.shown_span) < std::max(2.0, goal * 0.002)) strip.shown_span = goal;
        anim_touch();
      }
    }
  }
  const int64_t shown = static_cast<int64_t>(std::llround(strip.shown_span));
  if (strip.zoom_frac >= 0.0) {
    if (strip.shown_span == static_cast<double>(strip.span)) {
      strip.view_end = strip.zoom_t + static_cast<int64_t>(strip.zoom_frac * static_cast<double>(strip.span));
      strip.view_follow = strip.view_end >= edge;
      strip.zoom_frac = -1.0;
      if (strip.view_follow) strip.view_end = edge;
    } else {
      strip.view_end = strip.zoom_t + static_cast<int64_t>(strip.zoom_frac * static_cast<double>(shown));
    }
  }
  LiveRange view = view_window(strip.view_end, shown, strip.lo, edge);
  // The pictures far from the view go, once each time the view moves (B19).
  if (view.start_ms != strip.pruned_start || view.end_ms != strip.pruned_end) {
    strip.pruned_start = view.start_ms;
    strip.pruned_end = view.end_ms;
    prune_thumbs(strip, view);
  }
  double per_px = static_cast<double>(view.end_ms - view.start_ms) / std::max(1.0f, w);
  const auto x_of = [&](int64_t t) { return origin.x + static_cast<float>(static_cast<double>(t - view.start_ms) / per_px); };
  const auto t_of = [&](float x) { return view.start_ms + static_cast<int64_t>(std::llround((x - origin.x) * per_px)); };
  const auto pin = [&](int64_t end) { return end >= edge - 250; };  // a range ending at the live edge keeps riding it

  // ---- the tools, right-aligned on the chips' row: pause / live, zoom out and in, the full Timeline, Save
  const float save_w = px(8) + px(13) + px(6) + text_width(fonts().strong, tr("save")) + px(10);
  const float tool_step = px(24) + px(4);
  // A narrow deck gives up the zoom buttons first (the wheel still zooms).
  const bool zoom_tools = origin.x + w - save_w - px(6) - tool_step * 4 >= chips_end + px(8);
  float x = origin.x + w - save_w - px(6) - tool_step * (zoom_tools ? 4 : 2);
  const auto place = [&] {
    ImGui::SetCursorScreenPos(ImVec2(x, origin.y));
    x += tool_step;
  };
  // Live: the view and the range ride the live edge. Pause holds both still to pick from; play goes back to live.
  const bool riding = strip.view_follow && strip.follow;
  place();
  if (tool("##livepause", riding ? "pause" : "play", nullptr, riding ? tr("Pause: hold the strip still") : tr("Back to live"))) {
    strip.view_follow = strip.follow = !riding;
    strip.view_end = edge;
  }
  const auto zoom = [&](int direction) {
    const int64_t before = strip.span;
    strip.span = zoom_span(strip.span, direction, edge - strip.lo);
    if (strip.span == before) return;
    // In on the range, out from where the view ends.
    strip.view_end = direction < 0 ? (strip.range.start_ms + strip.range.end_ms) / 2 + strip.span / 2 : view.end_ms;
    strip.view_follow = strip.view_end >= edge;
  };
  if (zoom_tools) {
    place();
    if (tool("##livezoomout", "minus", nullptr, tr("Show more footage (the wheel zooms too)"))) zoom(1);
    place();
    if (tool("##livezoomin", "plus", nullptr, tr("Zoom in on the range"))) zoom(-1);
  }
  place();
  if (tool("##liveopen", "expand", nullptr, tr("Open the full Timeline on this footage"))) session_command(env, "timeline.open", tr("The Timeline did not open"));
  ImGui::SetCursorScreenPos(ImVec2(origin.x + w - save_w, origin.y));
  if (save_chip(save_w, strip.saving)) save_range(env);

  // ---- the strip: input first, so this frame draws the range where the pointer put it
  ImGui::SetCursorScreenPos(s0);
  ImGui::InvisibleButton("##livestrip", ImVec2(w, strip_h + ruler_h), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
  const bool strip_focused = ImGui::IsItemFocused();
  if (strip_focused) {
    // Allow keyboard/controller users focused on the live strip to nudge the selection or save it directly.
    int nudge = 0;
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft)) nudge = -5000;
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight)) nudge = 5000;
    if (nudge != 0) {
      strip.range = shift_range(strip.range, nudge, strip.lo, edge);
      strip.follow = strip.range.end_ms >= edge - 1500;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
      if (!strip.saving) save_range(env);
    }
    draw_focus_ring(ImGui::GetWindowDrawList(), s0, ImVec2(s0.x + w, s0.y + strip_h + ruler_h), true);
  }
  if (hovered && !wheel_scrolling()) strip.wheel = true;
  const ImGuiIO& io = ImGui::GetIO();
  const float mx = std::clamp(io.MousePos.x, s0.x, s1.x);
  const int64_t mt = std::clamp(t_of(mx), strip.lo, edge);
  const float grab = px(7);
  float xs = x_of(strip.range.start_ms), xe = x_of(strip.range.end_ms);
  if (ImGui::IsItemActivated()) {
    strip.dragged = false;
    strip.drag_at = mt;
    strip.drag_from = strip.range;
    strip.drag = std::fabs(mx - xs) <= grab ? 1 : std::fabs(mx - xe) <= grab ? 2 : mx > xs && mx < xe ? 3 : 4;
  }
  if (active && strip.drag != 0) {
    if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, px(3))) strip.dragged = true;
    if (strip.dragged) {
      if (strip.drag == 1) {
        strip.range = move_edge(strip.range, true, mt, strip.lo, edge, kShortest);
      } else {
        strip.range = strip.drag == 2 ? move_edge(strip.drag_from, false, mt, strip.lo, edge, kShortest)
                      : strip.drag == 3 ? shift_range(strip.drag_from, mt - strip.drag_at, strip.lo, edge)
                                        : clamp_range(strip.drag_at, mt, strip.lo, edge, kShortest);
        strip.follow = pin(strip.range.end_ms);
      }
      strip.want = strip.range.end_ms - strip.range.start_ms;
    }
  }
  if (ImGui::IsItemDeactivated()) {
    strip.drag = 0;
  } else if (!active) {
    strip.drag = 0;  // a press the strip never saw end (the window hid under it) does not hold the range still
  }
  // The wheel zooms around the pointer; Shift+wheel, or a sideways wheel, moves along the footage.
  if (hovered && !active && !wheel_scrolling()) {
    const float pan = io.KeyShift ? io.MouseWheel : -io.MouseWheelH;
    if (pan != 0.0f) {
      strip.view_end = view.end_ms - static_cast<int64_t>(pan * static_cast<float>(strip.span) / 5.0f);
      strip.view_follow = strip.view_end >= edge;
    } else if (io.MouseWheel != 0.0f) {
      const int64_t before = strip.span;
      strip.span = zoom_span(strip.span, io.MouseWheel < 0 ? 1 : -1, edge - strip.lo);
      if (strip.span != before) {
        const double right = static_cast<double>(s1.x - mx) / std::max(1.0f, w);
        strip.view_end = mt + static_cast<int64_t>(right * static_cast<double>(strip.span));
        strip.view_follow = strip.view_end >= edge;
        strip.zoom_t = mt;
        strip.zoom_frac = right;
      }
    }
    if (strip.view_follow) strip.view_end = edge;
    view = view_window(strip.view_end, shown, strip.lo, edge);
    per_px = static_cast<double>(view.end_ms - view.start_ms) / std::max(1.0f, w);
  }
  xs = x_of(strip.range.start_ms);
  xe = x_of(strip.range.end_ms);

  // ---- the filmstrip: one picture a slot, from the slot's middle, on the grid the session's start anchors
  std::vector<int64_t> want;
  draw->AddRectFilled(s0, s1, pal().canvas);
  draw->PushClipRect(s0, s1, true);
  const float tile_w = strip_h * 16.0f / 9.0f;
  const int64_t tile_ms = nice_step_ms(static_cast<int64_t>(std::ceil(static_cast<double>(view.end_ms - view.start_ms) / std::max(1.0f, w / tile_w))));
  for (const int64_t slot : strip_slots(view.start_ms, view.end_ms, tile_ms)) {
    const float a = x_of(slot), b = x_of(slot + tile_ms);
    for (const LiveRange& span : strip.spans) {
      const int64_t from = std::max(slot, span.start_ms), to = std::min(slot + tile_ms, span.end_ms);
      if (to <= from) continue;
      const int64_t moment = std::clamp(slot + tile_ms / 2, span.start_ms, span.end_ms - 1);
      draw->PushClipRect(ImVec2(std::max(s0.x, x_of(from)), s0.y), ImVec2(std::min(s1.x, x_of(to)), s1.y), true);
      const auto found = strip.thumbs.find(moment);
      if (found != strip.thumbs.end()) {
        picture(env, found->second, "film", ImVec2(a, s0.y), ImVec2(b - a, strip_h), 0.0f);
      } else {
        draw->AddRectFilled(ImVec2(a, s0.y), ImVec2(b, s1.y), pal().raised);
        if (asked_count(strip, moment) < kThumbTries) want.push_back(moment);
      }
      draw->PopClipRect();
    }
    draw->AddLine(ImVec2(a, s0.y), ImVec2(a, s1.y), pal().canvas, std::max(1.0f, px(1)));  // the frames' seams
  }
  // What the writer still holds: footage, not yet a picture. Light stripes up to the live edge.
  if (edge > strip.hi) {
    const float a = std::max(s0.x, x_of(strip.hi)), b = std::min(s1.x, x_of(edge));
    draw->AddRectFilled(ImVec2(a, s0.y), ImVec2(b, s1.y), pal().raised);
    draw->PushClipRect(ImVec2(a, s0.y), ImVec2(b, s1.y), true);
    for (float sx = a - strip_h; sx < b; sx += px(8)) {
      draw->AddLine(ImVec2(sx, s1.y), ImVec2(sx + strip_h, s0.y), with_alpha(pal().accent, 0.18f), px(2));
    }
    draw->PopClipRect();
  }
  // Outside the range is dimmed; the range wears the accent frame with a handle at each end.
  const ImU32 dim = with_alpha(pal().canvas, 0.62f);
  if (xs > s0.x) draw->AddRectFilled(s0, ImVec2(xs, s1.y), dim);
  if (xe < s1.x) draw->AddRectFilled(ImVec2(xe, s0.y), s1, dim);
  const float frame = px(2);
  draw->AddRect(ImVec2(xs, s0.y + frame / 2), ImVec2(xe, s1.y - frame / 2), pal().accent, 0.0f, 0, frame);
  for (int side = 0; side < 2; ++side) {
    const bool lit = (strip.drag == side + 1) || (hovered && !active && std::fabs(mx - (side == 0 ? xs : xe)) <= grab);
    // B7: a handle thickens and its fill brightens while it is grabbed or under the pointer (the fast token).
    const float lit_t = anim_to(ImGui::GetID(side == 0 ? "##handle_start" : "##handle_end"), lit ? 1.0f : 0.0f, kRateHover);
    const float handle = px(7) + px(2) * lit_t;
    const float hx = side == 0 ? xs : xe - handle;
    draw->AddRectFilled(ImVec2(hx, s0.y), ImVec2(hx + handle, s1.y), mix(pal().accent, pal().ink, 0.25f * lit_t));
    const float cx = hx + handle / 2, cy = (s0.y + s1.y) / 2;
    draw->AddLine(ImVec2(cx, cy - px(7)), ImVec2(cx, cy + px(7)), pal().on_accent, std::max(1.0f, px(1)));
  }
  // Where the pointer is.
  if (hovered && !active) draw->AddLine(ImVec2(mx, s0.y), ImVec2(mx, s1.y), with_alpha(pal().ink, 0.5f), 1.0f);
  draw->PopClipRect();
  draw->AddRect(s0, s1, pal().line, 0.0f, 0, 1.0f);

  // ---- the ruler: the session's clock, labelled where the labels fit
  const int64_t step = tick_step_ms(view.end_ms - view.start_ms, w, px(64));
  const int64_t minor = step / 5 >= 1000 ? step / 5 : step / 2;
  ImFont* small = fonts().small;
  for (int64_t t = std::max<int64_t>(0, (view.start_ms + minor - 1) / minor * minor); t <= view.end_ms; t += minor) {
    const float tx = x_of(t);
    const bool major = t % step == 0;
    draw->AddLine(ImVec2(tx, s1.y), ImVec2(tx, s1.y + px(major ? 5 : 3)), major ? pal().line_strong : pal().line, 1.0f);
    if (!major) continue;
    const std::string label_text = at_label(t);
    const float lw = text_width(small, label_text);
    const float lx = std::clamp(tx - lw / 2, s0.x, s1.x - lw);
    put_text(draw, small, small->LegacySize, ImVec2(lx, s1.y + px(5)), pal().muted, label_text.c_str());
  }

  // ---- scrubbing: the picture at the pointer, a second at a time
  if (hovered && !active) {
    const int64_t grain = std::max<int64_t>(1000, tile_ms / 4);
    const int64_t snapped = mt / grain * grain + grain / 2;
    const int64_t moment = picture_moment(strip, snapped < strip.hi ? snapped : mt);
    const auto found = moment >= 0 ? strip.thumbs.find(moment) : strip.thumbs.end();
    if (moment >= 0 && found == strip.thumbs.end() && asked_count(strip, moment) < kThumbTries) want.insert(want.begin(), moment);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(4), px(4)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().raised);
    ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
    // B6: the picture follows the pointer on the hover token instead of jumping with it.
    {
      const ImGuiID follow = ImGui::GetID("##scrub_follow");
      const ImVec2 target(io.MousePos.x + px(14), io.MousePos.y + px(18));
      ImGui::SetNextWindowPos(ImVec2(anim_to(follow ^ 0x1u, target.x, kRateHover), anim_to(follow ^ 0x2u, target.y, kRateHover)));
    }
    ImGui::BeginTooltip();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size(px(176), px(99));
    if (found != strip.thumbs.end()) {
      picture(env, found->second, "film", at, size, 0.0f);
    } else {
      ImDrawList* tip = ImGui::GetWindowDrawList();
      tip->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), pal().canvas);
      if (moment >= 0) draw_icon(tip, "film", ImVec2(at.x + (size.x - px(22)) / 2, at.y + (size.y - px(22)) / 2), px(22), pal().line_strong);
    }
    ImGui::Dummy(size);
    const std::string when = at_label(mt) + (moment < 0 ? (mt > strip.hi ? std::string("  ") + tr("being written") : std::string("  ") + tr("no footage")) : std::string());
    text(fonts().small, pal().ink, when);
    ImGui::EndTooltip();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
  }
  ask_thumbs(env, want);
  // The live edge moves a pixel every `per_px` ms: draw that often while it is on screen (never faster than 10 a second).
  if (writing && strip.view_follow) strip.tick_ms = static_cast<uint32_t>(std::clamp(per_px, 100.0, 500.0));
  ImGui::SetCursorScreenPos(ImVec2(origin.x, s1.y + ruler_h));
  fade_since(draw, body_v, open);
  end_pane();
}

namespace {

void set_live_sources(ViewEnv& env, const Json& list) { env.store.set_config(audio_sources_patch(list)); }

void toggle_live_source_mute(ViewEnv& env, const std::string& id) {
  const Json latest = audio_sources_of(env.store.config);
  const size_t at = audio_sources_index_of(latest, id);
  if (at >= latest.items().size()) return;
  const Json& source = latest.items()[at];
  if (!audio_source_enabled(source)) {
    const std::string block = audio_source_enable_block_reason(latest, id);
    if (!block.empty()) {
      env.store.toast(UiToast::error, tr("Source not enabled"), block);
      return;
    }
    Json fields = Json::object();
    fields.set("enabled", Json(true));
    fields.set("muted", Json(false));
    set_live_sources(env, audio_sources_with_fields(latest, id, fields));
  } else {
    set_live_sources(env, audio_sources_with_field(latest, id, "muted", Json(!audio_source_muted(source))));
  }
}

void add_live_source(ViewEnv& env, const std::string& kind, const std::string& device_id = std::string(),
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
  set_live_sources(env, audio_sources_with_entry(latest, entry));
}

void refresh_live_devices(ViewEnv& env) {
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

// The list is read once and kept; a chip press re-reads it when it is older than five seconds, so a device plugged in a
// moment ago is there.
void refresh_live_devices_if_old(ViewEnv& env) {
  if (env.panel.devices.is_null() || tick_ms() - env.panel.devices_at > 5000) refresh_live_devices(env);
}

void ensure_live_devices(ViewEnv& env) {
  PanelState& panel = env.panel;
  if (!panel.devices.is_null() || panel.devices_loading) return;
  panel.devices_loading = true;
  UiStore& store = env.store;
  store.bridge_call("devices.list", Json::object(), [&panel, &store](bool ok, const Json& data, const std::string&) {
    panel.devices_loading = false;
    panel.devices_at = tick_ms();
    if (ok) panel.devices = data;
    else store.toast(UiToast::error, tr("The device list did not load"), tr("Close BuffrX and open it again, then try once more."));
  });
}

StripState source_strip_state(const AudioSourceState& state) {
  switch (audio_source_state_kind(state.state)) {
    case SourceState::off: return StripState::off;
    case SourceState::muted: return StripState::muted;
    case SourceState::failed: return StripState::failed;
    case SourceState::recording: return StripState::recording;
    case SourceState::ready: return StripState::ready;
    case SourceState::waiting: break;
  }
  return StripState::waiting;
}

// One lane of status.audio.lanes, copied: the reply that brought it may be replaced between frames, and a
// row must draw the lane it was laid out with.
bool auto_lane(const Json& audio_status, const std::string& key, Json& lane) {
  for (const Json& item : audio_lanes_of(audio_status).items()) {
    if (audio_lane_key(item) == key) {
      lane = item;
      return true;
    }
  }
  return false;
}

// The value a lane draws: the person's own preference while it exists (written the moment a control moves),
// otherwise what the engine last reported for the lane. This is what keeps a fader from jumping back while
// the next status arrives.
double lane_volume(const Json& config, const Json& lane) {
  const std::string exe = lane["exe"].as_string();
  const Json& prefs = config["audio_app_prefs"];
  if (!exe.empty() && audio_pref_has(prefs, exe)) return audio_pref_volume(prefs, exe);
  return std::clamp(lane["volume"].as_double(1.0), 0.0, 1.0);
}
bool lane_muted(const Json& config, const Json& lane) {
  const std::string exe = lane["exe"].as_string();
  const Json& prefs = config["audio_app_prefs"];
  if (!exe.empty() && audio_pref_has(prefs, exe)) return audio_pref_muted(prefs, exe);
  return lane["muted"].as_bool(false);
}
// What a lane is doing, in the short sentence the strip's hover card uses. No track number and
// no encoder detail: this surface is the person's own.
std::string lane_state_text(const Json& lane, bool capturing) {
  const std::string state = lane["state"].as_string();
  if (state == "failed") return tr("Audio capture failed");
  if (state == "waiting") return tr("Waiting for this app to play sound");
  if (state == "covered") return tr("Shared with another app's capture");
  return capturing ? tr("Recording on its own track") : tr("Ready when the buffer or a recording runs");
}

// The marks a lane's row and strip say after its state.
std::string lane_marks(bool muted) {
  std::string out;
  if (muted) out += std::string(" \xC2\xB7 ") + tr("muted");
  return out;
}

void set_audio_prefs(ViewEnv& env, const std::string& exe, const Json& fields) {
  env.store.set_config(audio_pref_patch(exe, fields));
}

}  // namespace

// A strip in the expanded mixer. `source_id` binds it to one complete config.audio_sources entry; when empty,
// `pref_exe` or `other_group` binds it to one dynamic Automatic applications lane using the existing prefs.
struct StripView {
  std::string id;
  std::string name;
  std::string tip;
  StripState state = StripState::off;
  const char* icon_on = "speaker";
  const char* icon_off = "speakerOff";
  float volume = 1.0f;
  float level = 0.0f;
  bool enabled = true;
  bool muted = false;
  bool input = false;
  bool other_group = false;
  bool attention = false;  // a fault to act on: the state word turns red and the hover names it
  float gate = 0.0f;       // a microphone's noise threshold as a meter fraction; 0 draws no mark
  std::string pref_exe;
  // A group lane (game or own track): the middle slot moves it back into Desktop.
  bool back = false;
  bool game = false;
  std::string source_id;
  std::string source_kind;
  std::string structural_block;
  // The panel's rack: no frame and no state line. The state word stands in the percentage's place only when it is
  // not the usual one (recording or ready), so the faders get the height.
  bool compact = false;
  // A source whose device the panel can change in place (the microphone, Sound): a chip under the fader names it.
  bool device_pick = false;
  std::string header;  // the narrow rack's short word over the fader; tips keep the name
  std::string device_id;    // what the source holds: "default" or a device id
  std::string device_line;  // the hover's account of it: "Windows default: Name"
  std::vector<AudioExtraSource> extras;  // the other sources of its kind: counted by a badge, listed in the device box
};

// The full name and state on hover: the strip's own width only has room for the start of each. The card is
// drawn on the foreground list, because a tooltip window opened inside a popup can be hidden by it.
void strip_hint(const std::string& text) {
  if (text.empty()) return;
  ImFont* font = fonts().small;
  std::vector<std::string> lines;
  size_t start = 0;
  while (start <= text.size()) {
    const size_t end = text.find('\n', start);
    lines.push_back(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
    if (end == std::string::npos) break;
    start = end + 1;
  }
  // The first line is the title (the name), set in the strong face; the rest are plain, so a hover reads as a card.
  float width = 0.0f;
  for (size_t i = 0; i < lines.size(); ++i)
    width = std::max(width, text_width(i == 0 && lines.size() > 1 ? fonts().strong : font, lines[i]));
  const float line_h = font->LegacySize + px(2);
  const float title_extra = lines.size() > 1 ? std::max(0.0f, fonts().strong->LegacySize - font->LegacySize) + px(3) : 0.0f;
  const ImVec2 size(width + px(16), lines.size() * line_h + title_extra + px(10));
  const ImVec2 mouse = ImGui::GetIO().MousePos;
  const ImVec2 view = ImGui::GetMainViewport()->WorkPos;
  const ImVec2 view_size = ImGui::GetMainViewport()->WorkSize;
  float x = mouse.x + px(14);
  if (x + size.x > view.x + view_size.x - px(6)) x = mouse.x - size.x - px(14);
  x = std::max(view.x + px(6), x);
  float y = mouse.y + px(18);
  y = std::max(view.y + px(6), std::min(y, view.y + view_size.y - size.y - px(6)));
  ImDrawList* draw = ImGui::GetForegroundDrawList();
  draw->AddRectFilled(ImVec2(x, y), ImVec2(x + size.x, y + size.y), pal().raised);
  draw->AddRect(ImVec2(x, y), ImVec2(x + size.x, y + size.y), pal().line_strong);
  for (size_t i = 0; i < lines.size(); ++i) {
    const bool title = i == 0 && lines.size() > 1;
    put_text(draw, title ? fonts().strong : font, (title ? fonts().strong : font)->LegacySize,
                  ImVec2(x + px(8), y + px(5) + i * line_h + (i > 0 ? title_extra : 0.0f)), title ? pal().ink : pal().muted, lines[i].c_str());
  }
}

// The one-cell-wide channel of a mixer: the name and its state at the top, a vertical fader with the level in
// cells beside it, the percentage, and the mute at the foot. It commits its volume when the hand lets go, never
// on every frame of a drag. The name owns the full width: the strip's own menu sits at the foot beside the mute,
// where it costs no name its letters, and every channel starts its fader at the same height so five of them read
// as one row. Source strips edit their device or application and remove themselves; dynamic Automatic lanes keep
// the exclude control and the per-app preferences.
void expanded_strip(ViewEnv& env, StripView& strip, float w, float h) {
  UiStore& store = env.store;
  ImGui::PushID(strip.id.c_str());
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float bottom = pos.y + h;
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const bool source = !strip.source_id.empty();
  const bool silent = !strip.enabled || strip.muted;
  const float dim = anim_to(ImGui::GetID("##silent"), silent ? 1.0f : 0.0f, kRateHover);
  const float name_h = fonts().strong->LegacySize, small_h = fonts().small->LegacySize;
  // Every channel is a tile with a 1 px seam, the same frame the add tile draws dashed: the row reads as a rack.
  if (!strip.compact) draw->AddRect(ImVec2(pos.x - px(4), pos.y - px(6)), ImVec2(pos.x + w + px(4), bottom + px(4)), pal().line);
  const bool usual = strip.state == StripState::recording || strip.state == StripState::ready;
  const bool fault = strip.state == StripState::failed || strip.attention;

  // Name over its state, across the whole channel: a program's name is only cut when it is genuinely longer
  // than 76 units, and the whole of it is on hover.
  const float name_room = w - px(2);
  const float name_w = text_width(fonts().strong, strip.name);
  const ImU32 name_ink = strip.compact && fault ? pal().danger : mix(pal().ink, pal().faint, dim);
  const bool chip = strip.compact && strip.device_pick;
  if (chip) {
    const float name_w = text_width(fonts().strong, strip.header);
    // The name is the device button. Its corner mark takes the accent when more devices of this kind record too.
    const float mark = px(7), total = name_w + px(3) + mark;
    const float x = pos.x + std::max(0.0f, (w - total) / 2);
    put_text(draw, fonts().strong, name_h, ImVec2(x, pos.y), name_ink, strip.header.c_str());
    const bool more = !strip.extras.empty() && audio_extra_badge(strip.extras) != "+0";
    draw_icon(draw, "chevronDown", ImVec2(x + name_w + px(3), pos.y + (name_h - mark) / 2), mark,
              more ? pal().accent : pal().muted, 1.5f);
  } else if (name_w <= name_room) {
    put_text(draw, fonts().strong, name_h, ImVec2(pos.x + (w - name_w) / 2, pos.y), name_ink, strip.name.c_str());
  } else {
    ImGui::SetCursorScreenPos(ImVec2(pos.x + px(1), pos.y));
    text_ellipsis(fonts().strong, name_ink, strip.name, name_room);
  }
  const float state_y = pos.y + name_h + px(2);
  const char* state_text = audio_strip_label(strip.state);
  ImU32 state_color = fault ? pal().danger
                      : strip.state == StripState::recording  ? pal().accent
                      : strip.state == StripState::ready || strip.state == StripState::shared ? pal().muted
                                                              : pal().faint;
  // A muted channel says so at full strength while the rest of it dims: the icon alone was too quiet.
  if (strip.state != StripState::muted) state_color = mix(state_color, pal().faint, dim);
  else state_color = pal().ink;
  if (!strip.compact) {
    draw->PushClipRect(ImVec2(pos.x + px(1), state_y), ImVec2(pos.x + w - px(1), state_y + small_h), true);
    const float label_x = pos.x + std::max(px(1), (w - text_width(fonts().small, state_text)) / 2);
    put_text(draw, fonts().small, small_h, ImVec2(label_x, state_y), state_color, state_text);
    draw->PopClipRect();
  }
  // Every channel's header is these two lines (one in the compact rack), whatever it holds: the faders below line up.
  const float header_h = strip.compact ? name_h : name_h + px(2) + small_h;
  {
    std::string full = strip.name;
    // "Recording" is the normal state and adds nothing to a hover; a wait or a fault still shows.
    const bool recording_word = strip.state == StripState::recording;
    if (strip.compact && !recording_word) full += std::string("\n") + state_text;
    // The tip often opens with the state word the line above already said ("Recording"): only what it adds is shown.
    std::string extra = strip.tip;
    if (strip.compact) {
      const std::string word = state_text;
      if (extra.size() >= word.size() &&
          std::equal(word.begin(), word.end(), extra.begin(),
                     [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); })) {
        extra.erase(0, word.size());
        while (!extra.empty() && (extra.front() == ' ' || extra.front() == '\n')) extra.erase(0, 1);
        if (extra.rfind("\xC2\xB7", 0) == 0) extra.erase(0, 2);
        while (!extra.empty() && extra.front() == ' ') extra.erase(0, 1);
      }
    }
    if (!extra.empty()) full += "\n" + extra;
    if (!strip.device_line.empty()) full += "\n" + strip.device_line;
    full += "\n" + trf("Volume {n}%", {{"n", std::to_string(static_cast<int>(std::lround(strip.volume * 100)))}}) + (strip.muted ? std::string(", ") + tr("muted") : std::string());
    if (ImGui::IsMouseHoveringRect(ImVec2(pos.x, pos.y), ImVec2(pos.x + w, pos.y + header_h + px(6))) &&
        !ImGui::IsAnyItemActive()) {
      strip_hint(full);
    }
  }

  // The fader and the meter share the middle; the percentage, the foot's mute and the menu sit under them.
  const float foot_h = px(26);
  const float percent_y = bottom - foot_h - small_h - px(6);
  const float track_top = pos.y + header_h + px(8);
  // A short rack (the panel's audio pane) shortens the fader rather than running it under the percentage.
  const float track_h = std::max(px(36), percent_y - px(5) - track_top);
  const float pair_x = pos.x + (w - px(10) - px(6) - px(20)) / 2;
  // The level arrives in live dBFS; a rise shows at once, the fall is a fixed rate between samples, and the
  // panel is only asked for another frame while a cell is still lit above the sample.
  float sample = (strip.enabled ? strip.level : 0.0f) * (1.0f - dim);
  float& held = *ImGui::GetStateStorage()->GetFloatRef(ImGui::GetID("##held"), 0.0f);
  if (sample >= held || !anim_enabled()) {
    held = sample;
  } else {
    held = std::max(sample, held - 1.1f * std::min(ImGui::GetIO().DeltaTime, 0.1f));
    if (held > sample + 0.002f) anim_touch_slow();
  }
  const float level = held;
  ImGui::SetCursorScreenPos(ImVec2(pair_x, track_top));
  const int meter_cells = std::max(16, static_cast<int>(std::lround(unpx(track_h) / 6.0f)));
  vcells(unpx(track_h), level, meter_cells, 10);
  if (strip.gate > 0.0f) {
    // A microphone's noise threshold on its own meter: sound below the mark is cut.
    const float gate_y = std::round(track_top + track_h * (1.0f - std::min(strip.gate, 1.0f)));
    draw->AddLine(ImVec2(pair_x - px(3), gate_y), ImVec2(pair_x + px(13), gate_y), mix(pal().accent, pal().faint, dim), px(2));
    if (ImGui::IsMouseHoveringRect(ImVec2(pair_x - px(3), gate_y - px(4)), ImVec2(pair_x + px(13), gate_y + px(4))) &&
        !ImGui::IsAnyItemActive())
      strip_hint(tr("Noise threshold\nSound below this mark is cut. Change it in Settings, Audio."));
  }
  ImGui::SetCursorScreenPos(ImVec2(pair_x + px(16), track_top));
  float volume = strip.volume;
  if (slider_vertical_commit("##volume", volume, unpx(track_h), !strip.enabled)) {
    if (!strip.source_id.empty()) {
      const Json latest = audio_sources_of(store.config);
      set_live_sources(env, audio_sources_with_field(latest, strip.source_id, "volume", Json(static_cast<double>(volume))));
    } else if (!strip.pref_exe.empty()) {
      set_audio_prefs(env, strip.pref_exe, audio_volume_field(volume));
    } else if (strip.other_group) {
      store.set_config(audio_other_volume_patch(volume));
    }
  }
  // The fader took the wheel's hover: the deck must not scroll under it while the hand is here.
  if (ImGui::IsItemHovered() && !wheel_scrolling()) env.panel.live.audio_hover = true;
  const bool word = strip.compact && (!usual || fault);
  const std::string percent = word ? std::string(state_text) : std::to_string(static_cast<int>(std::lround(volume * 100))) + "%";
  const float pw = text_width(fonts().small, percent);
  put_text(draw, fonts().small, small_h, ImVec2(pos.x + (w - pw) / 2, percent_y), word ? state_color : mix(pal().ink, pal().faint, dim),
                percent.c_str());

  // The compact rack keeps only the mute under each fader: devices are changed in Settings, apps move from their rows.
  const bool can_edit_source =
      !strip.compact && source && (strip.source_kind == "output" || strip.source_kind == "input" || strip.source_kind == "app");
  const bool can_remove = !strip.compact && source && strip.source_kind != "desktop";
  const bool can_exclude = !strip.compact && !strip.pref_exe.empty();
  // Three fixed slots on every channel (mute, change, remove or exclude): a channel without one leaves its slot
  // empty, so the icons stand in the same columns across the whole rack.
  const float button_w = px(22.0f), gap = px(3.0f);
  const float slot0 = strip.compact ? pos.x + (w - button_w) / 2 : pos.x + (w - (button_w * 3 + gap * 2)) / 2;
  float fx = slot0;
  const float foot_y = bottom - foot_h;
  ImGui::SetCursorScreenPos(ImVec2(fx, foot_y));
  std::string mute_tip = !strip.enabled ? trf("Turn on {name}", {{"name", strip.name}})
                         : strip.muted    ? trf("Unmute {name}", {{"name", strip.name}})
                                          : trf("Mute {name}", {{"name", strip.name}});
  if (!strip.enabled && source) {
    const Json latest = audio_sources_of(store.config);
    const std::string block = audio_source_enable_block_reason(latest, strip.source_id);
    if (!block.empty()) mute_tip = block;
  }
  const bool muted_pressed = icon_button("##mute", silent ? strip.icon_off : strip.icon_on, mute_tip, !silent,
                                         unpx(button_w), 14);
  if (muted_pressed) {
    if (source) toggle_live_source_mute(env, strip.source_id);
    else if (!strip.pref_exe.empty()) set_audio_prefs(env, strip.pref_exe, audio_muted_field(!strip.muted));
    else if (strip.other_group) store.set_config(audio_other_muted_patch(!strip.muted));
  }
  // More of its kind than the one fader shows: a small "+N" beside the mute counts the ones that are on. Pressing it opens
  // them in Settings, and the device box below lists them to switch on or off.
  if (strip.compact && !chip && !strip.extras.empty()) {
    const std::string badge = audio_extra_badge(strip.extras);
    const bool any_on = badge != "+0";
    const float bw = text_width(fonts().small, badge) + px(7), bh = small_h + px(4);
    const ImVec2 bmin(pos.x + w - bw, foot_y + (px(22) - bh) / 2), bmax(pos.x + w, bmin.y + bh);
    ImGui::SetCursorScreenPos(bmin);
    const bool open_extras = ImGui::InvisibleButton("##extras", ImVec2(bw, bh), ImGuiButtonFlags_EnableNav);
    const bool badge_hot = ImGui::IsItemHovered() || item_focus_visible();
    draw_focus_ring(draw, bmin, bmax, ImGui::IsItemFocused());
    const std::string crowded = audio_many_note(audio_sources_of(store.config));
    const ImU32 ink = !crowded.empty() ? pal().warn : any_on ? pal().accent : pal().faint;
    draw->AddRect(bmin, bmax, badge_hot ? pal().ink : ink);
    put_text(draw, fonts().small, small_h, ImVec2(bmin.x + px(3.5f), bmin.y + px(2)), badge_hot ? pal().ink : ink, badge.c_str());
    if (badge_hot && !ImGui::IsAnyItemActive()) {
      strip_hint(audio_extra_hint(strip.extras, crowded));
    }
    if (open_extras) {
      env.panel.settings = "audio";
      env.panel.audio_pick = "src:" + strip.extras.front().id;
    }
  }
  fx = slot0 + button_w + gap;
  bool edit_pressed = false;
  bool remove_pressed = false;
  if (can_edit_source) {
    const bool blocked = !strip.structural_block.empty();
    ImGui::SetCursorScreenPos(ImVec2(fx, foot_y));
    ImGui::BeginDisabled(blocked);
    edit_pressed = icon_button("##sourceedit", "edit",
                               blocked ? strip.structural_block
                                       : strip.source_kind == "app" ? trf("Change {name} with another application", {{"name", strip.name}})
                                                                    : trf("Change {name}'s device", {{"name", strip.name}}),
                               false, unpx(button_w), 12);
    ImGui::EndDisabled();
    if (blocked && ImGui::IsMouseHoveringRect(ImVec2(fx, foot_y), ImVec2(fx + button_w, foot_y + px(22))) &&
        !ImGui::IsAnyItemActive())
      strip_hint(strip.structural_block);
  } else if (strip.back && !strip.compact) {
    ImGui::SetCursorScreenPos(ImVec2(fx, foot_y));
    if (icon_button("##laneback", "undo", tr("Back to Sound"), false, unpx(button_w), 12))
      store.set_config(audio_move_back_patch(strip.pref_exe, strip.game));
  }
  fx = slot0 + (button_w + gap) * 2;
  if (can_remove) {
    const bool blocked = !strip.structural_block.empty();
    ImGui::SetCursorScreenPos(ImVec2(fx, foot_y));
    ImGui::BeginDisabled(blocked);
    remove_pressed = icon_button("##sourceremove", "close",
                                 blocked ? strip.structural_block : trf("Remove {name} from the recording", {{"name", strip.name}}),
                                 false, unpx(button_w), 12, true);
    ImGui::EndDisabled();
    if (blocked && ImGui::IsMouseHoveringRect(ImVec2(fx, foot_y), ImVec2(fx + button_w, foot_y + px(22))) &&
        !ImGui::IsAnyItemActive())
      strip_hint(strip.structural_block);
  }
  if (can_exclude) {
    ImGui::SetCursorScreenPos(ImVec2(fx, foot_y));
    if (icon_button("##exclude", "close", strip.back ? tr("Don't record") : tr("Exclude this app: stop capturing it until you restore it"), false,
                    unpx(button_w), 12, true))
      set_audio_prefs(env, strip.pref_exe, audio_excluded_field(true));
  }
  if (edit_pressed) {
    if (strip.source_kind == "app") {
      AudioMixerState& mixer = env.panel.live.mixer;
      mixer.pick = true;
      mixer.pick_replace_id = strip.source_id;
      mixer.search.clear();
      mixer.first = mixer.programs.is_null();
    } else {
      ensure_live_devices(env);
      ImGui::OpenPopup("##sourcedevice");
    }
  }
  if (remove_pressed) {
    const Json latest = audio_sources_of(store.config);
    set_live_sources(env, audio_sources_without(latest, strip.source_id));
  }
  if (source && (strip.source_kind == "output" || strip.source_kind == "input")) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8), px(6)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().surface);
    ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
    if (ImGui::BeginPopup("##sourcedevice")) {
      const Json& latest = audio_sources_of(store.config);
      const size_t at = audio_sources_index_of(latest, strip.source_id);
      if (at >= latest.items().size()) {
        ImGui::CloseCurrentPopup();
      } else {
        const Json& current = latest.items()[at];
        text(fonts().strong, pal().ink, strip.source_kind == "output" ? tr("OUTPUT DEVICE") : tr("INPUT DEVICE"));
        const AudioOutputList choices = strip.source_kind == "output"
                                            ? audio_output_choices(env.panel.devices, audio_source_device_id(current), false)
                                            : audio_input_choices(env.panel.devices, audio_source_device_id(current), false);
        std::vector<bool> unavailable = choices.unavailable;
        for (size_t i = 0; i < choices.ids.size(); ++i) {
          if (!unavailable[i] && !choices.ids[i].empty() &&
              !audio_source_device_duplicate_reason(latest, strip.source_kind, choices.ids[i], strip.source_id).empty())
            unavailable[i] = true;
        }
        int selected = choices.selected;
        if (select("##devicepick", choices.labels, selected, 240, false, {}, false, {}, false, unavailable) &&
            selected >= 0 && static_cast<size_t>(selected) < choices.ids.size() &&
            !unavailable[static_cast<size_t>(selected)]) {
          set_live_sources(env, audio_sources_with_field(latest, strip.source_id, "device_id",
                                                         Json(choices.ids[static_cast<size_t>(selected)])));
          ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, px(6));
        if (icon_button("##devicepickrefresh", "refresh",
                        env.panel.devices_loading ? tr("Reading the devices\xE2\x80\xA6") : tr("Refresh audio devices"),
                        env.panel.devices_loading, 26, 13))
          refresh_live_devices(env);
      }
      ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
  }
  if (chip) {
    // A strip too narrow for a select: its header is the device button, and the device's name is on hover.
    const bool is_input = strip.source_kind == "input";
    const bool blocked = !strip.structural_block.empty();
    const ImVec2 cmin(pos.x, pos.y - px(2)), cmax(pos.x + w, pos.y + name_h + px(2));
    ImGui::SetCursorScreenPos(cmin);
    ImGui::BeginDisabled(blocked);
    const bool pressed = ImGui::InvisibleButton("##devicechip", ImVec2(w, cmax.y - cmin.y), ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    const bool focused = item_focus_visible() && !blocked;
    const bool open = ImGui::IsPopupOpen("##stripdevice");
    const float over = anim_item(hovered || focused || open ? 1.0f : 0.0f, kRateHover);
    if (over > 0.0f) draw->AddLine(ImVec2(cmin.x, cmax.y), cmax, with_alpha(pal().accent, over));
    draw_focus_ring(draw, cmin, cmax, focused);
    if (hovered && !open && !ImGui::IsAnyItemActive())
      strip_hint(blocked ? strip.structural_block
                         : std::string(is_input ? tr("Microphone device") : tr("Sound device")) + "\n" + strip.device_line + "\n" + tr("Press to change"));
    if (pressed && !blocked) {
      refresh_live_devices_if_old(env);
      ImGui::OpenPopup("##stripdevice");
    }
    // The list opens to the side with more room, so it is not cut off at the window's edge.
    const ImGuiViewport* view = ImGui::GetMainViewport();
    const bool up = cmin.y - view->WorkPos.y > view->WorkPos.y + view->WorkSize.y - cmax.y;
    ImGui::SetNextWindowPos(ImVec2(cmin.x, up ? cmin.y - px(2) : cmax.y + px(2)), ImGuiCond_Always, ImVec2(0, up ? 1.0f : 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(3), px(3)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().surface);
    ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
    if (ImGui::BeginPopup("##stripdevice")) {
      const Json latest = audio_sources_of(store.config);
      const size_t at = audio_sources_index_of(latest, strip.source_id);
      if (at >= latest.items().size()) {
        ImGui::CloseCurrentPopup();
      } else {
        const std::string current = audio_source_device_id(latest.items()[at]);
        const AudioOutputList choices = is_input ? audio_input_choices(env.panel.devices, current, false)
                                                 : audio_output_choices(env.panel.devices, current, false);
        const float row_w = px(230), row_h = px(22);
        if (env.panel.devices.is_null()) {
          ImGui::Dummy(ImVec2(row_w, px(4)));
          ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(8));
          text(fonts().small, pal().muted, tr("Reading the devices\xE2\x80\xA6"));
          ImGui::Dummy(ImVec2(row_w, px(4)));
        }
        ImDrawList* menu = ImGui::GetWindowDrawList();
        for (size_t i = 0; i < choices.ids.size(); ++i) {
          const std::string& id = choices.ids[i];
          // A device another input already records cannot be picked twice; one that is unplugged is greyed.
          const bool taken = !id.empty() && id != "default" &&
                             !audio_source_device_duplicate_reason(latest, is_input ? "input" : "output", id, strip.source_id).empty();
          if (taken && static_cast<int>(i) != choices.selected) continue;
          const bool off = choices.unavailable[i] || taken;
          ImGui::PushID(static_cast<int>(i));
          const ImVec2 row_at = ImGui::GetCursorScreenPos();
          const bool chosen = static_cast<int>(i) == choices.selected;
          const bool row_pressed = ImGui::InvisibleButton("##pick", ImVec2(row_w, row_h), ImGuiButtonFlags_EnableNav);
          const bool row_hot = ImGui::IsItemHovered() || item_focus_visible();
          if (row_hot && !off) menu->AddRectFilled(row_at, ImVec2(row_at.x + row_w, row_at.y + row_h), pal().raised);
          draw_focus_ring(menu, row_at, ImVec2(row_at.x + row_w, row_at.y + row_h), ImGui::IsItemFocused() && !off);
          if (chosen) draw_icon(menu, "check", ImVec2(row_at.x + px(5), row_at.y + (row_h - px(11)) / 2), px(11), pal().accent);
          ImGui::SetCursorScreenPos(ImVec2(row_at.x + px(21), row_at.y + (row_h - small_h) / 2));
          text_ellipsis(fonts().small, off ? pal().faint : chosen ? pal().accent : row_hot ? pal().ink : pal().muted,
                        audio_device_short(choices.labels[i]), row_w - px(27));
          ImGui::SetCursorScreenPos(ImVec2(row_at.x, row_at.y + row_h));
          // The list says the short name; the whole one is on hover when it differs.
          if (row_hot && audio_device_short(choices.labels[i]) != choices.labels[i]) set_tooltip(choices.labels[i]);
          ImGui::PopID();
          if (row_pressed && !off) {
            set_live_sources(env, audio_sources_with_field(latest, strip.source_id, "device_id", Json(id)));
            ImGui::CloseCurrentPopup();
          }
        }
        // The others of its kind, which the fader does not show: ticked ones record. A press switches one on or off and the
        // list stays open, so several can be set in a row.
        if (!strip.extras.empty()) {
          ImGui::Dummy(ImVec2(row_w, px(4)));
          const ImVec2 rule = ImGui::GetCursorScreenPos();
          menu->AddLine(ImVec2(rule.x + px(4), rule.y), ImVec2(rule.x + row_w - px(4), rule.y), pal().line);
          ImGui::Dummy(ImVec2(row_w, px(4)));
          ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(8));
          text(fonts().small, pal().faint, is_input ? tr("Other microphones") : tr("Other outputs"));
          for (const AudioExtraSource& extra : strip.extras) {
            ImGui::PushID(extra.id.c_str());
            const std::string block = extra.enabled ? std::string() : audio_source_enable_block_reason(latest, extra.id);
            const ImVec2 row_at = ImGui::GetCursorScreenPos();
            const bool row_pressed = ImGui::InvisibleButton("##extra", ImVec2(row_w, row_h), ImGuiButtonFlags_EnableNav);
            const bool row_hot = ImGui::IsItemHovered() || item_focus_visible();
            if (row_hot && block.empty()) menu->AddRectFilled(row_at, ImVec2(row_at.x + row_w, row_at.y + row_h), pal().raised);
            draw_focus_ring(menu, row_at, ImVec2(row_at.x + row_w, row_at.y + row_h), ImGui::IsItemFocused() && block.empty());
            // A tick box, not the single dot of the list above: each of these is switched on or off on its own.
            const ImVec2 box(row_at.x + px(5), row_at.y + (row_h - px(11)) / 2);
            menu->AddRect(box, ImVec2(box.x + px(11), box.y + px(11)), extra.enabled ? pal().accent : pal().line_strong);
            if (extra.enabled) draw_icon(menu, "check", box, px(11), pal().accent);
            ImGui::SetCursorScreenPos(ImVec2(row_at.x + px(21), row_at.y + (row_h - small_h) / 2));
            text_ellipsis(fonts().small, !block.empty() ? pal().faint : extra.enabled ? pal().accent : row_hot ? pal().ink : pal().muted,
                          audio_device_short(extra.name), row_w - px(27));
            ImGui::SetCursorScreenPos(ImVec2(row_at.x, row_at.y + row_h));
            if (row_hot) {
              if (!block.empty()) set_tooltip(block);
              else if (audio_device_short(extra.name) != extra.name) set_tooltip(extra.name);
            }
            ImGui::PopID();
            if (row_pressed && block.empty() && strip.structural_block.empty())
              set_live_sources(env, audio_sources_with_field(latest, extra.id, "enabled", Json(!extra.enabled)));
          }
        }
        ImGui::Dummy(ImVec2(row_w, 0));
      }
      ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
  }
  ImGui::SetCursorScreenPos(ImVec2(pos.x, bottom));
  ImGui::PopID();
}

// One compact source on the collapsed AUDIO pane: the source's own speaker, its name and state, the live
// level along the foot, and its mute. A press on the row opens the mixer; the mute is its own target.
bool compact_source_row(const std::string& id, const std::string& name, const std::string& status,
                        SourceState state, bool muted, bool enabled, float level, float w, float h,
                        const std::function<void()>& toggle_mute, const char* icon_on, const char* icon_off) {
  ImGui::PushID(id.c_str());
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const ImVec2 max(pos.x + w, pos.y + h);
  const bool pressed = ImGui::InvisibleButton("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered();
  const bool focused = item_focus_visible();
  const float over = anim_item(hovered || focused ? 1.0f : 0.0f, kRateHover);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  if (over > 0.0f) draw->AddRectFilled(pos, max, with_alpha(pal().raised, over));
  draw_focus_ring(draw, pos, max, focused);
  draw->AddLine(ImVec2(pos.x, max.y - 1), ImVec2(max.x, max.y - 1), pal().line, 1.0f);
  const float cy = pos.y + h / 2;
  const float right = max.x - px(26);
  // A long name ends in an ellipsis, never a letter cut in half; the whole of it is on hover.
  {
    const ImVec2 at(pos.x + px(4), cy - fonts().small->LegacySize / 2);
    const float limit = right - px(12);
    ImGui::PushFont(fonts().small);
    ImGui::PushStyleColor(ImGuiCol_Text, muted || !enabled ? pal().faint : pal().ink);
    render_ellipsis(draw, at, ImVec2(limit, at.y + fonts().small->LegacySize), limit, name);
    ImGui::PopStyleColor();
    ImGui::PopFont();
  }
  // A two-pixel meter along the row's foot: the source's live dBFS level.
  const float bar_x0 = pos.x + px(4), bar_x1 = right - px(14);
  draw->AddRectFilled(ImVec2(bar_x0, max.y - px(4)), ImVec2(bar_x1, max.y - px(2)), pal().raised);
  if (level > 0.0f && !muted && enabled) {
    const float fill = std::clamp(level, 0.0f, 1.0f) * (bar_x1 - bar_x0);
    draw->AddRectFilled(ImVec2(bar_x0, max.y - px(4)), ImVec2(bar_x0 + fill, max.y - px(2)), pal().ok);
  }
  const ImU32 dot = state == SourceState::failed    ? pal().danger
                    : state == SourceState::recording ? pal().accent
                    : state == SourceState::ready     ? pal().ok
                                                      : pal().faint;
  draw->AddCircleFilled(ImVec2(right - px(6), cy), px(2.0f), state == SourceState::failed ? dot : with_alpha(dot, muted || !enabled ? 0.35f : 0.9f));
  ImGui::SetCursorScreenPos(ImVec2(max.x - px(24), cy - px(11)));
  if (icon_button("##mute", muted || !enabled ? icon_off : icon_on,
                  !enabled ? trf("Turn on {name}", {{"name", name}}) : muted ? trf("Unmute {name}", {{"name", name}}) : trf("Mute {name}", {{"name", name}}), !muted && enabled, 22, 12)) {
    toggle_mute();
  }
  if (hovered && !ImGui::IsAnyItemActive()) tooltip_rect(pos, max, name + "\n" + status);
  ImGui::PopID();
  return pressed;
}

// The source menu's shared shape: wraps at five compact 76-unit strips (and at fewer when the screen is
// narrower), so a full list never overflows the popup.
struct MixerPopupShape {
  size_t columns = 1;
  size_t items = 0;
  bool show_add = false;
  float width = 340.0f;
  float fallback_height = 340.0f;
};

MixerPopupShape mixer_popup_shape(const Json& sources, bool picker, bool group = false) {
  MixerPopupShape shape;
  const ImGuiViewport* viewport = ImGui::GetMainViewport();
  const float margin = px(8);
  const float viewport_w = std::max(px(120), viewport->Size.x - margin * 2);
  if (picker) {
    shape.width = std::min(px(340), viewport_w);
    shape.fallback_height = px(340);
    return shape;
  }
  shape.show_add = group ? audio_source_add_block_reason(sources, "input").empty() : audio_sources_any_addable(sources);
  shape.items = sources.items().size() + (shape.show_add ? 1 : 0);
  const float around = px(2 * kMixerPaddingX);
  const float scroll_reserve = px(14);
  const float strip_w = px(kMixerStripWidth), gap = px(kMixerChannelGap), strip_h = px(kMixerStripHeight);
  const float max_by_width = std::floor((viewport_w - around - scroll_reserve + gap) / (strip_w + gap));
  const size_t max_cols = static_cast<size_t>(std::max(1.0f, std::min(5.0f, max_by_width)));
  shape.columns = audio_mixer_columns(shape.items, max_cols);
  if (shape.columns < 2 && max_cols >= 2) shape.columns = 2;
  shape.width = std::min(viewport_w, around + shape.columns * strip_w + (shape.columns - 1) * gap + scroll_reserve);
  const size_t rows = audio_mixer_rows(shape.items, shape.columns);
  const float grid_h = rows ? rows * strip_h + (rows - 1) * gap : px(44);
  shape.fallback_height = px(kMixerBodyTop + kMixerPaddingY) + grid_h + px(62);
  return shape;
}

// The app list the expanded mixer shows: search, the running programs loudest first, and one pick. It adds
// a source or changes one application source while keeping its stable ID and settings.
void draw_audio_picker(ViewEnv& env, const Json& sources, float width, float height) {
  LiveStrip& live = env.panel.live;
  AudioMixerState& mixer = live.mixer;
  UiStore& store = env.store;
  const bool replace = !mixer.pick_replace_id.empty();
  const bool addable = audio_source_add_block_reason(sources, "app").empty();
  // The snapshot: read only while this list is on screen. A refresh keeps the rows it already has.
  const bool first = mixer.programs.is_null();
  if (first || env.now_ms - mixer.programs_at >= 3000) {
    if (!mixer.programs_loading) {
      mixer.programs_at = env.now_ms;
      mixer.programs_loading = true;
      AudioMixerState* into = &mixer;
      store.bridge_call("sources.windows", Json::object(), [&store, into](bool ok, const Json& reply, const std::string&) {
        into->programs_loading = false;
        into->first = false;
        if (ok) into->programs = reply;
        store.dirty = true;
      });
    }
  }
  // Rows are ordered by what is making sound now, frozen while the pointer is in the list.
  const bool frozen = env.now_ms - mixer.activity_at < 1500;
  if (mixer.order.empty() || env.now_ms - mixer.order_at >= 1000) {
    std::vector<Json> choices = audio_program_choices(mixer.programs);
    std::sort(choices.begin(), choices.end(), [&](const Json& left, const Json& right) {
      const bool loud_left = program_sounding(mixer.sessions, left["exe"].as_string());
      const bool loud_right = program_sounding(mixer.sessions, right["exe"].as_string());
      if (loud_left != loud_right) return loud_left;
      return lower_text(left["exe"].as_string()) < lower_text(right["exe"].as_string());
    });
    std::vector<std::string> current;
    for (const Json& choice : choices) current.push_back(choice["exe"].as_string());
    mixer.order = audio_stable_order(mixer.order, current, frozen);
    mixer.order_at = env.now_ms;
  }

  const ImVec2 at = ImGui::GetCursorScreenPos();
  if (text_field("##mixsearch", mixer.search, unpx(width), tr("Search apps"), 64)) mixer.activity_at = env.now_ms;
  // A pick is a structural change: it rebuilds the encoder, so a manual recording refuses it. Said here, once,
  // at the moment the choice is made rather than as a warning over the whole mixer.
  const std::string structural_block = audio_sources_change_block_reason(env.store.status, env.store.connected);
  const bool structural_blocked = !structural_block.empty();
  const bool buffer_lost = !structural_blocked && env.store.status["buffering"].as_bool();
  const std::string note = structural_blocked ? structural_block : tr("Restarts the buffer and clears its footage.");
  const float note_h = (structural_blocked || buffer_lost)
                           ? text_size(fonts().small, fonts().small->LegacySize, width, note.c_str()).y
                           : 0.0f;
  const float note_gap = note_h > 0.0f ? px(kMixerGap) : 0.0f;
  ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + px(30)));
  const float list_h = std::max(1.0f, height - px(30) - note_gap - note_h);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, px(3)));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(6), px(4)));
  ImGui::BeginChild("##mixprograms", ImVec2(width, list_h), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_None);
  wheel_owner_rect(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x,
                                                   ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
  if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) mixer.activity_at = env.now_ms;
  const bool first_load = mixer.first || (mixer.programs.is_null() && mixer.programs_loading);
  if (first_load) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    spinner(ImGui::GetWindowDrawList(), ImVec2(pos.x + width / 2, pos.y + list_h / 2), px(8), pal().accent);
  } else {
    const std::string search = lower_text(mixer.search);
    int drawn = 0;
    for (const std::string& exe : mixer.order) {
      if (!search.empty() && lower_text(exe).find(search) == std::string::npos &&
          lower_text(program_name(exe)).find(search) == std::string::npos) {
        continue;
      }
      Json window = Json::object();
      for (const Json& choice : mixer.programs.items()) {
        if (same_program(choice["exe"].as_string(), exe)) {
          window = choice;
          break;
        }
      }
      if (window.is_null() || window["exe"].as_string().empty()) continue;
      const bool chosen = audio_source_has_program(sources, exe);
      Json replace_source = Json::object();
      if (replace) {
        const size_t at_source = audio_sources_index_of(sources, mixer.pick_replace_id);
        if (at_source < sources.items().size()) replace_source = sources.items()[at_source];
      }
      const bool replacing_this =
          replace && audio_source_kind(replace_source) == "app" &&
          audio_exe_key(replace_source["exe"].as_string()) == audio_exe_key(exe);
      const bool selectable = (replace ? (!chosen || replacing_this) : (!chosen && addable)) && !structural_blocked;
      ImGui::PushID(exe.c_str());
      const ImVec2 min = ImGui::GetCursorScreenPos();
      const float row_h = px(30), row_w = ImGui::GetContentRegionAvail().x;
      const bool pressed = ImGui::InvisibleButton("##program", ImVec2(row_w, row_h), ImGuiButtonFlags_EnableNav) && selectable;
      const bool hovered = ImGui::IsItemHovered();
      const bool focused = item_focus_visible();
      if (hovered) mixer.activity_at = env.now_ms;
      ImDrawList* draw = ImGui::GetWindowDrawList();
      if (hovered || focused) draw->AddRectFilled(min, ImVec2(min.x + row_w, min.y + row_h), pal().raised);
      draw_focus_ring(draw, min, ImVec2(min.x + row_w, min.y + row_h), focused);
      audio_speaker_icon(mixer.sessions, exe, ImVec2(min.x + px(5), min.y + (row_h - px(13)) / 2), px(13), env.now_ms,
                         env.panel);
      draw->PushClipRect(ImVec2(min.x + px(22), min.y), ImVec2(min.x + row_w - px(52), min.y + row_h), true);
      put_text(draw, fonts().strong, fonts().strong->LegacySize,
                    ImVec2(min.x + px(22), min.y + (row_h - fonts().strong->LegacySize) / 2), pal().ink,
                    program_name(exe).c_str());
      draw->PopClipRect();
      const char* mark = structural_blocked ? "" : replacing_this ? tr("Current") : chosen ? tr("In use") : selectable ? "" : tr("Full");
      const float mark_w = text_width(fonts().small, mark);
      put_text(draw, fonts().small, fonts().small->LegacySize,
                    ImVec2(min.x + row_w - px(10) - mark_w, min.y + (row_h - fonts().small->LegacySize) / 2),
                    replacing_this ? pal().accent : chosen ? pal().muted : pal().faint, mark);
      if (hovered) {
        const float peak = program_peak(mixer.sessions, exe);
        std::string tip = exe + "\n" + window["name"].as_string();
        if (structural_blocked) tip = structural_block + "\n" + tip;
        else if (!selectable) tip = std::string(chosen ? tr("Already selected in another source") : tr("No room for another application source")) + "\n" + tip;
        else tip += std::string("\n") + (peak < 0.0f                              ? tr("Audio activity is unavailable")
                                           : program_sounding(mixer.sessions, exe) ? tr("Making sound now")
                                                                                   : tr("No sound right now"));
        tooltip_rect(min, ImVec2(min.x + row_w, min.y + row_h), tip);
      }
      if (pressed) {
        Json latest = audio_sources_of(store.config);
        if (replace) {
          Json fields = Json::object();
          fields.set("exe", Json(window["exe"].as_string()));
          fields.set("window", Json(window["id"].as_string()));
          fields.set("legacy_blocked", Json(false));
          const std::string label = window["name"].as_string();
          fields.set("name", Json(label.empty() ? audio_source_default_english("app", window["exe"].as_string()) : label));
          set_live_sources(env, audio_sources_with_fields(latest, mixer.pick_replace_id, fields));
        } else if (audio_source_add_block_reason(latest, "app", window["exe"].as_string()).empty()) {
          set_live_sources(env, audio_sources_with_entry(latest, audio_source_make_app(audio_source_mint_id(latest), window)));
        }
        mixer.pick = false;
        mixer.pick_replace_id.clear();
      }
      ImGui::PopID();
      ++drawn;
    }
    if (drawn == 0) {
      text(fonts().small, pal().faint,
           mixer.order.empty() ? per_system(tr("No application windows found. Open the app, then refresh."),
                                            tr("No apps found. Play sound in an app, then refresh."))
                               : tr("No app matches that search."));
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleVar(2);
  if (note_h > 0.0f) {
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + px(30) + list_h + note_gap));
    text_wrapped(fonts().small, structural_blocked ? pal().danger : pal().muted, note, width);
  }
}

// One member of the Other lane: its own level, mute and exclude. Everything is written by the
// executable, so a lane that comes and goes never moves an edit onto another program. In the group layout
// the member comes from the Desktop lane and its preference key can be "windows-sounds", so the key and
// the row's own menu edit that key instead of an executable.
// The Desktop group's level: its bus is a scene and libobs meters no composite source, so it reads its apps'
// session peaks, as the app lanes do. -1 when not in the group layout.
float desktop_group_peak(const Json& audio_status, const Json& sessions) {
  if (!audio_status["auto"]["group"].as_bool(false)) return -1.0f;
  float peak = 0.0f;
  for (const Json& lane : audio_status["auto"]["lanes"].items()) {
    if (lane["track"].as_int(0) != 3) continue;
    for (const Json& app : lane["apps"].items()) {
      const std::string exe = app["exe"].as_string();
      if (!exe.empty()) peak = std::max(peak, program_peak(sessions, exe));
    }
  }
  return std::clamp(peak, 0.0f, 1.0f);
}

void other_member_row(ViewEnv& env, const Json& member, float width, bool group = false) {
  const std::string exe = member["exe"].as_string();
  const std::string key = group ? (member["key"].as_string().empty() ? audio_exe_key(exe) : member["key"].as_string())
                                : exe;
  const std::string name = group ? (member["name"].as_string().empty() ? program_name(exe) : member["name"].as_string())
                                 : program_name(exe);
  const Json prefs = env.store.config["audio_app_prefs"];
  const double volume = audio_member_volume(prefs, key);
  const bool muted = audio_member_muted(prefs, key);
  const bool failed = member["state"].as_string() == "failed";
  ImGui::PushID(key.c_str());
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float row_h = px(26), cy = pos.y + row_h / 2;
  const float name_min = pos.x + px(2), name_w = px(122);
  ImGui::SetCursorScreenPos(ImVec2(name_min, cy - fonts().small->LegacySize / 2));
  text_ellipsis(fonts().small, muted ? pal().faint : pal().ink, name, name_w);
  if (ImGui::IsMouseHoveringRect(ImVec2(name_min, pos.y), ImVec2(name_min + name_w, pos.y + row_h)) &&
      !ImGui::IsAnyItemActive()) {
    strip_hint(name + (exe.empty() ? "" : "\n" + exe) + "\n" +
               (failed ? std::string(tr("Audio capture failed")) : muted ? std::string(tr("Muted"))
                                                                     : group ? std::string(tr("Played through the Sound track"))
                                                                             : std::string(tr("Played through the Other audio track"))) +
               "\n" + trf("Volume {n}%", {{"n", std::to_string(static_cast<int>(std::lround(volume * 100)))}}));
  }
  int percent = static_cast<int>(std::lround(volume * 100.0));
  // The group row has three icons at its right (menu, mute, remove): the slider stops before them.
  const float slider_w = group ? std::max(px(48), std::min(px(96), width - px(132) - px(72))) : px(96), item_h = px(18);
  ImGui::SetCursorScreenPos(ImVec2(pos.x + px(132), cy - item_h / 2));
  const bool volume_released = slider_commit("##membervolume", percent, 0, 100, "%d%%", unpx(slider_w));
  if (ImGui::IsItemHovered()) {
    env.panel.live.audio_hover = true;
    env.panel.live.mixer.activity_at = env.now_ms;
  }
  tooltip(trf("{name} volume: {n}%", {{"name", name}, {"n", std::to_string(static_cast<int>(std::lround(volume * 100)))}}));
  if (volume_released) set_audio_prefs(env, key, audio_volume_field(percent / 100.0));
  float ix = pos.x + width - px(20);
  const float iy = pos.y + (row_h - px(20)) / 2;
  ImGui::SetCursorScreenPos(ImVec2(ix, iy));
  if (icon_button("##memberexclude", "close", group ? tr("Don't record") : tr("Exclude this app: stop capturing it until you restore it"), false, 20,
                  11, true)) {
    set_audio_prefs(env, key, audio_excluded_field(true));
  }
  ix -= px(22);
  ImGui::SetCursorScreenPos(ImVec2(ix, iy));
  if (icon_button("##membermute", muted ? "speakerOff" : "speaker", muted ? tr("Unmute") : tr("Mute"), !muted, 20, 11)) {
    set_audio_prefs(env, key, audio_muted_field(!muted));
  }
  if (group) {
    ix -= px(22);
    ImGui::SetCursorScreenPos(ImVec2(ix, iy));
    if (icon_button("##membermenu", "dots", tr("More"), false, 20, 11)) ImGui::OpenPopup("##membermenu");
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8), px(6)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().surface);
    ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
    if (ImGui::BeginPopup("##membermenu")) {
      const bool game = member["game"].as_bool(false);
      const bool capturable = member["capturable"].as_bool(true);
      const std::string note = tr_message(member["note"].as_string());
      const bool pinned = prefs[key]["pinned"].as_bool(false);
      const std::string replace = game ? std::string() : audio_own_holder(prefs, key);
      const std::string move_tip = !capturable ? (note.empty() ? std::string(tr("Can't have its own track")) : note)
                                  : !replace.empty() ? trf("Replaces {replace}", {{"replace", replace}})
                                                     : std::string();
      const std::string move_label = std::string(game ? tr("Game track") : tr("Own track")) + "##membermove";
      if (button(move_label.c_str(), Variant::ghost, nullptr, !capturable, 170, 28)) {
        const Json latest = env.store.config["audio_app_prefs"];
        env.store.set_config(audio_move_out_patch(latest, key, game));
        ImGui::CloseCurrentPopup();
      }
      if (!move_tip.empty()) tooltip(move_tip);
      if (key != kWindowsSoundsKey) {
        const std::string pin_label = std::string(pinned ? tr("Unpin") : tr("Pin")) + "##memberpin";
        if (button(pin_label.c_str(), Variant::ghost, nullptr, false, 170, 28)) {
          env.store.set_config(audio_pin_patch(key, !pinned));
          ImGui::CloseCurrentPopup();
        }
        tooltip(tr("Keep listed when closed"));
      }
      if (button(tr("Don't record##memberremove"), Variant::ghost, nullptr, false, 170, 28)) {
        env.store.set_config(audio_remove_patch(key));
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
  }
  // Close the layout at the row's own foot: ImGui 1.92 wants an item after a placed cursor.
  ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + row_h));
  ImGui::Dummy(ImVec2(0, 0));
  ImGui::PopID();
}

// The dynamic lanes of the one Automatic applications source: the engine-reported app lanes and Other
// group, their existing per-program preferences, the Other members, uncaptured warnings and excluded restore.
void draw_auto_mixer(ViewEnv& env, float width) {
  UiStore& store = env.store;
  const Json& config = store.config;
  const Json& status = store.status;
  const Json sources = audio_sources_of(config);
  const Json& audio_status = status["audio"];
  const bool group = audio_status["auto"]["group"].as_bool(false);
  const Json* auto_source = nullptr;
  if (!group) {
    for (const Json& source : sources.items()) {
      if (audio_source_kind(source) == "auto") {
        auto_source = &source;
        break;
      }
    }
    if (!auto_source || !audio_source_enabled(*auto_source)) return;
  }

  const Json& lanes = audio_lanes_of(audio_status);
  const Json prefs = config["audio_app_prefs"];
  LiveStrip& live = env.panel.live;
  AudioMixerState& mixer = live.mixer;
  const bool capturing = store.buffer_on() || status["recording"].as_bool();
  const bool recorded = audio_lanes_recorded(true, audio_status["recorded"].as_bool(true), capturing);
  const AutoAudioState state = audio_auto_state(audio_status, capturing);
  const ImVec2 start = ImGui::GetCursorScreenPos();
  float y = start.y;

  const bool frozen = env.now_ms - mixer.activity_at < 1500;
  std::vector<Json> app_lanes;
  Json other = Json::object();
  bool has_other = false;
  if (group) {
    // Group layout: track 3 is the Desktop lane (its members fold below), tracks 4 and 5 are app strips.
    for (const Json& lane : lanes.items()) {
      const int track = static_cast<int>(lane["track"].as_int(0));
      if (track == 3) {
        other = lane;
        has_other = true;
      } else if (track == 4 || track == 5 || track > 6) {
        app_lanes.push_back(lane);
      }
    }
    std::sort(app_lanes.begin(), app_lanes.end(), [](const Json& left, const Json& right) {
      return left["track"].as_int() < right["track"].as_int();
    });
  } else {
    // The lanes' order, frozen while a hand is in the mixer: a stream that starts cannot move the row under
    // the pointer. Keys are executable keys, never positions.
    std::vector<std::string> keys;
    for (const Json& lane : lanes.items()) keys.push_back(audio_lane_key(lane));
    mixer.lane_order = audio_stable_order(mixer.lane_order, keys, frozen);
    for (const std::string& key : mixer.lane_order) {
      Json lane;
      if (!auto_lane(audio_status, key, lane)) continue;
      if (audio_lane_other(lane)) {
        other = lane;
        has_other = true;
      } else if (app_lanes.size() < 3) {
        app_lanes.push_back(lane);
      }
    }
  }
  const Json& members = other["apps"];
  const bool has_members = has_other && !members.items().empty();

  if (!group) {
    // Everything below belongs to the Auto source: a hairline and its name say so, lanes or not.
    const std::string caption = trf("{source} \xC2\xB7 apps it found", {{"source", audio_source_display_name(*auto_source)}});
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float cap_w = text_width(fonts().small, caption);
    const float cap_mid = y + fonts().small->LegacySize / 2;
    put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(start.x, y), pal().muted, caption.c_str());
    draw->AddLine(ImVec2(start.x + cap_w + px(8), cap_mid), ImVec2(start.x + width, cap_mid), pal().line);
    y += fonts().small->LegacySize + px(10);
  }
  if (state != AutoAudioState::active) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    text_wrapped(fonts().small, pal().faint, audio_auto_line(state), width);
    y = ImGui::GetCursorScreenPos().y + px(6);
  }
  const bool draw_other = has_other && !group;
  const size_t total_lanes = app_lanes.size() + (draw_other ? 1u : 0u);
  if (total_lanes > 0) {
    const float strip_w = px(kMixerStripWidth), strip_h = px(kMixerStripHeight), gap = px(kMixerChannelGap);
    const float max_by_width = std::floor((width + gap) / (strip_w + gap));
    const size_t max_cols = static_cast<size_t>(std::max(1.0f, std::min(5.0f, max_by_width)));
    const size_t cols = audio_mixer_columns(total_lanes, max_cols);
    const size_t rows = audio_mixer_rows(total_lanes, cols);
    // Laid on the full grid's columns, from its left edge, so a lone app lines up under the sources.
    const float full_w = max_cols * strip_w + (max_cols - 1) * gap;
    const float x0 = start.x + std::max(0.0f, (width - full_w) * 0.5f);
    size_t index = 0;
    for (const Json& lane : app_lanes) {
      const std::string exe = lane["exe"].as_string();
      std::string pref = exe;
      if (pref.empty() && !lane["apps"].items().empty()) pref = lane["apps"].items()[0]["key"].as_string();
      StripView strip;
      strip.id = "lane" + audio_exe_key(pref);
      strip.name = audio_lane_title(lane);
      strip.volume = static_cast<float>(lane_volume(config, lane));
      strip.level = std::clamp(program_peak(mixer.sessions, exe), 0.0f, 1.0f);
      strip.muted = lane_muted(config, lane);
      strip.tip = lane_state_text(lane, capturing) + lane_marks(strip.muted);
      strip.state = audio_strip_state(true, strip.muted, recorded, lane["state"].as_string(), capturing);
      strip.pref_exe = pref;
      if (group) {
        const int track = static_cast<int>(lane["track"].as_int(0));
        strip.back = track == 4 || track == 5 || track > 6;
        strip.game = track == 4;
      }
      ImGui::SetCursorScreenPos(ImVec2(x0 + (index % cols) * (strip_w + gap),
                                       y + (index / cols) * (strip_h + px(kMixerChannelGap))));
      expanded_strip(env, strip, strip_w, strip_h);
      ++index;
    }
    if (draw_other) {
      StripView strip;
      strip.id = "otheraudio";
      strip.name = tr("Other");
      strip.volume = static_cast<float>(audio_other_volume(config));
      strip.muted = audio_other_muted(config);
      strip.other_group = true;
      strip.tip = tr("Apps without a track of their own share this one.\nOpen its list to set each app's level.");
      strip.state = audio_strip_state(true, strip.muted, recorded, other["state"].as_string("connected"), capturing);
      ImGui::SetCursorScreenPos(ImVec2(x0 + (index % cols) * (strip_w + gap),
                                       y + (index / cols) * (strip_h + px(kMixerChannelGap))));
      expanded_strip(env, strip, strip_w, strip_h);
    }
    y += rows * strip_h + (rows - 1) * px(kMixerChannelGap) + px(kMixerGap + 4);
  }

  // Programs the engine could not capture: named, with the reason. Without this the mixer would draw only its
  // lanes and read as if every program is being recorded.
  const size_t uncaptured = audio_uncaptured_total(audio_status);
  const std::vector<AutoWarning> warnings = audio_uncaptured_warnings(audio_status, 3);
  const std::vector<std::string> excluded = audio_excluded(prefs);
  if (uncaptured > 0) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    text(fonts().strong, pal().danger, tr("NOT RECORDED"));
    y += px(kAutoWarningLine);
    for (const AutoWarning& warning : warnings) {
      ImGui::SetCursorScreenPos(ImVec2(start.x, y));
      text_ellipsis(fonts().small, pal().danger, warning.name + ": " + warning.reason, width);
      if (ImGui::IsMouseHoveringRect(ImVec2(start.x, y), ImVec2(start.x + width, y + px(kAutoWarningLine))) &&
          !ImGui::IsAnyItemActive()) {
        strip_hint(warning.name + "\n" + warning.reason);
      }
      y += px(kAutoWarningLine);
    }
    if (uncaptured > warnings.size()) {
      ImGui::SetCursorScreenPos(ImVec2(start.x, y));
      text_ellipsis(fonts().small, pal().muted,
                    trn("+{n} more app is not recorded", "+{n} more apps are not recorded", static_cast<int64_t>(uncaptured - warnings.size())), width);
      y += px(kAutoWarningLine);
    }
    y += px(4);
  }
  if (has_members) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    const float head_h = px(24);
    const bool pressed = ImGui::InvisibleButton("##otherapps", ImVec2(width, head_h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = item_focus_visible();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (hovered || focused) draw->AddRectFilled(ImVec2(start.x, y), ImVec2(start.x + width, y + head_h), pal().raised);
    draw_focus_ring(draw, ImVec2(start.x, y), ImVec2(start.x + width, y + head_h), focused);
    draw_icon(draw, mixer.other_open ? "chevronDown" : "chevronRight",
              ImVec2(start.x + px(2), y + (head_h - px(12)) / 2), px(12), pal().muted, 1.5f);
    put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(start.x + px(18), y + (head_h - fonts().strong->LegacySize) / 2),
                  pal().ink, group ? tr("APPS IN SOUND") : tr("OTHER APPS"));
    const std::string count = std::to_string(members.items().size());
    const float count_w = text_width(fonts().small, count);
    put_text(draw, fonts().small, fonts().small->LegacySize,
                  ImVec2(start.x + width - px(8) - count_w, y + (head_h - fonts().small->LegacySize) / 2), pal().muted,
                  count.c_str());
    tooltip(group ? tr("Apps in Sound play on its track. Set each app's level here.")
                  : tr("Apps without a track of their own share one editable track. Set each app's level here."));
    if (pressed) mixer.other_open = !mixer.other_open;
    y += head_h + px(2);
    if (mixer.other_open) {
      const auto member_key = [](const Json& member) {
        const std::string key = member["key"].as_string();
        return key.empty() ? audio_exe_key(member["exe"].as_string()) : key;
      };
      std::vector<std::string> current;
      for (const Json& member : members.items()) current.push_back(member_key(member));
      mixer.member_order = audio_stable_order(mixer.member_order, current, frozen);
      const int rows = static_cast<int>(mixer.member_order.size());
      const float list_h = std::min(rows, 4) * px(29) + px(4);
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, px(3)));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, px(2)));
      ImGui::BeginChild("##othermembers", ImVec2(width, list_h), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollWithMouse);
      wheel_owner_rect(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x,
                                                       ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
      ImGuiListClipper clipper;
      clipper.Begin(rows, px(29));
      while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
          const std::string& key = mixer.member_order[static_cast<size_t>(i)];
          for (const Json& member : members.items()) {
            if (member_key(member) != key) continue;
            other_member_row(env, member, width, group);
            break;
          }
        }
      }
      ImGui::EndChild();
      ImGui::PopStyleVar(2);
      y += list_h + px(4);
    }
  } else if (has_other) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    text_ellipsis(fonts().small, pal().muted,
                  group ? tr("Apps appear here when they play sound") : tr("Other apps appear here when they play sound"),
                  width);
    y += px(20);
  }
  if (!excluded.empty()) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    const std::string label =
        group ? trn("Record again: {n} removed app", "Record again: {n} removed apps", static_cast<int64_t>(excluded.size()))
              : trn("Restore {n} excluded app", "Restore {n} excluded apps", static_cast<int64_t>(excluded.size()));
    if (button(label.c_str(), Variant::ghost, "undo", false, 0, 24)) store.set_config(audio_restore_excluded_patch(prefs));
    std::string names;
    for (const std::string& exe : excluded) names += (names.empty() ? "" : "\n") + program_name(exe);
    tooltip(std::string(tr("Bring these apps back:")) + "\n" + names);
    y += px(26);
  }
  if (audio_status["auto"]["performance_override"].as_bool()) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    text_wrapped(fonts().small, pal().muted,
                 tr("Performance mode is on: app audio is recorded as one mix until it ends. Its lanes return after."),
                 width);
    y = ImGui::GetCursorScreenPos().y + px(4);
  }
  ImGui::SetCursorScreenPos(ImVec2(start.x, y));
  ImGui::Dummy(ImVec2(0, 0));
}

void draw_audio_source_add_popup_live(ViewEnv& env, const std::string& lock_reason) {
  UiStore& store = env.store;
  AudioMixerState& mixer = env.panel.live.mixer;
  const Json latest = audio_sources_of(store.config);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(10), px(8)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().surface);
  ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
  if (ImGui::BeginPopup("##livesourceadd")) {
    if (store.status["audio"]["auto"]["group"].as_bool(false)) {
      const std::string block = !lock_reason.empty() ? lock_reason : audio_source_add_block_reason(latest, "input");
      if (button(tr("Microphone##livesourcekindinput"), Variant::ghost, nullptr, !block.empty(), 250, 30)) {
        add_live_source(env, "input");
        mixer.add_kind.clear();
        ImGui::CloseCurrentPopup();
      }
      if (!block.empty()) tooltip(block);
    } else {
    const std::string kind = mixer.add_kind;
    if (kind == "output" || kind == "input") {
      ensure_live_devices(env);
      text(fonts().strong, pal().ink, kind == "output" ? tr("ADD OUTPUT DEVICE") : tr("ADD INPUT DEVICE"));
      const AudioOutputList choices = kind == "output" ? audio_output_choices(env.panel.devices, "", true)
                                                       : audio_input_choices(env.panel.devices, "", true);
      int picked = choices.selected;
      const std::string block = lock_reason.empty() ? audio_source_add_block_reason(latest, kind) : lock_reason;
      std::vector<bool> unavailable = choices.unavailable;
      if (block.empty()) {
        for (size_t i = 0; i < choices.ids.size(); ++i) {
          if (!unavailable[i] && !choices.ids[i].empty() &&
              !audio_source_device_duplicate_reason(latest, kind, choices.ids[i]).empty())
            unavailable[i] = true;
        }
      }
      const bool changed = select("##newlivedevice", choices.labels, picked, 240, !block.empty(), {}, false, {},
                                  false, unavailable);
      ImGui::SameLine(0, px(6));
      if (icon_button("##newlivedevicerefresh", "refresh",
                      env.panel.devices_loading ? tr("Reading the devices\xE2\x80\xA6") : tr("Refresh audio devices"),
                      env.panel.devices_loading, 26, 13))
        refresh_live_devices(env);
      if (changed) {
        if (picked > 0 && static_cast<size_t>(picked) < choices.ids.size() &&
            !unavailable[static_cast<size_t>(picked)]) {
          const std::string label = choices.labels[static_cast<size_t>(picked)];
          const std::string candidate = audio_source_add_block_reason(
              latest, kind, choices.ids[static_cast<size_t>(picked)]);
          if (!candidate.empty()) {
            store.toast(UiToast::error, tr("Source not added"), candidate);
          } else {
            add_live_source(env, kind, choices.ids[static_cast<size_t>(picked)],
                            label == tr(kSystemDefaultDevice) ? std::string() : label);
            mixer.add_kind.clear();
            ImGui::CloseCurrentPopup();
          }
        }
      } else if (button(tr("Cancel##newlivesourcecancel"), Variant::ghost, "close", false, 0, 28)) {
        mixer.add_kind.clear();
        ImGui::CloseCurrentPopup();
      }
      if (!block.empty()) tooltip(block);
    } else {
      for (const std::string& option : audio_source_menu_kinds()) {
        const std::string block = !lock_reason.empty() ? lock_reason : audio_source_add_block_reason(latest, option);
        const std::string label = audio_source_kind_label(option) + "##livesourcekind" + option;
        if (button(label.c_str(), Variant::ghost, nullptr, !block.empty(), 250, 30)) {
          if (option == "output" || option == "input") {
            mixer.add_kind = option;
            ensure_live_devices(env);
          } else if (option == "app") {
            mixer.pick = true;
            mixer.pick_replace_id.clear();
            mixer.search.clear();
            mixer.first = mixer.programs.is_null();
            mixer.add_kind.clear();
            ImGui::CloseCurrentPopup();
          } else {
            add_live_source(env, option);
            mixer.add_kind.clear();
            ImGui::CloseCurrentPopup();
          }
        }
        if (!block.empty()) tooltip(block);
      }
    }
    }
    ImGui::EndPopup();
  }
  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar();
}

// The expanded mixer's own window: wider than the pane, anchored above it, inside the panel. It is an ImGui
// popup, so an outside click and Escape close it without inventing a second window or a modal. The same
// source list drives Settings: sources wrap into compact rows, and the popup scrolls when they outgrow it.
void draw_audio_mixer(ViewEnv& env, float width, float height) {
  LiveStrip& live = env.panel.live;
  AudioMixerState& mixer = live.mixer;
  UiStore& store = env.store;
  const Json& config = store.config;
  const Json sources = audio_sources_of(config);
  if (mixer.pick) {
    draw_audio_picker(env, sources, width, height);
    return;
  }
  const Json& status = store.status;
  const Json& audio_status = status["audio"];
  const bool group_mode = audio_status["auto"]["group"].as_bool(false);
  const std::string lock_reason = audio_sources_change_block_reason(status, store.connected);
  const bool structural_blocked = !lock_reason.empty();
  const float strip_w = px(kMixerStripWidth), strip_h = px(kMixerStripHeight), gap = px(kMixerChannelGap);
  const float max_by_width = std::floor((width + gap) / (strip_w + gap));
  const size_t max_cols = static_cast<size_t>(std::max(1.0f, std::min(5.0f, max_by_width)));
  const bool show_add_cell =
      group_mode ? audio_source_add_block_reason(sources, "input").empty() : audio_sources_any_addable(sources);
  const size_t item_count = sources.items().size() + (show_add_cell ? 1 : 0);
  const size_t cols = audio_mixer_columns(item_count, max_cols);
  const size_t rows = audio_mixer_rows(item_count, cols);
  const float total_w = cols * strip_w + (cols - 1) * gap;
  const ImVec2 start = ImGui::GetCursorScreenPos();
  const float grid_x = start.x + std::max(0.0f, (width - total_w) * 0.5f);
  // Microphones lead, under their own caption, so a voice never reads as one more program.
  const std::vector<const Json*> ordered = audio_sources_voice_first(sources);
  size_t voices = 0;
  while (voices < ordered.size() && audio_source_kind(*ordered[voices]) == "input") ++voices;
  const float caption_h = voices > 0 ? fonts().small->LegacySize + px(12) : 0.0f;
  const float grid_top = start.y + caption_h;
  const float grid_bottom = grid_top + (rows ? rows * strip_h + (rows - 1) * px(kMixerChannelGap) : 0.0f);
  if (voices > 0) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float cap_mid = start.y + fonts().small->LegacySize / 2;
    const auto caption = [&](const char* label, float x0, float x1) {
      const float label_w = text_width(fonts().small, label);
      put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(x0, start.y), pal().muted, label);
      if (x1 > x0 + label_w + px(8)) draw->AddLine(ImVec2(x0 + label_w + px(8), cap_mid), ImVec2(x1, cap_mid), pal().line);
    };
    const size_t voice_cols = std::min(voices, cols);
    const float voice_end = grid_x + voice_cols * strip_w + (voice_cols - 1) * gap;
    caption(tr("VOICE"), grid_x, voice_end);
    if (voices < cols) caption(tr("SOUND"), voice_end + gap, start.x + width);
  }
  size_t placed = 0;
  const auto next_cell = [&]() {
    const size_t index = placed++;
    ImGui::SetCursorScreenPos(ImVec2(grid_x + (index % cols) * (strip_w + gap),
                                     grid_top + (index / cols) * (strip_h + px(kMixerChannelGap))));
  };
  for (const Json* entry : ordered) {
    const Json& source = *entry;
    const std::string kind = audio_source_kind(source);
    const AudioSourceState state = audio_source_state_for(audio_status, source);
    StripView strip;
    strip.id = audio_source_id(source);
    strip.name = audio_source_display_name(source);
    strip.state = source_strip_state(state);
    strip.icon_on = kind == "input" ? "mic" : "speaker";
    strip.icon_off = kind == "input" ? "micOff" : "speakerOff";
    strip.input = kind == "input";
    strip.volume = static_cast<float>(audio_source_volume(source));
    strip.level = audio_source_level_from_db(state.level_db);
    if (kind == "desktop" && group_mode) strip.level = desktop_group_peak(audio_status, mixer.sessions);
    strip.enabled = audio_source_enabled(source);
    strip.muted = audio_source_muted(source);
    strip.tip = audio_source_state_line(state);
    strip.attention = audio_source_needs_attention(state);
    if (kind == "input") strip.gate = audio_source_level_from_db(audio_source_threshold_db(source));
    strip.source_id = audio_source_id(source);
    strip.source_kind = kind;
    strip.structural_block = lock_reason;
    next_cell();
    expanded_strip(env, strip, strip_w, strip_h);
  }
  bool open_source_add = false;
  if (show_add_cell) {
    next_cell();
    const ImVec2 cell_min = ImGui::GetCursorScreenPos();
    const ImVec2 a(cell_min.x - px(4), cell_min.y - px(6)), b(cell_min.x + strip_w + px(4), cell_min.y + strip_h + px(4));
    ImGui::BeginDisabled(structural_blocked);
    const bool pressed = ImGui::InvisibleButton("##mixersourceadd", ImVec2(strip_w, strip_h), ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    const bool focused = item_focus_visible() && !structural_blocked;
    const float hover = anim_item((hovered || focused) && !structural_blocked ? 1.0f : 0.0f, kRateHover);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (hover > 0.0f) draw->AddRectFilled(a, b, mix(pal().surface, pal().raised, hover));
    draw_focus_ring(draw, a, b, focused);
    const ImU32 edge = mix(pal().line, pal().line_strong, hover);
    const float dash = px(4);
    for (float t = a.x; t < b.x; t += dash * 2) {
      draw->AddLine(ImVec2(t, a.y + 0.5f), ImVec2(std::min(t + dash, b.x), a.y + 0.5f), edge);
      draw->AddLine(ImVec2(t, b.y - 0.5f), ImVec2(std::min(t + dash, b.x), b.y - 0.5f), edge);
    }
    for (float t = a.y; t < b.y; t += dash * 2) {
      draw->AddLine(ImVec2(a.x + 0.5f, t), ImVec2(a.x + 0.5f, std::min(t + dash, b.y)), edge);
      draw->AddLine(ImVec2(b.x - 0.5f, t), ImVec2(b.x - 0.5f, std::min(t + dash, b.y)), edge);
    }
    const ImU32 ink = structural_blocked ? pal().faint : mix(pal().muted, pal().accent, hover);
    const float glyph = px(16), mid_y = cell_min.y + strip_h / 2;
    draw_icon(draw, "plus", ImVec2(cell_min.x + (strip_w - glyph) / 2, mid_y - glyph - px(6)), glyph, ink);
    const char* add_label = group_mode ? tr("ADD MIC") : tr("ADD SOURCE");
    put_text(draw, fonts().strong, fonts().strong->LegacySize,
                  ImVec2(cell_min.x + (strip_w - text_width(fonts().strong, add_label)) / 2, mid_y + px(2)), ink, add_label);
    tooltip(structural_blocked ? lock_reason
                               : group_mode ? tr("Add a microphone.")
                                            : tr("Add an output, input, application, current game or Automatic applications source."));
    if (pressed && !structural_blocked) open_source_add = true;
  }

  ImGui::SetCursorScreenPos(ImVec2(start.x, grid_bottom + (rows ? px(kMixerGap + 8) : 0.0f)));
  draw_auto_mixer(env, width);
  float y = ImGui::GetCursorScreenPos().y;
  if (sources.items().empty()) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    text_wrapped(fonts().small, pal().muted, tr("No audio sources yet. Use ADD SOURCE to add sound to the recording."), width);
    y = ImGui::GetCursorScreenPos().y + px(4);
  }
  if (performance_one_track(status, store.config)) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y));
    text_wrapped(fonts().small, pal().muted, tr("Performance mode is on: it records one mixed track until it ends."), width);
    y = ImGui::GetCursorScreenPos().y + px(4);
  }
  if (structural_blocked) {
    ImGui::SetCursorScreenPos(ImVec2(start.x, y + px(2)));
    text_wrapped(fonts().small, pal().danger, lock_reason, width);
    y = ImGui::GetCursorScreenPos().y;
  }
  if (open_source_add) {
    if (group_mode) {
      if (audio_source_add_block_reason(sources, "input").empty()) add_live_source(env, "input");
    } else {
      mixer.add_kind.clear();
      ImGui::OpenPopup("##livesourceadd");
    }
  }
  draw_audio_source_add_popup_live(env, lock_reason);
  // Last, an item: a child that ends on a placed cursor is an ImGui error (at 150% the place is between two pixels).
  ImGui::SetCursorScreenPos(ImVec2(start.x, y));
  ImGui::Dummy(ImVec2(0, 0));
}

// A section caption: its name and a hairline. An optional plus at the far right is the section's one add; true when it
// was pressed.
bool audio_caption(const char* id, const char* label, float width, const std::string& add_tip = {}, bool add_disabled = false,
                   const char* add_icon = "plus", const char* note = nullptr) {
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const float h = px(18), mid = at.y + h / 2;
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float font = fonts().small->LegacySize;
  const float add_w = add_tip.empty() ? 0.0f : px(22);
  const float label_w = text_width(fonts().small, label);
  put_text(draw, fonts().small, font, ImVec2(at.x, mid - font / 2), pal().muted, label);
  // A faint word at the right end says what the group means (one shared track, one track each), when it fits.
  if (note && label_w + text_width(fonts().small, note) + add_w + px(24) > width) note = nullptr;
  const float note_w = note ? text_width(fonts().small, note) + px(8) : 0.0f;
  if (note) put_text(draw, fonts().small, font, ImVec2(at.x + width - add_w - note_w + px(8), mid - font / 2), pal().faint, note);
  const float line_x0 = at.x + label_w + px(8), line_x1 = at.x + width - add_w - note_w;
  if (line_x1 > line_x0) draw->AddLine(ImVec2(line_x0, mid), ImVec2(line_x1, mid), pal().line);
  bool pressed = false;
  if (!add_tip.empty()) {
    ImGui::SetCursorScreenPos(ImVec2(at.x + width - px(20), mid - px(10)));
    ImGui::PushID(id);
    if (add_disabled) {
      draw_icon(draw, add_icon, ImVec2(at.x + width - px(16), mid - px(6)), px(12), pal().faint, 1.5f);
      ImGui::Dummy(ImVec2(px(20), px(20)));
      tooltip(add_tip);
    } else {
      pressed = icon_button("##add", add_icon, add_tip, false, 20, 12);
    }
    ImGui::PopID();
  }
  ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + h));
  ImGui::Dummy(ImVec2(0, 0));
  return pressed;
}

// The pane's border says what audio is doing. A clip's track count is not shown: unused tracks are still written.
// The group pane's device faders sit beside the scrollable app list. Each app can move between Desktop and its own track.
void draw_audio_group_body(ViewEnv& env, float width) {
  UiStore& store = env.store;
  const Json& config = store.config;
  const Json& status = store.status;
  const Json& audio_status = status["audio"];
  const Json sources = audio_sources_of(config);
  const Json prefs = config["audio_app_prefs"];
  AudioMixerState& mixer = env.panel.live.mixer;
  const bool capturing = store.buffer_on() || status["recording"].as_bool();
  const bool recorded = audio_lanes_recorded(true, audio_status["recorded"].as_bool(true), capturing);
  const std::string lock_reason = audio_sources_change_block_reason(status, store.connected);
  // An app given its own track stays listed there even when it is not open (shown dim), so a press never makes it vanish.
  const std::vector<GroupAppRow> rows = audio_group_rows(audio_status, prefs, sources);

  const auto source_strip = [&](const Json& source) {
    const std::string kind = audio_source_kind(source);
    const AudioSourceState state = audio_source_state_for(audio_status, source);
    StripView strip;
    strip.id = audio_source_id(source);
    strip.name = audio_source_display_name(source);
    strip.state = source_strip_state(state);
    strip.icon_on = kind == "input" ? "mic" : "speaker";
    strip.icon_off = kind == "input" ? "micOff" : "speakerOff";
    strip.input = kind == "input";
    strip.volume = static_cast<float>(audio_source_volume(source));
    strip.level = kind == "desktop" ? desktop_group_peak(audio_status, mixer.sessions) : audio_source_level_from_db(state.level_db);
    strip.enabled = audio_source_enabled(source);
    strip.muted = audio_source_muted(source);
    strip.tip = audio_source_state_line(state);
    strip.attention = audio_source_needs_attention(state);
    if (kind == "input") strip.gate = audio_source_level_from_db(audio_source_threshold_db(source));
    strip.source_id = strip.id;
    strip.source_kind = kind;
    strip.structural_block = lock_reason;
    strip.compact = true;
    if (kind == "input" || kind == "desktop") {
      strip.header = kind == "input" ? tr("Mic") : tr("Out");
      strip.device_pick = true;
      strip.device_id = audio_source_device_id(source);
      strip.device_line = audio_device_line(env.panel.devices, kind == "input", strip.device_id);
      strip.extras = audio_extra_sources(sources, strip.id, kind == "input" ? "input" : "output");
    }
    return strip;
  };
  ensure_live_devices(env);
  // Keep the device faders beside the app list. Extra devices live in Audio settings.
  // The one shown is the first switched on, so its fader always moves something that records.
  const auto primary = [&](const char* kind) -> const Json* {
    const Json* first = nullptr;
    for (const Json& source : sources.items()) {
      if (audio_source_kind(source) != kind) continue;
      if (audio_source_enabled(source)) return &source;
      if (!first) first = &source;
    }
    return first;
  };
  std::vector<StripView> masters;
  if (const Json* mic = primary("input")) masters.push_back(source_strip(*mic));
  const bool no_mic = masters.empty();
  if (const Json* desktop = primary("desktop")) masters.push_back(source_strip(*desktop));
  std::vector<const GroupAppRow*> in_desktop;
  const GroupAppRow* game_slot = nullptr;
  const GroupAppRow* app_slot = nullptr;
  std::vector<const GroupAppRow*> more_apart;  // apps kept apart past track 6 (Linux)
  bool game_in_desktop = false;
  for (const GroupAppRow& row : rows) {
    if (row.track == 4) game_slot = &row;
    if (row.track == 5) app_slot = &row;
    if (row.track > 6) more_apart.push_back(&row);
    if (row.track == 3) {
      in_desktop.push_back(&row);
      game_in_desktop = game_in_desktop || row.game;
    }
  }

  // Only faults and limits sit under the pane, pinned, so the list's scroll never cuts them.
  const std::vector<std::string> excluded = audio_excluded(prefs);
  const size_t uncaptured = audio_uncaptured_total(audio_status);
  const bool performance = audio_status["auto"]["performance_override"].as_bool() || performance_one_track(status, env.store.config);
  const bool unsupported = audio_status["auto"]["unsupported"].as_bool();
  const float footer = (uncaptured > 0 || unsupported ? px(28) : 0.0f) + (performance ? px(20) : 0.0f);
  const float body_h = std::max(px(110), ImGui::GetContentRegionAvail().y - footer);
  const ImVec2 origin = ImGui::GetCursorScreenPos();

  const float master_w = px(40), master_gap = px(4);
  const size_t columns = masters.size() + (no_mic ? 1 : 0);
  const float masters_w = columns * master_w + (columns > 1 ? (columns - 1) * master_gap : 0.0f);
  const std::string mic_block = !lock_reason.empty() ? lock_reason : audio_source_add_block_reason(sources, "input");
  float mx = origin.x;
  if (no_mic) {
    // No microphone: the empty column says so, and a press adds one.
    ImGui::SetCursorScreenPos(ImVec2(mx, origin.y));
    ImGui::PushID("addmic");
    ImGui::BeginDisabled(!mic_block.empty());
    const bool pressed = ImGui::InvisibleButton("##addmic", ImVec2(master_w, body_h), ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    const bool hovered = (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || item_focus_visible()) && mic_block.empty();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw_focus_ring(draw, origin, ImVec2(mx + master_w, origin.y + body_h), ImGui::IsItemFocused() && mic_block.empty());
    const ImU32 ink = hovered ? pal().accent : pal().faint;
    const float mid = origin.y + body_h / 2;
    draw_icon(draw, "mic", ImVec2(mx + (master_w - px(16)) / 2, mid - px(18)), px(16), ink, 1.5f);
    const char* none = tr("No mic");
    put_text(draw, fonts().small, fonts().small->LegacySize, ImVec2(mx + (master_w - text_width(fonts().small, none)) / 2, mid + px(4)), ink, none);
    tooltip(mic_block.empty() ? tr("Add microphone") : mic_block);
    if (pressed && mic_block.empty()) add_live_source(env, "input");
    ImGui::PopID();
    mx += master_w + master_gap;
  }
  for (StripView& strip : masters) {
    ImGui::SetCursorScreenPos(ImVec2(mx, origin.y));
    expanded_strip(env, strip, master_w, body_h);
    mx += master_w + master_gap;
  }
  ImDrawList* pane_draw = ImGui::GetWindowDrawList();
  const float seam_x = std::round(origin.x + masters_w + px(10));
  pane_draw->AddLine(ImVec2(seam_x, origin.y), ImVec2(seam_x, origin.y + body_h), pal().line);

  const float list_x = seam_x + px(10);
  const float list_w = std::max(px(120), origin.x + width - list_x);
  ImGui::SetCursorScreenPos(ImVec2(list_x, origin.y));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
  // The pane's own two keys sit under the list, level with the strips' mute keys, so no track's header carries them.
  const float keys_h = px(26);  // the keys and the 4 units that lift them to the mute keys' line
  ImGui::BeginChild("##audioapps", ImVec2(list_w, body_h - keys_h), ImGuiChildFlags_NavFlattened,
                    ImGuiWindowFlags_NoScrollWithMouse);
  wheel_chains();
  smooth_scroll(px(48));
  const bool list_hovered = ImGui::IsWindowHovered();
  if (list_hovered) mixer.activity_at = env.now_ms;
  const bool list_scrolls = ImGui::GetScrollMaxY() > 0.0f;
  const float inner_w = ImGui::GetContentRegionAvail().x;

  // All rows share the same icon, name, meter and action columns, including across the two groups.
  const float row_h = px(24), indent = px(10), icon_w = px(20), icon = px(20);
  const float right_w = 2 * icon + px(4);
  float name_w = px(36);
  ImGui::PushFont(fonts().strong);
  for (const GroupAppRow& row : rows)
    name_w = std::max(name_w, ImGui::CalcTextSize(drawn(row.name.empty() ? program_name(row.exe) : row.name).c_str()).x);
  ImGui::PopFont();
  name_w = std::max(1.0f, std::min({name_w, px(150), inner_w - indent - icon_w - right_w - px(60)}));
  const auto app_row = [&](const GroupAppRow& row) {
    ImGui::PushID(row.key.c_str());
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const std::string name = row.name.empty() ? program_name(row.exe) : row.name;
    const StripState state = audio_strip_state(true, row.muted, recorded, row.state, capturing);
    const bool fault = row.state == "failed";
    const bool own = row.track != 3;
    const float x0 = at.x + indent;
    const float fader_x = x0 + icon_w + name_w + px(6);
    const float fader_w = std::max(px(30), at.x + inner_w - right_w - px(6) - fader_x);
    const float mid = at.y + row_h / 2;
    // The row under the pointer lights as one piece, so its fader and buttons read as its own.
    if (list_hovered && ImGui::IsMouseHoveringRect(ImVec2(x0 - px(4), at.y), ImVec2(at.x + inner_w, at.y + row_h)))
      draw->AddRectFilled(ImVec2(x0 - px(4), at.y + px(1)), ImVec2(at.x + inner_w, at.y + row_h - px(1)), with_alpha(pal().raised, 0.45f));
    const bool closed = row.state == "closed";
    const ImU32 ink = fault ? pal().danger : row.muted ? pal().faint : closed ? pal().muted : pal().ink;
    if (!row.exe.empty())
      draw_program_icon(env.images, row.exe, ImVec2(x0, mid - px(8)), px(16), row.muted || closed ? 0.4f : 1.0f);
    ImGui::SetCursorScreenPos(ImVec2(x0 + icon_w, mid - fonts().strong->LegacySize / 2));
    text_ellipsis(fonts().strong, ink, name, name_w, false);
    if (ImGui::IsMouseHoveringRect(ImVec2(x0, at.y), ImVec2(x0 + icon_w + name_w, at.y + row_h)) && !ImGui::IsAnyItemActive()) {
      std::string hint = name + "\n" + (fault ? std::string(tr("Not recorded")) : closed ? std::string(tr("Not open now")) : audio_strip_label(state));
      if (!row.note.empty()) hint += "\n" + row.note;
      strip_hint(hint);
    }
    ImGui::SetCursorScreenPos(ImVec2(fader_x, mid - px(8)));
    float volume = static_cast<float>(row.volume);
    const float level = row.muted || row.exe.empty() ? 0.0f : std::clamp(program_peak(mixer.sessions, row.exe), 0.0f, 1.0f);
    // A row's meter is most of the row: while the list or the column scrolls, the wheel scrolls and the meter is dragged.
    if (meter_fader_commit("##volume", volume, level, unpx(fader_w), false, !list_scrolls && !env.panel.live.deck_scrolls))
      set_audio_prefs(env, row.key, audio_volume_field(volume));
    if (ImGui::IsItemHovered()) {
      strip_hint(trf("Volume {n}%", {{"n", std::to_string(static_cast<int>(std::lround(volume * 100)))}}));
    }
    float bx = at.x + inner_w - right_w;
    ImGui::SetCursorScreenPos(ImVec2(bx, mid - icon / 2));
    if (icon_button("##mute", row.muted ? "speakerOff" : "speaker", row.muted ? trf("Unmute {name}", {{"name", name}}) : trf("Mute {name}", {{"name", name}}), !row.muted, 20, 13))
      set_audio_prefs(env, row.key, audio_muted_field(!row.muted));
    bx += icon + px(4);
    ImGui::SetCursorScreenPos(ImVec2(bx, mid - icon / 2));
    if (own) {
      if (icon_button("##back", "merge", tr("Record together"), false, 20, 14)) store.set_config(audio_move_back_patch(row.key, row.game));
    } else if (!row.capturable) {
      draw_icon(draw, "split", ImVec2(bx + (icon - px(14)) / 2, mid - px(7)), px(14), pal().faint, 1.5f);
      ImGui::Dummy(ImVec2(icon, icon));
      if (ImGui::IsItemHovered() && !ImGui::IsAnyItemActive()) strip_hint(row.note.empty() ? tr("Can't have its own track") : row.note);
    } else {
      const std::string holder = row.game ? std::string() : audio_own_holder(prefs, row.key);
      const std::string tip = !holder.empty() ? std::string(tr("Give it its own track")) + "\n" + trf("({holder} goes back to Sound)", {{"holder", holder}}) : std::string(tr("Give it its own track"));
      if (icon_button("##move", "split", tip, false, 20, 14))
        store.set_config(audio_move_out_patch(prefs, row.key, row.game));
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + row_h));
    ImGui::PopID();
  };

  const auto empty_row = [&](const char* glyph, const char* note) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float mid = at.y + row_h / 2;
    ImFont* font = fonts().small;
    draw_icon(draw, glyph, ImVec2(at.x + indent + px(2), mid - px(6)), px(12), pal().faint);
    put_text(draw, font, font->LegacySize, ImVec2(at.x + indent + icon_w, mid - font->LegacySize / 2), pal().faint, note);
    ImGui::Dummy(ImVec2(inner_w, row_h));
  };
  const auto track_has_device = [&](int track) {
    return std::any_of(sources.items().begin(), sources.items().end(), [track](const Json& source) {
      return audio_source_enabled(source) && source["device_track"].as_int() == track;
    });
  };
  // Each track's rows sit under its name, with only a thin edge and the name in the colour the Audio settings diagram
  // gives that track.
  const auto lane = [&](int track, const char* title, const char* hint, const auto& body) {
    const ImU32 color = track_color(track);
    const ImVec2 top = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float head_h = px(16);
    ImFont* font = fonts().tiny;
    put_text(draw, font, font->LegacySize, ImVec2(top.x + indent, top.y + (head_h - font->LegacySize) / 2 + px(1)), color, title);
    ImGui::Dummy(ImVec2(inner_w, head_h));
    if (ImGui::IsItemHovered() && !ImGui::IsAnyItemActive()) strip_hint(hint);
    body();
    draw->AddRectFilled(top, ImVec2(top.x + px(2), ImGui::GetCursorScreenPos().y), color);
    ImGui::Dummy(ImVec2(0, px(track == 5 ? 0 : 6)));
  };
  lane(3, tr("Sound"), tr("Apps recorded together"), [&] {
    if (in_desktop.empty()) {
      empty_row("speaker", unsupported ? tr("Whole desktop only") : capturing ? tr("Apps show when they play")
                                                                             : tr("Apps show while recording"));
    } else {
      for (const GroupAppRow* row : in_desktop) app_row(*row);
    }
  });
  lane(4, tr("Game"), tr("The game on its own track"), [&] {
    if (game_slot) app_row(*game_slot);
    else if (track_has_device(4)) empty_row("speaker", tr("Used by an audio device"));
    else empty_row("game", game_in_desktop ? tr("Recorded together") : tr("Your game will show here"));
  });
  lane(5, kOwnTrackAppMax > 1 ? tr("Separate apps") : tr("App track"),
       kOwnTrackAppMax > 1 ? tr("Apps on their own tracks") : tr("One app on its own track"), [&] {
    if (app_slot) app_row(*app_slot);
    for (const GroupAppRow* row : more_apart) app_row(*row);
    if (app_slot || !more_apart.empty()) return;
    if (track_has_device(5)) empty_row("speaker", tr("Used by an audio device"));
    else empty_row("appPlus", tr("Give an app its own track"));
  });
  ImGui::EndChild();
  ImGui::PopStyleVar(2);
  // The way to every device and filter (Settings, Audio), and beside it what brings back the apps taken out of the
  // recording.
  // Stay under the rows' icons, which the list's scrollbar moves in.
  const float bar = list_scrolls ? ImGui::GetStyle().ScrollbarSize : 0.0f;
  const ImVec2 keys(list_x + list_w - bar - px(22), origin.y + body_h - keys_h);  // 22 tall
  ImGui::SetCursorScreenPos(keys);
  if (icon_button("##audiosettings", "settings", tr("Audio settings"), false, 22, 13)) env.panel.settings = "audio";
  if (!excluded.empty()) {
    std::string again_tip = tr("Record again");
    for (const std::string& exe : excluded) again_tip += "\n" + program_name(exe);
    ImGui::SetCursorScreenPos(ImVec2(keys.x - px(26), keys.y));
    if (icon_button("##again", "undo", again_tip, false, 22, 13)) store.set_config(audio_restore_excluded_patch(prefs));
  }
  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + body_h + px(4)));

  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(10), px(4)));
  bool placed = false;
  const auto foot_text = [&](ImU32 color, const std::string& value, const std::string& hint) {
    if (placed) ImGui::SameLine(0, px(14));
    placed = true;
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (px(24) - fonts().small->LegacySize) / 2);
    text(fonts().small, color, value);
    if (!hint.empty()) tooltip(hint);
  };
  if (uncaptured > 0) {
    std::string names;
    for (const AutoWarning& warning : audio_uncaptured_warnings(audio_status, 6))
      names += (names.empty() ? "" : "\n") + warning.name + ": " + warning.reason;
    foot_text(pal().danger, trn("{n} app not recorded", "{n} apps not recorded", static_cast<int64_t>(uncaptured)), names);
  }
  if (unsupported) foot_text(pal().muted, tr("Whole desktop only"), tr_message(audio_status["auto"]["error"].as_string()));
  if (performance) {
    placed = false;
    foot_text(pal().muted, tr("Performance mode: one mixed track"), std::string());
  }
  ImGui::PopStyleVar();
}

void draw_audio(ViewEnv& env, ImVec2 size) {
  begin_pane("audio", tr("audio"), size, false);
  wheel_passes();
  LiveStrip& live = env.panel.live;
  live.audio_hover = false;
  live.audio_drawn_at = env.now_ms;
  const Json& config = env.store.config;
  if (config.is_null()) {
    end_pane();
    return;
  }
  UiStore& store = env.store;
  const Json sources = audio_sources_of(config);
  const Json& status = store.status;
  const Json& audio_status = status["audio"];
  AudioMixerState& mixer = live.mixer;
  const ImVec2 area = ImGui::GetContentRegionAvail();
  const ImVec2 at = ImGui::GetCursorScreenPos();
  bool open_mixer = false;
  if (env.panel.audio_mixer_open) {
    env.panel.audio_mixer_open = false;
    open_mixer = true;
  }
  const bool group_audio = audio_status["auto"]["group"].as_bool(false);
  if (group_audio) {
    draw_audio_group_body(env, area.x);
  } else {
  // The way in is explicit and always in the same place: the pane is the overview, the mixer is the depth.
  if (button(tr("Mixer##openaudio"), Variant::ghost, "expand", false, unpx(area.x), 22)) open_mixer = true;
  const float header = px(26);
  const float body_h = std::max(1.0f, area.y - header);

  ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + header));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, px(2)));
  ImGui::BeginChild("##audiosourceoverview", ImVec2(area.x, body_h), ImGuiChildFlags_None, ImGuiWindowFlags_None);
  wheel_chains();
  if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) mixer.activity_at = env.now_ms;
  const float row_h = px(28), row_gap = px(2);
  const ImVec2 child_start = ImGui::GetCursorScreenPos();
  const float row_w = ImGui::GetContentRegionAvail().x;
  float y = child_start.y;
  for (const Json* entry : audio_sources_voice_first(sources)) {  // microphones first, as in the mixer
    const Json& source = *entry;
    const std::string sid = audio_source_id(source);
    const std::string kind = audio_source_kind(source);
    const AudioSourceState state = audio_source_state_for(audio_status, source);
    const bool enabled = audio_source_enabled(source), muted = audio_source_muted(source);
    ImGui::SetCursorScreenPos(ImVec2(child_start.x, y));
    const float group_peak = kind == "desktop" ? desktop_group_peak(audio_status, mixer.sessions) : -1.0f;
    const bool pressed = compact_source_row(
        "source" + sid, audio_source_display_name(source), audio_source_state_line(state),
        audio_source_state_kind(state.state), muted, enabled,
        group_peak >= 0.0f ? group_peak : audio_source_level_from_db(state.level_db), row_w, row_h,
        [&env, sid] { toggle_live_source_mute(env, sid); }, kind == "input" ? "mic" : "speaker",
        kind == "input" ? "micOff" : "speakerOff");
    if (pressed) open_mixer = true;
    y += row_h + row_gap;
  }
  if (sources.items().empty()) {
    ImGui::SetCursorScreenPos(ImVec2(child_start.x, y));
    text_wrapped(fonts().small, pal().muted, tr("No audio sources. Open the mixer to add one."), row_w);
  }
  ImGui::SetCursorScreenPos(ImVec2(child_start.x, y));
  ImGui::Dummy(ImVec2(0, 0));
  ImGui::EndChild();
  ImGui::PopStyleVar(2);
  }

  // Popup sizing: the source view measures its wrapped rows and scrolls inside the popup when the window is
  // shorter than the content; the picker keeps its familiar fixed footprint.
  const MixerPopupShape shape = mixer_popup_shape(sources, mixer.pick, group_audio);
  const float margin = px(8);
  const ImGuiViewport* viewport = ImGui::GetMainViewport();
  const float desired_h = mixer.pick ? shape.fallback_height
                                     : (mixer.content_h > 0.0f ? mixer.content_h : shape.fallback_height);
  const float popup_h = std::min(desired_h, viewport->Size.y - margin * 2);
  const float popup_w = shape.width;
  const ImVec2 pane_pos = ImGui::GetWindowPos();
  const ImVec2 pane_size = ImGui::GetWindowSize();
  float px_pos = pane_pos.x + pane_size.x - popup_w;
  float py_pos = pane_pos.y - popup_h - px(6);
  px_pos = std::clamp(px_pos, viewport->Pos.x + margin, std::max(viewport->Pos.x + margin, viewport->Pos.x + viewport->Size.x - popup_w - margin));
  py_pos = std::max(py_pos, viewport->Pos.y + margin);
  if (py_pos + popup_h > viewport->Pos.y + viewport->Size.y - margin)
    py_pos = std::max(viewport->Pos.y + margin, viewport->Pos.y + viewport->Size.y - margin - popup_h);
  if (mixer.reopen) {
    open_mixer = true;
    mixer.reopen = false;
  }
  // Program activity is read only while the expanded mixer (or its application picker) is on screen, and in the
  // group layout while this card is drawn: the Desktop row's level is its apps' session peaks (a scene bus has no
  // libobs meter). The other collapsed rows use status.audio.source_states.
  if ((open_mixer || ImGui::IsPopupOpen("##audiomixer") || group_audio) &&
      (mixer.pick || audio_sources_has_kind(sources, "app") || audio_sources_has_kind(sources, "auto") || group_audio)) {
    if (env.now_ms - mixer.sessions_at >= 500 && !mixer.sessions_loading) {
      mixer.sessions_at = env.now_ms;
      mixer.sessions_loading = true;
      AudioMixerState* into = &mixer;
      store.bridge_poll("audio.sessions", Json::object(), [into](bool ok, const Json& reply) {
        into->sessions_loading = false;
        if (ok && reply.dump() == into->sessions.dump()) return false;
        if (ok) into->sessions = reply;
        return true;
      });
    }
  }
  if (open_mixer) {
    mixer.first = mixer.programs.is_null();
    ImGui::OpenPopup("##audiomixer");
  }
  if (ImGui::IsPopupOpen("##audiomixer")) {
    ImGui::SetNextWindowPos(ImVec2(px_pos, py_pos), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(popup_w, popup_h), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(kMixerPaddingX), px(kMixerPaddingY)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(6), px(6)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, pal().surface);
    ImGui::PushStyleColor(ImGuiCol_Border, pal().line_strong);
    if (ImGui::BeginPopup("##audiomixer", ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
      const ImVec2 pop = ImGui::GetWindowPos();
      const ImVec2 content = ImGui::GetContentRegionAvail();
      if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
        live.audio_hover = true;
        live.mixer.activity_at = env.now_ms;
      }
      if (mixer.pick) {
        ImGui::SetCursorScreenPos(ImVec2(pop.x + px(kMixerPaddingX), pop.y + px(kMixerPaddingY)));
        if (icon_button("##pickback", "chevronLeft", tr("Back to the mixer"), false, 22, 12)) {
          mixer.pick = false;
          mixer.pick_replace_id.clear();
        }
        ImGui::SameLine(0, px(6));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + px(3));
        text(fonts().strong, pal().ink, mixer.pick_replace_id.empty() ? tr("ADD AN APPLICATION") : tr("CHANGE APPLICATION"));
      } else {
        ImGui::SetCursorScreenPos(ImVec2(pop.x + px(12), pop.y + px(10) + (px(22) - fonts().strong->LegacySize) / 2));
        text(fonts().strong, pal().ink, tr("AUDIO MIXER"));
        ImGui::SetCursorScreenPos(ImVec2(pop.x + px(12) + content.x - px(48), pop.y + px(10)));
        if (icon_button("##audiosettings", "settings", tr("Audio settings: sources, devices, filters and tracks"), false, 22, 13)) {
          env.panel.settings = "audio";
          ImGui::CloseCurrentPopup();
        }
      }
      ImGui::SetCursorScreenPos(ImVec2(pop.x + px(12) + content.x - px(22), pop.y + px(10)));
      if (icon_button("##mixerclose", "close", tr("Close the mixer (Esc)"), false, 22, 13)) ImGui::CloseCurrentPopup();
      const float body_height = std::max(px(30), popup_h - px(kMixerBodyTop + kMixerPaddingY));
      ImGui::SetCursorScreenPos(ImVec2(pop.x + px(kMixerPaddingX), pop.y + px(kMixerBodyTop)));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
      ImGui::BeginChild("##mixerbody", ImVec2(content.x, body_height), ImGuiChildFlags_None, ImGuiWindowFlags_None);
      wheel_owner_rect(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x,
                                                       ImGui::GetWindowPos().y + ImGui::GetWindowSize().y));
      const float inner_w = ImGui::GetContentRegionAvail().x;
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(6), px(4)));
      draw_audio_mixer(env, inner_w, body_height);
      ImGui::PopStyleVar();
      const float inner_h = ImGui::GetCurrentWindow()->DC.CursorMaxPos.y - ImGui::GetWindowPos().y;
      ImGui::EndChild();
      ImGui::PopStyleVar();
      if (!mixer.pick) {
        const float new_h = px(kMixerBodyTop + kMixerPaddingY) + inner_h;
        if (std::fabs(new_h - mixer.content_h) > 0.5f) {
          mixer.content_h = new_h;
          anim_touch();
        }
      }
      ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);
  }
  if (!ImGui::IsPopupOpen("##audiomixer")) {
    mixer.content_h = 0.0f;
    mixer.pick = false;
    mixer.pick_replace_id.clear();
    mixer.add_kind.clear();
    mixer.reopen = false;
  }
  // Holds belong to programs on screen: a pruned row does not leave one behind for the session.
  std::vector<std::string> keep;
  for (const Json& source : sources.items()) {
    if (audio_source_kind(source) == "app") keep.push_back(source["exe"].as_string());
  }
  for (const Json& lane : audio_lanes_of(audio_status).items()) {
    if (!lane["exe"].as_string().empty()) keep.push_back(lane["exe"].as_string());
  }
  if (mixer.pick) keep.insert(keep.end(), mixer.order.begin(), mixer.order.end());
  audio_speaker_prune(keep);
  end_pane();
}



}  // namespace bx::ui
