#include "ns/RuntimeLiveness.h"

#include <chrono>
#include <utility>

namespace nativescript::common {

RuntimeLiveness::RuntimeLiveness(v8::Isolate* isolate, std::weak_ptr<Loop> loop)
    : isolate_(isolate), loop_(std::move(loop)) {}

bool RuntimeLiveness::Enter() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!alive_.load(std::memory_order_relaxed)) {
    return false;
  }
  sections_++;
  return true;
}

void RuntimeLiveness::Leave() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (--sections_ == 0) {
    drained_.notify_all();
  }
}

bool RuntimeLiveness::CloseAndDrain(const std::function<void()>& service) {
  std::unique_lock<std::mutex> lock(mutex_);
  alive_.store(false, std::memory_order_release);
  const bool waited = sections_ > 0;
  while (sections_ > 0) {
    lock.unlock();
    if (service) {
      service();
    }
    lock.lock();
    if (drained_.wait_for(lock, std::chrono::milliseconds(2),
                          [this] { return sections_ == 0; })) {
      break;
    }
  }
  return waited;
}

}  // namespace nativescript::common
