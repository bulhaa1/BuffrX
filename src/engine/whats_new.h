// The "What's new" sheet for this version, shown when GitHub's release notes are not on this PC (replayed from
// About, or before the release is published). Rewrite it with BUFFRX_VERSION: a test fails until it is.
// Read docs/release-notes-guide.md first: layout, plain short words, and the Discord post.
#pragma once

namespace bx {

inline constexpr const char* kWhatsNewVersion = "0.8.0";

inline constexpr const char* kWhatsNew = R"(## Highlights
- **Linux, in beta.** The same BuffrX for Linux, tested on an Intel laptop. Not yet tested on NVIDIA or AMD cards.
- **Share links, fixed.** Links are faster, connect directly on more networks, and a download that is cut off goes on from where it stopped.
- **Bring your old clips.** Import finds videos from NVIDIA App, OBS, Medal and more, or you choose the folder.
- **Buffering comes back.** After a locked screen or a closed window, the buffer keeps trying until it runs again.
- **Your own sounds.** Your mix is kept, and you can pick a piece of a longer file.

## Recording
- Improved: Performance mode keeps the shape of your screen, and the smaller size or lower frame rate if you chose one. Settings now says what happens to your sound tracks.
- Improved: ultrawide, upright and other unusual screens record in their own shape, without black bars. Not yet tested on a real ultrawide screen. (#41)
- Improved: a 16:9 game on an ultrawide screen is recorded without black bars, and so is a 21:9 game on a 32:9 screen.
- Improved: while the buffer waits for a picture, the log says why.
- Improved: the low memory warning is not repeated each time memory goes up and down.
- Fixed: Performance mode with Stretch no longer enlarges the picture of a small screen.
- Fixed: the buffer could stay on Starting after you unlocked your PC. (#38)
- Fixed: a clip that gets stuck while saving no longer blocks every later save.
- Fixed: BuffrX stops trying to record a game when your graphics driver is lost, and tells you.

## Games
- Fixed: a game that stops giving a picture and is no longer in front gives the recording back.
- Fixed: Greenshot and T3 Code are no longer taken for a game.
- Fixed: a borderless game in the middle of an ultrawide screen is now found.
- Fixed: long game names in other alphabets are no longer cut in the middle of a letter.

## Timeline
- **New:** press Screen share in the Timeline and your friends can see it when you share your screen on Discord. It is off every time you open the Timeline.
- Fixed: footage of a single game now carries the game's name, and clips you save from it go to that game's folder instead of Desktop.
- Fixed: footage that is in use while you delete it no longer goes missing from the list and stays on your disk.
- Fixed: stopping at the wrong moment no longer leaves an empty piece at the end of the Timeline.
- Fixed: opening a session again while it is still recording now shows its newest footage.

## Editor
- Improved: full screen plays much smoother, and opens and closes without a flicker.
- Improved: the editor opens in the middle of your screen.
- Improved: adding files starts in your clips folder.
- Fixed: AVI files you pick now open in the editor.

## Library
- **New:** Import brings in videos from NVIDIA App, AMD Adrenalin, OBS, Medal, SteelSeries Moments, Outplayed, Xbox Game Bar, Revidi or any folder. Not yet tried with a real AMD, Medal, Outplayed or Revidi folder.
- **New:** imported videos go to their game's folder and keep their date. Your originals stay where they are.
- Improved: the small .buffrx-audio.json files beside your clips are now hidden on Windows. (#22)
- Fixed: you can keep typing a clip's new name after you switch to another window and back.

## Sharing
- **New:** YouTube, TikTok, Instagram, X, Facebook and Reddit. BuffrX opens the site and shows your file, ready to drag in. It makes a copy the site can take when it needs one.
- Improved: pick the size beside Copy: the original, or 20, 50, 100 or 500 MB. In the share window it replaces Shrink for Discord.
- **New:** a download waits when your friend's PC is off, and goes on after you restart BuffrX. You can hide it while it waits.
- Improved: two PCs connect directly on more networks, so links are faster there.
- Improved: links keep their speed on a poor connection.
- Improved: your PC stays awake while a clip is being sent or received.
- Improved: the share window shows the speed, and says when it is connecting again.
- Improved: a clip you receive goes straight to the drive your clips are on, so it needs less free space.
- Improved: BuffrX looks for a new connection at once when you change Wi-Fi or turn a VPN on or off.
- Fixed: a link that lost its connection a few times deleted what had already arrived.
- Fixed: continuing a download could say the disk is full when there was room for the rest.

## Look and layout
- Improved: the share window is one list. Copy, BuffrX link, Discord and each site are one press.
- Improved: Browse in the editor is now called Import.

## App
- **New:** Your mix holds the sounds you picked yourself. Trying another set no longer clears them.
- **New:** choose which part of a longer sound file to use, up to 3 seconds.
- **New:** one volume for all BuffrX sounds, under Settings > Theme.
- **New:** Linux packages: AppImage, deb, rpm and Arch.
- Fixed: a frozen editor or Timeline window can no longer hold up the rest of BuffrX.
- Fixed: lists in Settings no longer cut off their text at a larger interface size.
- Fixed: buttons and lists keep their borders on a small screen.
)";

}  // namespace bx
