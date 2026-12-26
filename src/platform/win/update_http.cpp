// Each operation completes through a callback, so a deadline can cancel a server that trickles headers or body bytes without
// closing a synchronous handle.
#include "../../engine/update_http.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>

#include "../../shared/files.h"

namespace bx {

struct UpdateHttp::Impl {
  Impl() : complete_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
                 closed_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
  ~Impl() {
    close_request();
    if (connection_) WinHttpCloseHandle(connection_);
    if (session_) WinHttpCloseHandle(session_);
    if (complete_) CloseHandle(complete_);
    if (closed_) CloseHandle(closed_);
  }

  bool open(const std::string& url, const std::string& user_agent, Redirects redirects, int phase_ms, ULONGLONG deadline) {
    const std::wstring target = utf8_to_wide(url);
    wchar_t path[2048] = {0};
    wchar_t extra[4096] = {0};
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.lpszHostName = host_;
    parts.dwHostNameLength = 255;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2047;
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = 4095;
    if (!WinHttpCrackUrl(target.c_str(), 0, 0, &parts)) return false;
    object_ = std::wstring(path) + extra;
    port_ = parts.nPort;
    secure_ = parts.nScheme == INTERNET_SCHEME_HTTPS;
    redirects_ = redirects;
    if (!complete_ || !closed_) return false;
    deadline_ = deadline;
    phase_ms_ = std::max(1, std::min(phase_ms, 5000));
    const std::wstring agent = utf8_to_wide(user_agent);
#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
    session_ = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
#endif
    if (!session_) session_ = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                          WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!session_ || !WinHttpSetTimeouts(session_, phase_ms_, phase_ms_, phase_ms_, phase_ms_)) return false;
    connection_ = WinHttpConnect(session_, host_, port_, 0);
    return connection_ != nullptr;
  }

