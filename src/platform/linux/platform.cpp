// The Linux side of platform.h: secrets, power, memory, processes and the single-instance lock. What needs a desktop (folder actions,
// the clipboard, pickers, starting with the session, the tray and the hotkeys) goes through D-Bus and comes with the interface,
// milestone M4; until then those functions are not defined, so a build that calls one does not link.
#include "../../engine/platform.h"

#include <fcntl.h>
#include <gnutls/crypto.h>
#include <gnutls/gnutls.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#include "../../engine/link_math.h"
#include "../../shared/fs.h"
#include "../../shared/log.h"
#include "platform_math.h"

namespace bx {
namespace {

// ------------------------------------------------------------------ secrets

constexpr size_t kKeyBytes = 32, kNonceBytes = 12, kTagBytes = 16;
const char kSealContext[] = "BuffrX sealed secret 1";  // what DPAPI's entropy is on Windows: a seal of another program does not open

// Where this account's data lives. "" when there is no home to put it in.
std::string account_folder() {
  const char* chosen = std::getenv("BUFFRX_DATA_ROOT");
  std::string root = chosen ? chosen : "";
  if (root.empty() && !fs::app_data_root(root)) root.clear();
  return root;
}

// The key every secret of this account is sealed with, in a file only this account can read.
// shortcut: the file is as safe as the account's own files; hold the key in the Secret Service (KWallet, GNOME Keyring) once the
// engine speaks D-Bus, milestone M4, and keep the file for a desktop without one.
bool secret_key(unsigned char (&key)[kKeyBytes]) {
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);
  const std::string folder = account_folder();
  if (folder.empty()) return false;
  const std::string path = folder + "/secret.key";
  for (int attempt = 0; attempt < 2; ++attempt) {
    const int in = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in >= 0) {
      const bool whole = ::read(in, key, sizeof(key)) == static_cast<ssize_t>(sizeof(key));
      ::close(in);
      if (whole) return true;
      BX_LOG_WARN("the key file is damaged; secrets cannot be sealed or opened");
      return false;  // never replaced: that would throw away every secret it still might open
    }
    if (errno != ENOENT || !random_bytes(key, sizeof(key))) return false;
    // Written whole beside its place, then linked in: two engines starting together end up with one key.
    fs::make_dirs(folder);
    const std::string temp = path + "." + std::to_string(process_id());
    const int out = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (out < 0) return false;
    const bool written = ::write(out, key, sizeof(key)) == static_cast<ssize_t>(sizeof(key)) && ::fsync(out) == 0;
    ::close(out);
    const bool linked = written && (::link(temp.c_str(), path.c_str()) == 0 || errno == EEXIST);
    ::unlink(temp.c_str());
    if (!linked) return false;
  }
  return false;
}

// GnuTLS, not OpenSSL: its library has one name on every distribution, and OpenSSL's changed again with version 4.
using Cipher = std::unique_ptr<std::remove_pointer_t<gnutls_aead_cipher_hd_t>, decltype(&gnutls_aead_cipher_deinit)>;
Cipher open_cipher(unsigned char (&key)[kKeyBytes]) {
  const gnutls_datum_t datum{key, kKeyBytes};
  gnutls_aead_cipher_hd_t cipher = nullptr;
  if (gnutls_aead_cipher_init(&cipher, GNUTLS_CIPHER_CHACHA20_POLY1305, &datum) < 0) cipher = nullptr;
  gnutls_memset(key, 0, kKeyBytes);
  return Cipher(cipher, gnutls_aead_cipher_deinit);
}

}  // namespace

