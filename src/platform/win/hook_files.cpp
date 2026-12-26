// The Win32 side of hook-file integrity (docs/hook-plan.md Round 1 items 4-6): read version, hash and signature of the
// hook that would actually be injected and of the files BuffrX stages for OBS to copy. Never write to ProgramData and
// never fetch revocation data from the network: a bad hook stops injection for this run, nothing is repaired in place.
#include "../../engine/hook_files.h"

#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../shared/log.h"
#include "../../engine/anticheat.h"
#include "../../engine/gpu.h"

#ifndef WTD_CACHE_ONLY_URL_RETRIEVAL
#define WTD_CACHE_ONLY_URL_RETRIEVAL 0x00001000
#endif
// The SDK moves, so pin the fields we rely on: no UI, no revocation lookup and cached-only URL retrieval. A renamed
// constant or a changed value is a compile error here, not a silent network lookup on a person's PC.
static_assert(WTD_UI_NONE == 2, "WTD_UI_NONE changed");
static_assert(WTD_REVOCATION_CHECK_NONE == 0x00000010, "WTD_REVOCATION_CHECK_NONE changed");
static_assert(WTD_CACHE_ONLY_URL_RETRIEVAL == 0x00001000, "WTD_CACHE_ONLY_URL_RETRIEVAL changed");

namespace buffrx {
namespace {

std::string env_text(const char* name) {
  char buffer[MAX_PATH * 2] = {0};
  const DWORD size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
  return size > 0 && size < sizeof(buffer) ? std::string(buffer, size) : std::string();
}

std::string programdata_dir() {
  std::string root = env_text("PROGRAMDATA");
  if (root.empty()) root = "C:\\ProgramData";
  while (root.size() > 3 && (root.back() == '\\' || root.back() == '/')) root.pop_back();
  return root + "\\obs-studio-hook";
}

bool file_exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string read_text_file(const std::string& path) {
  HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return std::string();
  std::string text;
  char buffer[8192];
  DWORD read = 0;
  while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0) text.append(buffer, read);
  CloseHandle(file);
  return text;
}

std::string lower(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

std::string hex(const unsigned char* bytes, size_t count) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  out.reserve(count * 2);
  for (size_t i = 0; i < count; ++i) {
    out.push_back(digits[(bytes[i] >> 4) & 0xF]);
    out.push_back(digits[bytes[i] & 0xF]);
  }
  return out;
}

std::string sha256_file(const std::string& path) {
  HCRYPTPROV provider = 0;
  HCRYPTHASH hash = 0;
  if (!CryptAcquireContextA(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) return std::string();
  if (!CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
    CryptReleaseContext(provider, 0);
    return std::string();
  }
  HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    CryptDestroyHash(hash);
    CryptReleaseContext(provider, 0);
    return std::string();
  }
  unsigned char buffer[8192];
  DWORD read = 0;
  bool ok = true;
  while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
    if (!CryptHashData(hash, buffer, read, 0)) {
      ok = false;
      break;
    }
  }
  CloseHandle(file);
  std::string out;
  if (ok) {
    unsigned char digest[32] = {};
    DWORD size = sizeof(digest);
    if (CryptGetHashParam(hash, HP_HASHVAL, digest, &size, 0) && size == sizeof(digest)) out = hex(digest, size);
  }
  CryptDestroyHash(hash);
  CryptReleaseContext(provider, 0);
  return out;
}

struct Version {
  int major = 0, minor = 0, patch = 0, build = 0;
  std::string text;
};

Version file_version(const std::string& path) {
  Version out;
  DWORD size = GetFileVersionInfoSizeA(path.c_str(), nullptr);
  if (size == 0) return out;
  std::vector<unsigned char> bytes(size);
  if (!GetFileVersionInfoA(path.c_str(), 0, size, bytes.data())) return out;
  VS_FIXEDFILEINFO* info = nullptr;
  UINT info_size = 0;
  if (!VerQueryValueA(bytes.data(), "\\", reinterpret_cast<void**>(&info), &info_size) || info == nullptr || info_size < sizeof(VS_FIXEDFILEINFO))
    return out;
  out.major = static_cast<int>(HIWORD(info->dwFileVersionMS));
  out.minor = static_cast<int>(LOWORD(info->dwFileVersionMS));
  out.patch = static_cast<int>(HIWORD(info->dwFileVersionLS));
  out.build = static_cast<int>(LOWORD(info->dwFileVersionLS));
  char text[64] = {0};
  std::snprintf(text, sizeof(text), "%d.%d.%d.%d", out.major, out.minor, out.patch, out.build);
  out.text = text;
  return out;
}

