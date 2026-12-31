// The engine's main thread and the system it runs on: the message loop, its own command line, and the few requests only a running
// program can make (src/platform/win/app_loop.cpp, src/platform/linux/app_loop.cpp). The engine only.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace bx {

// Before anything touches a window or the graphics card.
void prepare_main_thread();
// This process's own arguments as UTF-8, whatever language a clip is named in.
std::vector<std::string> program_arguments(int argc, char** argv);
// What a log or a report may not say about the person, each with the words that take its place: the home folder, this PC's name.
std::vector<std::pair<std::string, std::string>> private_words();
// "Windows build 26100", or the name of the Linux system: one line at the top of a log file.
std::string system_line();
unsigned long current_thread_number();  // as a debugger shows it

// A short-lived media job yields CPU and disk to the game.
void yield_to_the_game();
double process_cpu_seconds();  // what this process has used, all its threads together
// Has the system start this program again after a crash, where it can.
void restart_after_crash();
// The program that connects next may bring its own window to the front.
void let_others_take_focus();
// BuffrX is writing and the person chose Quit: `quit` runs when they say it again. On this thread, now or later.
void ask_before_quit(std::function<void()> quit);

// Calls `woke` on this thread each time the displays come back on without the machine having slept. False when that cannot be known.
bool watch_display_power(std::function<void()> woke);

struct LoopPass {
  bool quit = false;
  uint32_t messages = 0;      // how many it handled
  uint32_t last_message = 0;  // the system's own number for the last one
};
LoopPass run_messages();  // everything that waits, without blocking
void quit_app();          // the next run_messages says so. From the main thread.

}  // namespace bx
