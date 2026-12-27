// The audio diagram ("Rivers"): how the six tracks of a clip are shared out. The apps sit in a row at the top; each
// one's river runs down into its track's box, and every track runs down into the Mix. Every box is placed here,
// never by a widget's own flow, so each river meets the exact edge of the box it joins. The model (who sits on
// which track, how full each track is) is pure and tested: ui_audio_math.h, audio_diagram_model.
//
// Two parts: the picture and under it a footer (tracks in use, "Why 6 tracks?") that never scrolls away, so the
// limit is always on screen. Small dots travel along the rivers only while the pointer is over the picture: at
// rest nothing moves and nothing redraws.
#include "ui_parts.h"

#include <algorithm>
#include <cmath>

#include "imgui_internal.h"
#include "ui_anim.h"
#include "audio_speaker.h"
#include "ui_audio_math.h"

namespace bx::ui::parts {
namespace {

// What the Mix has sounded like lately, one column per 250 ms (the poll's pace), newest last. The last column is the
// live value; the rest shift in on the clock, so a silent page records a flat line and asks for no frame to do it.
constexpr size_t kHistory = 96;
float g_history[kHistory] = {};
double g_history_at = 0.0;

void history_push(float live, double now) {
  if (g_history_at == 0.0 || now - g_history_at > 30.0) g_history_at = now;
  const int shifts = std::min(8, static_cast<int>((now - g_history_at) / 0.25));
  for (int i = 0; i < shifts; ++i) {
    std::copy(g_history + 1, g_history + kHistory, g_history);
    g_history[kHistory - 1] = 0.0f;
  }
  if (shifts > 0) g_history_at += shifts * 0.25;
  g_history[kHistory - 1] = live;
}

// A peak is an amplitude; a quiet voice is a tiny one. The square root is what the eye reads as "loud".
float seen(float peak) { return peak <= 0.0f ? 0.0f : std::sqrt(std::min(1.0f, peak)); }

struct Metrics {
  float chip_h, chip_gap, box_h, box_gap, river_top, river_bottom, mix_h, inner;
  size_t rows = 1;  // the tallest pile of apps above a track box
};

struct ChipBox {
  ImVec2 min, max;
};

Metrics metrics_for(float width) {
  Metrics m;
  m.chip_h = px(26);
  m.chip_gap = px(4);
  m.box_h = px(58);
  m.box_gap = px(10);
  m.river_top = px(34);     // from the pile of apps down into the box
  m.river_bottom = px(50);  // from the box down into the Mix
  m.mix_h = px(40);
  m.inner = std::min(px(700), std::max(px(320), width - px(14)));
  return m;
}

// Tracks 7 and up (Linux) are a short list under the picture, two to a row, and only the ones in use.
constexpr float kExtraRow = 24.0f, kExtraGap = 4.0f;

struct ExtraTrack {
  int track = 0;
  const AudioDiagramMember* member = nullptr;
  size_t more = 0;  // other members on the same track
};

std::vector<ExtraTrack> extras_of(const AudioDiagram& model) {
  std::vector<ExtraTrack> out;
  for (const AudioDiagramGroup& group : model.groups) {
    if (group.track <= 6 || group.members.empty()) continue;
    out.push_back({group.track, &group.members.front(), group.members.size() - 1});
  }
  return out;
}

float extras_height(const std::vector<ExtraTrack>& extras) {
  return extras.empty() ? 0.0f : static_cast<float>((extras.size() + 1) / 2) * px(kExtraRow + kExtraGap) + px(kExtraGap);
}

constexpr float kBodyMargin = 8.0f;   // room under the picture, design pixels
constexpr float kFootHeight = 30.0f;  // the footer row and the space above it
constexpr size_t kShown = 3;          // a track shows at most this many apps in the row; the rest are "+N"

// The explainer under the footer: the reason on the left and the six tracks on the right (stacked when the card is
// narrow). Measured here, before it is drawn, because the page reserves its height up front and the open/close
// animation scales it.
// Two equal columns on either side of a seam. Both end on one line: the reason's note sits at the foot of the left
// column, and the track rows share out the right column's height, so the two read as one aligned block.
struct WhyLayout {
  bool two = true;
  float col_w = 0, right_x = 0, reason_h = 0, callout_h = 0, body_h = 0, row_h = 0, height = 0;
};
constexpr float kWhyHead = 24.0f, kWhyRow = 26.0f, kWhyTop = 16.0f, kWhyPara = 8.0f, kWhyGap = 28.0f;

WhyLayout why_layout(float inner, const AudioWhy& why) {
  WhyLayout l;
  l.two = inner >= px(560);
  l.col_w = l.two ? std::floor((inner - px(kWhyGap)) / 2) : inner;
  l.right_x = l.two ? l.col_w + px(kWhyGap) : 0.0f;
  ImGui::PushFont(fonts().small);
  for (const std::string& paragraph : why.reason) l.reason_h += ImGui::CalcTextSize(paragraph.c_str(), nullptr, false, l.col_w).y + px(kWhyPara);
  l.callout_h = ImGui::CalcTextSize(why.callout.c_str(), nullptr, false, l.col_w - px(26)).y + px(18);
  ImGui::PopFont();
  const float left_h = l.reason_h + px(10) + l.callout_h;               // under the heading
  const float right_h = static_cast<float>(why.rows.size()) * px(kWhyRow);
  // Stacked, the two blocks keep their own heights; side by side the taller one sets both.
  l.body_h = l.two ? std::max(left_h, right_h) : left_h;
  l.row_h = l.two ? l.body_h / static_cast<float>(std::max<size_t>(1, why.rows.size())) : px(kWhyRow);
  l.height = px(kWhyTop) + px(kWhyHead) + l.body_h +
             (l.two ? 0.0f : px(16) + px(kWhyHead) + static_cast<float>(why.rows.size()) * l.row_h) + px(6);
  return l;
}

// One app of the top row: a real app, or the "+N" that stands for the rest of a long list.
struct Item {
  const AudioDiagramMember* member = nullptr;
  int track = 0;
  size_t more = 0;          // > 0: the "+N" item
  std::string hidden;       // the names behind "+N", for its tooltip
};

std::vector<Item> items_of(const AudioDiagram& model) {
  std::vector<Item> items;
  for (const AudioDiagramGroup& group : model.groups) {
    if (group.members.empty() || group.track > 6) continue;  // 7 and up have their own list under the picture
    const bool capped = group.members.size() > kShown;
    const size_t shown = capped ? kShown - 1 : group.members.size();
    for (size_t i = 0; i < shown; ++i) {
      Item item;
      item.member = &group.members[i];
      item.track = group.track;
      items.push_back(item);
    }
    if (capped) {
      Item more;
      more.track = group.track;
      more.more = group.members.size() - shown;
      for (size_t k = shown; k < group.members.size(); ++k) more.hidden += (more.hidden.empty() ? "" : "\n") + group.members[k].name;
      items.push_back(more);
    }
  }
  return items;
}

ImVec2 cubic(ImVec2 a, ImVec2 c1, ImVec2 c2, ImVec2 b, float t) {
  const float u = 1 - t;
  return ImVec2(u * u * u * a.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * b.x,
                u * u * u * a.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * b.y);
}

// One colour a step toward white: the bright head of a pulse, which stays the track's own hue.
ImU32 lift(ImU32 color, float amount) {
  const auto channel = [&](int shift) {
    const float c = static_cast<float>((color >> shift) & 0xFF);
    return static_cast<ImU32>(c + (255.0f - c) * amount);
  };
  return IM_COL32(channel(IM_COL32_R_SHIFT), channel(IM_COL32_G_SHIFT), channel(IM_COL32_B_SHIFT), (color >> IM_COL32_A_SHIFT) & 0xFF);
}

// A river from `a` down to `b`, leaving and arriving straight down. Sound rides it as pulses: a bright head and a tail
// that fades behind it, in the river's own colour. `phase` moves them, `strength` (0..1) sets how bright they are and
// 0 draws none; `glow` lays a soft wide band under the line. `dotted` makes the river itself a row of dots (the
// backup, which is a copy and flows the other way).
void river(ImDrawList* draw, ImVec2 a, ImVec2 b, ImU32 line, ImU32 pulse, float thickness, int pulses, float phase, bool dotted, bool up,
           float strength, float glow) {
  const float dy = (b.y - a.y) * 0.55f;
  const ImVec2 c1(a.x, a.y + dy), c2(b.x, b.y - dy);
  if (glow > 0.0f) draw->AddBezierCubic(a, c1, c2, b, with_alpha(pulse, 0.16f * glow), thickness + px(6));
  if (dotted) {
    const float length = std::max(1.0f, std::hypot(b.x - a.x, b.y - a.y));
    for (float d = 0.0f; d <= length; d += px(5)) draw->AddCircleFilled(cubic(a, c1, c2, b, d / length), std::max(1.0f, px(1.0f)), line, 8);
  } else {
    draw->AddBezierCubic(a, c1, c2, b, line, thickness);
  }
  if (strength <= 0.0f) return;
  constexpr int kSteps = 10;
  constexpr float kTail = 0.22f;  // the tail's length, as a share of the river
  const float dir = up ? -1.0f : 1.0f;
  for (int i = 0; i < pulses; ++i) {
    float head = std::fmod(phase + static_cast<float>(i) / pulses, 1.0f);
    if (up) head = 1.0f - head;
    ImVec2 last = cubic(a, c1, c2, b, head);
    for (int k = 1; k <= kSteps; ++k) {
      const float fall = 1.0f - static_cast<float>(k) / kSteps;
      const float t = std::clamp(head - dir * kTail * k / kSteps, 0.0f, 1.0f);
      const ImVec2 next = cubic(a, c1, c2, b, t);
      draw->AddLine(last, next, with_alpha(lift(pulse, 0.3f * fall), strength * fall * fall), thickness * (0.9f + 0.9f * fall));
      last = next;
    }
    draw->AddCircleFilled(cubic(a, c1, c2, b, head), thickness * 0.55f + px(1.2f), with_alpha(lift(pulse, 0.45f), std::min(1.0f, strength + 0.15f)), 12);
  }
}

const char* track_icon(int track) {
  switch (track) {
    case 2: return "mic";
    case 3: return "speaker";
    case 4: return "game";
    case 5: return "pin";
    case 6: return "copy";
    default: return "layers";
  }
}

struct Place {
  float stack_h = 0, boxes_y = 0, mix_y = 0, height = 0;
};

// The tallest pile of apps in any one column: every other pile sits on the same baseline.
size_t rows_of(const std::vector<Item>& items) {
  size_t rows = 1;
  for (int t = 2; t <= 6; ++t) rows = std::max<size_t>(rows, std::count_if(items.begin(), items.end(), [t](const Item& i) { return i.track == t; }));
  return rows;
}

Place place_for(const Metrics& m) {
  Place p;
  p.stack_h = m.rows * m.chip_h + (m.rows - 1) * m.chip_gap;
  p.boxes_y = p.stack_h + m.river_top;
  p.mix_y = p.boxes_y + m.box_h + m.river_bottom;
  p.height = p.mix_y + m.mix_h;
  return p;
}

}  // namespace

// One colour per track, so a river, its box and its icon read as one thing wherever they sit. The Mix and Sound use
// the theme's accent family; the rest are fixed hues that stay apart on every theme.
ImU32 track_color(int track) {
  switch (track) {
    case 2: return pal().ok;                  // the microphone: green, like "live"
    case 3: return IM_COL32(86, 160, 255, 255);   // desktop and apps: blue
    case 4: return IM_COL32(176, 124, 255, 255);  // the game: violet
    case 5: return pal().warn;                // one app kept apart: amber
    case 6: return IM_COL32(120, 150, 175, 255);  // the hidden copy: slate
    default: return track > 6 ? pal().warn : pal().accent;  // more apps kept apart (Linux), then the Mix
  }
}

float audio_diagram_height(ViewEnv& env, float width) {
  Metrics m = metrics_for(width);
  const AudioDiagram model = audio_diagram_model(env.store.status["audio"], env.store.config["audio_app_prefs"], audio_sources_of(env.store.config));
  m.rows = rows_of(items_of(model));
  static const AudioWhy text = audio_why();
  const float open = tween_to(ImGui::GetID("##why_open"), env.panel.live.mixer.why ? 1.0f : 0.0f, kDurBase);
  const float why = open > 0.0f ? std::round(why_layout(m.inner, text).height * open) : 0.0f;
  return place_for(m).height + extras_height(extras_of(model)) + px(kBodyMargin) + px(kFootHeight) + why;
}

void audio_diagram(ViewEnv& env, float width, float height) {
  UiStore& store = env.store;
  AudioMixerState& mixer = env.panel.live.mixer;
  const Json sources = audio_sources_of(store.config);
  const Json prefs = store.config["audio_app_prefs"];
  const AudioDiagram model = audio_diagram_model(store.status["audio"], prefs, sources);
  Metrics m = metrics_for(width);
  const std::vector<Item> items = items_of(model);
  m.rows = rows_of(items);
  const Place place = place_for(m);
  static const AudioWhy text = audio_why();
  const float why_open = tween_to(ImGui::GetID("##why_open"), mixer.why ? 1.0f : 0.0f, kDurBase);
  const WhyLayout why_l = why_open > 0.0f ? why_layout(m.inner, text) : WhyLayout{};  // nothing to measure while folded
  const float why_h = why_open > 0.0f ? std::round(why_l.height * why_open) : 0.0f;
  const std::vector<ExtraTrack> extras = extras_of(model);
  const float body_content = place.height + extras_height(extras) + px(kBodyMargin);

  // Live sound, from the same readings the mixer meters use: a program's session peak, or a device's own level.
  // level[t] is track t's loudest member (track 1, the Mix, the loudest of all); chip_level is each app's own.
  const Json& audio_status = std::as_const(store.status)["audio"];
  const Json& sessions = env.panel.audio_sessions;
  const auto member_peak = [&](const AudioDiagramMember& member) {
    const float peak = member.exe.empty() ? audio_source_level_from_db(audio_source_state_of(audio_status, member.key).level_db)
                                          : program_peak(sessions, member.exe);
    return member.closed ? 0.0f : seen(peak);
  };
  float level[kMaxAudioTracks + 1] = {};
  for (const AudioDiagramGroup& group : model.groups)
    for (const AudioDiagramMember& member : group.members) {
      level[group.track] = std::max(level[group.track], member_peak(member));
      level[1] = std::max(level[1], level[group.track]);
    }
  level[6] = std::max(level[6], level[1]);  // the backup is a copy of the Mix
  std::vector<float> chip_level(items.size(), 0.0f);
  for (size_t i = 0; i < items.size(); ++i) chip_level[i] = items[i].member ? member_peak(*items[i].member) : level[items[i].track];
  const auto sounding = [&](int track) { return level[track] * level[track] >= kAudiblePeak; };
  bool any_sound = false;
  for (int t = 1; t <= 6; ++t) any_sound = any_sound || sounding(t);
  history_push(level[1], ImGui::GetTime());
  const float body_h = std::max(px(90), std::min(body_content, height - px(kFootHeight) - why_h));
  const ImVec2 outer = ImGui::GetCursorScreenPos();

  // Performance mode records one mixed track: the others stay drawn, but faded, so the picture is not a lie.
  const bool perf = store.status["audio"]["auto"]["performance_override"].as_bool() || store.status["performance"]["active"].as_bool();
  const auto fade = [perf](ImU32 color, int track) { return perf && track != 1 ? with_alpha(color, 0.35f) : color; };

  ImGui::BeginChild("##audiodiagram", ImVec2(width, body_h), ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
  if (ImGui::GetScrollMaxY() > 0.0f) {  // a short pane scrolls; the wheel is the picture's only while it has something to scroll
    const ImVec2 win = ImGui::GetWindowPos();
    wheel_owner_rect(win, ImVec2(win.x + ImGui::GetWindowSize().x, win.y + ImGui::GetWindowSize().y));
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f) ImGui::SetScrollY(ImGui::GetScrollY() - ImGui::GetIO().MouseWheel * px(44));
  }
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const ImVec2 origin(std::round(ImGui::GetCursorScreenPos().x), std::round(ImGui::GetCursorScreenPos().y));

  // --- place every box first: the rivers and the hover read these, never a widget's own flow
  const float box_w = std::floor((m.inner - 4 * m.box_gap) / 5);
  ImVec2 box_min[7], box_max[7];  // by track number, 2..6
  for (int t = 2; t <= 6; ++t) {
    const float x = origin.x + (t - 2) * (box_w + m.box_gap);
    box_min[t] = ImVec2(x, std::round(origin.y + place.boxes_y));
    box_max[t] = ImVec2(x + box_w, box_min[t].y + m.box_h);
  }
  // Each track's apps pile up right above its own box, bottom-aligned, so every river drops straight down and none cross.
  std::vector<ChipBox> chips(items.size());
  for (int t = 2; t <= 6; ++t) {
    size_t n = 0, j = 0;
    for (const Item& item : items) n += item.track == t;
    for (size_t i = 0; i < items.size(); ++i) {
      if (items[i].track != t) continue;
      const float y = origin.y + place.stack_h - (n - j) * m.chip_h - (n - j - 1) * m.chip_gap;
      chips[i] = {ImVec2(box_min[t].x, y), ImVec2(box_max[t].x, y + m.chip_h)};
      ++j;
    }
  }
  const ImVec2 mix_min(origin.x, std::round(origin.y + place.mix_y)), mix_max(origin.x + m.inner, mix_min.y + m.mix_h);

  // The pointer over an app, a box or the Mix lights that track's rivers and dims the rest.
  const bool window_hot = ImGui::IsWindowHovered();
  int hot_track = 0;
  size_t hot_item = items.size();
  if (window_hot) {
    for (size_t i = 0; i < items.size(); ++i)
      if (ImGui::IsMouseHoveringRect(chips[i].min, chips[i].max)) {
        hot_track = items[i].track;
        hot_item = i;
      }
    for (int t = 2; t <= 6; ++t)
      if (ImGui::IsMouseHoveringRect(box_min[t], box_max[t])) hot_track = t;
    if (ImGui::IsMouseHoveringRect(mix_min, mix_max)) hot_track = 1;
  }
  // The dots ride a track's rivers while it is sounding, or while the pointer is on the picture; at rest they sit
  // still and nothing redraws.
  const bool moving = window_hot && ImGui::IsMouseHoveringRect(origin, ImVec2(origin.x + m.inner, mix_max.y));
  const double now = ImGui::GetTime();
  // Each track's pulses start at their own offset, so six rivers never beat in step.
  const auto phase_for = [&](int track) { return static_cast<float>(std::fmod(now * 0.5 + track * 0.17, 1.0)); };
  if (moving || any_sound) anim_touch_slow();
  const auto lit = [&](int track) { return hot_track == track; };
  const auto dim = [&](ImU32 color, int track) { return hot_track > 1 && hot_track != track ? with_alpha(color, 0.25f) : color; };
  const auto flow_color = [](int track) { return track_color(track); };

  // --- the rivers: from every app into its track, then from every track into the Mix
  const auto box_top = [&](int t) { return ImVec2(std::floor((box_min[t].x + box_max[t].x) / 2) + 0.5f, box_min[t].y); };
  const auto box_bottom = [&](int t) { return ImVec2(std::floor((box_min[t].x + box_max[t].x) / 2) + 0.5f, box_max[t].y); };
  for (const AudioDiagramGroup& group : model.groups) {
    if (group.track < 2 || group.track > 6 || group.members.empty()) continue;
    const bool on = lit(group.track);
    const bool bundle = group.members.size() > 1;
    const float v = level[group.track];
    const bool loud = sounding(group.track);
    // A sounding river is thicker, glows and carries pulses; a silent one is a thin line in its track's colour.
    // Pulses also run for a moment of hover, softly, so the picture shows its direction.
    const ImU32 color = flow_color(group.track);
    const float w = (on ? px(3.0f) : bundle ? px(2.5f) : px(2.0f)) + v * px(1.5f);
    const ImU32 line = dim(fade(with_alpha(color, on ? 1.0f : 0.4f + 0.6f * v), group.track), group.track);
    const ImU32 pulse = dim(fade(color, group.track), group.track);
    const int pulses = loud ? 1 + static_cast<int>(v * 2.0f) : 1;
    const float strength = loud ? 0.55f + 0.45f * v : moving ? 0.4f : 0.0f;
    const float glow = loud ? v : 0.0f;
    const ImVec2 top(box_top(group.track).x, origin.y + place.stack_h);  // from the foot of the pile, through the box, into the Mix
    river(draw, top, box_top(group.track), line, pulse, w, pulses, phase_for(group.track), false, false, strength, glow);
    river(draw, box_bottom(group.track), ImVec2(box_bottom(group.track).x, mix_min.y), line, pulse, w, pulses, phase_for(group.track), false, false,
          strength, glow);
  }
  // The hidden backup is a copy of the Mix: a dotted river that flows up into it, unless a device sits there.
  if (!model.group(6) || model.group(6)->members.empty())
    river(draw, ImVec2(box_bottom(6).x, mix_min.y), box_bottom(6), dim(fade(with_alpha(flow_color(6), 0.7f), 6), 6), dim(fade(flow_color(6), 6), 6), px(2.0f), 1,
          phase_for(6), true, true, sounding(6) ? 0.6f : moving ? 0.35f : 0.0f, 0.0f);

  // A box's live sound: a tint that follows the level and a bar along its foot, grown from the left. Silent: nothing.
  const auto sound_in = [&](ImVec2 lo, ImVec2 hi, float v, int track) {
    if (v <= 0.0f) return;
    draw->AddRectFilled(lo, hi, dim(fade(with_alpha(flow_color(track), 0.04f + 0.14f * v), track), track));
    draw->AddRectFilled(ImVec2(lo.x, hi.y - px(2)), ImVec2(lo.x + (hi.x - lo.x) * v, hi.y), dim(fade(flow_color(track), track), track));
  };

  // --- the apps at the top
  for (size_t i = 0; i < items.size(); ++i) {
    const Item& item = items[i];
    const ChipBox& box = chips[i];
    const float mid = (box.min.y + box.max.y) / 2;
    sound_in(box.min, box.max, chip_level[i], item.track);
    if (item.more) {
      draw->AddRect(box.min, box.max, dim(with_alpha(flow_color(item.track), 0.35f), item.track));
      const std::string label = "+" + std::to_string(item.more) + " more";
      draw->AddText(fonts().small, fonts().small->LegacySize, ImVec2(box.min.x + px(8), mid - fonts().small->LegacySize / 2), pal().muted, label.c_str());
      if (window_hot && ImGui::IsMouseHoveringRect(box.min, box.max)) tooltip_rect(box.min, box.max, item.hidden);
      continue;
    }
    const AudioDiagramMember& member = *item.member;
    const bool active = member.to_own || member.to_sound;
    ImGui::PushID(static_cast<int>(i));
    bool pressed = false;
    if (active) {
      ImGui::SetCursorScreenPos(box.min);
      pressed = ImGui::InvisibleButton("##chip", ImVec2(box.max.x - box.min.x, box.max.y - box.min.y));
    }
    const bool hovered = hot_item == i;
    draw->AddRect(box.min, box.max, dim(hovered && active ? lift(flow_color(item.track), 0.3f) : with_alpha(flow_color(item.track), 0.55f), item.track));
    float tx = box.min.x + px(8);
    if (!member.exe.empty() && draw_program_icon(env.images, member.exe, ImVec2(tx, std::round(mid - px(7))), px(14), member.closed ? 0.45f : 1.0f)) {
      tx += px(14) + px(7);
    } else {
      // A device has no program icon: it wears its kind's (a microphone, a speaker, the game's pad) in its track's colour.
      const char* kind = member.game ? "game" : item.track == 2 ? "mic" : "speaker";
      draw_icon(draw, kind, ImVec2(tx, std::round(mid - px(7))), px(14), member.closed ? pal().faint : flow_color(item.track), 1.5f);
      tx += px(14) + px(7);
    }
    ImGui::SetCursorScreenPos(ImVec2(tx, mid - fonts().strong->LegacySize / 2));
    const float name_room = std::max(px(20), box.max.x - px(7) - tx);
    // A cut-off name is read in full on hover, in the one card the chip's own hint uses.
    text_ellipsis(fonts().strong, member.closed ? pal().muted : pal().ink, member.name, name_room, false);
    if (hovered) {
      std::string tip = text_width(fonts().strong, member.name) > name_room ? member.name : std::string();
      const auto add = [&tip](const std::string& line) { tip += (tip.empty() ? "" : "\n") + line; };
      if (member.to_own) {
        const std::string holder = audio_own_holder(prefs, member.key);
        add("Click: give it its own track");
        if (!holder.empty()) add("(" + holder + " goes back to Sound)");
      } else if (member.to_sound) {
        add("Click: mix it back into Sound");
      } else if (member.game) {
        add("The game you are playing");
      }
      if (member.closed) add("Not open now");
      else if (chip_level[i] * chip_level[i] >= kAudiblePeak) add("Making sound now");
      if (!tip.empty()) tooltip_rect(box.min, box.max, tip);
    }
    if (pressed) {
      if (member.to_own) store.set_config(audio_move_out_patch(prefs, member.key, false));
      else if (member.to_sound) store.set_config(audio_move_back_patch(member.key, false));
    }
    ImGui::PopID();
  }

  // --- the five track boxes
  for (int t = 2; t <= 6; ++t) {
    const AudioDiagramTrack& track = model.tracks[t - 1];
    const AudioDiagramGroup* group = model.group(t);
    const bool empty = !group || group->members.empty();
    const ImU32 color = flow_color(t);
    const ImU32 edge = dim(fade(lit(t) ? lift(color, 0.3f) : with_alpha(color, empty ? 0.35f : 0.8f), t), t);
    if (!empty) draw->AddRectFilled(box_min[t], box_max[t], dim(fade(with_alpha(color, 0.07f), t), t));
    sound_in(box_min[t], box_max[t], level[t], t);
    draw->AddRect(box_min[t], box_max[t], edge);
    const ImU32 number = dim(fade(color, t), t);
    draw->AddText(fonts().strong, fonts().strong->LegacySize + px(3), ImVec2(box_min[t].x + px(10), box_min[t].y + px(8)), number, std::to_string(t).c_str());
    draw->AddText(fonts().strong, fonts().strong->LegacySize, ImVec2(box_min[t].x + px(30), box_min[t].y + px(9)), dim(fade(pal().ink, t), t), track.title.c_str());
    // The track's own icon, top right: it brightens with the sound and rests dim when the box is empty.
    draw_icon(draw, track_icon(t), ImVec2(box_max[t].x - px(10) - px(14), box_min[t].y + px(9)), px(14),
              dim(fade(with_alpha(color, empty ? 0.4f : 0.7f + 0.3f * level[t]), t), t), 1.5f);
    const ImU32 tone = dim(fade(with_alpha(color, empty ? 0.65f : 1.0f), t), t);
    // An empty microphone or Sound box says so where the tag would be; the others are already "Free".
    const std::string tag = empty && t == 2 ? "No mic" : empty && t == 3 ? "Empty" : track.tag;
    draw->AddText(fonts().small, fonts().small->LegacySize, ImVec2(box_min[t].x + px(10), box_max[t].y - px(12) - fonts().small->LegacySize), tone, tag.c_str());
    tooltip_rect(box_min[t], box_max[t],
                 t == 2   ? "Your microphone, always on its own track"
                 : t == 3 ? "Desktop sound and any number of apps, mixed together"
                 : t == 4 ? "The game you are playing, kept apart while it runs"
                 : t == 5 ? "One app kept apart, so the editor can change its volume alone"
                          : (empty ? "A hidden copy of the Mix, kept in case something goes wrong" : "A device you put on its own track"));
  }

  // --- the Mix: every river ends here
  draw->AddRectFilled(mix_min, mix_max, with_alpha(pal().accent, 0.12f));
  draw->AddRect(mix_min, mix_max, pal().accent);
  const AudioDiagramTrack& mix = model.tracks[0];
  const float mix_mid = (mix_min.y + mix_max.y) / 2;
  const std::string mix_title = "1 · " + mix.title;
  draw_icon(draw, track_icon(1), ImVec2(mix_min.x + px(10), mix_mid - px(7)), px(14), pal().accent, 1.5f);
  draw->AddText(fonts().strong, fonts().strong->LegacySize, ImVec2(mix_min.x + px(30), mix_mid - fonts().strong->LegacySize / 2), pal().ink, mix_title.c_str());
  const float tag_w = text_width(fonts().small, mix.tag) + px(12), tag_h = px(18);
  const ImVec2 tag_min(mix_max.x - px(10) - tag_w, std::round(mix_mid - tag_h / 2));
  draw->AddRect(tag_min, ImVec2(tag_min.x + tag_w, tag_min.y + tag_h), pal().accent);
  draw->AddText(fonts().small, fonts().small->LegacySize, ImVec2(tag_min.x + px(6), tag_min.y + (tag_h - fonts().small->LegacySize) / 2), pal().accent,
                mix.tag.c_str());
  // The Mix's recent sound as a mirrored waveform between its name and its tag, newest at the right.
  {
    const float x0 = mix_min.x + px(30) + text_width(fonts().strong, mix_title) + px(18), x1 = tag_min.x - px(14);
    const float step = px(3), top = mix_min.y + px(8), bottom = mix_max.y - px(8);
    const size_t columns = std::min(kHistory, static_cast<size_t>(std::max(0.0f, (x1 - x0) / step)));
    for (size_t c = 0; c < columns; ++c) {
      const float v = g_history[kHistory - columns + c];
      const float half = std::max(px(0.5f), v * (bottom - top) / 2);
      const float x = std::round(x1 - (columns - c) * step);
      // Older columns fade out to the left, so the line reads as time passing.
      const float age = 0.35f + 0.65f * static_cast<float>(c) / static_cast<float>(columns);
      const ImU32 ink = with_alpha(v > 0.0f ? lift(pal().accent, 0.25f * v) : pal().accent, (v > 0.0f ? 0.4f + 0.6f * v : 0.25f) * age);
      draw->AddRectFilled(ImVec2(x, mix_mid - half), ImVec2(x + px(2), mix_mid + half), ink);
    }
  }
  tooltip_rect(mix_min, mix_max, "Everything you record, mixed. The bars show how loud it has been lately");

  const float extra_w = std::floor((m.inner - m.box_gap) / 2);
  for (size_t i = 0; i < extras.size(); ++i) {
    const ExtraTrack& extra = extras[i];
    const AudioDiagramMember& member = *extra.member;
    const ImVec2 lo(origin.x + (i % 2) * (extra_w + m.box_gap), std::round(mix_max.y + px(kExtraGap) + (i / 2) * px(kExtraRow + kExtraGap)));
    const ImVec2 hi(lo.x + extra_w, lo.y + px(kExtraRow));
    draw->AddRect(lo, hi, fade(with_alpha(track_color(extra.track), 0.55f), extra.track));
    const std::string label = std::to_string(extra.track) + " \xC2\xB7 " + member.name +
                              (extra.more > 0 ? " +" + std::to_string(extra.more) : std::string());
    ImGui::SetCursorScreenPos(ImVec2(lo.x + px(8), (lo.y + hi.y - fonts().strong->LegacySize) / 2));
    text_ellipsis(fonts().strong, member.closed ? pal().muted : pal().ink, label, extra_w - px(16), false);
    if (member.to_sound) {
      ImGui::PushID(static_cast<int>(1000 + i));
      ImGui::SetCursorScreenPos(lo);
      if (ImGui::InvisibleButton("##extra", ImVec2(hi.x - lo.x, hi.y - lo.y))) store.set_config(audio_move_back_patch(member.key, false));
      if (ImGui::IsItemHovered()) tooltip_rect(lo, hi, label + "\nClick: mix it back into Sound");
      ImGui::PopID();
    }
  }

  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + body_content));
  ImGui::Dummy(ImVec2(m.inner, 0.0f));
  ImGui::EndChild();

  // --- the footer, outside the picture: tracks in use, and why there are only six
  const float foot_y = std::round(outer.y + body_h + px(10));
  const float fx = std::round(outer.x);
  ImDrawList* foot = ImGui::GetWindowDrawList();
  float cx = fx;
  // Six marks, and on Linux as many more as the highest track in use; past six they sit closer.
  int marks = 6;
  for (const ExtraTrack& extra : extras) marks = std::max(marks, extra.track);
  const float mark_w = marks > 6 ? px(6) : px(14), mark_step = marks > 6 ? px(8) : px(17);
  for (int i = 1; i <= marks; ++i) {
    const bool has = i == 1 || i == 6 || (model.group(i) && !model.group(i)->members.empty());
    foot->AddRectFilled(ImVec2(cx, foot_y + px(6)), ImVec2(cx + mark_w, foot_y + px(12)), has ? track_color(i) : pal().line);
    cx += mark_step;
  }
  size_t loud_apps = 0;
  for (size_t i = 0; i < items.size(); ++i) loud_apps += items[i].member && chip_level[i] * chip_level[i] >= kAudiblePeak;
  std::string used = perf ? std::string("Performance mode: one mixed track") : std::to_string(model.used) + " of " + std::to_string(kMaxAudioTracks) + " tracks in use";
  if (!perf && loud_apps > 0) used += " \xC2\xB7 " + std::to_string(loud_apps) + " making sound";
  foot->AddText(fonts().small, fonts().small->LegacySize, ImVec2(cx + px(6), foot_y + (px(18) - fonts().small->LegacySize) / 2), pal().faint,
                used.c_str());
  const std::string link = kMaxAudioTracks == 6 ? "Why only 6?" : "Why 16 tracks?";
  const float chevron = px(12), link_w = text_width(fonts().small, link) + chevron + px(6);
  const ImVec2 link_min(fx + m.inner - link_w, foot_y);
  ImGui::SetCursorScreenPos(link_min);
  if (ImGui::InvisibleButton("##why", ImVec2(link_w, px(18)))) mixer.why = !mixer.why;
  const ImU32 link_ink = ImGui::IsItemHovered() || mixer.why ? pal().accent : pal().muted;
  foot->AddText(fonts().small, fonts().small->LegacySize, ImVec2(link_min.x, foot_y + (px(18) - fonts().small->LegacySize) / 2), link_ink, link.c_str());
  // The chevron turns from right to down as the explainer opens, the same turn the Advanced disclosure makes.
  const ImVec2 chevron_at(link_min.x + link_w - chevron, foot_y + (px(18) - chevron) / 2);
  const int chevron_from = foot->VtxBuffer.Size;
  draw_icon(foot, "chevronRight", chevron_at, chevron, link_ink);
  rotate_since(foot, chevron_from, ImVec2(chevron_at.x + chevron / 2, chevron_at.y + chevron / 2), why_open * IM_PI * 0.5f);

  // The explainer folds open under the footer: its height follows the tween and the text fades in with it, clipped to the
  // part that is open so it never draws over what lies below.
  if (why_open > 0.0f) {
    const float top = foot_y + px(28);
    const ImVec2 clip_min(fx - px(2), top), clip_max(fx + m.inner + px(2), top + why_h);
    ImGui::PushClipRect(clip_min, clip_max, true);
    const int from = foot->VtxBuffer.Size;
    foot->AddLine(ImVec2(fx, top), ImVec2(fx + m.inner, top), pal().line);
    const float y0 = top + px(kWhyTop);
    // A heading: small, faint, with a rule under it that spans its column, so both columns start on the same line.
    const auto head = [&](float x, float y, const char* title) {
      foot->AddText(fonts().small, fonts().small->LegacySize, ImVec2(x, y), pal().faint, title);
      foot->AddLine(ImVec2(x, y + px(kWhyHead) - px(6)), ImVec2(x + why_l.col_w, y + px(kWhyHead) - px(6)), pal().line);
    };
    // Left: the reason, then what it means for the person, set at the column's foot.
    head(fx, y0, text.heading.c_str());
    const float body_top = y0 + px(kWhyHead);
    float y = body_top;
    for (const std::string& paragraph : text.reason) {
      ImGui::SetCursorScreenPos(ImVec2(fx, y));
      text_wrapped(fonts().small, pal().muted, paragraph, why_l.col_w);
      y = ImGui::GetCursorScreenPos().y + px(kWhyPara);
    }
    const float note_y = y + px(2);
    foot->AddRectFilled(ImVec2(fx, note_y), ImVec2(fx + why_l.col_w, note_y + why_l.callout_h), with_alpha(track_color(5), 0.07f));
    foot->AddRectFilled(ImVec2(fx, note_y), ImVec2(fx + px(2), note_y + why_l.callout_h), track_color(5));
    ImGui::SetCursorScreenPos(ImVec2(fx + px(14), note_y + px(9)));
    text_wrapped(fonts().small, pal().ink, text.callout, why_l.col_w - px(26));
    // Right: the six tracks in rows of one height, each in its own colour. Narrow, they sit under the reason.
    const float rx = fx + why_l.right_x;
    const float ry0 = why_l.two ? y0 : body_top + why_l.body_h + px(16);
    head(rx, ry0, kMaxAudioTracks == 6 ? "The six tracks" : "The tracks");
    if (why_l.two) {
      const float seam = std::round(fx + why_l.col_w + px(kWhyGap) / 2);
      foot->AddLine(ImVec2(seam, y0), ImVec2(seam, body_top + why_l.body_h), pal().line);
    }
    // The names' column is as wide as the longest name, so every description starts on one line and none is squeezed.
    float name_col = 0.0f;
    for (const AudioWhyRow& row : text.rows) name_col = std::max(name_col, text_width(fonts().strong, row.name));
    name_col += px(16);
    const float box = px(22);
    float ry = ry0 + px(kWhyHead);
    for (size_t i = 0; i < text.rows.size(); ++i) {
      const int t = static_cast<int>(i) + 1;
      const ImU32 color = track_color(t);
      const float row_mid = ry + why_l.row_h / 2;
      if (i > 0) foot->AddLine(ImVec2(rx, ry), ImVec2(rx + why_l.col_w, ry), with_alpha(pal().line, 0.55f));
      const ImVec2 box_min(rx, row_mid - box / 2), box_max(rx + box, row_mid + box / 2);
      foot->AddRectFilled(box_min, box_max, with_alpha(color, 0.12f));
      foot->AddRect(box_min, box_max, with_alpha(color, 0.8f));
      const std::string number = std::to_string(t);
      foot->AddText(fonts().strong, fonts().strong->LegacySize,
                    ImVec2(box_min.x + (box - text_width(fonts().strong, number)) / 2, row_mid - fonts().strong->LegacySize / 2), color, number.c_str());
      const float name_x = rx + box + px(12), desc_x = name_x + name_col;
      foot->AddText(fonts().strong, fonts().strong->LegacySize, ImVec2(name_x, row_mid - fonts().strong->LegacySize / 2), color, text.rows[i].name.c_str());
      ImGui::PushClipRect(ImVec2(desc_x, ry), ImVec2(rx + why_l.col_w, ry + why_l.row_h), true);
      foot->AddText(fonts().small, fonts().small->LegacySize, ImVec2(desc_x, row_mid - fonts().small->LegacySize / 2), pal().muted,
                    text.rows[i].desc.c_str());
      ImGui::PopClipRect();
      ry += why_l.row_h;
    }
    fade_since(foot, from, why_open);
    ImGui::PopClipRect();
  }
  ImGui::SetCursorScreenPos(ImVec2(outer.x, outer.y + body_h + px(kFootHeight) + why_h));
  ImGui::Dummy(ImVec2(m.inner, 0.0f));
}

}  // namespace bx::ui::parts
