// The controls in ImGui: icons stroked from the shared path set, the logo's place, panes with their
// titles set into the border, buttons, a square switch, segmented choices, selects, key caps, cell
// meters, the dial, sliders that commit on release, settings sections and rows.
// Everything is flat and square. Views compose these; none of them knows which theme is on.
#pragma once

#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "imgui.h"
#include "ui_anim.h"
#include "ui_store.h"
#include "ui_theme.h"

namespace bx::ui {

// The theme and scale every widget reads, set once per frame by the window that draws.
void set_theme(const Palette* palette, const Fonts* fonts, float scale);
const Palette& pal();
const Fonts& fonts();
float px(float value);    // design pixels → window pixels
bool layout_settling();   // a settings row moved this frame and wants one more; reading it clears it
float unpx(float value);  // window pixels → design pixels

void draw_icon(ImDrawList* draw, const std::string& name, ImVec2 min, float size, ImU32 color, float stroke = 1.7f,
               bool fill = false);
// A five-point star centred at `center`: filled for a favorite, stroked otherwise.
void draw_star(ImDrawList* draw, ImVec2 center, float size, ImU32 color, bool filled, float stroke = 1.6f);
void draw_mark(ImDrawList* draw, ImVec2 center, float size, ImU32 accent);  // the BuffrX mark, filled
// The mark's sampled bitmap, made once with the interface's device (UiHost::ensure_device). Until it exists the mark is
// drawn from its triangles.
void set_mark_texture(ImTextureID texture);
// The mark in the text colour (or an explicit tint), `size` units square, sampled from the antialiased bitmap.
void draw_app_icon(ImDrawList* draw, ImVec2 center, float size, ImU32 tint = 0);
void spinner(ImDrawList* draw, ImVec2 center, float radius, ImU32 color);

// Every text goes through these, never straight to ImGui: they join Arabic letters, order right-to-left runs, break Chinese and
// Japanese lines and give Turkish its capitals (ui_script.h). In the scripts ImGui sets right they are ImGui's own calls.
ImVec2 text_size(ImFont* font, float size, float wrap, const char* value, const char* end = nullptr);
void put_text(ImDrawList* draw, ImFont* font, float size, ImVec2 at, ImU32 color, const char* value, const char* end = nullptr, float wrap = 0);
std::vector<std::string> text_lines(ImFont* font, float size, const std::string& value, float width);  // where a text breaks at `width`; put_text() draws each
std::string drawn(const std::string& value);  // one line in the current font, for an ImGui call that draws a text itself
void render_ellipsis(ImDrawList* draw, ImVec2 min, ImVec2 max, float right, const std::string& value);
void unformatted_wrapped(const std::string& value, float width);
void set_tooltip(const std::string& value);
void text(ImFont* font, ImU32 color, const std::string& value);
// hover_tip false: the caller draws its own hover card, so the plain tooltip would stack under it.
// Centred in the box, set smaller when it is too long for it and cut when that is not enough; true when it was cut.
bool put_fitted(ImDrawList* draw, ImFont* font, ImVec2 min, ImVec2 max, ImU32 color, const std::string& value);
void text_ellipsis(ImFont* font, ImU32 color, const std::string& value, float max_width, bool hover_tip = true);
void text_wrapped(ImFont* font, ImU32 color, const std::string& value, float width);
// A field label: small, lower case. `color` 0 keeps it muted; the width drawn is returned so a control can sit beside it.
float label(const std::string& value, ImU32 color = 0);
float text_width(ImFont* font, const std::string& value);
void tooltip(const std::string& value, float wrap_width = 0);  // for the item just drawn, on hover
void tooltip_rect(ImVec2 min, ImVec2 max, const std::string& value, float wrap_width = 0);  // for an area with no item
// A window of its own sits over this rectangle (the clip page's WebView2 child): a hint is never drawn under it, so one that would
// land there is set above the pointer instead. Cleared (min == max) each frame the page is not shown.
void hint_keepout(ImVec2 min, ImVec2 max);

// A pane: a flat face on the ground with a 1 px seam, its title set into the top border and an optional
// aside at the border's right end. `focused` draws the 2 px accent border; `hover` draws the same border while the
// pointer is anywhere on the pane, for a pane that is itself one target. size.y == 0 fits the content. `padding_y`
// is the pane's inner padding top and bottom; a shorter one trims a pane whose last line needs a tighter foot.
void begin_pane(const char* id, const std::string& title, ImVec2 size, bool focused = false,
                const std::string& aside = std::string(), ImGuiWindowFlags flags = 0, bool hover = false,
                float padding_y = 13.0f, bool highlight = false);
void end_pane(float trim_bottom = 0.0f);
// The same frame drawn around a box the caller laid out itself.
void draw_pane(ImDrawList* draw, ImVec2 min, ImVec2 max, const std::string& title, bool focused = false,
               const std::string& aside = std::string());
// Escape, or B on a controller, for the dialog being drawn. Not while a list is open over it, nor in the frame that press closed the list.
// Ask on every frame.
bool cancel_pressed();
// One of two columns that stand side by side, as a child window. Up and down stay in the column they started in: ImGui counts a
// step to the side as nearly free, so down from the clip filters used to land on Save clip in the other column. Left and right
// cross to the nearest row of the other one: ImGui only crosses to a row at exactly the same height.
void begin_nav_column(const char* id, ImVec2 size, ImGuiChildFlags child, ImGuiWindowFlags flags);
void end_nav_column();
// Use for paint only. ImGui remembers the last click for shortcuts after the navigation cursor hides.
bool item_focus_visible();
// Unmistakable animated 2 px Omarchy accent focus cursor around any focused control (keyboard or controller).
void draw_focus_ring(ImDrawList* draw, ImVec2 min, ImVec2 max, bool focused);
// Cell meters: `count` cells lit from the start up to `value` (0..1). The vertical one is a level meter
// (ok, then warn, then danger in its top eighth).
void cells(float width, float value, int count, float height = 8, ImU32 color = 0);
void vcells(float height, float value, int count, float width = 10);

bool icon_button(const char* id, const char* icon, const std::string& tip, bool active = false, float size = 30,
                 float icon_size = 16, bool danger_hover = false, bool danger = false);
enum class Variant { normal, primary, ghost, danger };
bool button(const char* label, Variant variant = Variant::normal, const char* icon = nullptr, bool disabled = false,
            float width = 0, float height = 32, bool focus_ring = true);
// A switch: true when it was flipped (the caller writes the new value). `scale` shrinks the frame, the knob and its slot together.
bool toggle(const char* id, bool on, bool disabled = false, float scale = 1.0f);
// A square box that ticks, for one choice beside its label in a row.
bool checkbox(const char* id, bool on, bool disabled = false);
// A compact on/off chip for a group of related switches on one row: true when pressed (the caller writes the new value).
bool toggle_chip(const char* id_label, bool on, bool disabled = false, float height = 26);
// `hints`: one line per cell; the row's description follows the cell under the pointer, and the chosen one's otherwise.
bool segmented(const char* id, const std::vector<std::string>& labels, int& selected, float cell = 0.0f, float height = 28.0f,
               ImFont* font = nullptr, float padding = 12.0f, const std::vector<std::string>& hints = {});
// `right`: a right-aligned second column per row, for a count beside a name.
// `unavailable`: one flag per label; a flagged row is drawn grey and cannot be pressed, clicked or reached with the keys.
// `emphasis`: one flag per label; a flagged row gets the accent text and a divider above it (an action among choices).
// `fit_choices`: false keeps an explicit field width, for related fields that should match.
bool select(const char* id, const std::vector<std::string>& labels, int& selected, float width = 220,
            bool disabled = false, const std::vector<std::string>& hints = {}, bool strong = false,
            const std::vector<std::string>& right = {}, bool compact_rows = false,
            const std::vector<bool>& unavailable = {}, bool fit_choices = true, bool flat = false,
            const std::vector<bool>& emphasis = {});
// Keycaps for a chord; clickable ones rebind it.
bool chord_button(const char* id, const std::string& chord, const std::string& tip, bool clickable = true,
                  float height = 20, bool on_accent = false);
float chord_width(const std::string& chord, float height = 20);  // what chord_button will take, in window pixels
// An integer slider that reports only when the user lets go (no engine write per drag step).
bool slider_commit(const char* id, int& value, int minimum, int maximum, const char* format, float width = 220);
bool slider_vertical_commit(const char* id, float& value, float height, bool disabled);
// A slider that locks onto named steps (ticks on the rail, the chosen name beside it): reports the chosen index on release,
// or at once from the arrows and the wheel.
bool slider_steps(const char* id, int& index, const std::vector<std::string>& labels, float width);
// A horizontal volume fader over its own level meter (16 units tall): commits on release, the arrows and the wheel at once.
bool meter_fader_commit(const char* id, float& value, float level, float width, bool disabled, bool wheel = true);
void level_bar(float width, float value, float height = 4);
// A text field for `value`; true when it was committed (Enter or leaving the field).
// `flags`: ImGuiInputTextFlags (Password for a secret).
bool text_field(const char* id, std::string& value, float width, const char* hint = nullptr, int max_length = 256,
                int flags = 0, bool flat = false);

// The buffer as a tape: the seconds held, large, over a row of cells from the buffer's length ago to now,
// with the quarters labelled. The whole strip starts and stops the buffer: true when clicked.
bool timeline(const char* id, const std::string& state, double filled, double seconds, uint32_t pulse_age_ms, float width,
              float height_px = 0.0f);

// The natural height of the tape, in window pixels: the count, one row of cells and the legend.
float timeline_height();

// A settings card with a title (and optional right-aligned aside), holding rows. width < 0 fills the page; a card whose
// rows carry no labels ends at its own last control instead of at a stretch of empty face.
void begin_section(const char* id, const std::string& title, const std::function<void()>& aside = {}, float width = -1.0f);
void end_section(float trim_bottom = 0.0f);
// One settings row: the label on the left, the controls the caller draws after it at the right seam. A hint
// with no colour is a description and shows as a tooltip while the row is hovered; a hint with a colour is
// state (a path, a version, a problem) and stays on the row. control_h is the height of a control taller than
// the usual 28 px row, so the label is centred on it rather than on the row. value is a chosen value shown beside
// the label in the muted colour, so it reads as the answer to the label instead of another setting.
void begin_row(const std::string& label, const std::string& hint = std::string(), ImU32 hint_color = 0,
               float control_h = 0, const std::string& value = std::string(), ImU32 label_color = 0);
void end_row();
bool advanced(const char* id, const std::string& title, bool& open);  // the one disclosure per section
void note(const std::string& value, bool warn = false);

void draw_toasts(UiStore& store, ImVec2 anchor_bottom_right, float width);

}  // namespace bx::ui
