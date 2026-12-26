#include "ui_host.h"

#include "../../engine/platform.h"
#include "../../shared/log.h"
#include "app_wait.h"

namespace bx::ui {
namespace {
constexpr char kNoInterface[] = "the interface is not in this Linux build yet";
}

bool UiHost::start(UiBridge::Handler, const std::string& data_root, const std::string&, int) {
  data_root_ = data_root;
  return true;
}

void UiHost::request(const std::string& view) { BX_LOG_NOTE("asked to show \"%s\": %s", view.c_str(), kNoInterface); }

void UiHost::request_editor(const std::vector<std::string>& files) {
  unsigned long pid = 0;
  launch_editor(files, data_root_, pid);
}

void UiHost::wait(uint32_t idle_ms) { wait_for_messages(idle_ms); }
void UiHost::wake() { wake_app(); }

bool UiHost::capture(const std::string&, const std::string&, std::string& error) {
  error = kNoInterface;
  return false;
}
bool UiHost::input(const Json&, std::string& error) {
  error = kNoInterface;
  return false;
}

}  // namespace bx::ui
