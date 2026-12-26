#include "../../engine/process_tuning.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <fstream>
#include <string>

#include "../../shared/log.h"

namespace buffrx {

// The kernel gives each CPU a relative capacity on ARM, and names the efficiency cores of an Intel hybrid chip in a list of its own.
bool cpu_has_efficiency_cores() {
  std::ifstream list("/sys/devices/cpu_atom/cpus");
  std::string cpus;
  return static_cast<bool>(list >> cpus) && !cpus.empty();
}

bool apply_process_tuning(const TuningSet& set) {
  bool ok = true;
  if (set.below_normal) {
    const bool done = ::setpriority(PRIO_PROCESS, 0, 5) == 0;
    BX_LOG_INFO("tuning: nice 5 %s", done ? "accepted" : "refused");
    ok = ok && done;
  }
  // The scheduler places threads by load and nice value; there is no per-process request for the efficiency cores.
  if (set.efficiency_cores) BX_LOG_INFO("tuning: efficiency cores are the Linux scheduler's own choice; nothing applied");
  return ok;
}

bool apply_gpu_priority(void*, int priority) {
  if (priority != 0) BX_LOG_INFO("tuning: the graphics drivers here take no GPU priority; nothing applied");
  return true;
}

namespace {
bool set_thread_class(int nice_value, int io_class) {
  constexpr int kWhoThread = 1;  // IOPRIO_WHO_PROCESS, which takes a thread id
  const long tid = ::syscall(SYS_gettid);
  const bool io = ::syscall(SYS_ioprio_set, kWhoThread, static_cast<int>(tid), io_class) == 0;
  // Coming back up is refused to an ordinary account unless its limits allow it: the thread then stays polite.
  const bool cpu = ::setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice_value) == 0;
  return io && cpu;
}
constexpr int kIdleClass = 3 << 13;    // IOPRIO_CLASS_IDLE
constexpr int kNormalClass = 0;        // IOPRIO_CLASS_NONE: from the nice value
}  // namespace

void set_thread_background(bool background) { set_thread_class(background ? 10 : 0, background ? kIdleClass : kNormalClass); }

void lower_thread_priority() { ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 5); }

bool begin_background_io() {
  const bool done = set_thread_class(10, kIdleClass);
  BX_LOG_INFO("tuning: background I/O for the trim thread %s", done ? "accepted" : "refused");
  return done;
}

}  // namespace buffrx
