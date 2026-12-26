#include "discord_webhook.h"

#include "../shared/fs.h"
#include "../shared/json.h"
#include "../shared/log.h"
#include "https_upload.h"
#include "share_math.h"

namespace bx {
namespace {

std::string base_name(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// 32 hex characters from the system's random source: a boundary the file cannot plausibly contain. A
// generator that will not answer fails the post instead: a predictable boundary is not worth posting.
bool make_boundary(std::string& boundary) {
  unsigned char bytes[16] = {};
  if (!random_bytes(bytes, sizeof(bytes))) return false;
  static const char hex[] = "0123456789abcdef";
  boundary = "BuffrXShare";
  for (const unsigned char byte : bytes) {
    boundary += hex[byte >> 4];
    boundary += hex[byte & 15];
  }
  return true;
}

int64_t file_size_of(const std::string& path) {
  fs::Info info;
  return fs::info(path, info) && !info.dir ? info.size : -1;
}

const char* upload_end_text(UploadEnd end) {
  switch (end) {
    case UploadEnd::bad_address: return "the webhook address could not be read";
    case UploadEnd::no_file: return "the clip could not be opened";
    case UploadEnd::unavailable: return "the system's HTTP service would not start";
    case UploadEnd::no_server: return "Discord could not be reached (no internet?)";
    case UploadEnd::unreadable: return "the clip could not be read";
    case UploadEnd::cut: return "the upload to Discord stopped";
    case UploadEnd::unconfirmed: return "Discord did not confirm the post - check Discord before retrying";
    case UploadEnd::cancelled: return "cancelled";
    case UploadEnd::answered:
    case UploadEnd::no_connection: break;
  }
  return "the connection to Discord failed";
}

}  // namespace

WebhookPost discord_webhook_post(const std::string& url, const std::string& file, const std::string& content,
                                 const std::function<void(double)>& progress, const std::atomic<bool>* cancel) {
  WebhookPost result;
  if (!discord_webhook_valid(url)) {
    result.error = "the webhook address is not a Discord webhook";
    return result;
  }
  const int64_t size = file_size_of(file);
  if (size <= 0) {
    result.error = size == 0 ? "the clip is empty" : "the clip could not be opened";
    return result;
  }

  std::string boundary;
  if (!make_boundary(boundary)) {
    result.error = "the system's random source is unavailable";
    return result;
  }
  const std::string head = multipart_head(boundary, discord_payload_json(content), base_name(file));
  const std::string tail = multipart_tail(boundary);
  if (head.size() + static_cast<uint64_t>(size) + tail.size() > 0xFFFFFFFFull) {
    result.error = "the clip is too large to post";
    return result;
  }

  const UploadAnswer sent = https_upload(url + "?wait=true", "multipart/form-data; boundary=" + boundary, head, file, size, tail,
                                         progress, cancel);
  if (sent.end != UploadEnd::answered) {
    result.error = upload_end_text(sent.end);
    return result;
  }
  const int status = result.status = sent.status;
  if (status >= 200 && status < 300) {
    result.ok = true;
    return result;
  }
  Json answer;
  std::string parse_error;
  const bool parsed = Json::parse(sent.body, answer, parse_error);
  if (status == 429) {
    result.retry_after = parsed ? answer["retry_after"].as_double(1.0) : 1.0;
    result.error = "Discord asked to wait before posting again";
  } else if (status == 413) {
    result.error = "Discord said the clip is too large for this channel";
  } else if (status == 401 || status == 403 || status == 404) {
    result.error = "Discord no longer knows this webhook - it was deleted or the address is wrong";
  } else {
    result.error = "Discord refused the post (HTTP " + std::to_string(status) + ")";
  }
  BX_LOG_WARN("discord post failed: HTTP %d, code %lld", status,
              static_cast<long long>(parsed ? answer["code"].as_int(0) : 0));
  return result;
}

}  // namespace bx
