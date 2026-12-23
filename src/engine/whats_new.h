// The "What's new" sheet for this version, shown when GitHub's release notes are not on this PC (replayed from
// About, or before the release is published). Rewrite it with BUFFRX_VERSION: a test fails until it is.
// Read docs/release-notes-guide.md first: layout, plain short words, and the Discord post.
#pragma once

namespace bx {

inline constexpr const char* kWhatsNewVersion = "0.7.0";

inline constexpr const char* kWhatsNew = R"(## Highlights
- **Audio, REworked.** Use more than one mic or output device, each with its own volume and mute. Your game gets its own track, and you are told if sound could not be recorded.
- **Timeline, reworked.** A new look with the video filling the window, steadier seeking, and saved clips you can search and favorite.
- **Multi-monitor support.** Record all your screens side by side in one wide clip. Thanks to @sirJavaDrinKer for the pull request (#33).
- **Custom sounds.** Pick a sound set, or use your own file for each event.
- **HDR.** Record in HDR with HEVC or AV1.
- **Editor.** Color, effects, transitions, music, undo and Shorts export.
- **Safer recording.** If an encoder fails, your footage is saved and another takes over. Not yet tested on real AMD or Intel cards.

## Recording
- **New:** HDR recording with HEVC or AV1. Pick SDR, Auto or HDR. If HDR cannot run, you get SDR and the reason.
- **New:** HDR clips that Windows cannot play get a viewing copy in the panel, Preview, editor and Timeline. It is SDR if your PC cannot make an HDR one.
- **New:** record all displays side by side, under Settings > Capture. Thanks @sirJavaDrinKer (#33). Not yet tested on a real second monitor.
- **New:** Settings and the tray show how your screen or game is being recorded.
- **New:** a one-time speed check picks settings your PC can handle, then buffering starts. It runs again if your graphics driver or recording settings change.
- **New:** Try my encoder again, after BuffrX switched to another one.
- Improved: if an encoder fails, BuffrX saves your footage, switches to another and tells you. Not yet tested on real AMD or Intel cards.
- Improved: if an encoder crashes BuffrX twice while it starts, your processor records instead. You are told and can try again.
- Improved: if your graphics driver restarts, BuffrX saves your footage and restarts itself if it must. A recording continues in a new file.
- Improved: screens wider than 4096 pixels use AV1 or HEVC, or are shrunk to 4096 if neither works.
- Improved: AMD and Intel bit rates stay within what the encoder allows.
- Improved: shared MP4 and MOV clips start playing faster.
- Improved: if the window you picked is not open yet, BuffrX waits for it instead of recording the whole screen.
- Improved: if recording your screen or window stops working, BuffrX tries to bring it back and tells you if it cannot.
- Improved: if a clip's parts cannot be joined, each finished part is saved as its own clip.
- Fixed: a save that starts late now ends where you pressed it.
- Fixed: saves made just before quitting or signing out are no longer lost.
- Fixed: waking from sleep or changing video settings no longer leaves an old window capture behind.
- Fixed: recording an HDR screen no longer gives a black picture.

## Games
- **New:** pick a running game in the panel to start buffering. BuffrX remembers it.
- **New:** see remembered games in Settings.
- **New:** games on the Never inject list are recorded from their window. Anti-cheat games are listed, but only VALORANT is blocked by default.
- **New:** if game capture crashes a game, window capture takes over. You can undo this.
- **New:** add a game by picking its .exe, also for Performance mode.
- Improved: windowed Steam, Epic, GOG, Xbox, Riot and EA games are recognized.
- Improved: BuffrX says why it cannot use game capture on a game, for example when the game runs as administrator.
- Improved: game capture comes back after sleep, screen wake or a driver reset.
- Fixed: a game whose window changed during sleep is recorded again.

## Audio
- **New:** use more than one mic or output device, each with its own volume and mute.
- **New:** keep a closed app in the list.
- **New:** a picture in Settings > Audio shows what goes on each of the six tracks, and why there are six.
- **New:** Mono microphone, for a mic heard only on the left.
- **New:** give a device its own recording track.
- **New:** a backup fills in sound an app's track missed. A card tells you if sound could not be recorded.
- Improved: your game gets its own track, and one other app can too.
- Improved: desktop, game, app and mic sound each go to a fixed track. Old audio settings carry over.
- Improved: Noise gate is now Noise cancelling, with a strength setting.

## Timeline
- **New:** 15s, 30s and 60s buttons clip the last seconds.
- **New:** saved clips have search, a game filter, favorites, rename, delete, copy and show in folder.
- **New:** HDR footage is labelled HDR.
- **New:** Ctrl+Z puts back a marker you removed.
- **New:** delete all Timeline footage at once, under Settings > Storage.
- Improved: a click or a drag on the Timeline bar keeps the video playing afterwards. Drawing a clip range pauses it.
- Improved: holding an arrow key moves smoothly along the bar.
- Improved: dragging far along the bar shows the picture for that moment.
- Improved: stepping back from Live stays on what you just saw instead of jumping several seconds back.
- Improved: closing and reopening the Timeline within five minutes returns to the moment you were reviewing.
- Improved: marking a clip start or end during Live holds the picture.
- Improved: a very slow seek no longer moves the playhead away while it is still loading.
- Fixed: going to the very end of the footage shows the last picture.
- Fixed: Space and Esc work after you use the volume slider.
- Fixed: with Caps Lock on, M adds a marker again instead of muting.
- Fixed: a click while the mouse wheel is still scrolling is no longer overridden.
- Fixed: the preview restarts itself once after a playback error.
- Fixed: removing old footage no longer stops the video.
- Fixed: zooming quickly no longer loses steps.
- Fixed: changing the PC's clock no longer deletes the footage being recorded.
- Fixed: a long save no longer holds up other actions or reports a failure for a save that still finishes.
- Fixed: a brief read error no longer stops the video.
- Fixed: replaying up to the newest footage waits for the next piece instead of stopping.
- Fixed: the Timeline hover picture and marker tags no longer run off the screen.
- Fixed: marker tags stay readable when the Timeline is zoomed far out.
- Fixed: Clip just after a pause takes the footage you are watching, not the gap before it.
- Fixed: the Saving message stays up, and counts, until the clip is written.

## Editor
- **New:** exposure, highlights, shadows, warmth, tint, vibrance, Smooth motion, Sharpen and Vignette.
- **New:** apply the look to one clip or all.
- **New:** transitions between clips and music under the whole video.
- **New:** export as Original, Discord or Shorts (9:16), and keep HDR or turn it into SDR.
- **New:** see the rough file size before you save.
- **New:** undo and redo for the whole edit.
- **New:** drag blocks on the editor timeline to move them.
- **New:** Start this clip over undoes every change to one clip.
- **New:** press V to see the original, or P to save the frame as a screenshot.
- **New:** select, move, resize, recolor and delete screenshot marks.
- **New:** Circle, Marker, Steps and Copy for screenshots.
- Improved: a mixer sets volume, mute and listen alone for each sound track. Each track has its own row.
- Improved: if an encoder fails during export, the next one is tried.
- Improved: a cancelled export removes its leftover files.
- Fixed: you cannot edit a screenshot while Replace original saves it.
- Fixed: joined clips at Original size get no black bars when the first is cropped.
- Fixed: if a disk error stops an export, you are told. A short clip is no longer saved as finished.
- Fixed: pressing Cancel as Replace original finishes no longer deletes the original.

## Library
- **New:** a Recordings tab in the library and quick panel.
- **New:** search, favorites and sorting.
- **New:** full-screen previews.
- **New:** Copy screenshot to clipboard, ready to paste. It is off until you turn it on.
- **New:** HDR clips are labelled HDR.
- Improved: clips are sorted into game and program folders, edits beside originals. Old files move once. Nothing is deleted or overwritten, only empty folders are removed.

## Sharing
- Improved: Shrink for Discord keeps the video of clips with several sound tracks, and the mixed sound when it can.
- Improved: Shrink for Discord turns HDR into SDR, checks sound tracks and leaves small screenshots as they are.
- Improved: a failed share removes its leftover files.
- Fixed: Shrink for Discord waits for a long save to finish.
- Fixed: a clip that arrives while you play fullscreen no longer opens BuffrX over the game.
- Fixed: the small picture sent with a shared clip is checked before it is shown.
- Fixed: Shrink for Discord no longer makes a silent clip from one with several sound tracks.
- Fixed: sharing has the latest security fixes.

## Look and layout
- **New:** Sorbet and Harbor themes.
- Improved: Timeline has a new look. The video fills the window, with controls on top.
- Improved: in the editor, Speed is now in the Edit tab, next to a new Effects tab.
- Improved: the editor's Maximize button makes it bigger inside the panel.
- Improved: the screenshot Mosaic tool is now called Pixelate.
- Improved: a clearer question when you close the editor without saving.
- Improved: the Audio mixer lists mics, output devices and apps together.
- Improved: excluding and restoring an app is now called Don't record and Record again.
- Improved: at the same UI scale, the main window is bigger, and the quick panel has slightly bigger text.
- Improved: the quick panel names saves by kind and length, with the date and time under each.
- Improved: the editor's trim and sound lanes have a fixed, slimmer height.
- Improved: the About page has a new look.
- Improved: the Shared with me folder is now called Received.
- Improved: Show notifications is now called Enable notifications.
- Improved: updates show download and install progress.
- Improved: the What's new text is in normal case and easier to read.

## App
- **New:** the About page tells why BuffrX was made.
- **New:** notification sound sets, a sound for each event, or your own files.
- **New:** hide notification cards and keep the sounds.
- **New:** a GPU self-test.
- Improved: Compatibility report is now a Bug report file: hardware, settings, recent problems and log. Nothing is sent.
- Improved: before restarting to update, BuffrX also warns you about clips still being sent or received, and about the replay buffer.
- Improved: a failed update is retried. After three failed installs you get the release page.
- Improved: if settings cannot be saved, BuffrX keeps them, retries and tells you.
- Improved: a folder path that is too long is refused with a message.
- Fixed: updates can replace read-only program files.
- Fixed: a virus scanner holding the download no longer breaks updates.
- Fixed: the Discord button on the About page opens an invite that works.

## Removed
- The Automatic and Selected apps audio switch, and automatic tracks for up to three apps.
- The History list in the main panel.
- The Hide video button in Timeline.
- The AMD Rate control setting. AMD now uses standard VBR.
- The Frost hide option in the screenshot editor.
)";

}  // namespace bx
