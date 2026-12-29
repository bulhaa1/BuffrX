#include "game_watch.h"

#include <algorithm>
#include <cctype>

namespace bx {

namespace {

std::string lowered(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (char character : value) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
  return out;
}

// A process name normalised the way the lists hold it: lowercased with a trailing ".exe" removed.
std::string normalize_exe(const std::string& value) {
  std::string name = lowered(value);
  if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0) name.erase(name.size() - 4);
  return name;
}

// Call of Duty names a new executable every year, so the family is known by its ending.
bool cod_name(const std::string& name) { return name.size() > 4 && name.compare(name.size() - 4, 4, "-cod") == 0; }

// Rewind's denylist, carried over: a denylist not an allowlist, so an unknown fullscreen app is still a
// candidate. Load-bearing entries are the overlays (RTSS/Afterburner draw on top of a game and would
// win detection outright) and the launchers (Steam sits fullscreen while a game runs).
const char* const kExcluded[] = {
    // Browsers and web apps
    "chrome", "firefox", "msedge", "brave", "opera", "vivaldi", "arc", "chromium", "opera_gx", "waterfox",
    "librewolf", "thorium",
    // Editors and IDEs
    "code", "devenv", "idea64", "rider64", "webstorm64", "pycharm64", "clion64", "sublime_text", "notepad++",
    "atom", "cursor", "zed", "positrond", "vscodium",
    // AI assistants and agents
    "claude", "codex", "opencode", "openchamber", "windsurf", "kiro", "trae", "chatgpt", "mscopilot",
    "copilotapp", "perplexity", "lmstudio", "ollama", "t3 code", "t3 code (alpha)", "t3 code (beta)", "t3 code (nightly)",
    // Terminals and shells
    "windowsterminal", "powershell", "pwsh", "cmd", "conhost",
    // Communication
    "discord", "goofcord", "spotify", "slack", "teams", "zoom", "telegram", "signal", "whatsapp", "skype",
    // Media players
    "vlc", "mpc-hc", "mpc-hc64", "mpv", "wmplayer", "potplayer", "potplayermini64", "foobar2000",
    // Performance overlays: they draw on top of the game and are often the frontmost window
    "rtss", "msiafterburner",
    // Capture tools and this product line
    "electron", "rewind", "buffrx", "buffrx-engine", "buffrx-ui", "buffrx-launcher",
    "buffrx-editor", "obs64", "obs32", "streamlabs",
    // Shell and system
    "explorer", "dwm", "shellexperiencehost", "searchhost", "systemsettings", "applicationframehost",
    "textinputhost", "lockapp", "startmenuexperiencehost", "searchui", "cortana", "taskmgr", "snippingtool", "greenshot",
    "widgets", "lightshot",
    // Office and documents
    "powerpnt", "excel", "winword", "acrobat", "acrord32", "mstsc", "onenote", "outlook", "notepad",
    // Game launchers, which sit fullscreen while a game runs
    "steam", "steamwebhelper", "epicgameslauncher", "battle.net", "galaxyclient", "riotclientservices",
    "eadesktop", "origin", "gogalaxy", "ubisoftconnect", "bethesda.net_launcher",
#ifndef _WIN32
    // The same kinds of program under the names they run by on Linux. Only here: "dolphin" is a file manager on KDE and an
    // emulator on Windows. gamescope is left out on purpose, the game is inside its window.
    "firefox-bin", "firefox-esr", "zen", "zen-bin", "epiphany", "brave-browser", "google-chrome", "chromium-browser", "helium",
    "code-oss", "codium", "gnome-text-editor", "gnome-builder", "kate", "kwrite", "gedit",
    "alacritty", "kitty", "ghostty", "foot", "footclient", "wezterm-gui", "konsole", "ptyxis", "kgx", "gnome-terminal-server",
    "xterm", "tilix", "terminator", "xfce4-terminal",
    "vesktop", "telegram-desktop", "signal-desktop", "element-desktop", "thunderbird", "webkitwebprocess",
    "totem", "showtime", "celluloid", "haruna", "smplayer", "dragon", "kodi", "loupe", "eog", "gwenview", "evince", "papers",
    "okular", "soffice.bin", "gimp", "inkscape", "krita", "blender", "kdenlive", "resolve", "obs", "gpu-screen-recorder-gtk",
    "gnome-shell", "plasmashell", "kwin_wayland", "kwin_x11", "gnome-control-center", "gnome-software", "plasma-discover",
    "nautilus", "dolphin", "thunar", "nemo", "pcmanfm", "pcmanfm-qt", "waybar", "walker", "hyprlock", "swaylock", "xwayland",
    "virt-manager", "remote-viewer", "gnome-boxes", "remmina",
    "lutris", "heroic", "bottles", "prismlauncher",
#endif
};

}  // namespace

