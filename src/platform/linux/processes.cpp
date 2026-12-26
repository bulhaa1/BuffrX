#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <iterator>

#include "../../engine/audio_auto.h"
#include "../../shared/fs.h"
#include "processes.h"

namespace bx {
namespace {

std::string read_all(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::string leaf(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// The program a process is. Wine and Proton run every Windows program from one loader, which puts the program's own Windows path
// first on its command line: that name is the game's.
std::string program_name(const std::string& folder) {
  const std::string command = read_all(folder + "/cmdline").c_str();  // up to the first NUL
  if (command.size() > 4) {
    std::string end = command.substr(command.size() - 4);
    for (char& c : end) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (end == ".exe") return leaf(command);
  }
  char target[4096];
  const ssize_t length = ::readlink((folder + "/exe").c_str(), target, sizeof(target));
  std::string name = length > 0 ? leaf(std::string(target, static_cast<size_t>(length))) : std::string();
  const std::string deleted = " (deleted)";  // the file was replaced by an update while it ran
  if (name.size() > deleted.size() && name.compare(name.size() - deleted.size(), deleted.size(), deleted) == 0) name.resize(name.size() - deleted.size());
  return name;
}

}  // namespace

bool process_node(uint32_t pid, AutoProcessNode& node) {
  static const uint64_t ticks_per_second = static_cast<uint64_t>(::sysconf(_SC_CLK_TCK));
  const std::string folder = "/proc/" + std::to_string(pid);
  // "pid (name) state ppid ...": the name may hold spaces and brackets, so the fields are counted from the last bracket.
  const std::string stat = read_all(folder + "/stat");
  const size_t bracket = stat.rfind(')');
  if (bracket == std::string::npos) return false;  // it ended
  node = AutoProcessNode();
  node.pid = pid;
  const char* at = stat.c_str() + bracket + 1;
  for (int field = 3; field <= 22 && *at; ++field) {
    while (*at == ' ') ++at;
    if (field == 4) node.parent_pid = static_cast<uint32_t>(std::strtoul(at, nullptr, 10));
    if (field == 22 && ticks_per_second > 0) node.created_ms = std::strtoull(at, nullptr, 10) * 1000 / ticks_per_second + 1;  // since boot; 0 means unknown
    while (*at && *at != ' ') ++at;
  }
  node.exe = program_name(folder);
  return true;
}

std::vector<AutoProcessNode> auto_process_snapshot() {
  std::vector<AutoProcessNode> out;
  std::vector<fs::Entry> entries;
  fs::list("/proc", entries);
  for (const fs::Entry& entry : entries) {
    if (entry.name.find_first_not_of("0123456789") != std::string::npos) continue;
    AutoProcessNode node;
    if (!process_node(static_cast<uint32_t>(std::strtoul(entry.name.c_str(), nullptr, 10)), node)) continue;
    if (!node.exe.empty()) out.push_back(std::move(node));  // else a kernel thread, or another user's program
  }
  return out;
}

}  // namespace bx
