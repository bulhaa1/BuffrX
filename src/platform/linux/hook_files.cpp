// Linux games are not captured by a library put into them, so there are no hook files to look at. The rows and the wording are
// hook_files.h's, for the commands that report them.
#include "../../engine/hook_files.h"

namespace buffrx {

HookFilesResult hook_files_check(const std::string&) {
  HookFilesResult result;
  result.overall = HookFileProblem::not_used;
  return result;
}

std::string hook_files_evidence_line(const HookFilesResult&) { return "hook files: none are used on Linux"; }

std::string hook_report_collect(const std::string&, const std::string&, const std::vector<std::pair<std::string, std::string>>&) {
  return "{\n  \"hook\": \"none is used on Linux\"\n}\n";
}

}  // namespace buffrx