void certificate_identity(PCCERT_CONTEXT cert, std::string& publisher, std::string& thumbprint) {
  if (!cert) return;  // an unsigned file must never reach a Cert* call with a null context
  char name[256] = {0};
  const DWORD name_size = CertGetNameStringA(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, sizeof(name));
  if (name_size > 1) publisher = name;
  DWORD hash_size = 0;
  if (CertGetCertificateContextProperty(cert, CERT_SHA1_HASH_PROP_ID, nullptr, &hash_size) && hash_size > 0 &&
      hash_size <= 64) {
    std::vector<unsigned char> digest(hash_size);
    if (CertGetCertificateContextProperty(cert, CERT_SHA1_HASH_PROP_ID, digest.data(), &hash_size))
      thumbprint = hex(digest.data(), hash_size);
  }
}

// WTD_UI_NONE, WTD_REVOKE_NONE, and provider flags for no revocation lookup and cached-only URL retrieval:
// no prompt and no unsolicited network lookup. The publisher and thumbprint come from the verified primary signer in
// WinTrust's provider state, never from CERT_FIND_ANY over arbitrary embedded certificates.
bool signature_ok(const std::string& path, std::string& publisher, std::string& thumbprint) {
  WINTRUST_FILE_INFO file{};
  file.cbStruct = sizeof(file);
  file.pcwszFilePath = nullptr;
  file.hFile = INVALID_HANDLE_VALUE;
  const int wide_size = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
  std::wstring wide(wide_size > 0 ? static_cast<size_t>(wide_size) : 0, L'\0');
  if (wide_size > 0) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wide[0], wide_size);
  file.pcwszFilePath = wide.empty() ? nullptr : wide.c_str();
  WINTRUST_DATA data{};
  data.cbStruct = sizeof(data);
  data.dwUIChoice = WTD_UI_NONE;
  data.fdwRevocationChecks = WTD_REVOKE_NONE;
  data.dwUnionChoice = WTD_CHOICE_FILE;
  data.pFile = &file;
  data.dwStateAction = WTD_STATEACTION_VERIFY;
  // WTD_REVOCATION_CHECK_NONE is a provider flag (0x10), not a value for fdwRevocationChecks.
  data.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;
  const GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  const LONG verdict = WinVerifyTrust(0, const_cast<GUID*>(&action), &data);
  const bool valid = verdict == ERROR_SUCCESS;

  // The provider state belongs to this call: read the verified signer before WTD_STATEACTION_CLOSE frees it.
  if (data.hWVTStateData) {
    CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(data.hWVTStateData);
    if (provider) {
      CRYPT_PROVIDER_SGNR* signer = WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0);
      std::vector<SignerIdentity> signers;
      if (signer) {
        for (DWORD index = 0;; ++index) {
          CRYPT_PROVIDER_CERT* chain = WTHelperGetProvCertFromChain(signer, index);
          if (!chain || !chain->pCert) break;
          SignerIdentity identity;
          certificate_identity(chain->pCert, identity.publisher, identity.thumbprint);
          if (identity.publisher.empty() && identity.thumbprint.empty()) break;
          signers.push_back(std::move(identity));
        }
      }
      const SignerIdentity chosen = verified_signer(signers);
      publisher = chosen.publisher;
      thumbprint = chosen.thumbprint;
    }
  }
  data.dwStateAction = WTD_STATEACTION_CLOSE;
  WinVerifyTrust(0, const_cast<GUID*>(&action), &data);
  return valid;
}

HookFileEvidence inspect(const std::string& path) {
  HookFileEvidence out;
  out.present = file_exists(path);
  if (!out.present) {
    out.problem = HookFileProblem::missing;
    return out;
  }
  const Version version = file_version(path);
  out.major = version.major;
  out.minor = version.minor;
  out.patch = version.patch;
  out.build = version.build;
  out.sha256 = sha256_file(path);
  out.signature_ok = signature_ok(path, out.publisher, out.thumbprint);
  if (path.size() >= 5 && path.compare(path.size() - 5, 5, ".json") == 0) {
    bx::Json parsed;
    std::string error;
    out.parsed = bx::Json::parse(read_text_file(path), parsed, error);
  }
  // A diagnostic read never writes: a locked or read-only hook is named, never repaired.
  HANDLE probe = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (probe == INVALID_HANDLE_VALUE) {
    out.problem = GetLastError() == ERROR_SHARING_VIOLATION ? HookFileProblem::locked : HookFileProblem::unreadable;
    return out;
  }
  CloseHandle(probe);
  if (GetFileAttributesA(path.c_str()) & FILE_ATTRIBUTE_READONLY) {
    out.problem = HookFileProblem::readonly;
    return out;
  }
  out.problem = hook_file_problem(true, out.signature_ok, out.publisher, version.major, version.major);
  return out;
}

