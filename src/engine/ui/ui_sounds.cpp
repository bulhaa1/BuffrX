// Notification sounds on the Theme page: the set cards with their waveform and preview sweep, then
// one row per notice with its own play, file pick and undo.
#include "ui_sounds.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"

#include "../sound_sets.h"
#include "ui_anim.h"
#include "ui_parts.h"
#include "ui_store.h"
#include "ui_theme.h"
#include "ui_views.h"
#include "ui_widgets.h"

namespace bx::ui {
namespace {

constexpr int kWaveBars = 40;
constexpr int kRowBars = 32;

struct SoundPreviewState {
  bool playing = false;
  std::string set;
  SoundEvent event = SoundEvent::saved;
  uint32_t started_ms = 0;
  double seconds = 0.0;
  bool from_row = false;
  bool piece = false;  // the piece of a long file being chosen
};

SoundPreviewState& preview_state() {
  static SoundPreviewState state;
  return state;
}

bool g_import_busy[kSoundEventCount] = {};

// A file longer than a notice may be: the piece of it to use, chosen under its row.
struct SoundCut {
  bool open = false;
  SoundEvent event = SoundEvent::saved;
  std::string path;
  double seconds = 0.0;  // of the file
  double start = 0.0;
  double length = kSoundMaxSeconds;
  std::vector<float> envelope;
};

SoundCut& sound_cut() {
  static SoundCut cut;
  return cut;
}

bool ends_with_wav(std::string name) {
  if (name.size() < 4) return false;
  auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c; };
  const size_t at = name.size() - 4;
  return name[at] == '.' && lower(static_cast<unsigned char>(name[at + 1])) == 'w' &&
         lower(static_cast<unsigned char>(name[at + 2])) == 'a' &&
         lower(static_cast<unsigned char>(name[at + 3])) == 'v';
}

bool is_hex_char(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

std::string custom_display_name(const std::string& leaf, const std::string& key) {
  std::string name = leaf;
  const std::string prefix = key + "-";
  if (name.rfind(prefix, 0) == 0) name.erase(0, prefix.size());
  if (ends_with_wav(name)) {
    name.resize(name.size() - 4);
    if (name.size() >= 7 && name[name.size() - 7] == '-') {
      bool hex = true;
      for (size_t i = name.size() - 6; i < name.size(); ++i) hex = hex && is_hex_char(name[i]);
      if (hex) name.resize(name.size() - 7);
    }
  }
  for (char& c : name) {
    if (c == '_') c = ' ';
  }
  return name.empty() ? leaf : name;
}

const char* event_icon(SoundEvent e) {
  switch (e) {
    case SoundEvent::saved: return "save";
    case SoundEvent::quick: return "scissors";
    case SoundEvent::shot: return "camera";
    case SoundEvent::started: return "record";
    case SoundEvent::stopped: return "stop";
    case SoundEvent::alert: return "alert";
  }
  return "save";
}

std::map<std::string, std::string> sound_picks(const Json& config) {
  std::map<std::string, std::string> picks;
  const Json& stored = config["sound_event_set"];
  if (stored.is_object()) {
    for (const auto& [key, value] : stored.fields()) {
      SoundEvent event = SoundEvent::saved;
      if (sound_event_from_key(key, event)) picks[key] = value.as_string();
    }
  }
  return picks;
}

std::string sound_leaf_for(const Json& config, const std::string& key) {
  const Json& sound_custom = config["sound_custom"];
  return sound_custom.is_object() ? sound_custom[key].as_string() : std::string();
}

const std::array<float, kWaveBars>& card_waveform(const std::string& id) {
  static std::map<std::string, std::array<float, kWaveBars>> cache;
  const auto found = cache.find(id);
  if (found != cache.end()) return found->second;
  std::array<float, kWaveBars> envelope{};
  const std::vector<uint8_t> wav = sound_render_wav(id, SoundEvent::saved);
  const std::vector<float> shape = wav_envelope(wav.data(), wav.size(), kWaveBars);
  for (int i = 0; i < kWaveBars && i < static_cast<int>(shape.size()); ++i) {
    envelope[static_cast<size_t>(i)] = shape[static_cast<size_t>(i)];
  }
  return cache.emplace(id, envelope).first->second;
}

const std::array<float, kRowBars>& set_waveform(const std::string& set, SoundEvent event) {
  static std::map<std::pair<std::string, int>, std::array<float, kRowBars>> cache;
  const std::string id = sound_set_or_default(set);
  const auto key = std::make_pair(id, static_cast<int>(event));
  const auto found = cache.find(key);
  if (found != cache.end()) return found->second;
  std::array<float, kRowBars> envelope{};
  const std::vector<uint8_t> wav = sound_render_wav(id, event);
  const std::vector<float> shape = wav_envelope(wav.data(), wav.size(), kRowBars);
  for (int i = 0; i < kRowBars && i < static_cast<int>(shape.size()); ++i) {
    envelope[static_cast<size_t>(i)] = shape[static_cast<size_t>(i)];
  }
  return cache.emplace(key, envelope).first->second;
}

std::map<std::string, std::array<float, kRowBars>>& custom_envelope_cache() {
  static std::map<std::string, std::array<float, kRowBars>> cache;
  return cache;
}

std::set<std::string>& custom_envelope_asked() {
  static std::set<std::string> asked;
  return asked;
}

const std::array<float, kRowBars>& custom_envelope(UiStore* store, SoundEvent event, const std::string& leaf) {
  static const std::array<float, kRowBars> zeros{};
  auto& cache = custom_envelope_cache();
  const auto found = cache.find(leaf);
  if (found != cache.end()) return found->second;
  auto& asked = custom_envelope_asked();
  if (asked.insert(leaf).second) {
    Json args = Json::object();
    args.set("event", Json(sound_event_key(event)));
    args.set("play", Json(false));
    store->bridge_call("sounds.preview", std::move(args),
                       [leaf](bool ok, const Json& data, const std::string&) {
                         if (!ok) return;
                         std::array<float, kRowBars> envelope{};
                         const auto& values = data["envelope"].items();
                         for (size_t i = 0; i < values.size() && i < envelope.size(); ++i) {
                           const double value = values[i].as_double(0.0);
                           envelope[i] = static_cast<float>(std::clamp(value, 0.0, 1.0));
                         }
                         custom_envelope_cache()[leaf] = envelope;
                       });
  }
  return zeros;
}

void add_piece(Json& args, const SoundCut& cut) {
  args.set("path", Json(cut.path));
  args.set("start", Json(cut.start));
  args.set("seconds", Json(cut.length));
}

void request_preview(UiStore* store, SoundEvent event, const std::string& set_id, uint32_t start_ms,
                     bool from_row = false, const SoundCut* cut = nullptr, int volume = -1) {
  Json args = Json::object();
  args.set("event", Json(sound_event_key(event)));
  if (volume >= 0) args.set("volume", Json(volume));
  if (!set_id.empty()) args.set("set", Json(set_id));
  if (cut) add_piece(args, *cut);
  const bool piece = cut != nullptr;
  const int event_index = static_cast<int>(event);
  store->bridge_call("sounds.preview", std::move(args),
                     [store, set_id, event_index, start_ms, from_row, piece](bool ok, const Json& data,
                                                                             const std::string& error) {
                       if (!ok) {
                         store->toast(UiToast::error, tr("The sound did not play"), error);
                         return;
                       }
                       SoundPreviewState& state = preview_state();
                       state.seconds = data["seconds"].as_double(0.0);
                       state.playing = state.seconds > 0.0;
                       state.set = set_id;
                       state.event = static_cast<SoundEvent>(event_index);
                       state.started_ms = start_ms;
                       state.from_row = from_row;
                       state.piece = piece;
                       store->dirty = true;
                     });
}

void import_sound(UiStore* store, Json args, bool* busy, bool close_cut_on_ok = false) {
  *busy = true;
  store->bridge_call("sounds.import", std::move(args), [store, busy, close_cut_on_ok](bool ok, const Json& config, const std::string& error) {
    *busy = false;
    if (!ok) {
      store->toast(UiToast::error, tr("The sound was not added"), error);
      return;
    }
    if (close_cut_on_ok) sound_cut().open = false;
    store->config = config;
    store->dirty = true;
  });
}

// A short file is used as it is. A longer one opens the choice of a piece under its row.
void choose_sound(UiStore* store, SoundEvent event, bool* busy, const std::string& label) {
  *busy = true;
  const std::string key = sound_event_key(event);
  Json pick = Json::object();
  pick.set("kind", Json("sound"));
  pick.set("title", Json(trf("Choose a sound for {name}", {{"name", label}})));
  store->bridge_call("app.pick_file", std::move(pick),
                     [store, event, key, busy](bool ok, const Json& data, const std::string& error) {
                       if (!ok) {
                         *busy = false;
                         store->toast(UiToast::error, tr("The file picker did not open"), error);
                         return;
                       }
                       const std::string path = data["path"].as_string();
                       if (path.empty()) {
                         *busy = false;
                         return;
                       }
                       Json args = Json::object();
                       args.set("path", Json(path));
                       store->bridge_call("sounds.open", std::move(args),
                                          [store, event, key, path, busy](bool opened, const Json& file, const std::string& open_error) {
                                            *busy = false;
                                            if (!opened) {
                                              store->toast(UiToast::error, tr("The sound was not added"), open_error);
                                              return;
                                            }
                                            const double seconds = file["seconds"].as_double(0.0);
                                            if (seconds <= kSoundMaxSeconds + 0.1) {
                                              Json whole = Json::object();
                                              whole.set("event", Json(key));
                                              whole.set("path", Json(path));
                                              import_sound(store, std::move(whole), busy);
                                              return;
                                            }
                                            SoundCut& cut = sound_cut();
                                            cut = SoundCut();
                                            cut.open = true;
                                            cut.event = event;
                                            cut.path = path;
                                            cut.seconds = seconds;
                                            for (const Json& value : file["envelope"].items())
                                              cut.envelope.push_back(static_cast<float>(std::clamp(value.as_double(0.0), 0.0, 1.0)));
                                            store->dirty = true;
                                          });
                     });
}

void pick_set(UiStore* store, const std::string& key, const std::string& set_id) {
  Json args = Json::object();
  args.set("event", Json(key));
  args.set("set", Json(set_id));
  store->bridge_call("sounds.choose", std::move(args),
                     [store](bool ok, const Json& config, const std::string& error) {
                       if (!ok) {
                         store->toast(UiToast::error, tr("The sound was not changed"), error);
                         return;
                       }
                       store->config = config;
                       store->dirty = true;
                     });
}

// The chosen piece of a long file: press or drag on the waveform to move it, then its length, play and use.
void cut_block(UiStore* store, ImVec2 min, float width, uint32_t now_ms, bool playing, double progress, bool* busy) {
  SoundCut& cut = sound_cut();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float wave_h = px(48);
  const ImVec2 max(min.x + width, min.y + wave_h);
  const auto clamp_start = [&] { cut.start = std::clamp(cut.start, 0.0, std::max(0.0, cut.seconds - cut.length)); };
  ImGui::SetCursorScreenPos(min);
  ImGui::InvisibleButton("##piece", ImVec2(width, wave_h), ImGuiButtonFlags_EnableNav);
  if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    const double at = (ImGui::GetIO().MousePos.x - min.x) / width * cut.seconds;
    cut.start = std::round((at - cut.length / 2) * 10.0) / 10.0;
    clamp_start();
  }
  const float piece_a = min.x + width * static_cast<float>(cut.start / cut.seconds);
  const float piece_b = std::max(piece_a + px(3), min.x + width * static_cast<float>((cut.start + cut.length) / cut.seconds));
  draw->AddRectFilled(min, max, pal().canvas);
  draw->AddRectFilled(ImVec2(piece_a, min.y), ImVec2(piece_b, max.y), with_alpha(pal().accent, 0.18f));
  const int bars = static_cast<int>(cut.envelope.size());
  for (int b = 0; b < bars; ++b) {
    const float x = min.x + px(2) + (width - px(6)) * static_cast<float>(b) / static_cast<float>(std::max(1, bars - 1));
    const float bar_h = std::max(px(1), cut.envelope[static_cast<size_t>(b)] * (wave_h - px(12)));
    draw->AddRectFilled(ImVec2(x, max.y - px(6) - bar_h), ImVec2(x + px(2), max.y - px(6)),
                        x >= piece_a - px(2) && x <= piece_b ? pal().accent : pal().line_strong);
  }
  draw->AddRect(ImVec2(piece_a, min.y), ImVec2(piece_b, max.y), pal().accent);
  if (playing) {
    const float x = piece_a + (piece_b - piece_a) * static_cast<float>(progress);
    draw->AddLine(ImVec2(x, min.y), ImVec2(x, max.y), pal().ink, px(1));
  }

  ImGui::SetCursorScreenPos(ImVec2(min.x, max.y + px(8)));
  if (icon_button("##play_piece", "play", tr("Play this piece"), playing, 28, 12)) request_preview(store, cut.event, {}, now_ms, false, &cut);
  ImGui::SameLine(0, px(8));
  if (icon_button("##earlier", "minus", tr("0.1 s earlier"), false, 28, 12)) cut.start -= 0.1, clamp_start();
  ImGui::SameLine(0, px(4));
  if (icon_button("##later", "plus", tr("0.1 s later"), false, 28, 12)) cut.start += 0.1, clamp_start();
  ImGui::SameLine(0, px(10));
  char at[48];
  const int tenths = static_cast<int>(std::lround(cut.start * 10.0));  // whole tenths first, or 59.99 reads as 0:60.0
  std::snprintf(at, sizeof at, "%d:%02d.%d", tenths / 600, tenths / 10 % 60, tenths % 10);
  ImGui::AlignTextToFramePadding();
  text(fonts().small, pal().muted, at);
  ImGui::SameLine(0, px(14));
  std::vector<std::string> lengths;
  for (const char* length : {"0.5", "1", "1.5", "2", "2.5", "3"}) lengths.push_back(trf("{n} s", {{"n", local_number(length)}}));
  int length = std::clamp(static_cast<int>(std::lround(cut.length * 2.0)) - 1, 0, static_cast<int>(lengths.size()) - 1);
  const float actions_x = min.x + width - px(160);
  const float slider_w = std::clamp(unpx(actions_x - ImGui::GetCursorScreenPos().x - px(12)), 90.0f, 230.0f);
  if (slider_steps("##length", length, lengths, slider_w)) {
    cut.length = (length + 1) * 0.5;
    clamp_start();
  }
  ImGui::SetCursorScreenPos(ImVec2(actions_x, max.y + px(8)));
  if (button(tr("Cancel##cut"), Variant::ghost, nullptr, false, 72, 28)) cut.open = false;
  ImGui::SameLine(0, px(8));
  if (button(tr("Use##cut"), Variant::primary, nullptr, *busy, 80, 28)) {
    Json args = Json::object();
    args.set("event", Json(sound_event_key(cut.event)));
    add_piece(args, cut);
    import_sound(store, std::move(args), busy, true);
  }
}

}  // namespace

