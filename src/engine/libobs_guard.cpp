#include "libobs_guard.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <obs.h>
#include <util/base.h>

#include "../shared/files.h"
#include "../shared/log.h"
#include "compat_report.h"
#include "driver_fault.h"
#include "game_hook.h"

namespace bx {
namespace {

std::atomic<unsigned long> g_device_lost_at{0};
std::atomic<bool> g_capture_wanted{false};
// Set once before the handlers exist and read by them afterwards.
std::string g_marker_path;
std::mutex g_limiter_mutex;
buffrx::LogLimiter g_limiter;
// The latest "settings:" block per encoder (keyed by its log header), bounded: a handful of encoders exist at once.
std::mutex g_blocks_mutex;
std::vector<std::pair<std::string, std::string>> g_blocks;  // oldest first
constexpr size_t kBlockKeep = 8;
std::mutex g_probe_mutex;
std::string g_probe_note;
std::mutex g_start_mutex;
std::string g_start_key, g_start_id;  // the encoder being started; empty when none is

// Runs on whichever thread libobs logs from: no engine lock, no call into libobs, a bounded buffer.
void log_handler(int level, const char* format, va_list args, void*) {
  char message[2048];
  std::vsnprintf(message, sizeof(message), format ? format : "", args);
  size_t length = std::strlen(message);
  while (length > 0 && (message[length - 1] == '\n' || message[length - 1] == '\r')) message[--length] = '\0';
  if (level == LOG_INFO && encoder_settings_block_is(message)) {
    // The one info message let into engine.log: what an encoder really runs (AMF lowers the preset at init and says so only here).
    const size_t close = std::string(message).find("] settings:");
    const std::string header = std::string(message).substr(0, close + 1);
    {
      std::lock_guard<std::mutex> lock(g_blocks_mutex);
      if (g_blocks.size() >= kBlockKeep) g_blocks.erase(g_blocks.begin());
      g_blocks.emplace_back(header, message);
    }
    BX_LOG_NOTE("libobs: %s", message);
    return;
  }
  if (buffrx::is_encoder_probe_line(message)) {
    // Why AMF or QSV was skipped: a debug or info line OBS would drop, kept at note level and in the report.
    {
      std::lock_guard<std::mutex> lock(g_probe_mutex);
      g_probe_note = message;
    }
    BX_LOG_NOTE("libobs: %s", message);
    return;
  }
  if (level == LOG_INFO && buffrx::hook_log_is_noteworthy(message)) {
    // Attach, graphics API and inject-helper exit codes are the three facts a hook diagnosis needs. They arrive as
    // INFO from win-capture; keep them at note level in engine.log, through the same limiter as warnings.
    int suppressed = 0;
    bool admit = false;
    {
      std::lock_guard<std::mutex> lock(g_limiter_mutex);
      admit = g_limiter.admit(message, GetTickCount(), suppressed);
    }
    if (suppressed > 0) BX_LOG_WARN("libobs: %d similar hook lines suppressed", suppressed);
    if (admit) BX_LOG_NOTE("libobs: %s", message);
    return;
  }
  if (level > LOG_WARNING) {
    // Info and debug follow the engine's own policy: stderr only.
    if (level == LOG_INFO) BX_LOG_INFO("libobs: %s", message);
    else BX_LOG_DEBUG("libobs: %s", message);
    return;
  }
  if (buffrx::is_libobs_noise_line(message)) {
    BX_LOG_DEBUG("libobs: %s", message);
    return;
  }
  if (buffrx::is_device_lost_line(message)) {
    unsigned long now = GetTickCount();
    g_device_lost_at = now == 0 ? 1 : now;
  }
  int suppressed = 0;
  bool admit = false;
  {
    std::lock_guard<std::mutex> lock(g_limiter_mutex);
    admit = g_limiter.admit(format, GetTickCount(), suppressed);
  }
  if (suppressed > 0) BX_LOG_WARN("libobs: %d similar lines suppressed", suppressed);
  if (!admit) return;
  if (level == LOG_ERROR) BX_LOG_ERROR("libobs: %s", message);
  else BX_LOG_WARN("libobs: %s", message);
}

bool relaunch_allowed_here() {
  // A test engine runs on a data root of its own and its harness stops only the pids it started: a copy it did not start
  // would be left behind. BUFFRX_CRASH_RELAUNCH=1 asks for the real behaviour there too.
  char probe[8] = {0};
  if (GetEnvironmentVariableA("BUFFRX_CRASH_RELAUNCH", probe, sizeof(probe)) > 0) return probe[0] == '1';
  return GetEnvironmentVariableA("BUFFRX_DATA_ROOT", nullptr, 0) == 0;
}

void spawn_relaunch() {
  wchar_t path[MAX_PATH * 2] = {0};
  if (GetModuleFileNameW(nullptr, path, MAX_PATH * 2) == 0) return;
  std::wstring directory = path;
  const size_t slash = directory.find_last_of(L"\\/");
  if (slash != std::wstring::npos) directory.resize(slash);
  std::wstring command = L"\"" + std::wstring(path) + L"\" --relaunch-after " + std::to_wstring(GetCurrentProcessId());
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr,
                     directory.c_str(), &startup, &process)) {
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
  }
}

