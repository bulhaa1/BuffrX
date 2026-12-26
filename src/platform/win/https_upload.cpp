#include "../../engine/https_upload.h"

#include <windows.h>
#include <winhttp.h>

#include <vector>

#include "../../shared/files.h"

namespace bx {
namespace {

struct Handle {
  HINTERNET handle = nullptr;
  ~Handle() {
    if (handle) WinHttpCloseHandle(handle);
  }
};

}  // namespace

UploadAnswer https_upload(const std::string& url, const std::string& content_type, const std::string& head, const std::string& file,
                          int64_t size, const std::string& tail, const std::function<void(double)>& progress,
                          const std::atomic<bool>* cancel) {
  const auto ended = [](UploadEnd end) {
    UploadAnswer answer;
    answer.end = end;
    return answer;
  };
  const std::wstring wide_url = utf8_to_wide(url);
  URL_COMPONENTS parts{};
  parts.dwStructSize = sizeof(parts);
  wchar_t host[256] = {0};
  wchar_t path[1024] = {0};
  parts.lpszHostName = host;
  parts.dwHostNameLength = 255;
  parts.lpszUrlPath = path;
  parts.dwUrlPathLength = 1023;
  wchar_t extra[512] = {0};
  parts.lpszExtraInfo = extra;
  parts.dwExtraInfoLength = 511;
  if (!WinHttpCrackUrl(wide_url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
    return ended(UploadEnd::bad_address);
  }
  const std::wstring object = std::wstring(path) + extra;

  HANDLE input = CreateFileW(utf8_to_wide(file).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (input == INVALID_HANDLE_VALUE) {
    return ended(UploadEnd::no_file);
  }
  struct FileOwner {
    HANDLE handle;
    ~FileOwner() { CloseHandle(handle); }
  } file_owner{input};
  Handle session;
#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
  session.handle = WinHttpOpen(L"BuffrX", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
#endif
  if (!session.handle) {
    session.handle = WinHttpOpen(L"BuffrX", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  }
  if (!session.handle) {
    return ended(UploadEnd::unavailable);
  }
  DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
  protocols |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
  WinHttpSetOption(session.handle, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
  WinHttpSetTimeouts(session.handle, 15000, 15000, 60000, 60000);

  Handle connection;
  connection.handle = WinHttpConnect(session.handle, host, parts.nPort, 0);
  Handle request;
  if (connection.handle) {
    request.handle = WinHttpOpenRequest(connection.handle, L"POST", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
  }
  if (!request.handle) {
    return ended(UploadEnd::no_connection);
  }
  DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  WinHttpSetOption(request.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects));

  const std::wstring headers = L"Content-Type: " + utf8_to_wide(content_type);
  if (!WinHttpSendRequest(request.handle, headers.c_str(), static_cast<DWORD>(headers.size()), WINHTTP_NO_REQUEST_DATA, 0,
                          static_cast<DWORD>(head.size() + static_cast<uint64_t>(size) + tail.size()), 0)) {
    return ended(GetLastError() == ERROR_WINHTTP_NAME_NOT_RESOLVED ? UploadEnd::no_server : UploadEnd::no_connection);
  }
  auto write = [&](const char* data, DWORD length) {
    DWORD written = 0;
    return WinHttpWriteData(request.handle, data, length, &written) && written == length;
  };
  if (!write(head.data(), static_cast<DWORD>(head.size()))) {
    return ended(UploadEnd::cut);
  }
  std::vector<char> buffer(256 * 1024);
  uint64_t sent = 0;
  double reported = -1.0;
  while (true) {
    if (cancel && cancel->load()) {
      return ended(UploadEnd::cancelled);
    }
    DWORD read = 0;
    if (!ReadFile(input, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
      return ended(UploadEnd::unreadable);
    }
    if (read == 0) break;
    if (!write(buffer.data(), read)) {
      return ended(UploadEnd::cut);
    }
    sent += read;
    const double share = static_cast<double>(sent) / static_cast<double>(size);
    if (progress && (share >= 1.0 || share - reported >= 0.01)) {
      reported = share;
      progress(share);
    }
  }
  if (!write(tail.data(), static_cast<DWORD>(tail.size())) || !WinHttpReceiveResponse(request.handle, nullptr)) {
    return ended(UploadEnd::unconfirmed);
  }
  DWORD status = 0, status_size = sizeof(status);
  WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                      &status, &status_size, WINHTTP_NO_HEADER_INDEX);
  UploadAnswer result = ended(UploadEnd::answered);
  result.status = static_cast<int>(status);
  for (DWORD available = 0; WinHttpQueryDataAvailable(request.handle, &available) && available > 0 && result.body.size() < 65536;) {
    std::string chunk(available, '\0');
    DWORD read = 0;
    if (!WinHttpReadData(request.handle, chunk.data(), available, &read) || read == 0) break;
    result.body.append(chunk.data(), read);
  }
  return result;
}

}  // namespace bx
