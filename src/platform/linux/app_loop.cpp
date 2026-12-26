// The engine's main thread on Linux: GLib's main loop, run one pass at a time by the engine's own.
#include "../../engine/app_loop.h"

#include <glib.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>

#include "../../engine/machine_facts.h"
#include "../../engine/process_tuning.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "app_wait.h"

namespace bx {
namespace {
std::atomic<bool> g_quit{false};
}

void prepare_main_thread() {
  // A job run_child started ends with the engine that waits for it (child_process.cpp names it): the kernel sees to it.
  char engine[16] = {0};
  if (read_env("BUFFRX_END_WITH", engine, sizeof(engine)) > 0) {
    const long pid = std::strtol(engine, nullptr, 10);
    if (pid == static_cast<long>(getppid())) {
      prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (pid != static_cast<long>(getppid())) _exit(1);  // it went in between
    }
    unsetenv("BUFFRX_END_WITH");
  }
  signal(SIGPIPE, SIG_IGN);  // a client that hung up is an error from write, not the end of the engine
}

std::vector<std::string> program_arguments(int argc, char** argv) { return std::vector<std::string>(argv, argv + argc); }

std::vector<std::pair<std::string, std::string>> private_words() {
  std::vector<std::pair<std::string, std::string>> words;
  char home[1024] = {0};
  if (read_env("HOME", home, sizeof(home)) > 3) {
    std::string folder = home;
    while (folder.size() > 3 && folder.back() == '/') folder.pop_back();
    words.emplace_back(folder, "~");
  }
  char machine[256] = {0};
  if (gethostname(machine, sizeof(machine) - 1) == 0) {
    const std::string name = machine;
    if (name.size() >= 3 && name != "localhost" && name != "fedora" && name != "ubuntu" && name != "archlinux")
      words.emplace_back(name, "<this pc>");  // a distribution's own default says nothing about the person
  }
  return words;
}

std::string system_line() { return system_name(); }

unsigned long current_thread_number() { return static_cast<unsigned long>(gettid()); }

void yield_to_the_game() {
  setpriority(PRIO_PROCESS, 0, 5);
  buffrx::set_thread_background(true);
}

double process_cpu_seconds() {
  rusage used{};
  getrusage(RUSAGE_SELF, &used);
  const auto seconds = [](const timeval& time) { return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_usec) / 1e6; };
  return seconds(used.ru_utime) + seconds(used.ru_stime);
}

void restart_after_crash() {}  // no desktop offers it; libobs_guard.cpp starts BuffrX again after a driver fault

void let_others_take_focus() {}  // Wayland passes the right along with the click itself

// shortcut: asked for by the tray's Quit alone, and there is no tray yet; the box comes with the interface (M4).
bool confirm_quit_while_writing() { return true; }

// A capture on Linux is a stream the desktop goes on with by itself when the screens come back.
bool watch_display_power(std::function<void()>) { return true; }

LoopPass run_messages() {
  LoopPass pass;
  // Bounded: a flood of signals must not keep the tick from coming round.
  while (pass.messages < 200 && g_main_context_iteration(nullptr, FALSE)) ++pass.messages;
  pass.quit = g_quit;
  return pass;
}

void quit_app() {
  g_quit = true;
  wake_app();
}

void wait_for_messages(uint32_t at_most_ms) {
  if (g_quit) return;
  bool due = false;
  const guint timer = g_timeout_add(
      at_most_ms,
      [](gpointer data) -> gboolean {
        *static_cast<bool*>(data) = true;
        return G_SOURCE_REMOVE;
      },
      &due);
  g_main_context_iteration(nullptr, TRUE);
  if (!due) g_source_remove(timer);
}

void wake_app() { g_main_context_wakeup(nullptr); }

}  // namespace bx
