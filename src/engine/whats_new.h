// The "What's new" sheet for this version, shown when GitHub's release notes are not on this PC (replayed from
// About, or before the release is published). Rewrite it with BUFFRX_VERSION: a test fails until it is.
// Read docs/release-notes-guide.md first: layout, plain short words, and the Discord post.
#pragma once

namespace bx {

inline constexpr const char* kWhatsNewVersion = "0.8.0";

inline constexpr const char* kWhatsNew = R"(## Highlights
- **Linux, in beta.** One command installs it on any distribution. Tested on Intel laptops. Not yet tested on NVIDIA or AMD cards.
- **Share links, fixed.** Links are faster, connect directly on more networks, and a download that is cut off goes on from where it stopped.
- **Bring your old clips.** Settings > Storage finds the clips NVIDIA App, OBS, Medal and more saved, and imports them in one press.
- **Buffering comes back.** After a locked screen or a closed window, the buffer keeps trying until it runs again.
- **Your language.** BuffrX speaks 29 languages and starts in the one your system uses.

## Recording
- Improved: Performance mode keeps the shape of your screen, and the smaller size or lower frame rate if you chose one. Settings now says what happens to your sound tracks.
- Improved: ultrawide, upright and other unusual screens record in their own shape, without black bars. Not yet tested on a real ultrawide screen. (#41)
- Improved: a 16:9 game on an ultrawide screen is recorded without black bars, and so is a 21:9 game on a 32:9 screen.
- Improved: while the buffer waits for a picture, the log says why.
- Improved: the low memory warning is not repeated each time memory goes up and down.
- Fixed: Performance mode with Stretch no longer enlarges the picture of a small screen.
- Fixed: the buffer could stay on Starting after you unlocked your PC. (#38)
- Fixed: a clip that gets stuck while saving no longer blocks every later save.
- Fixed: a clip you save just as a game closes or the buffer stops is no longer lost.
- Fixed: BuffrX stops trying to record a game when your graphics driver is lost, and tells you.

## Games
- Fixed: a game that stops giving a picture and is no longer in front gives the recording back.
- Fixed: some HDR games no longer record too bright or washed out. If a 10-bit game without HDR looks wrong, record its window instead.
- Fixed: Greenshot, T3 Code and many other desktop apps are no longer taken for a game.
- Fixed: a borderless game in the middle of an ultrawide screen is now found.
- Fixed: long game names in other alphabets are no longer cut in the middle of a letter.

## Timeline
- **New:** press Screen share in the Timeline and your friends can see it when you share your screen on Discord. It is off every time you open the Timeline.
- Fixed: footage of a single game now carries the game's name, and clips you save from it go to that game's folder instead of Desktop.
- Fixed: footage that is in use while you delete it no longer goes missing from the list and stays on your disk.
- Fixed: stopping at the wrong moment no longer leaves an empty piece at the end of the Timeline.
- Fixed: opening a session again while it is still recording now shows its newest footage.
- Fixed: Play clip now repeats a clip that ends where the footage ends. It stopped there.
- Fixed: Back 10 seconds and the arrow keys now cross a part with no footage. They stopped at its edge.

## Editor
- Improved: full screen plays much smoother, and opens and closes without a flicker.
- Improved: the editor opens in the middle of your screen.
- Improved: adding files starts in your clips folder.
- Improved: Discord under Export makes clips of up to 20 MB, Discord's new limit for free accounts.
- Improved: the export options and the save buttons stay in place when you pick another preset or save a copy.
- Fixed: AVI files you pick now open in the editor.
- Fixed: an exported clip has the same colors as the original in every player.
- Fixed: holding Delete or another edit key does its job once.

## Library
- **New:** Import finds the clips NVIDIA App, AMD Adrenalin, OBS, Medal, SteelSeries Moments, Outplayed, Xbox Game Bar and Revidi saved, or the ones in any folder. Not yet tried with a real AMD, Medal, Outplayed or Revidi folder.
- **New:** in Settings > Storage, untick the apps you do not want and press Import.
- **New:** imported clips go to their game's folder and keep their date. Your originals stay where they are.
- **New:** the import shows how much is left, and warns you first when the drive has no room for it.
- **New:** select several clips and delete them together. Press the checklist button, or hold Ctrl and click.
- Improved: the small .buffrx-audio.json files beside your clips are now hidden on Windows. (#22)
- Fixed: you can keep typing a clip's new name after you switch to another window and back.
- Fixed: a clip's new name keeps what comes after a dot, as in Round 1.5.
- Fixed: AVI files in your library now show their picture and length.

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
- Fixed: a link works again after your PC could not read the clip for a moment.
- Fixed: pressing a link twice no longer downloads the clip twice.
- Fixed: a link that has no downloads left says so at once.
- Fixed: a BuffrX link can carry MOV, WEBM and AVI clips. Your friend needs 0.8 for these.

## Look and layout
- Improved: the share window is one list. Copy, BuffrX link, Discord and each site are one press.
- Improved: Browse in the editor is now called Import.
- Improved: the shortcuts sheet, the guide and the hotkey window are easier to read.

## App
- **New:** press Alt+C while a save notification is up to watch, star, copy or share the clip over your game. On Linux the notification has buttons, and Alt+C opens the clip in BuffrX.
- **New:** the save notification shows a picture of your clip.
- **New:** when you close a game, a notification shows what you saved in it.
- **New:** choose which notifications you get and how long they stay, under Settings > System.
- **New:** use all of BuffrX with a controller: the sticks move and scroll, and hints show the right buttons.
- **New:** Settings > Hotkeys shows your controller. Press a button on the picture to change it. A saves the new shortcut and B cancels.
- **New:** on Windows, PlayStation 4, PlayStation 5 and Switch Pro controllers work without Steam. Not yet tested with real ones.
- **New:** name your profiles, and press 1 to 4 to switch.
- **New:** a short guide on the first start.
- **New:** Your mix holds the sounds you picked yourself. Trying another set no longer clears them.
- **New:** choose which part of a longer sound file to use, up to 3 seconds.
- **New:** one volume for all BuffrX sounds, under Settings > Theme.
- **New:** choose your language under Settings > Language. It covers the app, the editor, the Timeline and the notifications. An editor or Timeline that is already open changes the next time you open it.
- **New:** on Linux, one command installs BuffrX, adds what is missing, and updates come by themselves. There are deb, rpm and Arch packages too.
- Improved: controller shortcuts all use View with another button, so games do not react to them. View and RB saves a clip now. Shortcuts you changed stay as they are.
- Fixed: a frozen editor or Timeline window can no longer hold up the rest of BuffrX.
- Fixed: Enter or a controller button on a slider no longer moves it to where your mouse is.
- Fixed: Enter or a controller's A presses the highlighted button in every window. On Delete it could do the opposite.
- Fixed: the arrow keys and the D-pad now move down into your clips, and between the two sides of the window.
- Fixed: B on a controller closes every window and list.
- Improved: with a controller, the highlight stays where you were when you close a clip, a tab or Settings.
- Fixed: a button you already hold when a controller connects no longer counts as a press.
- Fixed: buttons you press in a game no longer reach BuffrX the next time you open it.
- Fixed: lists in Settings no longer cut off their text at a larger interface size.
- Fixed: buttons and lists keep their borders on a small screen.
)";

}  // namespace bx
