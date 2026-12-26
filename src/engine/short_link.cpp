#include "short_link.h"

#include <cstdlib>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include "../shared/fs.h"
#include "../shared/json.h"
#include "update_http.h"

namespace bx {
namespace {

std::string quoted(const std::string& text) {
  std::string out = "\"";
  for (char c : text) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  out += '"';
  return out;
}

// Localhost only: a probe may point the attempt at a development service, and nothing else, so an
// environment variable can never be used to send a ticket somewhere real. The authority is parsed
// rather than prefix-matched: "127.0.0.1:80.evil.com" and "localhost:9@evil.com" are not local.
bool loopback(const std::string& endpoint) {
  const size_t scheme = endpoint.find("://");
  if (scheme == std::string::npos) return false;
  const std::string head = endpoint.substr(0, scheme);
  if (head != "http" && head != "https") return false;
  std::string authority = endpoint.substr(scheme + 3);
  const size_t slash = authority.find('/');
  if (slash != std::string::npos) authority.resize(slash);
  const size_t colon = authority.rfind(':');
  const std::string host = colon == std::string::npos ? authority : authority.substr(0, colon);
  const std::string port = colon == std::string::npos ? std::string() : authority.substr(colon + 1);
  if (host != "127.0.0.1" && host != "localhost") return false;
  return port.empty() || port.find_first_not_of("0123456789") == std::string::npos;
}

const char* kNoConnection = "No connection for a short link, using the long one.";
const char* kTimedOut = "Short link timed out, falling back to the long link.";
const char* kUnavailable = "Short link unavailable, falling back to the long link.";

// The service every run talks to: the product's own, or a loopback one a probe pointed at.
std::string service_endpoint() {
  const char* probe = std::getenv("BUFFRX_SHORTEN_URL");
  if (probe != nullptr && loopback(probe)) return probe;
  return kShortLinkEndpoint;
}

// One attempt. `failure` is the line to show when this returns false.
bool attempt(const std::string& endpoint, const std::string& body, std::string& url, const char*& failure,
             bool& retry) {
  failure = kUnavailable;
  retry = true;
  // No redirect: an answer that points elsewhere is an error, never a second place a ticket goes. Every wait is the same short one:
  // nothing here may hold a share.
  UpdateHttp request;
  if (!request.open(endpoint, "BuffrX", UpdateHttp::Redirects::never, kShortLinkTimeoutMs, uptime_ms() + 4ull * kShortLinkTimeoutMs)) {
    retry = false;
    return false;
  }
  int status = 0;
  if (!request.post("Content-Type: application/json", body) || !request.receive(status)) {
    failure = request.failure() == UpdateHttp::Failure::no_connection ? kNoConnection
              : request.failure() == UpdateHttp::Failure::timed_out   ? kTimedOut
                                                                      : kUnavailable;
    return false;
  }
  if (status != 200) {
    // A 400 says our own request was wrong: asking again cannot help, and it would double the wait.
    retry = status >= 500;
    failure = kUnavailable;
    return false;
  }
  std::string text;
  char buffer[1024];
  size_t read = 0;
  while (request.read(buffer, sizeof(buffer), read) && read > 0) {
    text.append(buffer, read);
    if (text.size() > 8192) {  // an answer this long is not ours
      retry = false;
      failure = kUnavailable;
      return false;
    }
  }
  Json reply;
  std::string error;
  const std::string candidate =
      Json::parse(text, reply, error) && reply.is_object() ? reply["url"].as_string() : std::string();
  // The shape is checked here rather than trusted: whatever comes back is put in the clipboard. It must
  // stay on the service this request went to, so a wrong answer cannot hand over another host.
  const size_t origin_end = endpoint.find('/', endpoint.find("://") + 3);
  const std::string origin = endpoint.substr(0, origin_end);
  const size_t code = candidate.rfind(origin + "/s/", 0);
  if (code != 0 || candidate.size() < origin.size() + 6 || candidate.size() > 200) {
    retry = false;
    failure = kUnavailable;
    return false;
  }
  url = candidate;
  return true;
}

}  // namespace

const char kShortLinkEndpoint[] = "https://buffrx.app/api/shorten";

std::string link_fragment(const std::string& url) {
  const size_t hash = url.find('#');
  if (hash == std::string::npos || hash + 1 >= url.size()) return std::string();
  return url.substr(hash + 1);
}

std::string revoke_endpoint(const std::string& shorten_endpoint) {
  const size_t path = shorten_endpoint.rfind("/api/shorten");
  if (path == std::string::npos) return std::string();
  std::string out = shorten_endpoint;
  out.replace(path, std::string::npos, "/api/revoke");
  return out;
}

ShortLink shorten_link(const std::string& long_url, int64_t expires) {
  ShortLink result;
  result.url = long_url;
  // A link page link is https and carries its ticket after the '#'. Anything else is handed back
  // untouched: it is not something the service could resolve.
  const std::string fragment = link_fragment(long_url);
  if (fragment.empty() || fragment.size() > 400 || long_url.rfind("https://", 0) != 0) return result;
  // A probe may point the attempt at a loopback service and at nothing else; every other run uses the
  // product's own endpoint.
  const std::string endpoint = service_endpoint();
  const std::string body =
      "{\"fragment\":" + quoted(fragment) + ",\"expires\":" + std::to_string(expires) + "}";

  // The long link was complete before this began: the sheet must not wait on the service. The attempt
  // runs on a thread of its own and this answers after kShortLinkAnswerMs whatever WinHTTP is doing (a
  // network that drops packets instead of refusing them can hold every phase to its own timeout). One
  // retry covers a blip; its result is dropped when the sheet has already been answered.
  struct Outcome {
    std::string url;
    const char* failure = kUnavailable;
  };
  auto outcome = std::make_shared<std::promise<Outcome>>();
  std::future<Outcome> answered = outcome->get_future();
  std::thread worker;
  try {
    worker = std::thread([outcome, endpoint, body] {
      Outcome made;
      for (int tries = 0; tries < 2; ++tries) {
        bool retry = true;
        if (attempt(endpoint, body, made.url, made.failure, retry) || !retry) break;
        // A timeout has already spent the sheet's whole budget; a second 1.5 s wait only piles up work.
        if (made.failure == kTimedOut) break;
      }
      outcome->set_value(made);
    });
  } catch (...) {
    result.note = kUnavailable;  // no thread to spare: the long link is the answer
    return result;
  }
  worker.detach();
  if (answered.wait_for(std::chrono::milliseconds(kShortLinkAnswerMs)) != std::future_status::ready) {
    result.note = kTimedOut;
    return result;
  }
  const Outcome made = answered.get();
  if (made.url.empty()) {
    result.note = made.failure;
  } else {
    result.url = made.url;
  }
  return result;
}

// Best effort: the code behind a stopped link is deleted by the service, with the ticket as the only proof
// of ownership. Nothing waits for the answer and nothing is reported; a code that survives expires with the
// link it points at. The answer is not a URL, which is why `attempt` is only used for its request.
void revoke_short_link(const std::string& fragment) {
  if (fragment.empty() || fragment.size() > 400) return;
  const std::string endpoint = revoke_endpoint(service_endpoint());
  if (endpoint.empty()) return;  // not this service's address: nothing to ask
  const std::string body = "{\"fragment\":" + quoted(fragment) + "}";
  try {
    std::thread([endpoint, body] {
      std::string ignored;
      const char* failure = kUnavailable;
      bool retry = false;
      attempt(endpoint, body, ignored, failure, retry);
    }).detach();
  } catch (...) {
    // No thread to spare: the row expires on its own.
  }
}

}  // namespace bx