void sounds_section(ViewEnv& env) {
  using namespace parts;
  UiStore* store = &env.store;
  const Json& config = env.store.config;
  begin_section("##sounds", tr("Sounds"));
  if (!config["notifications"].as_bool()) {
    begin_row(tr("Notifications are off"), tr("Turn them on under System to hear these sounds."), pal().warn);
    if (button(tr("Open System##open_system"), Variant::ghost, nullptr, false, 0, 28)) env.panel.settings = "system";
    end_row();
  } else if (!config["notification_sound"].as_bool()) {
    begin_row(tr("Notification sound is off"), tr("Previews still play here."), pal().warn);
    if (button(tr("Turn on##turn_on_sound"), Variant::normal, nullptr, false, 0, 28)) {
      set(env, "notification_sound", Json(true));
    }
    end_row();
  }

  const std::string base = sound_set_or_default(config["sound_set"].as_string());
  const std::map<std::string, std::string> picks = sound_picks(config);
  const std::vector<SoundSetInfo>& sets = sound_sets();
  const bool has_mix = base == kSoundMix || !picks.empty() || (config["sound_custom"].is_object() && !config["sound_custom"].fields().empty());

  begin_row(tr("Volume"), "", 0);
  int volume = static_cast<int>(config["sound_volume"].as_int(100));
  if (slider_commit("##sound_volume", volume, 0, 200, "%d%%")) {
    set(env, "sound_volume", Json(volume));
    // Said here: the preview runs on another worker and can start before the setting is written.
    request_preview(store, SoundEvent::saved, {}, env.now_ms, false, nullptr, volume);
  }
  end_row();
  ImGui::Dummy(ImVec2(0, px(8)));

  SoundPreviewState& playing = preview_state();
  double progress = 0.0;
  if (playing.playing) {
    const double elapsed = static_cast<double>(static_cast<int32_t>(env.now_ms - playing.started_ms)) / 1000.0;
    if (elapsed >= playing.seconds) {
      playing.playing = false;
    } else {
      progress = std::clamp(playing.seconds > 0.0 ? elapsed / playing.seconds : 0.0, 0.0, 1.0);
      anim_touch_slow();
    }
  }

  ImDrawList* draw = ImGui::GetWindowDrawList();

  // Clicking a card uses it for every sound; the play button only previews it. The person's own mix is the last card.
  const float avail = ImGui::GetContentRegionAvail().x;
  const float gap = px(8);
  const int columns = avail > px(600) ? 3 : 2;
  const float w = std::floor((avail - gap * (columns - 1)) / columns);
  const float h = px(72);
  const ImVec2 origin = ImGui::GetCursorScreenPos();

  static const SoundSetInfo kMixCard{kSoundMix, N_("Your mix")};
  const size_t cards = sets.size() + (has_mix ? 1 : 0);
  for (size_t i = 0; i < cards; ++i) {
    const bool mix = i == sets.size();
    const SoundSetInfo& info = mix ? kMixCard : sets[i];
    const ImVec2 min(origin.x + static_cast<float>(i % static_cast<size_t>(columns)) * (w + gap),
                     origin.y + static_cast<float>(i / static_cast<size_t>(columns)) * (h + gap));
    const ImVec2 max(min.x + w, min.y + h);
    const ImVec2 play_min(max.x - px(8) - px(24), min.y + px(8));
    const ImVec2 play_max(play_min.x + px(24), play_min.y + px(24));

    ImGui::SetCursorScreenPos(min);
    ImGui::PushID(info.id);
    ImGui::SetNextItemAllowOverlap();
    const bool tile_pressed = ImGui::InvisibleButton("sound_tile", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool tile_hovered = ImGui::IsItemHovered();
    const bool on = base == info.id;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool over_play =
        mouse.x >= play_min.x && mouse.x <= play_max.x && mouse.y >= play_min.y && mouse.y <= play_max.y;
    const bool hot = tile_hovered && !over_play;

    draw->AddRectFilled(min, max, on ? pal().canvas : hot ? pal().raised : pal().canvas);
    // The description is the title: no separate set name above it.
    draw->PushClipRect(ImVec2(min.x + px(10), min.y), ImVec2(play_min.x - px(6), max.y), true);
    put_text(draw, fonts().strong, fonts().strong->LegacySize, ImVec2(min.x + px(10), min.y + px(8)), pal().ink,
                  tr(info.name));
    if (!mix && sound_set_is_default(info) && text_width(fonts().strong, tr(info.name)) + text_width(fonts().label, tr("(default)")) + px(22) < play_min.x - min.x) {
      const float name_w = text_width(fonts().strong, tr(info.name));
      put_text(draw, fonts().label, fonts().label->LegacySize,
                    ImVec2(min.x + px(10) + name_w + px(6), min.y + px(9)), pal().muted, tr("(default)"));
    }
    draw->PopClipRect();

    const std::string mix_file = mix ? sound_leaf_for(config, "saved") : std::string();
    const std::array<float, kRowBars>* own = mix_file.empty() ? nullptr : &custom_envelope(store, SoundEvent::saved, mix_file);
    const std::array<float, kWaveBars>& envelope = card_waveform(mix ? sound_set_for(SoundEvent::saved, kSoundMix, picks) : info.id);
    const float bar_w = px(2);
    const float left = min.x + px(10);
    const float span = std::max(0.0f, (max.x - px(10)) - left - bar_w);
    const float bottom = max.y - px(8);
    const bool playing_this =
        playing.playing && !playing.from_row && !playing.piece && playing.set == info.id && playing.event == SoundEvent::saved;
    for (int b = 0; b < kWaveBars; ++b) {
      const float x = left + (kWaveBars > 1 ? span * static_cast<float>(b) / static_cast<float>(kWaveBars - 1) : 0.0f);
      const float level = own ? (*own)[static_cast<size_t>(b * kRowBars / kWaveBars)] : envelope[static_cast<size_t>(b)];
      const float bar_h = std::max(px(1), level * px(18));
      ImU32 color = on ? pal().accent : pal().line_strong;
      if (playing_this && static_cast<float>(b + 1) / static_cast<float>(kWaveBars) <= static_cast<float>(progress)) {
        color = on ? pal().ink : pal().accent;
      }
      draw->AddRectFilled(ImVec2(x, bottom - bar_h), ImVec2(x + bar_w, bottom), color);
    }

    const float border = on ? px(2) : 1.0f;
    draw->AddRect(ImVec2(min.x + border / 2, min.y + border / 2), ImVec2(max.x - border / 2, max.y - border / 2),
                  on ? pal().accent : hot ? pal().muted : pal().line, 0, 0, border);

    if (playing_this) {
      const ImVec2 halo_min(play_min.x - px(4), play_min.y - px(4));
      const ImVec2 halo_max(play_max.x + px(4), play_max.y + px(4));
      draw->AddRectFilled(halo_min, halo_max, with_alpha(pal().accent, 0.18f), px(2));
      draw->AddRect(halo_min, halo_max, pal().accent, px(2), 0, 1.0f);
    }

    if (!over_play) {
      tooltip_rect(min, max, mix ? std::string(tr("Use the sounds you chose yourself."))
                                 : trf("Use {set} for every sound.", {{"set", sound_set_label(info)}}) + (has_mix ? std::string(" ") + tr("Your mix is kept.") : std::string()));
    }

    ImGui::SetCursorScreenPos(play_min);
    const std::string tip = trf("Preview {set}", {{"set", sound_set_label(info)}});
    const bool play_pressed = icon_button("##play_set", "play", tip, playing_this, 24, 12);
    if (play_pressed) {
      request_preview(store, SoundEvent::saved, info.id, env.now_ms, false);
    } else if (tile_pressed && !over_play) {
      Json patch = Json::object();
      patch.set("sound_set", Json(info.id));
      store->set_config(patch);
      request_preview(store, SoundEvent::saved, info.id, env.now_ms, false);
    }
    ImGui::PopID();
  }
  const int card_rows = static_cast<int>((cards + static_cast<size_t>(columns) - 1) / static_cast<size_t>(columns));
  ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + static_cast<float>(card_rows) * (h + gap)));
  ImGui::Dummy(ImVec2(avail, 0));

  // Each sound: one row per event with its set picker and its own waveform preview.
  ImGui::Dummy(ImVec2(0, px(10)));
  text(fonts().small, pal().muted, tr("Each sound"));
  const ImVec2 rows_origin = ImGui::GetCursorScreenPos();
  const float row_w = ImGui::GetContentRegionAvail().x;
  const float row_h = px(52);
  SoundCut& cut = sound_cut();
  const float cut_h = px(100);
  float row_y = rows_origin.y;
  for (int index = 0; index < kSoundEventCount; ++index) {
    const SoundEvent event = static_cast<SoundEvent>(index);
    const std::string key = sound_event_key(event);
    const std::string label = sound_event_label(event);
    const std::string leaf = base == kSoundMix ? sound_leaf_for(config, key) : std::string();
    bool* busy = &g_import_busy[index];
    const ImVec2 row_min(rows_origin.x, row_y);
    row_y += row_h;
    const ImVec2 row_max(row_min.x + row_w, row_min.y + row_h);
    const bool row_hovered =
        ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && ImGui::IsMouseHoveringRect(row_min, row_max) &&
        !ImGui::IsAnyItemActive() &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (row_hovered) draw->AddRectFilled(row_min, row_max, pal().raised);
    if (index > 0) draw->AddLine(ImVec2(row_min.x, row_min.y), ImVec2(row_max.x, row_min.y), pal().line);

    const float select_w = px(160);
    const float wave_w = px(150);
    const float wave_h = px(32);
    const float select_x = row_max.x - select_w;
    const float wave_x = select_x - px(10) - wave_w;
    const float control_y = row_min.y + (row_h - wave_h) / 2;
    const ImVec2 wave_min(wave_x, control_y);
    const ImVec2 wave_max(wave_x + wave_w, control_y + wave_h);

    ImGui::PushID(key.c_str());

    ImGui::SetCursorScreenPos(wave_min);
    const bool wave_pressed = ImGui::InvisibleButton("##wave", ImVec2(wave_w, wave_h), ImGuiButtonFlags_EnableNav);
    const bool wave_hovered = ImGui::IsItemHovered();
    tooltip(tr("Play"));

    const std::array<float, kRowBars>* shape = nullptr;
    if (!leaf.empty()) {
      shape = &custom_envelope(store, event, leaf);
    } else {
      shape = &set_waveform(sound_set_for(event, base, picks), event);
    }
    const std::array<float, kRowBars>& envelope = *shape;
    const bool playing_row = playing.playing && playing.from_row && playing.event == event;
    const float icon_size = px(11);
    const float play_side = px(14);
    const ImVec2 row_play_min(wave_min.x + px(2), wave_min.y + (wave_h - play_side) / 2);
    const ImVec2 row_play_max(row_play_min.x + play_side, row_play_min.y + play_side);
    if (playing_row) {
      draw->AddRectFilled(row_play_min, row_play_max, with_alpha(pal().accent, 0.18f), px(2));
      draw->AddRect(row_play_min, row_play_max, pal().accent, px(2), 0, 1.0f);
    }
    draw_icon(draw, "play", ImVec2(row_play_min.x + (play_side - icon_size) / 2, row_play_min.y + (play_side - icon_size) / 2),
              icon_size, playing_row ? pal().accent : wave_hovered ? pal().ink : pal().muted, 1.7f, true);
    const float bar_w = px(2);
    const float bars_left = wave_min.x + px(18);
    const float bars_right = wave_max.x - px(4);
    const float span = std::max(0.0f, bars_right - bars_left - bar_w);
    const float bottom = wave_max.y - px(4);
    for (int b = 0; b < kRowBars; ++b) {
      const float x = bars_left + (kRowBars > 1 ? span * static_cast<float>(b) / static_cast<float>(kRowBars - 1) : 0.0f);
      const float bar_h = std::max(px(1), envelope[static_cast<size_t>(b)] * px(24));
      ImU32 color = wave_hovered ? pal().muted : pal().line_strong;
      if (playing_row &&
          static_cast<float>(b + 1) / static_cast<float>(kRowBars) <= static_cast<float>(progress)) {
        color = pal().accent;
      }
      draw->AddRectFilled(ImVec2(x, bottom - bar_h), ImVec2(x + bar_w, bottom), color);
    }
    if (wave_hovered) {
      draw->AddRect(ImVec2(wave_min.x + 0.5f, wave_min.y + 0.5f), ImVec2(wave_max.x - 0.5f, wave_max.y - 0.5f),
                    pal().line_strong);
    }

    const ImVec2 tile_min(row_min.x, row_min.y + (row_h - px(32)) / 2);
    const ImVec2 tile_max(tile_min.x + px(32), tile_min.y + px(32));
    draw->AddRectFilled(tile_min, tile_max, pal().raised);
    const float glyph = px(15);
    draw_icon(draw, event_icon(event), ImVec2(tile_min.x + (px(32) - glyph) / 2, tile_min.y + (px(32) - glyph) / 2),
              glyph, pal().ink);

    // The picker on the right already names the source; a second line only says what is happening now.
    const std::string state = *busy ? tr("Adding your file\xE2\x80\xA6") : std::string();
    const float text_x = tile_max.x + px(12);
    const float text_w = std::max(0.0f, wave_min.x - px(10) - text_x);
    const float line1_h = fonts().strong->LegacySize;
    const float line2_h = fonts().small->LegacySize;
    const float total_h = state.empty() ? line1_h : line1_h + px(2) + line2_h;
    const float text_y = row_min.y + (row_h - total_h) / 2;
    draw->PushClipRect(ImVec2(text_x, row_min.y), ImVec2(text_x + text_w, row_max.y), true);
    put_text(draw, fonts().strong, line1_h, ImVec2(text_x, text_y), pal().ink, label.c_str());
    if (!state.empty()) put_text(draw, fonts().small, line2_h, ImVec2(text_x, text_y + line1_h + px(2)), pal().muted, state.c_str());
    draw->PopClipRect();

    std::vector<std::string> items;
    items.reserve(sets.size() + 2);
    for (const SoundSetInfo& info : sets) items.push_back(tr(info.name));
    const bool has_file = !leaf.empty();
    if (has_file) items.push_back(trf("File: {file}", {{"file", custom_display_name(leaf, key)}}));
    const int own_index = static_cast<int>(items.size());
    items.push_back(tr("Your own file\xE2\x80\xA6"));
    std::vector<bool> emphasis(items.size(), false);
    emphasis[static_cast<size_t>(own_index)] = true;
    int selected = 0;
    if (has_file) {
      selected = static_cast<int>(sets.size());
    } else {
      const std::string effective = sound_set_for(event, base, picks);
      for (size_t si = 0; si < sets.size(); ++si) {
        if (effective == sets[si].id) {
          selected = static_cast<int>(si);
          break;
        }
      }
    }
    ImGui::SetCursorScreenPos(ImVec2(select_x, row_min.y + (row_h - ImGui::GetFrameHeight()) / 2));
    if (select("##select", items, selected, 160, *busy, {}, false, {}, false, {}, false, false, emphasis)) {
      if (selected == own_index) {
        choose_sound(store, event, busy, label);
      } else if (selected >= 0 && selected < static_cast<int>(sets.size())) {
        const std::string id = sets[static_cast<size_t>(selected)].id;
        pick_set(store, key, id);
        request_preview(store, event, id, env.now_ms, true);
      }
    }
    if (wave_pressed) request_preview(store, event, std::string(), env.now_ms, true);
    if (cut.open && cut.event == event) {
      cut_block(store, ImVec2(row_min.x, row_y + px(4)), row_w, env.now_ms, playing.playing && playing.piece, progress, busy);
      row_y += cut_h;
    }
    ImGui::PopID();
  }
  ImGui::SetCursorScreenPos(ImVec2(rows_origin.x, row_y));
  ImGui::Dummy(ImVec2(row_w, 0));
  end_section();
}

}  // namespace bx::ui
