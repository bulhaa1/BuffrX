#include <windows.h>
#include <tlhelp32.h>

#include "../../engine/audio_auto.h"

namespace bx {
namespace {

std::string narrow(const wchar_t* text) {
  if (!text) return std::string();
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
  if (size <= 1) return std::string();
  std::string out(static_cast<size_t>(size - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
  return out;
}

}  // namespace

std::vector<AutoProcessNode> auto_process_snapshot() {
  std::vector<AutoProcessNode> out;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return out;
  PROCESSENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  if (Process32First(snapshot, &entry)) {
    do {
      AutoProcessNode node;
      node.pid = entry.th32ProcessID;
      node.parent_pid = entry.th32ParentProcessID;
      node.exe = narrow(entry.szExeFile);
      // Creation time is the identity a reused process id cannot fake. It is read only for the snapshot
      // the grouping already takes, never on a timer of its own.
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, node.pid);
      if (process) {
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (GetProcessTimes(process, &creation, &exit, &kernel, &user)) {
          ULARGE_INTEGER ticks{};
          ticks.LowPart = creation.dwLowDateTime;
          ticks.HighPart = creation.dwHighDateTime;
          node.created_ms = ticks.QuadPart / 10000ULL;
        }
        CloseHandle(process);
      }
      out.push_back(std::move(node));
    } while (Process32Next(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return out;
}

}  // namespace bx
