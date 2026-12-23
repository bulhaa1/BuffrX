#include "ui_images.h"

#include <algorithm>

#include <windows.h>
#include <shobjidl.h>

#include "../app_paths.h"
#include "../media.h"

namespace bx::ui {

namespace {

// A program's icon as straight-alpha BGRA, `box` pixels square, from the shell (the same picture Explorer shows).
bool shell_icon(const std::string& path_utf8, int box, std::vector<uint8_t>& bgra, int& width, int& height) {
  const int wide_len = MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, nullptr, 0);
  if (wide_len <= 1) return false;
  std::wstring path(static_cast<size_t>(wide_len), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, path.data(), wide_len);
  path.resize(static_cast<size_t>(wide_len - 1));
  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  bool ok = false;
  IShellItemImageFactory* factory = nullptr;
  if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))) && factory) {
    HBITMAP bitmap = nullptr;
    if (SUCCEEDED(factory->GetImage(SIZE{box, box}, SIIGBF_ICONONLY, &bitmap)) && bitmap) {
      BITMAP info{};
      if (GetObject(bitmap, sizeof(info), &info) && info.bmWidth > 0 && info.bmHeight > 0) {
        BITMAPINFO header{};
        header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        header.bmiHeader.biWidth = info.bmWidth;
        header.bmiHeader.biHeight = -info.bmHeight;  // top-down
        header.bmiHeader.biPlanes = 1;
        header.bmiHeader.biBitCount = 32;
        header.bmiHeader.biCompression = BI_RGB;
        bgra.assign(static_cast<size_t>(info.bmWidth) * static_cast<size_t>(info.bmHeight) * 4, 0);
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, bitmap, 0, static_cast<UINT>(info.bmHeight), bgra.data(), &header, DIB_RGB_COLORS) != 0;
        ReleaseDC(nullptr, dc);
        width = info.bmWidth;
        height = info.bmHeight;
        // The shell hands back premultiplied alpha; the interface blends straight alpha.
        if (ok) {
          for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
            const unsigned a = bgra[i + 3];
            if (a > 0 && a < 255)
              for (int c = 0; c < 3; ++c) bgra[i + c] = static_cast<uint8_t>(std::min(255u, (bgra[i + c] * 255u + a / 2) / a));
          }
        }
      }
      DeleteObject(bitmap);
    }
    factory->Release();
  }
  if (SUCCEEDED(com)) CoUninitialize();
  return ok;
}

}  // namespace

ImageCache::~ImageCache() { stop(); }

void ImageCache::start() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (worker_.joinable()) return;
  stopping_ = false;
  worker_ = std::thread([this] { run(); });
}

void ImageCache::stop() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    queue_.clear();
  }
  wake_.notify_all();
  if (worker_.joinable()) worker_.join();
}

ImTextureID ImageCache::get(const std::string& path, int box, ImVec2* size, bool* failed) {
  if (failed) *failed = false;
  if (path.empty()) {
    if (failed) *failed = true;
    return 0;
  }
  const std::string key = path + "|" + std::to_string(box);
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = entries_.find(key);
  if (found == entries_.end()) {
    entries_[key].used = ++clock_;
    // Newest first: what was just scrolled into view matters more than what scrolled past.
    queue_.push_front(Request{key, path, box});
    wake_.notify_all();
    return 0;
  }
  Entry& entry = found->second;
  entry.used = ++clock_;
  if (entry.state == Entry::failed && failed) *failed = true;
  if (entry.state != Entry::ready) return 0;
  if (size) *size = ImVec2(static_cast<float>(entry.width), static_cast<float>(entry.height));
  return entry.texture;
}

ImTextureID ImageCache::icon(const std::string& exe, int box) {
  const std::string full = app_path_of(exe);
  if (full.empty()) return 0;
  return get("icon:" + full, box);
}

void ImageCache::run() {
  while (true) {
    Request request;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
      if (stopping_) return;
      request = queue_.front();
      queue_.pop_front();
      // Asked for and scrolled away before its turn: skip it rather than decode what nobody sees.
      auto found = entries_.find(request.key);
      if (found == entries_.end() || found->second.state != Entry::queued) continue;
    }
    std::vector<uint8_t> pixels;
    int width = 0, height = 0;
    std::string error;
    // A decode that throws ends the process: this thread is the only thing between a malformed file
    // and the whole engine.
    bool ok = false;
    try {
      if (request.path.rfind("icon:", 0) == 0) ok = shell_icon(request.path.substr(5), request.box, pixels, width, height);
      else ok = media_decode_image(request.path, request.box, pixels, width, height, error);
    } catch (const std::exception& failure) {
      error = failure.what();
    } catch (...) {
      error = "the picture could not be decoded";
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = entries_.find(request.key);
    if (found == entries_.end()) continue;
    if (ok) {
      found->second.pixels = std::move(pixels);
      found->second.width = width;
      found->second.height = height;
      found->second.state = Entry::decoded;
    } else {
      found->second.state = Entry::failed;
    }
  }
}

bool ImageCache::upload(int most, const Create& create) {
  bool any = false;
  std::lock_guard<std::mutex> lock(mutex_);
  int made = 0;
  for (auto& item : entries_) {
    Entry& entry = item.second;
    if (entry.state != Entry::decoded) continue;
    if (made++ >= most) break;  // the rest next frame; loading() keeps the frames coming
    entry.texture = create(entry.pixels.data(), entry.width, entry.height);
    entry.state = entry.texture ? Entry::ready : Entry::failed;
    std::vector<uint8_t>().swap(entry.pixels);  // the pixels live on the GPU now
    any = true;
  }
  return any;
}

void ImageCache::trim(const Release& release, size_t max_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  size_t total = 0;
  for (const auto& item : entries_) total += item.second.bytes();
  if (total <= max_bytes) return;
  std::vector<std::pair<uint64_t, std::string>> order;
  order.reserve(entries_.size());
  for (const auto& item : entries_) order.emplace_back(item.second.used, item.first);
  std::sort(order.begin(), order.end());
  // Oldest first, and the newest entry is never dropped: it is what this frame asked for, even if it alone is over budget.
  for (size_t i = 0; i + 1 < order.size() && total > max_bytes; ++i) {
    auto found = entries_.find(order[i].second);
    if (found == entries_.end()) continue;
    const size_t bytes = found->second.bytes();
    total = bytes >= total ? 0 : total - bytes;
    if (found->second.texture) release(found->second.texture);
    entries_.erase(found);
  }
}

void ImageCache::clear(const Release& release) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& item : entries_) {
    if (item.second.texture) release(item.second.texture);
  }
  entries_.clear();
  queue_.clear();
}

bool ImageCache::loading() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!queue_.empty()) return true;
  for (const auto& item : entries_) {
    if (item.second.state == Entry::queued || item.second.state == Entry::decoded) return true;
  }
  return false;
}

}  // namespace bx::ui
