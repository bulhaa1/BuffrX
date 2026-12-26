// Posts one file to one https address: what stands before it, the file, what stands after it. TLS 1.2 or newer, and no redirect:
// an answer that points elsewhere is an error, never a second place the file goes.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace bx {

enum class UploadEnd {
  answered,     // `status` and `body` say what the server thinks of it
  bad_address,
  no_file,      // it could not be opened, or it is empty
  unavailable,  // the system's own web client would not start
  no_server,    // the name did not resolve
  no_connection,
  unreadable,   // the file, half way through
  cut,          // the connection, half way through
  unconfirmed,  // everything was sent and no answer came: the server may have it
  cancelled,
};

struct UploadAnswer {
  UploadEnd end = UploadEnd::no_connection;
  int status = 0;
  std::string body;  // at most the first 64 KB or so
};

// `size` is what of `file` is sent. `progress` hears the share of the file that is out, in steps of a hundredth.
UploadAnswer https_upload(const std::string& url, const std::string& content_type, const std::string& head, const std::string& file,
                          int64_t size, const std::string& tail, const std::function<void(double)>& progress,
                          const std::atomic<bool>* cancel);

}  // namespace bx
