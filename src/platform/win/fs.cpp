#include "../../shared/fs.h"
#include "../../shared/l10n.h"

#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#ifndef FOFX_RECYCLEONDELETE
#define FOFX_RECYCLEONDELETE 0x00080000
#endif

#include <algorithm>
#include <cctype>

#include "../../shared/files.h"
#include "../../shared/log.h"

namespace bx::fs {
namespace {

constexpr int64_t kEpochDifference = 116444736000000000LL;  // 1601 to 1970, in 100 ns

int64_t joined(DWORD high, DWORD low) { return static_cast<int64_t>((static_cast<uint64_t>(high) << 32) | low); }

template <typename Data>
void fill(const Data& data, Info& out) {
  out.dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  out.link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  out.hidden = (data.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
  out.size = joined(data.nFileSizeHigh, data.nFileSizeLow);
  out.modified_ms = std::max<int64_t>(0, joined(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime) - kEpochDifference) / 10000;
}

}  // namespace

unsigned long last_error() { return GetLastError(); }
bool error_is_exists(unsigned long error) { return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS; }
bool error_is_busy(unsigned long error) { return error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED; }
bool error_is_missing(unsigned long error) { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }

bool exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool is_dir(const std::string& path) {
  const DWORD attributes = GetFileAttributesA(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool make_dir(const std::string& path) { return CreateDirectoryA(path.c_str(), nullptr) != 0; }
bool remove_file(const std::string& path) { return DeleteFileA(path.c_str()) != 0; }
bool remove_dir(const std::string& path) { return RemoveDirectoryA(path.c_str()) != 0; }

bool move_file(const std::string& from, const std::string& to, Move how) {
  const DWORD flags = how == Move::replace    ? MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
                      : how == Move::anywhere ? MOVEFILE_COPY_ALLOWED
                                              : MOVEFILE_WRITE_THROUGH;
  return MoveFileExA(from.c_str(), to.c_str(), flags) != 0;
}

bool copy_file(const std::string& from, const std::string& to, bool replace) {
  return CopyFileA(from.c_str(), to.c_str(), replace ? FALSE : TRUE) != 0;
}

bool link_file(const std::string& from, const std::string& to) { return CreateHardLinkA(to.c_str(), from.c_str(), nullptr) != 0; }

bool can_link(const std::string& from_directory, const std::string& to_directory) {
  char from[MAX_PATH] = {0}, to[MAX_PATH] = {0};
  DWORD flags = 0;
  return GetVolumePathNameA(from_directory.c_str(), from, MAX_PATH) && GetVolumePathNameA(to_directory.c_str(), to, MAX_PATH) &&
         lstrcmpiA(from, to) == 0 && GetVolumeInformationA(from, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) &&
         (flags & FILE_SUPPORTS_HARD_LINKS) != 0;
}

bool set_modified(const std::string& path, int64_t modified_ms) {
  HANDLE file = CreateFileA(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const int64_t ticks = modified_ms * 10000 + kEpochDifference;
  const FILETIME time{static_cast<DWORD>(ticks & 0xffffffff), static_cast<DWORD>(ticks >> 32)};
  const bool set = SetFileTime(file, nullptr, nullptr, &time) != 0;
  CloseHandle(file);
  return set;
}

bool info(const std::string& path, Info& out) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data)) return false;
  fill(data, out);
  return true;
}

void hide_file(const std::string& path) {
  const DWORD attributes = GetFileAttributesA(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_HIDDEN)) return;
  SetFileAttributesA(path.c_str(), attributes | FILE_ATTRIBUTE_HIDDEN);
}

bool list(const std::string& directory, std::vector<Entry>& out) {
  WIN32_FIND_DATAA data{};
  HANDLE find = FindFirstFileExA((directory + "\\*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                 FIND_FIRST_EX_LARGE_FETCH);
  if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;  // an empty drive root
  do {
    const std::string name = data.cFileName;
    if (name == "." || name == "..") continue;
    Entry entry;
    fill(data, entry);
    entry.name = name;
    out.push_back(std::move(entry));
  } while (FindNextFileA(find, &data));
  const DWORD error = GetLastError();
  FindClose(find);
  SetLastError(error);
  return error == ERROR_NO_MORE_FILES;
}

std::string full_path(const std::string& path) {
  if (path.empty()) return std::string();
  const DWORD needed = GetFullPathNameA(path.c_str(), 0, nullptr, nullptr);
  if (needed == 0) return std::string();
  std::string out(needed, '\0');
  const DWORD written = GetFullPathNameA(path.c_str(), needed, out.data(), nullptr);
  if (written == 0 || written >= needed) return std::string();
  out.resize(written);
  return out;
}

std::string path_key(const std::string& path) {
  std::string key = path;
  for (char& c : key) c = c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return key;
}

int64_t free_bytes(const std::string& path) {
  ULARGE_INTEGER free_to_caller{};
  if (path.empty() || !GetDiskFreeSpaceExA(path.c_str(), &free_to_caller, nullptr, nullptr)) return 0;
  return static_cast<int64_t>(free_to_caller.QuadPart);
}

namespace {

bool read_at(HANDLE file, uint64_t offset, std::vector<uint8_t>& buffer) {
  if (buffer.empty()) return true;
  LARGE_INTEGER at{};
  at.QuadPart = static_cast<LONGLONG>(offset);
  DWORD read = 0;
  return SetFilePointerEx(file, at, nullptr, FILE_BEGIN) &&
         ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) && read == buffer.size();
}

bool measure(HANDLE file, uint64_t& size, uint64_t& ticks) {
  BY_HANDLE_FILE_INFORMATION data{};
  if (!GetFileInformationByHandle(file, &data)) return false;
  size = static_cast<uint64_t>(joined(data.nFileSizeHigh, data.nFileSizeLow));
  ticks = static_cast<uint64_t>(joined(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime));
  return true;
}

}  // namespace

bool read_ends(const std::string& path, size_t bytes, Ends& out) {
  HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  uint64_t size = 0;
  uint64_t ticks = 0;
  bool ok = measure(file, out.size, out.modified_ticks);
  if (ok) {
    out.head.resize(static_cast<size_t>(std::min<uint64_t>(out.size, bytes)));
    out.tail.resize(out.size > bytes ? static_cast<size_t>(std::min<uint64_t>(out.size - bytes, bytes)) : 0);
    ok = read_at(file, 0, out.head) && read_at(file, out.size - out.tail.size(), out.tail) && measure(file, size, ticks) &&
         size == out.size && ticks == out.modified_ticks;
  }
  CloseHandle(file);
  return ok;
}

bool MappedFile::open(const std::string& path, size_t bytes) {
  close();
  HANDLE file = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  file_ = file;
  mapping_ = CreateFileMappingA(file, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(bytes), nullptr);
  if (mapping_) view_ = static_cast<char*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, bytes));
  if (!view_) close();
  return view_ != nullptr;
}

