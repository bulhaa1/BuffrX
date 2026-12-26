// The engine's main thread on Linux: GLib's main loop, run one pass at a time by the engine's own.
#include "../../engine/app_loop.h"

#include <gio/gio.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "../../engine/machine_facts.h"
#include "../../engine/process_tuning.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "app_wait.h"
#include "desktop_bus.h"

namespace bx {
namespace {
std::atomic<bool> g_quit{false};
}

void prepare_main_thread() {
  // Kept for the run: while nobody holds the context, g_main_context_invoke runs its work on the thread that asks instead of this one.
  g_main_context_acquire(nullptr);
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

// The question is a notification with two buttons, the one dialog every desktop has. No answer in a minute means no, as Esc does on
// Windows. A desktop whose notifications have no buttons is not asked: quitting finishes what is being written, it loses nothing.
bool confirm_quit_while_writing() {
  constexpr char kName[] = "org.freedesktop.Notifications";
  constexpr char kPath[] = "/org/freedesktop/Notifications";
  struct Question {
    guint32 id = 0;
    bool open = false, yes = false;
  };
  static Question question;
  GDBusConnection* bus = session_bus();
  if (question.open) return false;  // it is on screen already
  if (!bus) return true;
  const auto call = [&](const char* method, GVariant* arguments, const char* type) {
    return g_dbus_connection_call_sync(bus, kName, kPath, kName, method, arguments, G_VARIANT_TYPE(type), G_DBUS_CALL_FLAGS_NONE, 5000,
                                       nullptr, nullptr);
  };
  bool buttons = false;
  if (GVariant* answer = call("GetCapabilities", nullptr, "(as)")) {
    GVariantIter* all = nullptr;
    const gchar* one = nullptr;
    g_variant_get(answer, "(as)", &all);
    while (g_variant_iter_next(all, "&s", &one)) buttons = buttons || std::strcmp(one, "actions") == 0;
    g_variant_iter_free(all);
    g_variant_unref(answer);
  }
  if (!buttons) return true;
  GVariantBuilder actions, hints;
  g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
  for (const char* word : {"quit", "Stop and quit", "keep", "Keep writing"}) g_variant_builder_add(&actions, "s", word);
  g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(2));  // it stays until it is answered
  g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string(kDesktopId));
  GVariant* shown = call("Notify",
                         g_variant_new("(susssasa{sv}i)", "BuffrX", 0u, kDesktopId, "BuffrX is still writing", "Stop it and quit?", &actions,
                                       &hints, 0),
                         "(u)");
  if (!shown) return true;
  question = Question{0, true, false};
  g_variant_get(shown, "(u)", &question.id);
  g_variant_unref(shown);
  const guint heard = g_dbus_connection_signal_subscribe(
      bus, kName, kName, nullptr, kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* signal, GVariant* arguments, gpointer) {
        guint32 id = 0;
        g_variant_get_child(arguments, 0, "u", &id);
        if (id != question.id) return;
        if (std::strcmp(signal, "ActionInvoked") == 0) {
          const gchar* button = nullptr;
          g_variant_get_child(arguments, 1, "&s", &button);
          question.yes = std::strcmp(button, "quit") == 0;
          question.open = false;
        } else if (std::strcmp(signal, "NotificationClosed") == 0) {
          question.open = false;
        }
      },
      nullptr, nullptr);
  const guint timer = g_timeout_add_seconds(
      60,
      [](gpointer) -> gboolean {
        question.open = false;
        return G_SOURCE_CONTINUE;
      },
      nullptr);
  while (question.open && !g_quit) g_main_context_iteration(nullptr, TRUE);
  g_source_remove(timer);
  g_dbus_connection_signal_unsubscribe(bus, heard);
  if (GVariant* closed = call("CloseNotification", g_variant_new("(u)", question.id), "()")) g_variant_unref(closed);
  question.open = false;
  return question.yes;
}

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
