#include "../../shared/sha256.h"

#include <windows.h>
#include <bcrypt.h>

#include <vector>

namespace bx {
namespace {

std::string hex_of(const unsigned char* bytes, size_t size) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (size_t i = 0; i < size; ++i) {
    out.push_back(kDigits[bytes[i] >> 4]);
    out.push_back(kDigits[bytes[i] & 0x0F]);
  }
  return out;
}

}  // namespace

struct Sha256::Impl {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  std::vector<unsigned char> object;
  ~Impl() {
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
  }
};

Sha256::Sha256() : impl_(std::make_unique<Impl>()) {
  Impl& self = *impl_;
  if (BCryptOpenAlgorithmProvider(&self.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return;
  DWORD length = 0, produced = 0;
  if (BCryptGetProperty(self.algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&length), sizeof(length), &produced, 0) != 0) return;
  self.object.resize(length);
  if (BCryptCreateHash(self.algorithm, &self.hash, self.object.data(), length, nullptr, 0, 0) != 0) return;
  ready = true;
}

Sha256::~Sha256() = default;

bool Sha256::add(const void* data, size_t size) {
  if (!ready) return false;
  if (size > 0 && BCryptHashData(impl_->hash, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(size), 0) != 0) ready = false;
  return ready;
}

bool Sha256::finish(std::string& hex) {
  if (!ready) return false;
  unsigned char digest[32] = {0};
  if (BCryptFinishHash(impl_->hash, digest, sizeof(digest), 0) != 0) return false;
  hex = hex_of(digest, sizeof(digest));
  return true;
}

}  // namespace bx
