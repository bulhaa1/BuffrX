// A bounded web request for the update worker and the short link. Every step has a limit of its own and the whole request has a
// deadline, so a server that trickles its headers or its body is cut off. WinHTTP on Windows, libcurl on Linux
// (src/platform/<system>/update_http.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace bx {

class UpdateHttp {
public:
  enum class Redirects {
    never,
    https_only,  // followed, but never from https to http
  };
  enum class Failure { none, no_connection, timed_out, other };

  UpdateHttp();
  ~UpdateHttp();
  UpdateHttp(const UpdateHttp&) = delete;
  UpdateHttp& operator=(const UpdateHttp&) = delete;

  // `deadline` is an uptime_ms() value. False for an address that cannot be read.
  bool open(const std::string& url, const std::string& user_agent, Redirects redirects, int phase_ms, uint64_t deadline);
  bool send(const std::string& header = std::string());                          // GET, with at most one header line
  bool post(const std::string& header, const std::string& body);                 // POST
  bool receive(int& status);                                                     // waits for the answer's status
  bool read(void* buffer, size_t capacity, size_t& bytes);                       // 0 bytes: the body is complete
  bool content_length(int64_t& length) const;                                    // false when the server declared none
  Failure failure() const;                                                       // why the last call returned false

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace bx