void MappedFile::close() {
  if (view_) UnmapViewOfFile(view_);
  if (mapping_) CloseHandle(mapping_);
  if (file_) CloseHandle(file_);
  view_ = nullptr;
  mapping_ = file_ = nullptr;
}

bool probe_write(const std::string& path) {
  HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  CloseHandle(file);  // FILE_FLAG_DELETE_ON_CLOSE removes the probe
  return true;
}

size_t path_length(const std::string& path) { return utf8_to_wide(path).size(); }

void trash_files(const std::vector<std::string>& paths) {
  const HRESULT initialised = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  IFileOperation* operation = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&operation));
  // FOFX_RECYCLEONDELETE makes a volume without a Recycle Bin fail instead of deleting for good.
  if (SUCCEEDED(hr)) hr = operation->SetOperationFlags(FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI);
  if (SUCCEEDED(hr)) {
    int queued = 0;
    for (const std::string& path : paths) {
      IShellItem* item = nullptr;
      if (FAILED(SHCreateItemFromParsingName(utf8_to_wide(native_path(path)).c_str(), nullptr, IID_PPV_ARGS(&item)))) continue;
      if (SUCCEEDED(operation->DeleteItem(item, nullptr))) ++queued;
      item->Release();
    }
    if (queued > 0) hr = operation->PerformOperations();
  }
  if (FAILED(hr)) BX_LOG_WARN("could not move %zu files to the Recycle Bin (0x%08lx)", paths.size(), static_cast<unsigned long>(hr));
  if (operation) operation->Release();
  if (initialised == S_OK || initialised == S_FALSE) CoUninitialize();
}

