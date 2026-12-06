#ifndef NATIVESCRIPT_COMMON_RUNTIME_LIVENESS_H_
#define NATIVESCRIPT_COMMON_RUNTIME_LIVENESS_H_

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

namespace v8 {
class Isolate;
}

namespace nativescript::common {

class Loop;

// Whether one runtime still takes work from other threads, and the way to
// hand it that work. Work that outlives a call captures the runtime's token on
// the isolate thread when it is dispatched, and from then on reaches the
// isolate only through it: the token never dereferences or compares the
// isolate's address, which a later isolate may reuse.
//
// Closing it is the first step of the runtime's teardown, before the loop
// shuts down. From then on Post refuses work, Enter fails, and work already
// posted is dropped when it would run.
//
// Every method is callable from any thread unless noted.
class RuntimeLiveness : public std::enable_shared_from_this<RuntimeLiveness> {
 public:
  RuntimeLiveness(v8::Isolate* isolate, std::weak_ptr<Loop> loop);
  RuntimeLiveness(const RuntimeLiveness&) = delete;
  RuntimeLiveness& operator=(const RuntimeLiveness&) = delete;

  bool IsAlive() const { return alive_.load(std::memory_order_acquire); }

  // Safe to use in a task the token ran, on the isolate's thread, and inside
  // a section (Enter succeeded), where the isolate cannot be disposed.
  // Anywhere else it may name a disposed isolate, or a later one at the same
  // address: only carry it, never call into it.
  v8::Isolate* isolate() const { return isolate_; }

  // The runtime's loop; null once it is gone. Isolate thread.
  std::shared_ptr<Loop> LockLoop() const { return loop_.lock(); }

  // Runs `task` on the isolate's thread as a nestable V8 task, unless the
  // token closes first. False, with `task` destroyed on the calling thread,
  // when it is closed already or the loop is gone or stopped. Whatever `task`
  // owns may therefore be released on any thread, so it must own no V8 state.
  bool Post(std::function<void()> task);

  // A section in which a background thread may use isolate-owned state it was
  // handed (a V8 background task, raw pointers into loader state). False once
  // closed. Each successful Enter is paired with one Leave, after the section
  // has released everything it holds: once the last section leaves, teardown
  // destroys that state and may drop the runtime's last loop reference.
  bool Enter();
  void Leave();

  // Teardown, on the isolate's thread under its Locker: refuses new work, then
  // waits for every section to leave. `service` runs before the first wait and
  // between short waits: it cancels sections that have not started (queued
  // work) and performs the GCs that a V8 background task in a section may be
  // waiting for, which only the isolate's thread can. True when a section was
  // in progress.
  bool CloseAndDrain(const std::function<void()>& service);

 private:
  std::atomic<bool> alive_{true};
  std::mutex mutex_;
  std::condition_variable drained_;
  int sections_ = 0;
  v8::Isolate* const isolate_;
  const std::weak_ptr<Loop> loop_;
};

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_RUNTIME_LIVENESS_H_
