// Hook-file integrity, provenance and the redacted report — the pure part of docs/hook-plan.md Round 1.
//
// libobs's win-capture copies its signed hook from our staged files into %PROGRAMDATA%\obs-studio-hook and then injects
// the copy from there (OBS 33 game-capture-file-init.c: update_hook_file compares *version numbers only*, leaves an
// equal version alone and refuses a newer major). So both the shared file that is really injected and our staged
// candidate matter. A file is trusted only when it is present, has a valid OBS signature and the OBS publisher; a
// newer installed major is refused exactly as OBS refuses it. A hash mismatch at the same version is evidence, not a
// refusal: OBS and BuffrX ship different builds with the same version number.
//
// No Win32 in here: the checks that need WinVerifyTrust and the version API live in hook_files.cpp. This file is the
// decision and the wording, so a test can hold them without touching ProgramData.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "../shared/json.h"

namespace buffrx {

inline constexpr const char* kObsHookPublisher = "OBS Project, LLC";

enum class HookFileProblem {
  none, missing, unsigned_file, wrong_publisher, newer_major, unreadable_version,
  unreadable,  // the file exists but a diagnostic read failed (access denied, for example)
  locked,      // the file is open by another process without read sharing
  readonly,    // read-only on disk: OBS cannot refresh it; we never repair it ourselves
  not_used     // this system captures games without one (Linux)
};

struct HookFileEvidence {
  bool present = false;
  bool signature_ok = false;
  std::string publisher;
  int major = 0, minor = 0, patch = 0, build = 0;
  std::string sha256;
  std::string thumbprint;
  bool parsed = true;  // for a JSON manifest: the text parsed; presence alone is not proof
  HookFileProblem problem = HookFileProblem::missing;
};

// `actual_*` describes the file win-capture would inject (the shared ProgramData hook, or our staged fallback when
// there is no shared one); `candidate_major` describes the staged file OBS copies from. Missing is a named failure:
// on a refusal or an absent hook nothing may be injected this run.
inline HookFileProblem hook_file_problem(bool present, bool signature_ok, const std::string& publisher, int actual_major,
                                         int candidate_major) {
  if (!present) return HookFileProblem::missing;
  if (!signature_ok) return HookFileProblem::unsigned_file;
  if (publisher != kObsHookPublisher) return HookFileProblem::wrong_publisher;
  if (actual_major <= 0 || candidate_major <= 0) return HookFileProblem::unreadable_version;
  if (actual_major > candidate_major) return HookFileProblem::newer_major;
  return HookFileProblem::none;
}

inline bool hook_file_allowed(const HookFileEvidence& evidence) {
  return evidence.problem == HookFileProblem::none;
}

inline const char* hook_problem_reason(HookFileProblem problem) {
  switch (problem) {
    case HookFileProblem::none: return "verified";
    case HookFileProblem::missing: return "the hook file is missing";
    case HookFileProblem::unsigned_file: return "the hook file has no valid OBS signature";
    case HookFileProblem::wrong_publisher: return "the hook file is signed by another publisher";
    case HookFileProblem::newer_major: return "a newer major version is installed beside BuffrX";
    case HookFileProblem::unreadable_version: return "the hook file's version could not be read";
    case HookFileProblem::unreadable: return "the hook file could not be read";
    case HookFileProblem::locked: return "the hook file is locked by another process";
    case HookFileProblem::readonly: return "the hook file is read-only";
    case HookFileProblem::not_used: return "not used on this system";
  }
  return "unknown";
}

// OBS's `update_hook_file` overwrites the shared hook while its *full* version is older than the staged one, then
// refuses only when the installed major is greater. Version numbers are compared field by field, never as a string.
inline int hook_version_compare(const HookFileEvidence& a, const HookFileEvidence& b) {
  const int left[] = {a.major, a.minor, a.patch, a.build};
  const int right[] = {b.major, b.minor, b.patch, b.build};
  for (size_t i = 0; i < 4; ++i) {
    if (left[i] < right[i]) return -1;
    if (left[i] > right[i]) return 1;
  }
  return 0;
}

// The file win-capture really injects: the shared copy OBS keeps up to date, or `obs_module_file` when there is none.
// An older shared copy is replaced by OBS from the staged file, so the bytes actually injected are the staged ones.
// This is evidence about OBS's normal behaviour, never something this validator writes.
enum class HookActiveSource { shared, staged, module, refused_newer };

inline HookActiveSource hook_active_source(const HookFileEvidence& shared, const HookFileEvidence& staged,
                                           const HookFileEvidence& module) {
  if (!shared.present) return module.present ? HookActiveSource::module : HookActiveSource::staged;
  // A candidate is the staged file when it has a version, else the module copy OBS falls back to.
  const HookFileEvidence& candidate = staged.major > 0 ? staged : module;
  if (!candidate.present || candidate.major <= 0) return HookActiveSource::shared;
  if (shared.major > candidate.major) return HookActiveSource::refused_newer;
  if (hook_version_compare(shared, candidate) < 0) return staged.major > 0 ? HookActiveSource::staged : HookActiveSource::module;
  return HookActiveSource::shared;
}

inline const char* hook_active_source_name(HookActiveSource source) {
  switch (source) {
    case HookActiveSource::shared: return "shared";
    case HookActiveSource::staged: return "staged";
    case HookActiveSource::module: return "module";
    case HookActiveSource::refused_newer: return "refused_newer";
  }
  return "shared";
}

// `WTHelperGetProvSignerFromChain(..., 0, ...)` is the verified primary signer. A certificate found with
// CERT_FIND_ANY in the embedded PKCS#7 can be any embedded certificate, so it is never used as signer evidence.
struct SignerIdentity {
  std::string publisher;
  std::string thumbprint;
};

inline SignerIdentity verified_signer(const std::vector<SignerIdentity>& signers) {
  return signers.empty() ? SignerIdentity{} : signers[0];
}

// A Vulkan implicit layer is enabled by a REG_DWORD whose value is 0 (OBS writes zero). Value 1 disables it, and
// another registry type or an absent value is not an enabled layer.
inline bool vulkan_registry_enabled(bool present, uint32_t type, const std::vector<unsigned char>& data) {
  (void)type;
  (void)data;
  if (!present) return false;
  if (type != 4 /* REG_DWORD */ || data.size() < sizeof(uint32_t)) return false;
  uint32_t value = 0;
  for (size_t i = 0; i < sizeof(value); ++i) value |= static_cast<uint32_t>(data[i]) << (8 * i);
  return value == 0;
}

// Who wrote a hook file is *evidence*, never an inference from the folder it sits in. A byte match with our staged
// file or with an installed OBS file is something we can show; with no match the writer stays unknown.
inline std::string hook_writer_evidence(const std::string& actual_sha, const std::string& staged_sha,
                                        const std::string& installed_obs_sha, const std::string& obs_version) {
  std::string out;
  if (!installed_obs_sha.empty() && actual_sha == installed_obs_sha) {
    out = "bytes match OBS Studio " + (obs_version.empty() ? std::string("(version unknown)") : obs_version);
  }
  if (!staged_sha.empty() && actual_sha == staged_sha) {
    if (!out.empty()) out += "; ";
    out += "bytes match the BuffrX-staged hook";
  }
  if (out.empty()) out = "writer unknown (a file's location is not evidence of who wrote it)";
  return out;
}

inline std::string ascii_lower(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

// Windows paths are case-insensitive, so a report with `C:\Users\Name` must be redacted by a replacement registered
// for `C:\Users\name`. Matching the whole path (never a bare word) keeps incidental text alone. The replacement is a
// plain token without quotes or backslashes, so the JSON stays valid.
inline void replace_all_text(std::string& text, const std::string& from, const std::string& to) {
  if (from.empty()) return;
  const std::string needle = ascii_lower(from);
  size_t at = 0;
  for (;;) {
    const size_t found = ascii_lower(text).find(needle, at);
    if (found == std::string::npos) break;
    text.replace(found, from.size(), to);
    at = found + to.size();
  }
}

// Paths arrive with either slash, and a machine name is not a path. Redact every spelling before a report leaves.
inline std::string hook_report_redact(std::string text,
                                      const std::vector<std::pair<std::string, std::string>>& replacements) {
  for (const auto& entry : replacements) {
    replace_all_text(text, entry.first, entry.second);
    std::string slashed = entry.first;
    for (char& c : slashed) {
      if (c == '\\') c = '/';
    }
    if (slashed != entry.first) replace_all_text(text, slashed, entry.second);
    // The report is JSON, where a backslash is written twice. Redact that spelling too, or a path kept as text
    // would still carry a user name after the report was dumped.
    std::string escaped = entry.first;
    for (size_t at = escaped.find('\\'); at != std::string::npos; at = escaped.find('\\', at + 2)) {
      escaped.insert(at, "\\");
      at += 2;
    }
    if (escaped != entry.first) replace_all_text(text, escaped, entry.second);
  }
  return text;
}

struct HookReportFile {
  std::string role;       // shared64, staged64, module64, ... — never a private path
  std::string path;       // redacted before the report is written
  std::string version;
  std::string sha256;
  std::string thumbprint;
  std::string publisher;
  std::string signature;
  std::string problem;
  bool present = false;
  bool allowed = false;
  bool manifest = false;  // a Vulkan JSON layer file: not a signed PE, so signature is "n/a"
  bool parsed = false;    // the manifest parsed; kept separate from its presence
};

inline HookReportFile describe(const std::string& role, const std::string& path, const HookFileEvidence& evidence) {
  HookReportFile out;
  out.role = role;
  out.path = path;
  out.present = evidence.present;
  out.version = evidence.major > 0
                    ? std::to_string(evidence.major) + "." + std::to_string(evidence.minor) + "." +
                          std::to_string(evidence.patch) + "." + std::to_string(evidence.build)
                    : std::string("unknown");
  out.sha256 = evidence.sha256;
  out.thumbprint = evidence.thumbprint;
  out.publisher = evidence.publisher;
  out.signature = evidence.signature_ok ? "valid" : (evidence.present ? "invalid" : "absent");
  out.problem = hook_problem_reason(evidence.problem);
  out.allowed = hook_file_allowed(evidence);
  return out;
}

inline std::string report_hash(const std::vector<HookReportFile>& files, const std::string& role) {
  for (const HookReportFile& file : files) {
    if (file.role == role) return file.sha256;
  }
  return std::string();
}

struct HookReportFacts {
  std::vector<HookReportFile> files;
  bool engine_elevated = false;
  bool vulkan_registered_64 = false;
  bool vulkan_registered_32 = false;
  std::string obs_version;
  std::string writer;
  std::string anti_cheat;             // only when the tester named an exe
  std::vector<std::string> adapters;  // GPU names and drivers, no user data
};

inline bx::Json hook_report_json(const HookReportFacts& facts) {
  bx::Json out = bx::Json::object();
  out.set("report_version", bx::Json(1));
  out.set("engine_elevated", bx::Json(facts.engine_elevated));
  out.set("obs_version", bx::Json(facts.obs_version.empty() ? std::string("unknown") : facts.obs_version));
  out.set("vulkan_registered_64", bx::Json(facts.vulkan_registered_64));
  out.set("vulkan_registered_32", bx::Json(facts.vulkan_registered_32));
  out.set("writer", bx::Json(facts.writer));
  out.set("anti_cheat", bx::Json(facts.anti_cheat));
  bx::Json files = bx::Json::array();
  for (const HookReportFile& item : facts.files) {
    bx::Json file = bx::Json::object();
    file.set("role", bx::Json(item.role));
    file.set("path", bx::Json(item.path));
    file.set("present", bx::Json(item.present));
    file.set("version", bx::Json(item.version));
    file.set("sha256", bx::Json(item.sha256));
    file.set("thumbprint", bx::Json(item.thumbprint));
    file.set("publisher", bx::Json(item.publisher));
    file.set("signature", bx::Json(item.manifest ? std::string("n/a") : item.signature));
    file.set("problem", bx::Json(item.problem));
    file.set("allowed", bx::Json(item.allowed));
    file.set("manifest", bx::Json(item.manifest));
    file.set("parsed", bx::Json(item.parsed));
    files.push(file);
  }
  out.set("files", files);
  bx::Json adapters = bx::Json::array();
  for (const std::string& adapter : facts.adapters) adapters.push(bx::Json(adapter));
  out.set("adapters", adapters);
  return out;
}

// The result of looking at the files on this PC. The decision and the evidence are kept apart so the caller can refuse
// injection on a bad result and still print the facts that led there.
struct HookFilesResult {
  HookFileEvidence active;  // the hook win-capture would inject (shared, staged or module — see active_source)
  HookFileProblem overall = HookFileProblem::missing;
  std::vector<HookReportFile> report;
  std::string writer;
  std::string obs_version;
  int candidate_major = 0;
  bool vulkan_staged = false;
  HookActiveSource active_source = HookActiveSource::shared;
};

// The inventory follows what prepare-runtime.ps1 actually stages. The helpers live only in the module data folder;
// the shared hook DLLs and the Vulkan manifests also have a staged copy under core\win-capture\data. Nothing is
// required in core that is not packaged there.
struct HookInventoryItem {
  const char* role;
  const char* name;
  enum class Dir { shared, staged, module } dir;
  bool manifest = false;
  bool required = false;
  bool versioned = true;  // the helper EXEs carry no version resource: their signature is checked, their version is not
};

inline std::vector<HookInventoryItem> hook_inventory() {
  return {
      {"shared64", "graphics-hook64.dll", HookInventoryItem::Dir::shared, false, false},
      {"shared32", "graphics-hook32.dll", HookInventoryItem::Dir::shared, false, false},
      {"staged64", "graphics-hook64.dll", HookInventoryItem::Dir::staged, false, true},
      {"staged32", "graphics-hook32.dll", HookInventoryItem::Dir::staged, false, false},
      {"module64", "graphics-hook64.dll", HookInventoryItem::Dir::module, false, true},
      {"module32", "graphics-hook32.dll", HookInventoryItem::Dir::module, false, false},
      {"helper64", "inject-helper64.exe", HookInventoryItem::Dir::module, false, true, false},
      {"helper32", "inject-helper32.exe", HookInventoryItem::Dir::module, false, false, false},
      {"offsets64", "get-graphics-offsets64.exe", HookInventoryItem::Dir::module, false, true, false},
      {"offsets32", "get-graphics-offsets32.exe", HookInventoryItem::Dir::module, false, false, false},
      {"vulkan64", "obs-vulkan64.json", HookInventoryItem::Dir::staged, true, true},
      {"vulkan32", "obs-vulkan32.json", HookInventoryItem::Dir::staged, true, false},
  };
}

struct HookFileDirs {
  std::string shared;  // ProgramData\obs-studio-hook — read only, never written by us
  std::string staged;  // runtime\core\win-capture\data — the source OBS copies from
  std::string module;  // runtime\data\obs-plugins\win-capture — obs_module_file's fallback
};

// The provider seam: `inspect(path)` supplies evidence from real files or, in the hook_files unit test, from a fake
// directory map. No global ProgramData override and no writes are involved. `installed_sha` and `obs_version` are
// evidence about an installed OBS, supplied by the caller so the decision stays pure.
template <class Inspect>
HookFilesResult hook_files_check_with(const HookFileDirs& dirs, Inspect inspect, const std::string& installed_sha,
                                      const std::string& obs_version) {
  HookFilesResult result;
  result.overall = HookFileProblem::none;
  result.candidate_major = 0;
  HookFileEvidence shared64, staged64, module64, selected;
  bool have_staged64 = false, have_module64 = false;
  for (const HookInventoryItem& item : hook_inventory()) {
    const std::string& root = item.dir == HookInventoryItem::Dir::shared
                                  ? dirs.shared
                                  : (item.dir == HookInventoryItem::Dir::staged ? dirs.staged : dirs.module);
    HookFileEvidence evidence = inspect(root + "\\" + item.name);
    if (!evidence.present) evidence.problem = HookFileProblem::missing;
    if (item.manifest) {
      // A manifest is not a signed PE: it is allowed when present and parsed, whatever WinTrust said of it. A lock,
      // an unreadable or a read-only file keeps its own named problem.
      evidence.signature_ok = false;
      const bool access_problem = evidence.problem == HookFileProblem::locked ||
                                  evidence.problem == HookFileProblem::unreadable ||
                                  evidence.problem == HookFileProblem::readonly;
      if (evidence.present && !access_problem)
        evidence.problem = evidence.parsed ? HookFileProblem::none : HookFileProblem::unreadable;
    } else if (!item.versioned && evidence.problem == HookFileProblem::unreadable_version) {
      evidence.problem = HookFileProblem::none;
    }
    HookReportFile file = describe(item.role, root + "\\" + item.name, evidence);
    file.manifest = item.manifest;
    file.parsed = item.manifest && evidence.present && evidence.parsed;
    result.report.push_back(file);
    if (std::string(item.role) == "shared64") shared64 = evidence;
    if (std::string(item.role) == "staged64") { staged64 = evidence; have_staged64 = true; }
    if (std::string(item.role) == "module64") { module64 = evidence; have_module64 = true; }
    if (!item.required || hook_file_allowed(evidence)) continue;
    // Every candidate that can be injected is validated, not merely reported. An absent optional 32-bit file is
    // named but does not stop the 64-bit hook; a required file that fails closes the door on injection this run.
    if (result.overall == HookFileProblem::none || evidence.problem == HookFileProblem::missing)
      result.overall = evidence.problem;
  }
  // A shared copy OBS left behind is validated even though a missing one is normal on a clean PC: OBS writes it
  // itself from our staged file. We never write there, so a bad shared file refuses injection for this run.
  if (shared64.present && !hook_file_allowed(shared64) && result.overall == HookFileProblem::none)
    result.overall = shared64.problem;
  result.active_source = hook_active_source(shared64, staged64, module64);
  if (result.active_source == HookActiveSource::refused_newer) result.overall = HookFileProblem::newer_major;
  selected = result.active_source == HookActiveSource::staged
                 ? staged64
                 : (result.active_source == HookActiveSource::module ? module64 : shared64);
  result.active = selected;
  result.candidate_major = (have_staged64 && staged64.major > 0) ? staged64.major : (have_module64 ? module64.major : 0);
  // The file actually injected is the one whose bytes and version are reported. When OBS replaces an older shared
  // copy, the evidence is the staged bytes, not the old shared file's.
  HookReportFile active_row = describe("active", std::string(hook_active_source_name(result.active_source)), selected);
  active_row.manifest = false;
  active_row.parsed = false;
  result.report.push_back(active_row);
  result.vulkan_staged = std::any_of(result.report.begin(), result.report.end(), [](const HookReportFile& file) {
    return file.role == "vulkan64" && file.present;
  });
  result.writer = hook_writer_evidence(selected.sha256, report_hash(result.report, "staged64"), installed_sha, obs_version);
  result.obs_version = obs_version;
  return result;
}

HookFilesResult hook_files_check(const std::string& runtime_root);
std::string hook_files_evidence_line(const HookFilesResult& result);
std::string report_hash(const std::vector<HookReportFile>& files, const std::string& role);
// `--hook-report`: one redacted JSON document, no network, no writes. `exe_path` is optional (anti-cheat markers).
std::string hook_report_collect(const std::string& runtime_root, const std::string& exe_path,
                                const std::vector<std::pair<std::string, std::string>>& redactions);

// The whole report as it is shown or written. Nothing here leaves the PC, but a tester pastes it into a public issue,
// so paths and the machine name are replaced first.
inline std::string hook_report_text(const HookReportFacts& facts,
                                    const std::vector<std::pair<std::string, std::string>>& redactions) {
  return hook_report_redact(hook_report_json(facts).dump(2), redactions);
}

}  // namespace buffrx
