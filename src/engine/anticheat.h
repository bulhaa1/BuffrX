// Which anti-cheat a game ships with, told from the names of files and folders the vendors' own installers put beside a game.
//
// Best effort and only ever a hint: a name that is not here means "not known", never "none". It reads directory listings and
// nothing else - no handle on the game's process, no look inside it - so finding out is itself invisible to the anti-cheat. It is
// used to be careful, not to decide anything about the hook: BuffrX loads OBS's own hook exactly as OBS does (game_hook.h); this is
// only so that something BuffrX draws of its own (the recording dot over the game) can keep away from a game that watches its screen,
// and so a card can name what a game that refused the hook is protected by.
#pragma once

#include <string>
#include <vector>

namespace bx {

// The anti-cheat named by file and folder names found beside a game ("" when none is recognised). Names are matched whole or by
// prefix, case-insensitively: "EasyAntiCheat", "EasyAntiCheat_EOS.exe", "BattlEye", "BEService_x64.exe", "GameGuard", "xigncode", "Equ8",
// "EAAntiCheat.GameService.exe".
std::string anticheat_from_names(const std::vector<std::string>& names);

// The same for a program's path: its folder and up to three parents are listed (names only), and a Riot Games library folder is
// Vanguard's. Empty path or nothing found: "".
std::string anticheat_near(const std::string& exe_path);

}  // namespace bx
