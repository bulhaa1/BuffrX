// The pure rules behind the Linux desktop fixes: sandboxed programs' process numbers, Sway's hotkeys, lock screens, driver
// advice, virtual mixers and the old menu entry. Included by engine_tests.cpp after check(), like the other *_tests.h headers;
// call test_linux_ux_wave1b() from main().
#pragma once

#include <cstdio>
#include <string>

#include "../src/engine/audio_router.h"
#include "../src/engine/gpu_policy.h"
#include "../src/platform/linux/desktop_entry.h"
#include "../src/platform/linux/platform_math.h"
#include "../src/platform/linux/sway_keys_math.h"

void test_linux_ux_wave1b() {
  using namespace bx;
  std::printf("linux desktop fixes\n");

  // A Flatpak's PID 2 is the host's kthreadd, whose name cannot be read: an empty name is the start of every binary.
  check(!claimed_process_plays("", "firefox") && !claimed_process_plays("", ""), "a process without a name is never the one playing");
  check(!claimed_process_plays("sshd", "firefox"), "another program's number is refused");
  check(claimed_process_plays("firefox", "firefox") && claimed_process_plays("firefox-bin", "firefox") &&
            claimed_process_plays("vlc", "vlc-wrapper") && claimed_process_plays("Game.exe", "wine64-preloader") &&
            claimed_process_plays("mpv", ""),
        "the program's own number is believed");
  check(!seen_process_plays("") && !seen_process_plays("pipewire-pulse") && !seen_process_plays("pulseaudio") &&
            seen_process_plays("firefox"),
        "the server's own number counts unless it is a relay or has no name");

  check(sway_combo(mod::alt, '1') == "Mod1+1" && sway_combo(mod::control | mod::shift, key::f1 + 8) == "Control+Shift+F9" &&
            sway_combo(mod::win, 'A') == "Mod4+a" && sway_combo(mod::alt | mod::no_repeat, key::print_screen) == "Mod1+Print" &&
            sway_combo(mod::alt, 0x07).empty(),
        "a chord in Sway's words");
  check(sway_exec("/usr/bin/buffrx", "--save") == "exec \"'/usr/bin/buffrx' --save\"" &&
            sway_exec("/home/a b/BuffrX.AppImage", "--quick") == "exec \"'/home/a b/BuffrX.AppImage' --quick\"",
        "the command a Sway key runs holds a path with spaces together");
  check(sway_exec("/tmp/it's/buffrx", "--save").empty() && sway_exec("/tmp/$x/buffrx", "--save").empty() &&
            sway_exec("/tmp/a\"b/buffrx", "--save").empty() && sway_exec("/usr/bin/buffrx", "").empty(),
        "a path Sway cannot be given is refused");
  check(shell_word("/usr/bin/buffrx") == "/usr/bin/buffrx" && shell_word("/a b/x") == "'/a b/x'" && shell_word("it's") == "'it'\\''s'",
        "a shell word is quoted only when it has to be");

  const std::set<std::string> taken = sway_bound_combos(
      "# bindsym Mod1+9 nothing\n"
      "set $mod Mod1\n"
      "set $modifier Mod4\n"
      "bindsym $mod+4 workspace number 4\n"
      "bindsym --no-repeat --locked $modifier+Ctrl+x exec x\n"
      "bindsym {\n"
      "    $mod+Shift+F9 exec y\n"
      "}\n"
      "mode \"resize\" {\n"
      "    bindsym $mod+r mode default\n"
      "    bindsym {\n"
      "        $mod+t exec z\n"
      "    }\n"
      "}\n"
      "bindsym Super+Prior exec w\n");
  check(taken.count(sway_combo_key("Mod1+4")) && taken.count(sway_combo_key("Mod4+Control+x")) &&
            taken.count(sway_combo_key("Mod1+Shift+F9")) && taken.count(sway_combo_key("Mod4+Page_Up")),
        "keys the Sway config binds are seen, through variables, flags and blocks");
  check(!taken.count(sway_combo_key("Mod1+9")) && !taken.count(sway_combo_key("Mod1+r")) && !taken.count(sway_combo_key("Mod1+t")) &&
            taken.size() == 4,
        "a comment's key and a mode's keys are free");

  std::string stream = sway_message(kSwayRunCommand, "[{\"success\":true}]") + sway_message(kSwayWorkspaceEvent, "{\"change\":\"reload\"}");
  std::string arrived = stream.substr(0, 20), payload, why;
  uint32_t type = 99;
  bool broken = true;
  check(!sway_take_message(arrived, type, payload, broken) && !broken, "half a message waits");
  arrived += stream.substr(20);
  check(sway_take_message(arrived, type, payload, broken) && type == kSwayRunCommand && sway_succeeded(payload, why),
        "a whole message is taken");
  check(sway_take_message(arrived, type, payload, broken) && type == kSwayWorkspaceEvent && sway_event_change(payload) == "reload" &&
            arrived.empty(),
        "the reload event is read");
  arrived = "not sway at all";
  check(!sway_take_message(arrived, type, payload, broken) && broken, "another framing is broken");
  check(!sway_succeeded("[{\"success\":false,\"error\":\"no\"}]", why) && why == "no" && !sway_succeeded("[]", why) &&
            !sway_succeeded("", why),
        "a refused or missing answer is not success");
  check(sway_config_text("{\"config\":\"set $mod Mod4\\n\"}") == "set $mod Mod4\n", "the configuration's text");

  check(is_screen_locker("swaylock") && is_screen_locker("gtklock") && is_screen_locker("waylock") && is_screen_locker("hyprlock") &&
            !is_screen_locker("swayidle") && !is_screen_locker("swaylock-wrapper") && !is_screen_locker(""),
        "the lock screens by name");
  SessionLock lock;
  lock.screen = true;
  check(lock.changed() && lock.locked, "a lock screen locks");
  lock.hint = true;
  check(!lock.changed() && lock.locked, "logind saying it too is no news");
  lock.screen = false;
  check(!lock.changed() && lock.locked, "still hinted: still locked");
  lock.hint = false;
  check(lock.changed() && !lock.locked, "both gone unlocks");
  check(!lock.changed(), "and only once");

  const auto advice = [](const char* os) { return encode_driver_advice(os, "nvidia"); };
  const auto names = [&advice](const char* os, const char* package) { return advice(os).find(package) != std::string::npos; };
  check(names("fedora ", "xorg-x11-drv-nvidia-cuda-libs") && names("nobara fedora", "RPM Fusion"), "NVIDIA on Fedora");
  check(names("cachyos arch", "nvidia-utils"), "NVIDIA on Arch");
  check(names("ubuntu debian", "ubuntu-drivers") && names("linuxmint ubuntu debian", "ubuntu-drivers") &&
            names("debian ", "libnvidia-encode1"),
        "NVIDIA on Ubuntu and Debian");
  check(names("opensuse-tumbleweed opensuse suse", "openSUSE"), "NVIDIA on openSUSE");
  check(names("gentoo ", "libnvidia-encode") && names("gentoo ", "nouveau") && encode_driver_advice("fedora ", "qualcomm").empty(),
        "NVIDIA elsewhere, and no advice for an unknown card");

  check(audio_router_exe("easyeffects") && audio_router_exe("/usr/bin/jamesdsp") && audio_router_name("easyeffects") == "EasyEffects" &&
            !audio_target_allowed("jamesdsp") && audio_target_allowed("firefox"),
        "Linux's virtual mixers are not captured as apps");

  const std::string packaged = "[Desktop Entry]\nExec=buffrx --show\n";
  check(desktop_entry_program(desktop_entry_for(packaged, "/home/a/BuffrX.AppImage")) == "/home/a/BuffrX.AppImage" &&
            desktop_entry_program(desktop_entry_for(packaged, "/a\\b/buffrx")) == "/a\\b/buffrx" &&
            desktop_entry_program(packaged).empty(),
        "the program a written menu entry stands for");
  check(stale_desktop_entry("/home/a/BuffrX.AppImage", true) && stale_desktop_entry("/home/a/gone/buffrx", false) &&
            !stale_desktop_entry("/home/a/opt/buffrx", true) && !stale_desktop_entry("", false),
        "only an AppImage's or a vanished program's entry is stale");
}
