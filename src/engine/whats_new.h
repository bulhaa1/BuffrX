// The "What's new" sheet for this version, shown when GitHub's release notes are not on this PC (replayed from
// About, or before the release is published). Rewrite it with BUFFRX_VERSION: a test fails until it is.
// Read docs/release-notes-guide.md first: layout, plain short words, and the Discord post.
#pragma once

namespace bx {

inline constexpr const char* kWhatsNewVersion = "0.8.0";

inline constexpr const char* kWhatsNew = R"(## Highlights
- **Linux, in beta.** The same BuffrX for Linux, tested on an Intel laptop. Not yet tested on NVIDIA or AMD cards.
- **Share links, fixed.** Links no longer give up halfway. A transfer that is cut off goes on from where it stopped.
- **Buffering comes back.** After a locked screen or a closed window, the buffer keeps trying until it runs again.
- **Your own sounds.** Your mix is kept, and you can pick a piece of a longer file.

## Recording
- Improved: Performance mode keeps the shape of your screen, and the smaller size or lower frame rate if you chose one. Settings now says what happens to your sound tracks.
- Improved: ultrawide screens record without black bars at 720p, 1080p and 1440p. Not yet tested on a real ultrawide screen. (#41)
- Improved: while the buffer waits for a picture, the log says why.
- Improved: the low memory warning is not repeated each time memory goes up and down.
- Fixed: the buffer could stay on Starting after you unlocked your PC. (#38)
- Fixed: a clip that gets stuck while saving no longer blocks every later save.
- Fixed: BuffrX stops trying to record a game when your graphics driver is lost, and tells you.

## Games
- Fixed: a game that stops giving a picture and is no longer in front gives the recording back.
- Fixed: Greenshot is no longer taken for a game.
- Fixed: long game names in other alphabets are no longer cut in the middle of a letter.

## Timeline
- Fixed: footage of a single game now carries the game's name, and clips you save from it go to that game's folder instead of Desktop.
- Fixed: footage that is in use while you delete it no longer goes missing from the list and stays on your disk.

## Editor
- Improved: full screen plays much smoother, and opens in one step.

## Library
- Improved: the small .buffrx-audio.json files beside your clips are now hidden on Windows. (#22)
- Fixed: you can keep typing a clip's new name after you switch to another window and back.

## Sharing
- Improved: links are faster on poor connections.
- Improved: the share window shows the speed, and says when it is connecting again.
- Fixed: a link that lost its connection a few times deleted what had already arrived.

## App
- **New:** Your mix holds the sounds you picked yourself. Trying another set no longer clears them.
- **New:** choose which part of a longer sound file to use, up to 3 seconds.
- **New:** one volume for all BuffrX sounds, under Settings > Theme.
- **New:** Linux packages: AppImage, deb, rpm and Arch.
- Fixed: a frozen editor or Timeline window can no longer hold up the rest of BuffrX.
- Fixed: lists in Settings no longer cut off their text at a larger interface size.
)";

}  // namespace bx