bool trash_file(const std::string& path) {
  // The shell item this goes through refuses a path that mixes the engine's two separators.
  const std::string native = native_path(path);
  const std::wstring wide = utf8_to_wide(native);

  // IFileOperation is apartment-threaded. A command worker has no COM yet; a thread that already has
  // it in another mode keeps it, because the operation still works through COM's own marshalling.
  const HRESULT initialised = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool uninitialise = initialised == S_OK || initialised == S_FALSE;
  bool recycled = false;
  HRESULT create = E_FAIL;
  HRESULT item_result = E_FAIL;
  HRESULT flags_result = E_FAIL;
  HRESULT delete_result = E_FAIL;
  HRESULT perform_result = E_FAIL;
  BOOL aborted = FALSE;
  IFileOperation* operation = nullptr;
  IShellItem* item = nullptr;
  create = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&operation));
  if (SUCCEEDED(create)) item_result = SHCreateItemFromParsingName(wide.c_str(), nullptr, IID_PPV_ARGS(&item));
  if (SUCCEEDED(create) && SUCCEEDED(item_result)) {
    // FOFX_RECYCLEONDELETE makes a volume without a Recycle Bin fail instead of deleting for good.
    const DWORD flags = FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    flags_result = operation->SetOperationFlags(flags);
    if (SUCCEEDED(flags_result)) delete_result = operation->DeleteItem(item, nullptr);
    if (SUCCEEDED(delete_result)) perform_result = operation->PerformOperations();
    if (SUCCEEDED(perform_result)) perform_result = operation->GetAnyOperationsAborted(&aborted);
    if (SUCCEEDED(perform_result)) recycled = aborted == FALSE && !exists(path);
  }
  if (item) item->Release();
  if (operation) operation->Release();
  if (uninitialise) CoUninitialize();
  if (!recycled) {
    // The numbers are what says why: a COM mode the worker already had, a shell item that would not parse, or
    // an operation the shell refused. One line, so a person's "it did not delete" has an answer in the log.
    BX_LOG_WARN("could not move a file to the Recycle Bin: %s (com 0x%08lx, create 0x%08lx, item 0x%08lx, flags 0x%08lx, "
                "delete 0x%08lx, perform 0x%08lx, aborted %d)",
                path.c_str(), static_cast<unsigned long>(initialised), static_cast<unsigned long>(create),
                static_cast<unsigned long>(item_result), static_cast<unsigned long>(flags_result),
                static_cast<unsigned long>(delete_result), static_cast<unsigned long>(perform_result),
                static_cast<int>(aborted));
    return false;
  }
  return true;
}

bool make_dirs(const std::string& path) {
  if (path.empty()) return false;
  if (is_dir(path)) return true;
  for (size_t i = 0; i < path.size(); ++i) {
    const bool last = i + 1 == path.size();
    if (path[i] != '\\' && path[i] != '/' && !last) continue;
    const std::string partial = path.substr(0, i + 1);
    if (partial.size() <= 3) continue;  // "C:\\"
    if (!is_dir(partial) && !make_dir(partial) && !error_is_exists(last_error())) return false;
  }
  return is_dir(path);
}

SharedReader::SharedReader(const std::string& path)
    : file_(CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, 0, nullptr)) {}
SharedReader::~SharedReader() {
  if (ok()) CloseHandle(file_);
}
bool SharedReader::ok() const { return file_ != INVALID_HANDLE_VALUE; }
int64_t SharedReader::size() const {
  LARGE_INTEGER bytes{};
  return GetFileSizeEx(file_, &bytes) ? bytes.QuadPart : 0;
}
int64_t SharedReader::read(void* out, size_t bytes) const {
  DWORD got = 0;
  return ReadFile(file_, out, static_cast<DWORD>(bytes), &got, nullptr) ? static_cast<int64_t>(got) : -1;
}

std::string executable_path() {
  std::vector<wchar_t> path(32768);
  const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  return length < path.size() ? wide_to_utf8(std::wstring(path.data(), length)) : std::string();
}

std::string launch_path() { return executable_path(); }

