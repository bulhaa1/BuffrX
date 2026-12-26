#include "update_feed.h"

#include <cstdlib>
#include <algorithm>
#include <string>

#include "../shared/fs.h"
#include "../shared/json.h"
#include "../version.h"
#include "update_http.h"
#include "update_math.h"

namespace bx {
namespace {

// One GET into a string. False with `error` set when the request, the connection or the status fails.
// `status` is 0 when the request never reached a server, which the caller reads as "no network".
bool http_get(const std::string& url, int timeout_ms, uint64_t deadline, size_t max_bytes, std::string& body, int& status,
              std::string& error, const std::string& user_agent) {
  body.clear();
  status = 0;
  if (url.compare(0, 8, "https://") != 0 && !(is_loopback_url(url) && url.compare(0, 7, "http://") == 0)) {
    error = "not an https address";
    return false;
  }

  // The API answers directly; anything that points elsewhere is not our release and is not followed.
  UpdateHttp request;
  if (!request.open(url, user_agent, UpdateHttp::Redirects::never, timeout_ms, deadline)) {
    error = "could not open the request";
    return false;
  }

  if (!request.send("Accept: application/vnd.github+json")) {
    error = "could not send the request";
    return false;
  }
  if (!request.receive(status)) {
    error = "no answer";
    return false;
  }
  if (status == 404) {
    error = "no release published yet";
    return false;
  }
  if (status != 200) {
    error = "GitHub answered " + std::to_string(status);
    return false;
  }

  char buffer[8192];
  size_t read = 0;
  while (true) {
    if (!request.read(buffer, sizeof(buffer), read)) {
      error = "the answer was interrupted";
      return false;
    }
    if (read == 0) break;
    body.append(buffer, read);
    if (body.size() > max_bytes) {
      error = "the answer was too large";
      return false;
    }
  }
  return true;
}

}  // namespace

// Localhost only: a probe may point the attempt at a development service, and nothing else, so an
// environment variable can never be used to send a request somewhere real. The authority is parsed rather
// than prefix-matched: "127.0.0.1:80.evil.com" and "localhost:9@evil.com" are not local.
bool is_loopback_url(const std::string& endpoint) {
  const size_t scheme = endpoint.find("://");
  if (scheme == std::string::npos) return false;
  const std::string head = endpoint.substr(0, scheme);
  if (head != "http" && head != "https") return false;
  std::string authority = endpoint.substr(scheme + 3);
  const size_t slash = authority.find('/');
  if (slash != std::string::npos) authority.resize(slash);
  const size_t colon = authority.rfind(':');
  const std::string name = colon == std::string::npos ? authority : authority.substr(0, colon);
  const std::string port = colon == std::string::npos ? std::string() : authority.substr(colon + 1);
  if (name != "127.0.0.1" && name != "localhost") return false;
  return port.empty() || port.find_first_not_of("0123456789") == std::string::npos;
}

std::string update_feed_url() {
  const char* probe = std::getenv("BUFFRX_UPDATE_FEED");
  if (probe != nullptr && is_loopback_url(probe)) return probe;
  return "https://api.github.com/repos/bulhaa1/BuffrX/releases/latest";
}

UpdateFeed parse_update_feed(const std::string& payload, const std::string& asset_name) {
  UpdateFeed feed;
  Json json;
  std::string parse_error;
  if (!Json::parse(payload, json, parse_error)) {
    feed.error = "the answer was not readable";
    return feed;
  }
  const std::string tag = json["tag_name"].as_string();
  if (tag.empty()) {
    feed.error = "the answer was not a release";
    return feed;
  }
  feed.ok = true;
  feed.latest = tag;
  feed.notes = json["body"].as_string();

  for (const Json& asset : json["assets"].items()) {
    if (asset["name"].as_string() != asset_name) continue;
    feed.url = asset["browser_download_url"].as_string();
    feed.digest = asset["digest"].as_string();
    break;
  }
  if (feed.url.empty()) feed.error = std::string("the release has no ") + asset_name;
  return feed;
}

UpdateFeed fetch_update_feed(const std::string& url, int timeout_ms, const std::string& user_agent) {
  UpdateFeed feed;
  std::string body;
  int status = 0;
  const uint64_t deadline = uptime_ms() + 15000;
  const int phase_ms = std::max(1, std::min(timeout_ms, 5000));
  if (!http_get(url, phase_ms, deadline, 1024 * 1024, body, status, feed.error, user_agent)) {
    if ((status != 0 && status < 500) || uptime_ms() >= deadline ||
        !http_get(url, phase_ms, deadline, 1024 * 1024, body, status, feed.error, user_agent)) return feed;
  }
#ifdef _WIN32
  return parse_update_feed(body);
#else
  feed = parse_update_feed(body);
  if (!feed.ok) return feed;
  feed = parse_update_feed(body, update_linux_asset_name(feed.latest));
  if (feed.url.empty()) {  // a release for Windows alone: for this system the running version is the newest
    feed.latest = BUFFRX_VERSION;
    feed.error.clear();
  }
  return feed;
#endif
}

}  // namespace bx