bool game_process_excluded(const std::string& exe) {
  const std::string name = normalize_exe(exe);
  if (name.empty()) return true;  // nothing to hook: never a candidate
  for (const char* exclude : kExcluded) {
    if (name == exclude) return true;
  }
  return false;
}

const std::vector<std::string>& builtin_exclusions() {
  static const std::vector<std::string> names(std::begin(kExcluded), std::end(kExcluded));
  return names;
}

bool exclusion_is_builtin(const std::string& name) {
  // An empty entry is nobody's: it is a list entry with nothing in it, not something we ship.
  const std::string normalized = normalize_exe(name);
  if (normalized.empty()) return false;
  return game_process_excluded(name);
}

std::vector<std::string> exclusion_entries(const std::vector<std::string>& user_names,
                                          const std::vector<std::string>& builtin_names) {
  // The user's own entries first: those are the ones they added and the ones they will look for,
  // and burying them under the hundred-odd names the product already excludes makes an entry they
  // just typed look like it did not save. Then the built-ins, in the order they are declared.
  // Anything in both lists appears once, and an empty entry is dropped rather than rendered blank.
  std::vector<std::string> combined;
  combined.reserve(builtin_names.size() + user_names.size());
  const auto seen_before = [&combined](const std::string& name) {
    return std::any_of(combined.begin(), combined.end(), [&](const std::string& earlier) {
      return normalize_exe(earlier) == normalize_exe(name);
    });
  };
  for (const std::string& name : user_names) {
    if (normalize_exe(name).empty() || seen_before(name)) continue;
    combined.push_back(name);
  }
  for (const std::string& name : builtin_names) {
    if (normalize_exe(name).empty() || seen_before(name)) continue;
    combined.push_back(name);
  }
  return combined;
}

// Online games with a strong anti-cheat (decided with the owner, 2026-12-21; only VALORANT blocked by default since
// 2026-12-22). Image names as Discord's public
// detectable-games list gives them (rainbowsix_vulkan from its Siege entry).
const std::vector<HookOffGame>& builtin_hook_off() {
  static const std::vector<HookOffGame> games = {
      {"Apex Legends", {"r5apex", "r5apex_dx12"}},
      {"ARC Raiders", {"pioneergame"}},
      {"Battlefield 2042", {"bf2042"}},
      {"Battlefield 6", {"bf6"}},
      {"Call of Duty", {"cod", "cod22-cod", "cod23-cod", "cod25-cod", "mp23-cod", "sp22-cod", "sp23-cod",
                        "sp24-cod", "sp25-cod"}},
      {"Counter-Strike 2", {"cs2"}},
      {"DayZ", {"dayz_x64"}},
      {"Delta Force", {"deltaforceclient-win64-shipping"}},
      {"Escape from Tarkov", {"escapefromtarkov", "escapefromtarkovarena"}},
      {"Fortnite", {"fortniteclient-win64-shipping", "fortniteclient-win64-shipping_eac_eos"}},
      {"League of Legends", {"league of legends"}},
      {"PUBG: Battlegrounds", {"tslgame", "tslgame_be", "tslgame_uc"}},
      {"Rainbow Six Siege", {"rainbowsix", "rainbowsix_be", "rainbowsix_vulkan", "rainbowsixgame"}},
      {"Rust", {"rustclient"}},
      {"The Finals", {"discovery"}},
      {"VALORANT", {"valorant-win64-shipping"}, true},
  };
  return games;
}

bool game_hook_off(const std::string& exe, const std::vector<std::string>& names,
                   const std::vector<std::string>& allowed) {
  if (game_process_excluded(exe, names)) return true;
  const std::string name = normalized_exe_name(exe);
  // Blocking any one executable of a preselected game blocks them all, next year's Call of Duty included.
  const HookOffGame* game = hook_builtin_game(name);
  if (game && std::any_of(names.begin(), names.end(),
                          [&](const std::string& entry) { return hook_builtin_game(entry) == game; })) {
    return true;
  }
  for (const std::string& entry : allowed) {
    if (normalized_exe_name(entry) == name) return false;
  }
  return game && game->blocked;
}

const HookOffGame* hook_builtin_game(const std::string& exe) {
  const std::string name = normalized_exe_name(exe);
  for (const HookOffGame& game : builtin_hook_off()) {
    for (const char* builtin : game.exes) {
      if (name == builtin || (cod_name(name) && cod_name(builtin))) return &game;
    }
  }
  return nullptr;
}

bool hook_game_blocked(const HookOffGame& game, const std::vector<std::string>& names,
                       const std::vector<std::string>& allowed) {
  return std::any_of(game.exes.begin(), game.exes.end(),
                     [&](const char* exe) { return game_hook_off(exe, names, allowed); });
}