std::string executable_dir() {
  const std::string path = executable_path();
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

bool videos_dir(std::string& out) {
  PWSTR wide = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &wide)) || !wide) return false;
  const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  std::string value(static_cast<size_t>(std::max(needed, 0)), '\0');
  if (needed > 0) WideCharToMultiByte(CP_UTF8, 0, wide, -1, value.data(), needed, nullptr, nullptr);
  CoTaskMemFree(wide);
  if (!value.empty() && value.back() == '\0') value.pop_back();
  out = value;
  return !out.empty();
}

bool app_data_root(std::string& out) {
  char local[MAX_PATH] = {0};
  if (GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH) == 0) return false;
  out = std::string(local) + "\\BuffrX";
  return true;
}

bool writer_closed(const std::string& path) {
  HANDLE handle = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;  // held for writing, or not there: not seen finishing
  CloseHandle(handle);
  return true;
}

}  // namespace bx::fs

namespace bx {

void sleep_ms(unsigned milliseconds) { Sleep(milliseconds); }
uint32_t process_id() { return GetCurrentProcessId(); }
void end_process_now(int code) {
  TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
  std::abort();  // never reached; the compiler cannot know
}

std::string code_location(const void* address) {
  HMODULE module = nullptr;
  char path[MAX_PATH] = "unknown";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(address), &module)) {
    GetModuleFileNameA(module, path, MAX_PATH);
  }
  const char* slash = std::strrchr(path, '\\');
  char offset[24];
  std::snprintf(offset, sizeof(offset), "+0x%llx",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module)));
  return (slash ? slash + 1 : path) + std::string(offset);
}

size_t read_standard_input(char* out, size_t size) {
  DWORD got = 0;
  return ReadFile(GetStdHandle(STD_INPUT_HANDLE), out, static_cast<DWORD>(size), &got, nullptr) ? got : 0;
}


std::tm local_now() {
  SYSTEMTIME now{};
  GetLocalTime(&now);
  std::tm out{};
  out.tm_year = now.wYear - 1900;
  out.tm_mon = now.wMonth - 1;
  out.tm_mday = now.wDay;
  out.tm_hour = now.wHour;
  out.tm_min = now.wMinute;
  out.tm_sec = now.wSecond;
  return out;
}

bool random_bytes(void* out, size_t size) {
  return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}
std::tm local_tm(std::time_t when) {
  std::tm at{};
  localtime_s(&at, &when);
  return at;
}

std::string time_of_day_text(const std::tm& at) {
  SYSTEMTIME system{};
  system.wYear = static_cast<WORD>(at.tm_year + 1900);
  system.wMonth = static_cast<WORD>(at.tm_mon + 1);
  system.wDay = static_cast<WORD>(at.tm_mday);
  system.wHour = static_cast<WORD>(at.tm_hour);
  system.wMinute = static_cast<WORD>(at.tm_min);
  wchar_t wide[64] = {0};
  if (GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &system, nullptr, wide, 64) > 0) {
    char utf8[128] = {0};
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, sizeof(utf8), nullptr, nullptr);
    return utf8;
  }
  char text[16];
  std::snprintf(text, sizeof(text), "%d:%02d", at.tm_hour, at.tm_min);
  return text;
}

void write_env(const char* name, const char* value) { SetEnvironmentVariableA(name, value); }

uint64_t uptime_ms() { return GetTickCount64(); }
uint32_t tick_ms() { return GetTickCount(); }
size_t read_env(const char* name, char* out, size_t size) { return GetEnvironmentVariableA(name, out, static_cast<DWORD>(size)); }
uint64_t awake_ms() {
  ULONGLONG now = 0;
  QueryUnbiasedInterruptTime(&now);
  return now / 10000;  // 100 ns units
}

std::vector<std::string> l10n::system_languages() {
  std::vector<std::string> out;
  ULONG count = 0, size = 0;
  if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) || size < 2) return out;
  std::vector<wchar_t> names(size);
  if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, names.data(), &size)) return out;
  for (const wchar_t* at = names.data(); *at;) {
    std::string tag;
    for (; *at; ++at) tag += static_cast<char>(*at);  // a language tag is ASCII
    ++at;
    out.push_back(tag);
  }
  return out;
}

}  // namespace bx