std::string protect_secret(const std::string& secret) {
  unsigned char key[kKeyBytes];
  // The nonce, the sealed text, the tag.
  std::vector<uint8_t> sealed(kNonceBytes + secret.size() + kTagBytes);
  if (!secret_key(key) || !random_bytes(sealed.data(), kNonceBytes)) return std::string();
  const Cipher cipher = open_cipher(key);
  size_t length = secret.size() + kTagBytes;
  const bool ok = cipher && gnutls_aead_cipher_encrypt(cipher.get(), sealed.data(), kNonceBytes, kSealContext, sizeof(kSealContext), kTagBytes,
                                                       secret.data(), secret.size(), sealed.data() + kNonceBytes, &length) == 0;
  return ok ? base64url_encode(sealed) : std::string();
}

bool unprotect_secret(const std::string& sealed, std::string& secret) {
  secret.clear();
  std::vector<uint8_t> bytes;
  if (sealed.empty() || !base64url_decode(sealed, bytes) || bytes.size() < kNonceBytes + kTagBytes) return false;
  unsigned char key[kKeyBytes];
  if (!secret_key(key)) return false;
  const size_t size = bytes.size() - kNonceBytes - kTagBytes;
  std::string text(size, '\0');
  const Cipher cipher = open_cipher(key);
  size_t length = size;
  const bool ok = cipher && gnutls_aead_cipher_decrypt(cipher.get(), bytes.data(), kNonceBytes, kSealContext, sizeof(kSealContext), kTagBytes,
                                                       bytes.data() + kNonceBytes, size + kTagBytes, text.data(), &length) == 0;
  if (ok) secret = text;
  gnutls_memset(text.data(), 0, text.size());
  return ok;
}

// ------------------------------------------------------------------ one instance

namespace {
int g_instance_lock = -1;
}