// Never returns. Not exit(): static destructors would run on a process libobs has just declared broken.
void crash_handler(const char* format, va_list args, void*) {
  static std::atomic<bool> entered{false};
  if (entered.exchange(true)) TerminateProcess(GetCurrentProcess(), 5);
  char message[1024];
  std::vsnprintf(message, sizeof(message), format ? format : "", args);
  size_t length = std::strlen(message);
  while (length > 0 && (message[length - 1] == '\n' || message[length - 1] == '\r')) message[--length] = '\0';
  BX_LOG_ERROR("libobs crashed: %s", message);  // the log write flushes the file
  const bool wanted = g_capture_wanted.load();
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  buffrx::CrashMarker before;
  buffrx::crash_marker_read(g_marker_path, before);
  buffrx::CrashDecision decision = buffrx::crash_decide(before.history, wanted, now);
  if (decision.relaunch && !relaunch_allowed_here()) decision.relaunch = false;
  buffrx::CrashMarker marker = buffrx::crash_marker_after(before, message, wanted, now, decision);
  if (std::unique_lock<std::mutex> lock(g_start_mutex, std::try_to_lock); lock) {
    buffrx::crash_marker_count_encoder(marker, g_start_key, g_start_id);
  }
  write_file_atomic(g_marker_path, buffrx::crash_marker_to_json(marker).dump(2));
  BX_LOG_ERROR("libobs crashed: %s", decision.relaunch ? "BuffrX starts again" : "BuffrX does not start again by itself");
  if (decision.relaunch) spawn_relaunch();
  TerminateProcess(GetCurrentProcess(), 5);
}

// libobs asks a UI thread for some work. Running it blindly could change behaviour, so for now it is only named.
void drop_ui_task(obs_task_t task, void*, bool) {
  static std::atomic<int> said{0};
  if (said.fetch_add(1) >= 8) return;
  HMODULE module = nullptr;
  char path[MAX_PATH] = "unknown";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(task), &module))
    GetModuleFileNameA(module, path, MAX_PATH);
  const char* slash = std::strrchr(path, '\\');
  BX_LOG_WARN("a libobs UI task was dropped: %s+0x%llx", slash ? slash + 1 : path,
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(task) - reinterpret_cast<uintptr_t>(module)));
}

}  // namespace

void note_dropped_ui_tasks() { obs_set_ui_task_handler(drop_ui_task); }

void install_libobs_handlers(const std::string& data_root) {
  g_marker_path = data_root + bx::fs::kSep + "driver_crash.json";
  base_set_log_handler(log_handler, nullptr);
  base_set_crash_handler(crash_handler, nullptr);
}

std::string libobs_encoder_settings_block(const std::string& encoder_name) {
  std::lock_guard<std::mutex> lock(g_blocks_mutex);
  for (auto entry = g_blocks.rbegin(); entry != g_blocks.rend(); ++entry) {
    if (entry->first.find(encoder_name) != std::string::npos) return entry->second;
  }
  return std::string();
}

void libobs_encoder_starting(const std::string& key, const std::string& id) {
  std::lock_guard<std::mutex> lock(g_start_mutex);
  g_start_key = key;
  g_start_id = id;
}

void libobs_encoder_start_over(bool runs) {
  std::string key, id;
  {
    std::lock_guard<std::mutex> lock(g_start_mutex);
    key.swap(g_start_key);
    id.swap(g_start_id);
  }
  buffrx::CrashMarker marker;
  if (!runs || key.empty() || !buffrx::crash_marker_read(g_marker_path, marker)) return;
  if (marker.encoder_key != key || marker.encoder_id != id) return;
  buffrx::crash_marker_forget_encoder(marker);
  write_file_atomic(g_marker_path, buffrx::crash_marker_to_json(marker).dump(2));
}

std::string libobs_encoder_probe_note() {
  std::lock_guard<std::mutex> lock(g_probe_mutex);
  return g_probe_note;
}

unsigned long libobs_device_lost_at_ms() { return g_device_lost_at.load(); }

void libobs_note_device_lost() {
  const unsigned long now = GetTickCount();
  g_device_lost_at = now == 0 ? 1 : now;
}

bool reserve_driver_restart(std::string& error) {
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  buffrx::CrashMarker before;
  buffrx::crash_marker_read(g_marker_path, before);
  const auto decision = buffrx::crash_decide(before.history, true, now);
  if (!decision.relaunch) {
    error = "The graphics device was lost again after a recent automatic restart. Restart BuffrX when ready.";
    return false;
  }
  auto marker = buffrx::crash_marker_after(before, "capture device remained removed", true, now, decision);
  marker.card.clear();  // The normal handoff exits cleanly and has no crash card to show.
  if (write_file_atomic(g_marker_path, buffrx::crash_marker_to_json(marker).dump(2))) return true;
  error = "Could not save the graphics driver restart history.";
  return false;
}

void libobs_set_capture_wanted(bool wanted) { g_capture_wanted = wanted; }

void wait_for_dying_engine(unsigned long pid) {
  if (HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
    WaitForSingleObject(process, 30000);
    CloseHandle(process);
  }
  // The driver has just reset: starting the graphics device on it at once is how the first start failed too.
  Sleep(5000);
}

}  // namespace bx
