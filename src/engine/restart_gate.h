#pragma once
#include <cstddef>
#include <mutex>
#include <string_view>

namespace bx {
inline bool restart_command_protected(std::string_view command) {
  return command != "engine.restart" && command != "hello" && command != "status.get" &&
         command != "config.get" && command != "logs.tail";
}

class RestartGate {
public:
  class Lease {
  public:
    Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Lease(Lease&& other) noexcept : gate_(other.gate_) { other.gate_ = nullptr; }
    ~Lease() { if (gate_) gate_->release(); }
    explicit operator bool() const { return gate_ != nullptr; }
  private:
    friend class RestartGate;
    explicit Lease(RestartGate* gate) : gate_(gate) {}
    RestartGate* gate_ = nullptr;
  };
  Lease admit() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (restarting_) return Lease();
    ++active_;
    return Lease(this);
  }
  bool begin_restart() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (restarting_ || active_) return false;
    restarting_ = true;
    return true;
  }
  void cancel() { std::lock_guard<std::mutex> lock(mutex_); restarting_ = false; }
  bool restarting() const { std::lock_guard<std::mutex> lock(mutex_); return restarting_; }
private:
  void release() { std::lock_guard<std::mutex> lock(mutex_); --active_; }
  mutable std::mutex mutex_;
  size_t active_ = 0;
  bool restarting_ = false;
};
}
