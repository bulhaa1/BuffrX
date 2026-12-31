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
#include <utility>

#include "../../engine/machine_facts.h"
#include "../../engine/process_tuning.h"
#include "../../shared/fs.h"
#include "../../shared/l10n.h"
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
void ask_before_quit(std::function<void()> quit) {
  static constexpr char kName[] = "org.freedesktop.Notifications";
  static constexpr char kPath[] = "/org/freedesktop/Notifications";
  static struct {
    guint32 id = 0;  // the card on screen; 0 when nothing is asked
    guint heard = 0, timer = 0;
    bool asking = false;  // a question is on its way to the desktop
    GDBusConnection* bus = nullptr;
    std::function<void()> quit;
  } question;
  if (question.id || question.asking) return;  // it is on screen or on its way already
  GDBusConnection* bus = session_bus();
  if (!bus) return quit();
  question.asking = true;
  question.bus = bus;
  question.quit = std::move(quit);
  // A desktop that cannot ask quits at once, as a card without buttons does.
  static const auto answer_now = [] {
    question.asking = false;
    question.bus = nullptr;
    const std::function<void()> answer = std::exchange(question.quit, nullptr);
    if (answer) answer();
  };
  // Taken away with the answer, whatever it was.
  static const auto close = [](bool yes) {
    question.asking = false;
    if (const guint timer = std::exchange(question.timer, 0)) g_source_remove(timer);
    if (const guint heard = std::exchange(question.heard, 0)) {
      if (question.bus) g_dbus_connection_signal_unsubscribe(question.bus, heard);
    }
    const guint32 id = std::exchange(question.id, 0);
    if (id && question.bus) {
      g_dbus_connection_call(question.bus, kName, kPath, kName, "CloseNotification", g_variant_new("(u)", id), nullptr,
                             G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
    }
    question.bus = nullptr;
    const std::function<void()> answer = std::exchange(question.quit, nullptr);
    if (yes && answer) answer();
  };
  g_dbus_connection_call(
      bus, kName, kPath, kName, "GetCapabilities", nullptr, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
      +[](GObject* source, GAsyncResult* result, gpointer) {
        GError* failed = nullptr;
        GVariant* answer = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &failed);
        if (failed) g_error_free(failed);
        bool buttons = false;
        if (answer) {
          GVariantIter* all = nullptr;
          const gchar* one = nullptr;
          g_variant_get(answer, "(as)", &all);
          while (all && g_variant_iter_next(all, "&s", &one)) buttons = buttons || std::strcmp(one, "actions") == 0;
          if (all) g_variant_iter_free(all);
          g_variant_unref(answer);
        }
        if (!buttons) {
          answer_now();
          return;
        }
        GVariantBuilder actions, hints;
        g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
        for (const char* word : {"quit", tr("Stop and quit"), "keep", tr("Keep writing")}) g_variant_builder_add(&actions, "s", word);
        g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(2));  // it stays until it is answered
        g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string(kDesktopId));
        g_dbus_connection_call(
            G_DBUS_CONNECTION(source), kName, kPath, kName, "Notify",
            g_variant_new("(susssasa{sv}i)", "BuffrX", 0u, kDesktopId, tr("BuffrX is still writing"), tr("Stop it and quit?"), &actions, &hints, 0),
            G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
            +[](GObject* source, GAsyncResult* result, gpointer) {
              GError* failed = nullptr;
              GVariant* shown = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &failed);
              if (failed) g_error_free(failed);
              guint32 id = 0;
              if (shown) {
                g_variant_get(shown, "(u)", &id);
                g_variant_unref(shown);
              }
              if (!id) {
                answer_now();
                return;
              }
              question.id = id;
              GDBusConnection* conn = G_DBUS_CONNECTION(source);
              question.heard = g_dbus_connection_signal_subscribe(
                  conn, kName, kName, nullptr, kPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                  +[](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* signal, GVariant* arguments, gpointer) {
                    guint32 id = 0;
                    g_variant_get_child(arguments, 0, "u", &id);
                    if (!question.id || id != question.id) return;
                    const gchar* button = "";
                    if (std::strcmp(signal, "ActionInvoked") == 0) g_variant_get_child(arguments, 1, "&s", &button);
                    else if (std::strcmp(signal, "NotificationClosed") != 0) return;
                    close(std::strcmp(button, "quit") == 0);
                  },
                  nullptr, nullptr);
              question.timer = g_timeout_add_seconds(
                  60,
                  +[](gpointer) -> gboolean {
                    question.timer = 0;
                    close(false);
                    return G_SOURCE_REMOVE;
                  },
                  nullptr);
            },
            nullptr);
      },
      nullptr);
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