  // The verb is known only here, and WinHTTP wants it when the request is made.
  bool start(const wchar_t* verb, const std::string& header, const std::string& body) {
    if (!connection_ || request_) return false;
    body_ = body;
    request_ = WinHttpOpenRequest(connection_, verb, object_.c_str(), nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, secure_ ? WINHTTP_FLAG_SECURE : 0);
    DWORD redirect_policy = redirects_ == Redirects::never || !secure_ ? WINHTTP_OPTION_REDIRECT_POLICY_NEVER
                                                                      : WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    if (!request_ || !WinHttpSetOption(request_, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy,
                                       sizeof(redirect_policy))) return false;
    if (WinHttpSetStatusCallback(request_, &Impl::callback,
                                 WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) ==
        WINHTTP_INVALID_STATUS_CALLBACK) return false;
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(this);
    if (!WinHttpSetOption(request_, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) return false;
    context_set_ = true;
    begin();
    const std::wstring headers = utf8_to_wide(header);
    // The body has to stay in place until the send completes: it is this object's own copy.
    if (!WinHttpSendRequest(request_, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                            static_cast<DWORD>(headers.size()), body_.empty() ? WINHTTP_NO_REQUEST_DATA : body_.data(),
                            static_cast<DWORD>(body_.size()), static_cast<DWORD>(body_.size()), reinterpret_cast<DWORD_PTR>(this))) return failed(GetLastError());
    return wait_for(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE);
  }

  bool receive(DWORD& status) {
    begin();
    if (!WinHttpReceiveResponse(request_, nullptr) || !wait_for(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE))
      return false;
    DWORD size = sizeof(status);
    return WinHttpQueryHeaders(request_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                               WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) != FALSE;
  }

  bool read(void* buffer, DWORD capacity, DWORD& bytes) {
    begin();
    if (!WinHttpReadData(request_, buffer, capacity, nullptr) || !wait_for(WINHTTP_CALLBACK_STATUS_READ_COMPLETE))
      return false;
    bytes = bytes_.load(std::memory_order_acquire);
    return true;
  }

  // The body's declared size, for a progress line. False when the server sent none (a chunked answer).
  bool content_length(int64_t& length) const {
    length = 0;
    if (!request_) return false;
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (!WinHttpQueryHeaders(request_, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &value, &size, WINHTTP_NO_HEADER_INDEX))
      return false;
    length = value;
    return length > 0;
  }

  bool failed(DWORD code) {
    failure_ = code == ERROR_WINHTTP_NAME_NOT_RESOLVED || code == ERROR_WINHTTP_CANNOT_CONNECT ? Failure::no_connection
               : code == ERROR_WINHTTP_TIMEOUT                                                 ? Failure::timed_out
                                                                                               : Failure::other;
    return false;
  }

  static void CALLBACK callback(HINTERNET, DWORD_PTR context, DWORD status, void* information, DWORD length) {
    auto* self = reinterpret_cast<Impl*>(context);
    if (!self) return;
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
      SetEvent(self->closed_);
    } else if (status == WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE ||
               status == WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE ||
               status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE ||
               status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
      self->bytes_.store(length, std::memory_order_relaxed);
      if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR && information && length >= sizeof(WINHTTP_ASYNC_RESULT)) {
        self->error_.store(static_cast<WINHTTP_ASYNC_RESULT*>(information)->dwError, std::memory_order_relaxed);
      }
      self->status_.store(status, std::memory_order_release);
      SetEvent(self->complete_);
    }
  }

  void begin() {
    status_.store(0, std::memory_order_relaxed);
    bytes_.store(0, std::memory_order_relaxed);
    error_.store(0, std::memory_order_relaxed);
    ResetEvent(complete_);
  }

  bool wait_for(DWORD expected) {
    const ULONGLONG now = GetTickCount64();
    if (now >= deadline_) {
      close_request();
      return failed(ERROR_WINHTTP_TIMEOUT);
    }
    const DWORD wait_ms = static_cast<DWORD>(std::min<ULONGLONG>(phase_ms_, deadline_ - now));
    if (WaitForSingleObject(complete_, wait_ms) != WAIT_OBJECT_0) {
      close_request();
      return failed(ERROR_WINHTTP_TIMEOUT);
    }
    return status_.load(std::memory_order_acquire) == expected || failed(error_.load(std::memory_order_relaxed));
  }

  void close_request() {
    if (!request_) return;
    WinHttpCloseHandle(request_);
    request_ = nullptr;
    // HANDLE_CLOSING is the last callback. The callback context and read buffer must outlive it.
    if (context_set_) WaitForSingleObject(closed_, INFINITE);
    context_set_ = false;
  }

  HANDLE complete_ = nullptr, closed_ = nullptr;
  HINTERNET session_ = nullptr, connection_ = nullptr, request_ = nullptr;
  std::atomic<DWORD> status_{0}, bytes_{0}, error_{0};
  wchar_t host_[256] = {0};
  std::wstring object_;
  std::string body_;
  INTERNET_PORT port_ = 0;
  bool secure_ = false;
  Redirects redirects_ = Redirects::never;
  Failure failure_ = Failure::none;
  ULONGLONG deadline_ = 0;
  int phase_ms_ = 5000;
  bool context_set_ = false;
};

UpdateHttp::UpdateHttp() : impl_(std::make_unique<Impl>()) {}
UpdateHttp::~UpdateHttp() = default;

bool UpdateHttp::open(const std::string& url, const std::string& user_agent, Redirects redirects, int phase_ms, uint64_t deadline) {
  return impl_->open(url, user_agent, redirects, phase_ms, deadline);
}
bool UpdateHttp::send(const std::string& header) { return impl_->start(L"GET", header, std::string()); }
bool UpdateHttp::post(const std::string& header, const std::string& body) { return impl_->start(L"POST", header, body); }
bool UpdateHttp::receive(int& status) {
  DWORD value = 0;
  if (!impl_->receive(value)) return false;
  status = static_cast<int>(value);
  return true;
}
bool UpdateHttp::read(void* buffer, size_t capacity, size_t& bytes) {
  DWORD got = 0;
  if (!impl_->read(buffer, static_cast<DWORD>(capacity), got)) return false;
  bytes = got;
  return true;
}
bool UpdateHttp::content_length(int64_t& length) const { return impl_->content_length(length); }
UpdateHttp::Failure UpdateHttp::failure() const { return impl_->failure_; }

}  // namespace bx
