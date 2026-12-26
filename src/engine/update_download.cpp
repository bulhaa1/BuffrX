#include "update_download.h"

#include "update_feed.h"
#include "update_http.h"

#include "../shared/files.h"
#include "../shared/sha256.h"

#include <cstdio>
#include <algorithm>
#include <vector>

namespace bx {
namespace {

std::string lowered(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
  }
  return text;
}

}  // namespace

std::string sha256_hex_of(std::string_view bytes) {
  Sha256 hasher;
  std::string hex;
  if (!hasher.ready) return hex;
  if (!hasher.add(bytes.data(), bytes.size())) return {};
  hasher.finish(hex);
  return hex;
}

std::string sha256_file(const std::string& path, std::string& error) {
  FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    error = "the update could not be opened";
    return {};
  }
  Sha256 hasher;
  std::vector<char> buffer(64 * 1024);
  size_t got = 0;
  while ((got = std::fread(buffer.data(), 1, buffer.size(), file)) > 0) {
    if (!hasher.add(buffer.data(), got)) {
      std::fclose(file);
      error = "the update could not be checked";
      return {};
    }
  }
  if (std::ferror(file)) {
    std::fclose(file);
    error = "the update could not be read";
    return {};
  }
  std::fclose(file);
  std::string hex;
  if (!hasher.finish(hex)) {
    error = "the update could not be checked";
    return {};
  }
  return hex;
}

bool digest_text_equals(const std::string& digest, const std::string& hex) {
  if (digest.empty() || hex.empty()) return false;
  std::string left = lowered(digest);
  if (left.rfind("sha256:", 0) == 0) left.erase(0, 7);
  else if (left.find(':') != std::string::npos) return false;  // another algorithm is not ours
  return !left.empty() && left == lowered(hex);
}

static DownloadOutcome download_attempt(const std::string& url, const std::string& digest, const std::string& dest_path,
                                        int timeout_ms, uint64_t deadline, DownloadProgress progress, void* context,
                                        const std::atomic<bool>* cancel) {
  DownloadOutcome outcome;
  if (digest.empty()) {
    outcome.error = "the release published no digest";
    return outcome;
  }

  if (url.compare(0, 8, "https://") != 0 && !(is_loopback_url(url) && url.compare(0, 7, "http://") == 0)) {
    outcome.error = "the download address is not https";
    return outcome;
  }

  // GitHub serves assets from another host: follow that, but never step down from https. A local
  // HTTP probe cannot redirect to another host.
  UpdateHttp request;
  if (!request.open(url, "BuffrX", UpdateHttp::Redirects::https_only, timeout_ms, deadline)) {
    outcome.error = "could not open the download";
    return outcome;
  }

  int status = 0;
  if (!request.send() || !request.receive(status)) {
    outcome.error = "the download did not answer";
    return outcome;
  }
  if (status != 200) {
    outcome.error = "the download answered " + std::to_string(status);
    return outcome;
  }
  int64_t declared = 0;
  request.content_length(declared);

  const std::string partial = dest_path + ".partial";
  // A virus scanner opens a new program file as soon as it is closed: it is waited for, not answered with another download.
  constexpr int kScannerRetries = 80;  // 8 s
  const auto discard = [&] { retry_while_shared([&] { return fs::remove_file(partial); }, kScannerRetries); };
  std::FILE* file = nullptr;
  retry_while_shared([&] { return (file = std::fopen(partial.c_str(), "wb")) != nullptr; }, kScannerRetries);
  if (file == nullptr) {
    outcome.error = "the update could not be written";
    return outcome;
  }

  Sha256 hasher;
  std::vector<char> buffer(64 * 1024);
  size_t read = 0;
  uint64_t total = 0;
  bool received = true;
  while (true) {
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
      outcome.error = "the update was cancelled";
      received = false;
      break;
    }
    if (!request.read(buffer.data(), buffer.size(), read)) {
      outcome.error = "the download was interrupted";
      received = false;
      break;
    }
    if (read == 0) break;
    total += read;
    if (total > 512ULL * 1024 * 1024 || std::fwrite(buffer.data(), 1, read, file) != read ||
        !hasher.add(buffer.data(), read)) {
      outcome.error = total > 512ULL * 1024 * 1024 ? "the update was too large" : "the update could not be written or checked";
      received = false;
      break;
    }
    if (progress != nullptr) progress(context, static_cast<int64_t>(total), declared);
  }
  if (std::fclose(file) != 0) {
    outcome.error = "the update could not be written";
    received = false;
  }
  if (!received) {
    discard();
    return outcome;
  }

  std::string hex;
  if (!hasher.finish(hex) || !digest_text_equals(digest, hex)) {
    discard();
    outcome.error = "the file does not match the release";
    return outcome;
  }
  // Hash the closed file too: a buffered write can fail after fwrite accepted the input.
  retry_while_shared([&] { return (file = std::fopen(partial.c_str(), "rb")) != nullptr; }, kScannerRetries);
  Sha256 disk_hasher;
  bool disk_ok = file != nullptr;
  if (file) {
    size_t got = 0;
    while ((got = std::fread(buffer.data(), 1, buffer.size(), file)) > 0) {
      if (uptime_ms() >= deadline || !disk_hasher.add(buffer.data(), got)) { disk_ok = false; break; }
    }
    if (std::ferror(file)) disk_ok = false;
    if (std::fclose(file) != 0) disk_ok = false;
  }
  std::string disk_hex;
  if (!disk_ok || uptime_ms() >= deadline || !disk_hasher.finish(disk_hex) ||
      !digest_text_equals(digest, disk_hex)) {
    discard();
    outcome.error = "the written update did not check out";
    return outcome;
  }
  if (!retry_while_shared([&] { return fs::move_file(partial, dest_path, fs::Move::replace); }, kScannerRetries)) {
    outcome.error = "the verified update could not be put in place (system error " + std::to_string(fs::last_error()) + ")";
    discard();
    return outcome;
  }
  outcome.ok = true;
  outcome.path = dest_path;
  return outcome;
}

DownloadOutcome download_verified(const std::string& url, const std::string& digest, const std::string& dest_path,
                                  int timeout_ms, DownloadProgress progress, void* context,
                                  const std::atomic<bool>* cancel) {
  // The budget covers the whole attempt, not each read: a 24 MB installer over a slow line still finishes,
  // and a server that trickles is still cut off.
  const uint64_t deadline = uptime_ms() + static_cast<uint64_t>(std::max(1000, timeout_ms));
  DownloadOutcome outcome = download_attempt(url, digest, dest_path, timeout_ms, deadline, progress, context, cancel);
  if (!outcome.ok && uptime_ms() < deadline &&
      (outcome.error == "the download did not answer" || outcome.error == "the download was interrupted")) {
    outcome = download_attempt(url, digest, dest_path, timeout_ms, deadline, progress, context, cancel);
  }
  return outcome;
}

}  // namespace bx
