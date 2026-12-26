// SHA-256 over a stream of buffers, so a download, a file check and the tests all hash the same way. Windows' own library on
// Windows, a plain implementation on Linux (src/platform/<system>/sha256.cpp).
#pragma once

#include <cstddef>
#include <memory>
#include <string>

namespace bx {

struct Sha256 {
  Sha256();
  ~Sha256();
  Sha256(const Sha256&) = delete;
  Sha256& operator=(const Sha256&) = delete;

  bool add(const void* data, size_t size);
  bool finish(std::string& hex);  // lower-case; once

  bool ready = false;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace bx