// A lock on an open file: it goes with the process, whatever way that ends, so there is no stale one to clear.
bool acquire_single_instance() {
  if (g_instance_lock >= 0) return true;
  const char* runtime = std::getenv("XDG_RUNTIME_DIR");
  const std::string folder = runtime && *runtime ? runtime : account_folder();
  if (folder.empty()) return true;  // no home or runtime folder: never touch /buffrx.lock
  if (!runtime || !*runtime) fs::make_dirs(folder);
  const int file = ::open((folder + "/buffrx.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (file < 0) return true;  // no place for a lock: starting is better than refusing forever
  if (::flock(file, LOCK_EX | LOCK_NB) != 0) {
    ::close(file);
    return false;
  }
  g_instance_lock = file;
  return true;
}

void release_single_instance() {
  if (g_instance_lock >= 0) ::close(g_instance_lock);
  g_instance_lock = -1;
}

// ------------------------------------------------------------------ the machine

namespace {

std::string first_line(const std::string& path) {
  std::string line;
  if (FILE* file = std::fopen(path.c_str(), "re")) {
    char text[256];
    if (std::fgets(text, sizeof(text), file)) line = text;
    std::fclose(file);
  }
  while (!line.empty() && (line.back() == '\n' || line.back() == ' ')) line.pop_back();
  return line;
}

}  // namespace

bool on_battery_power() {
  const std::string folder = "/sys/class/power_supply/";
  bool mains = false, battery = false;
  std::vector<fs::Entry> supplies;
  fs::list(folder, supplies);
  for (const fs::Entry& entry : supplies) {
    const std::string supply = folder + entry.name + "/";
    const std::string type = first_line(supply + "type");
    // A mouse or a headset reports a battery too: only the machine's own counts.
    if (type == "Battery" && first_line(supply + "scope") != "Device" && first_line(supply + "status") == "Discharging") battery = true;
    if (is_ac_power_supply_type(type) && first_line(supply + "online") == "1") mains = true;
  }
  return battery && !mains;
}

namespace {
long long meminfo_kb(const char* format) {
  FILE* file = std::fopen("/proc/meminfo", "re");
  if (!file) return -1;
  char line[256];
  long long kilobytes = -1;
  while (kilobytes < 0 && std::fgets(line, sizeof(line), file)) {
    if (std::sscanf(line, format, &kilobytes) != 1) kilobytes = -1;
  }
  std::fclose(file);
  return kilobytes;
}
}  // namespace

int64_t system_free_memory_mb() {
  const long long kilobytes = meminfo_kb("MemAvailable: %lld kB");
  return kilobytes < 0 ? -1 : kilobytes / 1024;
}

uint64_t system_memory_bytes() { return static_cast<uint64_t>(std::max(0ll, meminfo_kb("MemTotal: %lld kB"))) * 1024; }

double process_memory_mb() {
  FILE* file = std::fopen("/proc/self/statm", "re");
  if (!file) return 0.0;
  long long whole = 0, resident = 0;
  const bool read = std::fscanf(file, "%lld %lld", &whole, &resident) == 2;
  std::fclose(file);
  return read ? static_cast<double>(resident) * static_cast<double>(::sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0) : 0.0;
}

bool process_loopback_supported() { return true; }  // every PipeWire stream is a node of its own

bool process_is_elevated() { return ::geteuid() == 0; }

// Nothing is ever put into a running game here (the Vulkan and OpenGL layer is loaded by the game itself), so another account's
// process is only reported, as on Windows.
TargetElevation process_target_elevation(uint32_t pid) {
  struct stat data{};
  if (pid == 0 || ::stat(("/proc/" + std::to_string(pid)).c_str(), &data) != 0) return TargetElevation::unknown;
  return data.st_uid == 0 ? TargetElevation::elevated : TargetElevation::not_elevated;
}

std::string process_image_stamp(uint32_t pid) {
  struct stat data{};
  if (pid == 0 || ::stat(("/proc/" + std::to_string(pid) + "/exe").c_str(), &data) != 0) return std::string();
  return std::to_string(data.st_size) + ":" + std::to_string(data.st_mtim.tv_sec) + "." + std::to_string(data.st_mtim.tv_nsec);
}

std::vector<std::string> window_process_paths() { return {}; }  // no window list on Wayland; see capture_enum.cpp

std::string executable_path() {
  return fs::executable_path();
}

std::string executable_directory() { return fs::executable_dir(); }

namespace {

uint64_t linux_network_signature() {
  struct ifaddrs* list = nullptr;
  if (::getifaddrs(&list) != 0 || !list) return 0;
  uint64_t hash = 1469598103934665603ULL;
  auto mix = [&](const void* data, size_t len) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < len; ++i) {
      hash ^= bytes[i];
      hash *= 1099511628211ULL;
    }
  };
  for (struct ifaddrs* cur = list; cur != nullptr; cur = cur->ifa_next) {
    if (!cur->ifa_addr || !cur->ifa_name) continue;
    const int family = cur->ifa_addr->sa_family;
    if (family == AF_INET) {
      const auto* sin = reinterpret_cast<const struct sockaddr_in*>(cur->ifa_addr);
      if ((ntohl(sin->sin_addr.s_addr) >> 24) == 127) continue;
      mix(cur->ifa_name, std::strlen(cur->ifa_name));
      mix(&sin->sin_addr, sizeof(sin->sin_addr));
    } else if (family == AF_INET6) {
      const auto* sin6 = reinterpret_cast<const struct sockaddr_in6*>(cur->ifa_addr);
      if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr)) continue;
      mix(cur->ifa_name, std::strlen(cur->ifa_name));
      mix(&sin6->sin6_addr, sizeof(sin6->sin6_addr));
    }
  }
  ::freeifaddrs(list);
  return hash ? hash : 1;
}

}  // namespace

void NetworkChangeWatch::start(void (*)(void*), void*) { signature_ = linux_network_signature(); }

bool NetworkChangeWatch::poll_changed() {
  const uint64_t sig = linux_network_signature();
  if (sig == 0) return false;
  const bool changed = signature_ != 0 && sig != signature_;
  signature_ = sig;
  return changed;
}

void NetworkChangeWatch::stop() { signature_ = 0; }

}  // namespace bx