bool vulkan_registered(bool x64) {
  const std::string folder = programdata_dir() + (x64 ? "\\obs-vulkan64.json" : "\\obs-vulkan32.json");
  const int wide_size = MultiByteToWideChar(CP_UTF8, 0, folder.c_str(), -1, nullptr, 0);
  std::wstring value(wide_size > 0 ? static_cast<size_t>(wide_size) : 0, L'\0');
  if (wide_size > 0) MultiByteToWideChar(CP_UTF8, 0, folder.c_str(), -1, &value[0], wide_size);
  const wchar_t* key = L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";
  DWORD flags = x64 ? KEY_WOW64_64KEY : KEY_WOW64_32KEY;
  HKEY roots[] = {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER};
  for (HKEY root : roots) {
    HKEY opened = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_READ | flags, &opened) != ERROR_SUCCESS) continue;
    DWORD type = 0, size = 0;
    const LONG found = RegQueryValueExW(opened, value.c_str(), nullptr, &type, nullptr, &size);
    bool enabled = false;
    if (found == ERROR_SUCCESS && type == REG_DWORD && size == sizeof(DWORD)) {
      DWORD data = 1;
      DWORD read = size;
      if (RegQueryValueExW(opened, value.c_str(), nullptr, nullptr, reinterpret_cast<BYTE*>(&data), &read) == ERROR_SUCCESS &&
          read == sizeof(data)) {
        std::vector<unsigned char> bytes(reinterpret_cast<unsigned char*>(&data),
                                         reinterpret_cast<unsigned char*>(&data) + sizeof(data));
        enabled = vulkan_registry_enabled(true, type, bytes);
      }
    }
    RegCloseKey(opened);
    if (enabled) return true;
  }
  return false;
}

std::string installed_obs_hook_sha(const std::string& name, std::string& obs_version) {
  HKEY key = nullptr;
  char path[MAX_PATH * 2] = {0};
  DWORD size = sizeof(path);
  if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\OBS Studio", 0, KEY_READ | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS) {
    const LONG result = RegQueryValueExA(key, "", nullptr, nullptr, reinterpret_cast<BYTE*>(path), &size);
    RegCloseKey(key);
    if (result != ERROR_SUCCESS || path[0] == '\0') return std::string();
  } else {
    return std::string();
  }
  char version[64] = {0};
  DWORD version_size = sizeof(version);
  static const char* const uninstall_keys[] = {
      "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\OBS Studio",
      "SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\OBS Studio",
  };
  for (const char* key : uninstall_keys) {
    version_size = sizeof(version);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, "DisplayVersion", RRF_RT_REG_SZ, nullptr, version, &version_size) ==
        ERROR_SUCCESS) {
      obs_version = version;
      break;
    }
  }
  std::string root(path);
  while (root.size() > 3 && (root.back() == '\\' || root.back() == '/')) root.pop_back();
  return sha256_file(root + "\\data\\obs-plugins\\win-capture\\" + name);
}

bool elevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  TOKEN_ELEVATION information{};
  DWORD size = sizeof(information);
  const BOOL ok = GetTokenInformation(token, TokenElevation, &information, sizeof(information), &size);
  CloseHandle(token);
  return ok != FALSE && information.TokenIsElevated != 0;
}

}  // namespace

HookFilesResult hook_files_check(const std::string& runtime_root) {
  HookFileDirs dirs;
  dirs.shared = programdata_dir();  // read only: OBS writes its own copy there, this validator never does
  dirs.staged = runtime_root + "\\core\\win-capture\\data";
  dirs.module = runtime_root + "\\data\\obs-plugins\\win-capture";
  std::string obs_version;
  const std::string installed_sha = installed_obs_hook_sha("graphics-hook64.dll", obs_version);
  return hook_files_check_with(
      dirs, [](const std::string& path) { return inspect(path); }, installed_sha, obs_version);
}

std::string hook_files_evidence_line(const HookFilesResult& result) {
  std::string out = "game hook in use: version ";
  out += result.active.major > 0 ? std::to_string(result.active.major) + "." + std::to_string(result.active.minor) + "." +
                                      std::to_string(result.active.patch) + "." + std::to_string(result.active.build)
                                 : "unknown";
  out += ", sha256 " + (result.active.sha256.empty() ? std::string("unknown") : result.active.sha256);
  out += ", thumbprint " + (result.active.thumbprint.empty() ? std::string("unknown") : result.active.thumbprint);
  out += ", " + result.writer;
  if (result.overall == HookFileProblem::newer_major)
    out += "; a newer major is installed beside BuffrX, so the hook is refused this run";
  return out;
}

std::string hook_report_collect(const std::string& runtime_root, const std::string& exe_path,
                                const std::vector<std::pair<std::string, std::string>>& redactions) {
  const HookFilesResult files = hook_files_check(runtime_root);
  HookReportFacts facts;
  facts.files = files.report;
  facts.obs_version = files.obs_version;
  facts.writer = files.writer;
  facts.engine_elevated = elevated();
  facts.vulkan_registered_64 = vulkan_registered(true);
  facts.vulkan_registered_32 = vulkan_registered(false);
  if (!exe_path.empty()) facts.anti_cheat = bx::anticheat_near(exe_path);
  for (const bx::GpuAdapterInfo& adapter : bx::gpu_adapters()) {
    std::string line = adapter.name;
    if (!adapter.driver.empty()) line += " (" + adapter.driver + ")";
    facts.adapters.push_back(line);
  }
  return hook_report_text(facts, redactions);
}

}  // namespace buffrx
