#include "../../engine/https_upload.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

namespace bx {
namespace {

struct Upload {
  const std::string* head = nullptr;
  const std::string* tail = nullptr;
  FILE* file = nullptr;
  int64_t size = 0;
  int64_t sent = 0;  // of head, file and tail together
  bool unreadable = false;
  double reported = -1.0;
  const std::function<void(double)>* progress = nullptr;
  const std::atomic<bool>* cancel = nullptr;
  std::string body;

  int64_t total() const { return static_cast<int64_t>(head->size() + tail->size()) + size; }

  size_t give(char* out, size_t room) {
    const int64_t head_size = static_cast<int64_t>(head->size());
    size_t part = 0;
    if (sent < head_size) {
      part = std::min(room, head->size() - static_cast<size_t>(sent));
      std::memcpy(out, head->data() + sent, part);
    } else if (sent < head_size + size) {
      part = std::fread(out, 1, std::min<size_t>(room, static_cast<size_t>(head_size + size - sent)), file);
      if (part == 0) {
        unreadable = true;
        return CURL_READFUNC_ABORT;
      }
    } else {
      const size_t at = static_cast<size_t>(sent - head_size - size);
      part = std::min(room, tail->size() - at);
      std::memcpy(out, tail->data() + at, part);
    }
    sent += static_cast<int64_t>(part);
    const double share = static_cast<double>(std::clamp<int64_t>(sent - head_size, 0, size)) / static_cast<double>(size);
    if (*progress && share > reported && (share >= 1.0 || share - reported >= 0.01)) {
      reported = share;
      (*progress)(share);
    }
    return part;
  }
};

size_t on_give(char* out, size_t size, size_t count, void* upload) { return static_cast<Upload*>(upload)->give(out, size * count); }

size_t on_take(char* data, size_t size, size_t count, void* upload) {
  std::string& body = static_cast<Upload*>(upload)->body;
  if (body.size() < 65536) body.append(data, size * count);
  return size * count;
}

int on_tick(void* upload, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  const std::atomic<bool>* cancel = static_cast<Upload*>(upload)->cancel;
  return cancel && cancel->load() ? 1 : 0;
}

}  // namespace

UploadAnswer https_upload(const std::string& url, const std::string& content_type, const std::string& head, const std::string& file,
                          int64_t size, const std::string& tail, const std::function<void(double)>& progress,
                          const std::atomic<bool>* cancel) {
  UploadAnswer answer;
  const auto ended = [&answer](UploadEnd end) {
    answer.end = end;
    return answer;
  };
  if (url.compare(0, 8, "https://") != 0) return ended(UploadEnd::bad_address);
  const std::unique_ptr<FILE, int (*)(FILE*)> input(std::fopen(file.c_str(), "rbe"), std::fclose);
  if (!input) return ended(UploadEnd::no_file);
  static const bool ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
  const std::unique_ptr<CURL, void (*)(CURL*)> curl(ready ? curl_easy_init() : nullptr, curl_easy_cleanup);
  if (!curl) return ended(UploadEnd::unavailable);
  curl_slist* list = curl_slist_append(nullptr, ("Content-Type: " + content_type).c_str());
  list = curl_slist_append(list, "Expect:");
  const std::unique_ptr<curl_slist, void (*)(curl_slist*)> headers(list, curl_slist_free_all);

  Upload upload;
  upload.head = &head;
  upload.tail = &tail;
  upload.file = input.get();
  upload.size = size;
  upload.progress = &progress;
  upload.cancel = cancel;
  CURL* easy = curl.get();
  // Every one of these is a promise the header makes: one that cannot be set means nothing is sent.
  const bool promised = curl_easy_setopt(easy, CURLOPT_URL, url.c_str()) == CURLE_OK &&
                        curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "https") == CURLE_OK &&
                        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L) == CURLE_OK &&
                        curl_easy_setopt(easy, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2)) == CURLE_OK;
  if (!promised) return ended(UploadEnd::unavailable);
  curl_easy_setopt(easy, CURLOPT_USERAGENT, "BuffrX");
  curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
  // A connection that has stood still for a minute is gone. There is no limit on the whole: a slow line takes the time it takes.
  curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 60L);
  curl_easy_setopt(easy, CURLOPT_POST, 1L);
  curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(upload.total()));
  curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers.get());
  curl_easy_setopt(easy, CURLOPT_READFUNCTION, on_give);
  curl_easy_setopt(easy, CURLOPT_READDATA, &upload);
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, on_take);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, &upload);
  curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, on_tick);
  curl_easy_setopt(easy, CURLOPT_XFERINFODATA, &upload);

  const CURLcode code = curl_easy_perform(easy);
  long status = 0;
  curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
  // A server may refuse a file before it has all of it, and close: that refusal is the answer.
  if (code == CURLE_OK || status >= 200) {
    answer.status = static_cast<int>(status);
    answer.body = std::move(upload.body);
    return ended(UploadEnd::answered);
  }
  if (code == CURLE_ABORTED_BY_CALLBACK) return ended(upload.unreadable ? UploadEnd::unreadable : UploadEnd::cancelled);
  if (code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_RESOLVE_PROXY) return ended(UploadEnd::no_server);
  if (upload.sent == 0) return ended(UploadEnd::no_connection);
  return ended(upload.sent < upload.total() ? UploadEnd::cut : UploadEnd::unconfirmed);
}

}  // namespace bx