void hook_game_set(const HookOffGame& game, bool block, std::vector<std::string>& names, std::vector<std::string>& allowed) {
  const auto ours = [&](const std::string& entry) { return hook_builtin_game(entry) == &game; };
  names.erase(std::remove_if(names.begin(), names.end(), ours), names.end());
  allowed.erase(std::remove_if(allowed.begin(), allowed.end(), ours), allowed.end());
  if (block == game.blocked) return;
  std::vector<std::string>& list = block ? names : allowed;
  list.insert(list.end(), game.exes.begin(), game.exes.end());
}

std::string normalized_exe_name(const std::string& value) {
  // A path picked in Explorer is kept by its file name, which is what a running process is compared with.
  const size_t slash = value.find_last_of("\\/");
  size_t first = slash == std::string::npos ? 0 : slash + 1, last = value.size();
  while (first < last && std::isspace(static_cast<unsigned char>(value[first]))) ++first;
  while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1]))) --last;
  return normalize_exe(value.substr(first, last - first));
}

bool process_path_is(const std::string& path, const std::string& exe) {
  if (exe.empty()) return false;
  const size_t slash = path.find_last_of("\\/");
  return lowered(slash == std::string::npos ? path : path.substr(slash + 1)) == lowered(exe);
}

bool game_process_excluded(const std::string& exe, const std::vector<std::string>& extra) {
  if (game_process_excluded(exe)) return true;
  const std::string name = normalize_exe(exe);
  for (const std::string& entry : extra) {
    if (!entry.empty() && normalize_exe(entry) == name) return true;
  }
  return false;
}

bool game_process_included(const std::string& exe, const std::vector<std::string>& included,
                           const std::vector<std::string>& excluded) {
  if (exe.empty() || included.empty()) return false;
  const std::string name = normalized_exe_name(exe);
  if (name.empty()) return false;
  return std::any_of(included.begin(), included.end(), [&](const std::string& entry) {
    return normalized_exe_name(entry) == name;
  }) && !game_process_excluded(exe, excluded);
}

bool game_windowed_eligible(const std::string& exe, const std::vector<std::string>& included,
                            const std::vector<std::string>& excluded) {
  // Match the Windows game clients, including the Steam builds. Jagex's launcher is a separate process.
  static const std::vector<std::string> known_clients = {"runescape", "rs2client", "osclient"};
  return game_process_included(exe, known_clients, excluded) || game_process_included(exe, included, excluded);
}

bool game_can_auto_remember(const std::string& exe, const std::vector<std::string>& included,
                           const std::vector<std::string>& excluded, const std::vector<std::string>& ignored) {
  return !game_process_excluded(exe, excluded) && !game_process_included(exe, included, {}) &&
         !game_process_included(exe, ignored, {});
}

std::vector<std::string> game_auto_remember_cleared(const std::vector<std::string>& ignored,
                                                    const std::string& exe) {
  const std::string name = normalized_exe_name(exe);
  std::vector<std::string> kept;
  kept.reserve(ignored.size());
  for (const std::string& entry : ignored) {
    if (normalized_exe_name(entry) != name) kept.push_back(entry);
  }
  return kept;
}

std::string screenshot_game_title(const std::string& exe, const std::string& title, bool fullscreen,
                                  const std::vector<std::string>& extra) {
  if (!fullscreen || game_process_excluded(exe, extra)) return {};
  return title.empty() ? exe : title;
}

GameCaptureDecision game_capture_observe(GameCaptureState& state, uint32_t now_ms, const std::string& exe,
                                         const std::string& title, bool eligible_window, bool excluded, bool active_alive) {
  const bool candidate = !exe.empty() && eligible_window && !excluded && !game_process_excluded(exe);
  auto clear_candidate = [&state] {
    state.candidate_exe.clear();
    state.candidate_title.clear();
    state.candidate_since_ms = 0;
  };
  if (state.capturing && !active_alive) {
    // The game exited: nothing is left to capture. Any other game in front starts its own clock next sample.
    clear_candidate();
    state.capturing = false;
    state.active_exe.clear();
    state.active_title.clear();
    return GameCaptureDecision::leave;
  }
  if (!candidate) {
    // Alt-tabbed to something that is not a game (the game keeps its capture), or a flicker that was never one.
    clear_candidate();
    return GameCaptureDecision::none;
  }
  if (state.capturing && lowered(exe) == lowered(state.active_exe)) {
    clear_candidate();  // the game itself is in front: nothing to decide
    return GameCaptureDecision::none;
  }
  if (lowered(exe) != lowered(state.candidate_exe)) {
    state.candidate_exe = exe;
    state.candidate_title = title;
    state.candidate_since_ms = now_ms;
    return GameCaptureDecision::none;
  }
  const uint32_t settle = state.capturing ? kGameHandoverSettleMs : kGameEnterSettleMs;
  if (now_ms - state.candidate_since_ms < settle) return GameCaptureDecision::none;
  state.capturing = true;
  state.active_exe = exe;
  state.active_title = title;
  clear_candidate();
  return GameCaptureDecision::enter;
}

}  // namespace bx
