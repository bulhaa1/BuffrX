// Pieces the panel, the quick panel and Settings share: the actions (each a protocol
// command whose failure becomes a toast), the titlebar, thumbnails, the clip card's menu, the rename and
// delete dialogs and the hotkey recorder.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ui_format.h"
#include "ui_views.h"
#include "ui_widgets.h"

namespace bx::ui::parts {

// The actions every surface offers.
void toggle_buffer(ViewEnv& env);
void save_clip(ViewEnv& env);
bool draw_save_feedback(ViewEnv& env, ImDrawList* draw, ImVec2 icon, float size, ImU32 color);
void quick_clip(ViewEnv& env);
void screenshot(ViewEnv& env);
void toggle_recording(ViewEnv& env);
// `preview`: the clip plays first, in the editor process; Edit there turns it into the editor.
void open_editor(ViewEnv& env, const std::vector<std::string>& files, bool preview = false);
void set(ViewEnv& env, const char* key, Json value);  // one setting

// The audio program list, shared by Settings > Audio and the panel's mixer: one row per program (two windows
// of one exe are one process-loopback source), its measured activity, and the state the engine reports for a
// selected slot. Pure reads of the lists already on hand; nothing here samples or lists on its own.
std::string lower_text(std::string text);
bool same_program(const std::string& left, const std::string& right);
bool own_audio_program(const std::string& exe);
std::string program_name(const std::string& exe);
// Explorer's picker for a program, anywhere one is named. `chosen` gets the full path; a cancel does nothing.
void browse_program(UiStore& store, const char* title, std::function<void(const std::string&)> chosen);
std::vector<Json> audio_program_choices(const Json& windows);
float program_peak(const Json& sessions, const std::string& exe);
bool program_sounding(const Json& sessions, const std::string& exe);
void audio_speaker_prune(const std::vector<std::string>& keep);
// A program's speaker, its waves moving only while its meter says it sounds and only where it is seen.
// With `images`, the program's own icon takes its place (an accent bar under it while it sounds); no icon, the speaker.
void audio_speaker_icon(const Json& sessions, const std::string& exe, ImVec2 at, float size, uint32_t now_ms,
                        PanelState& panel, ImageCache* images = nullptr);
// The program's own icon at a point, `size` px square, or false when it has none yet (the caller draws its own glyph).
bool draw_program_icon(ImageCache& images, const std::string& exe, ImVec2 at, float size, float alpha = 1.0f);
std::string audio_slot_hint(const Json& status, size_t index, bool game, const std::string& name);
// How the six audio tracks are shared out: what is recorded on the left, the tracks on the right, a line from each
// group to its track, and "Why 6 tracks?" under it. Drawn in a child of `width` x `height` (window pixels) that
// scrolls when it does not fit. Pressing an app moves it between Sound and the own track, as its row does.
void audio_diagram(ViewEnv& env, float width, float height);
// The height the diagram wants at `width`, so Settings can size it (window pixels).
float audio_diagram_height(ViewEnv& env, float width);
// The colour of one of the six tracks, as the diagram and the panel pane both draw it.
ImU32 track_color(int track);

// The Timeline: the panel's and the tray's TIMELINE entry opens (or closes) the preview, and the notices a writer
// state change earns once - started, paused outside the game, stopped for disk space. Called once per frame.
void timeline_action(ViewEnv& env);
void timeline_notices(UiStore& store);

// The frameless window's titlebar: mark, wordmark, title, the caller's buttons, then minimise /
// close. Registers itself as the window's drag handle.
void titlebar(ViewEnv& env, const std::string& title, const std::function<void()>& buttons);
// A titlebar button: an icon button the window does not drag on.
bool bar_button(ViewEnv& env, const char* id, const char* icon, const std::string& tip, bool active = false);
// The update's one-line state, or "" when nothing is on offer: "UPDATE READY", "GETTING UPDATE",
// "UPDATE FAILED" or "UPDATE AVAILABLE". The badge and the titlebar's label share it, so they never disagree.
std::string update_state_text(const ViewEnv& env);
// The update badge and its drop-down: the version running and the one on offer, nothing else. Draws nothing
// when there is no newer release; true when it drew, so the caller can lay the next button after it. `compact`
// makes it small enough for the quick panel's hint bar; `with_label` draws the state text immediately before it.
bool update_badge(ViewEnv& env, bool compact = false, bool with_label = false);
// The restart prompt, once per downloaded version: restart now, or later (the next launch applies it).
void update_restart_dialog(ViewEnv& env);

ImU32 tone_color(Tone tone);
void apply_profile(ViewEnv& env, int index);  // profiles.apply, then the profiles and config read again
// A thumbnail (or the screenshot itself) filling `size`, cropped to cover; an icon while it loads.
// `zoom` shows 1/zoom of the picture, centred (a hovered card's picture grows a little); 1 is the whole picture.
void thumbnail(ViewEnv& env, const UiMedia& item, ImVec2 min, ImVec2 size, float rounding, float zoom = 1.0f);
// A picture from a file already on disk (a Timeline session's poster), fitted the same way; `icon` while it loads.
void picture(ViewEnv& env, const std::string& path, const char* icon, ImVec2 min, ImVec2 size, float rounding, float zoom = 1.0f);
// A small boxed "HDR" mark in the panel's own ink, drawn at the thumbnail's top-left corner.
void hdr_mark(ImDrawList* draw, ImVec2 at);

const UiMedia* find_media(const ViewEnv& env, const std::string& file);

// Favorites: the star on a card, in the menu and in the preview toolbar. The set lives in the store and
// ui.json; toggling marks the store dirty and the layout saved.
bool toggle_favorite(ViewEnv& env, const UiMedia& item);
void favorite_button(ViewEnv& env, const char* id, const std::string& file, float size = 28, float glyph = 15);

std::vector<LinkView> link_views(const Json& state);
void copy_link(UiStore& store, const std::string& url);
void link_stop_button(ViewEnv& env, const char* id, const LinkView& link, float size, float icon_size, bool framed);
void open_preview(ViewEnv& env, const UiMedia& item, const std::vector<UiMedia>& list);
// The card's "…" menu: preview, edit, copy, show in folder, open, rename, delete.
void media_menu(ViewEnv& env, const char* popup_id, const UiMedia& item, const std::vector<UiMedia>& list);
// A Timeline card's menu: preview the footage, trim a clip out of it, erase it (asked twice, as Settings asks), show it.
void session_menu(ViewEnv& env, const char* popup_id, bool armed, const std::function<void(const char* action)>& run);
void run_media_action(ViewEnv& env, const std::string& action, const UiMedia& item, const std::vector<UiMedia>& list);

// The share sheet: opens for one library file and starts fitting it to the upload limit (the setting,
// or `limit_mib`). Drawn by media_dialogs; closing it cancels a job nobody used.
void open_share(UiStore& store, PanelState& panel, const UiMedia& item, int limit_mib = 0);
inline void open_share(ViewEnv& env, const UiMedia& item, int limit_mib = 0) { open_share(env.store, env.panel, item, limit_mib); }
void close_share(UiStore& store, PanelState& panel);

std::string hotkey_label(const std::string& action);
void hotkey_recorder(ViewEnv& env);
void media_dialogs(ViewEnv& env);
void open_import(ViewEnv& env);  // the sheet that brings in videos from other clip apps

// The once-after-an-install changelog sheet: this build's release notes, or a button that asks GitHub for
// them. Also the one place version_seen moves forward.
void whats_new(ViewEnv& env);

}  // namespace bx::ui::parts
