#include "../../engine/update_http.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstring>

#include "../../shared/fs.h"

namespace bx {

// One request on a libcurl multi handle, moved along by whichever call is waiting. The transfer is paused while unread body is
// held, so a large download never piles up in memory.
struct UpdateHttp::Impl {
  static constexpr size_t kHeldBytes = 256 * 1024;

  Impl() {
    static const bool ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!ready) return;
    multi = curl_multi_init();
    easy = curl_easy_init();
  }
  ~Impl() {
    if (added) curl_multi_remove_handle(multi, easy);
    if (easy) curl_easy_cleanup(easy);
    if (multi) curl_multi_cleanup(multi);
    curl_slist_free_all(headers);
  }

  static size_t on_body(char* data, size_t size, size_t count, void* self_pointer) {
    Impl& self = *static_cast<Impl*>(self_pointer);
    if (self.held.size() - self.taken >= kHeldBytes) {
      self.paused = true;
      return CURL_WRITEFUNC_PAUSE;
    }
    self.held.append(data, size * count);
    return size * count;
  }

  bool open(const std::string& url, const std::string& agent, Redirects redirects, int phase, uint64_t until) {
    if (!easy || !multi || (url.compare(0, 8, "https://") != 0 && url.compare(0, 7, "http://") != 0)) return false;
    deadline = until;
    phase_ms = std::max(1, std::min(phase, 5000));
    const bool secure = url.compare(0, 8, "https://") == 0;
    const char* scheme = secure ? "https" : "http";
    return curl_easy_setopt(easy, CURLOPT_URL, url.c_str()) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, scheme) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, "https") == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, secure && redirects == Redirects::https_only ? 1L : 0L) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_USERAGENT, agent.c_str()) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(phase_ms)) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &Impl::on_body) == CURLE_OK &&
           curl_easy_setopt(easy, CURLOPT_WRITEDATA, this) == CURLE_OK;
  }

  bool start(const std::string& header, const std::string* body) {
    if (!easy || added) return false;
    if (!header.empty()) headers = curl_slist_append(headers, header.c_str());
    if (body) {
      headers = curl_slist_append(headers, "Expect:");  // no extra round trip before a small body
      curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body->size()));
      curl_easy_setopt(easy, CURLOPT_COPYPOSTFIELDS, body->c_str());
    }
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    added = curl_multi_add_handle(multi, easy) == CURLM_OK;
    return added && step(0);
  }

  bool failed(Failure why) {
    failure = why;
    return false;
  }

  // Moves the transfer along, waiting at most `wait_ms` for the network. False when it ended badly.
  bool step(int wait_ms) {
    if (done) return result == CURLE_OK;
    int running = 0;
    if (wait_ms > 0) curl_multi_poll(multi, nullptr, 0, wait_ms, nullptr);
    if (curl_multi_perform(multi, &running) != CURLM_OK) return failed(Failure::other);
    int left = 0;
    while (const CURLMsg* message = curl_multi_info_read(multi, &left)) {
      if (message->msg != CURLMSG_DONE) continue;
      done = true;
      result = message->data.result;
    }
    if (!done || result == CURLE_OK) return true;
    switch (result) {
      case CURLE_COULDNT_RESOLVE_HOST:
      case CURLE_COULDNT_RESOLVE_PROXY:
      case CURLE_COULDNT_CONNECT: return failed(Failure::no_connection);
      case CURLE_OPERATION_TIMEDOUT: return failed(Failure::timed_out);
      default: return failed(Failure::other);
    }
  }

  // Waits until `ready` holds, for one phase and never past the deadline.
  template <typename Ready>
  bool wait_for(Ready ready) {
    const uint64_t phase_end = std::min<uint64_t>(deadline, uptime_ms() + static_cast<uint64_t>(phase_ms));
    while (!ready()) {
      const uint64_t now = uptime_ms();
      if (now >= phase_end) return failed(Failure::timed_out);
      if (!step(static_cast<int>(std::min<uint64_t>(phase_end - now, 250)))) return false;
    }
    return true;
  }

  long status() const {
    long code = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
    return code;
  }

  // The final answer's status is known once its body starts or the transfer ends; before that it may be a redirect's.
  bool answered() const { return done || held.size() > taken || paused; }

  CURLM* multi = nullptr;
  CURL* easy = nullptr;
  curl_slist* headers = nullptr;
  std::string held;
  size_t taken = 0;
  uint64_t deadline = 0;
  int phase_ms = 5000;
  bool added = false, done = false, paused = false;
  CURLcode result = CURLE_OK;
  Failure failure = Failure::none;
};

UpdateHttp::UpdateHttp() : impl_(std::make_unique<Impl>()) {}
UpdateHttp::~UpdateHttp() = default;

bool UpdateHttp::open(const std::string& url, const std::string& user_agent, Redirects redirects, int phase_ms, uint64_t deadline) {
  return impl_->open(url, user_agent, redirects, phase_ms, deadline);
}
bool UpdateHttp::send(const std::string& header) { return impl_->start(header, nullptr); }
bool UpdateHttp::post(const std::string& header, const std::string& body) { return impl_->start(header, &body); }

bool UpdateHttp::receive(int& status) {
  if (!impl_->added || !impl_->wait_for([this] { return impl_->answered(); })) return false;
  status = static_cast<int>(impl_->status());
  return status > 0;
}

bool UpdateHttp::read(void* buffer, size_t capacity, size_t& bytes) {
  Impl& self = *impl_;
  bytes = 0;
  if (!self.added || uptime_ms() >= self.deadline) return self.failed(Failure::timed_out);
  if (self.held.size() == self.taken) {
    self.held.clear();
    self.taken = 0;
    if (self.paused) {
      self.paused = false;
      curl_easy_pause(self.easy, CURLPAUSE_CONT);
    }
    if (!self.wait_for([&self] { return self.done || self.held.size() > self.taken; })) return false;
  }
  bytes = std::min(capacity, self.held.size() - self.taken);
  std::memcpy(buffer, self.held.data() + self.taken, bytes);
  self.taken += bytes;
  return true;
}

bool UpdateHttp::content_length(int64_t& length) const {
  curl_off_t declared = 0;
  length = 0;
  if (!impl_->easy || curl_easy_getinfo(impl_->easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &declared) != CURLE_OK || declared <= 0) return false;
  length = static_cast<int64_t>(declared);
  return true;
}

UpdateHttp::Failure UpdateHttp::failure() const { return impl_->failure; }

}  // namespace bx
