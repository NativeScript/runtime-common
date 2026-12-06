#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "FakePlatform.h"
#include "loader/CompilePool.h"
#include "ns/RuntimeLiveness.h"

// RuntimeLiveness::Post needs a Loop, which needs V8; it is Enter, a post to
// the loop and Leave, and the V8-free part is what these tests cover.

using namespace nativescript::common;
using loader::CompilePool;
using loader::FileJobSignal;

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    failures++;
    std::fprintf(stderr, "FAIL %s\n", what);
  }
}

constexpr size_t kStack = 2 * 1024 * 1024;

// Never destroyed, like CompilePool::Shared(): its threads wait on it forever.
CompilePool& NewPool(unsigned threads) { return *new CompilePool(threads); }

// Opened once; every Wait returns after that.
class Latch {
 public:
  // Notifies under the lock, so a waiter that then destroys the latch cannot
  // do it while this call still uses it.
  void Open() {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = true;
    cv_.notify_all();
  }
  bool Wait(std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this] { return open_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;
};

void TestLivenessSections() {
  auto liveness =
      std::make_shared<RuntimeLiveness>(nullptr, std::weak_ptr<Loop>());
  Check(liveness->IsAlive(), "a new token is alive");
  Check(liveness->Enter(), "enter while alive");
  liveness->Leave();
  int serviced = 0;
  Check(!liveness->CloseAndDrain([&] { serviced++; }),
        "nothing to wait for without a section");
  Check(serviced == 0, "no service without a section");
  Check(!liveness->IsAlive(), "closed");
  Check(!liveness->Enter(), "no section after closing");
  Check(!liveness->CloseAndDrain(nullptr), "closing again is harmless");
}

void TestLivenessWaitsForSections() {
  auto liveness =
      std::make_shared<RuntimeLiveness>(nullptr, std::weak_ptr<Loop>());
  Latch entered;
  Latch release;
  std::atomic<bool> left{false};
  Check(liveness->Enter(), "enter");
  std::thread worker([&] {
    entered.Open();
    release.Wait();
    left = true;
    liveness->Leave();
  });
  entered.Wait();
  int serviced = 0;
  const bool waited = liveness->CloseAndDrain([&] {
    // The service runs before the first wait and between waits; the
    // section ends only once it has run a few times.
    if (++serviced == 3) {
      release.Open();
    }
  });
  worker.join();
  Check(waited, "drain reports the section it waited for");
  Check(left.load(), "drain returned only after the section left");
  Check(serviced >= 3, "service ran between waits");
}

void TestPoolRunsEveryJobOnce() {
  CompilePool& pool = NewPool(2);
  constexpr int kJobs = 50;
  std::atomic<int> runs{0};
  std::atomic<int> discards{0};
  std::mutex mutex;
  std::condition_variable cv;
  int done = 0;
  const int runJobsBefore = fake_platform::runJobCalls.load();
  int owner = 0;
  for (int i = 0; i < kJobs; i++) {
    Check(pool.Post(&owner, kStack,
                    [&](bool run) {
                      (run ? runs : discards)++;
                      std::lock_guard<std::mutex> lock(mutex);
                      done++;
                      cv.notify_all();
                    }),
          "post");
  }
  std::unique_lock<std::mutex> lock(mutex);
  Check(cv.wait_for(lock, std::chrono::seconds(10),
                    [&] { return done == kJobs; }),
        "every job finished");
  lock.unlock();
  Check(runs.load() == kJobs, "every job ran");
  Check(discards.load() == 0, "none discarded");
  Check(fake_platform::runJobCalls.load() - runJobsBefore == kJobs,
        "each job through platform::RunJob");
}

void TestPoolDiscardsOneOwner() {
  CompilePool& pool = NewPool(1);
  int ownerA = 0;
  int ownerB = 0;
  Latch blockerRunning;
  Latch releaseBlocker;
  Check(pool.Post(&ownerB, kStack,
                  [&](bool) {
                    blockerRunning.Open();
                    releaseBlocker.Wait();
                  }),
        "post blocker");
  blockerRunning.Wait();

  std::atomic<int> aRuns{0};
  std::atomic<int> aDiscards{0};
  std::thread::id discardThread;
  Latch bRan;
  std::atomic<bool> bRun{false};
  for (int i = 0; i < 3; i++) {
    pool.Post(&ownerA, kStack, [&](bool run) {
      if (run) {
        aRuns++;
      } else {
        aDiscards++;
        discardThread = std::this_thread::get_id();
      }
    });
  }
  pool.Post(&ownerB, kStack, [&](bool run) {
    bRun = run;
    bRan.Open();
  });

  pool.Discard(&ownerA);
  Check(aDiscards.load() == 3, "every queued job of the owner discarded");
  Check(discardThread == std::this_thread::get_id(),
        "discarded on the calling thread");
  releaseBlocker.Open();
  Check(bRan.Wait(), "the other owner's job still runs");
  Check(bRun.load(), "with run == true");
  Check(aRuns.load() == 0, "a discarded job never runs");
}

// Quiesce's pattern: the drain's service discards the runtime's queued jobs,
// so a teardown never waits behind another isolate's compile.
void TestDrainDoesNotWaitForOtherOwners() {
  CompilePool& pool = NewPool(1);
  auto liveness =
      std::make_shared<RuntimeLiveness>(nullptr, std::weak_ptr<Loop>());
  int other = 0;
  Latch blockerRunning;
  Latch releaseBlocker;
  Latch blockerDone;
  pool.Post(&other, kStack, [&](bool) {
    blockerRunning.Open();
    releaseBlocker.Wait();
    blockerDone.Open();
  });
  blockerRunning.Wait();

  std::atomic<int> ran{0};
  std::atomic<int> discarded{0};
  Check(liveness->Enter(), "section for the job");
  Check(pool.Post(liveness.get(), kStack,
                  [&ran, &discarded, liveness](bool run) mutable {
                    if (run && liveness->IsAlive()) {
                      ran++;
                    } else if (!run) {
                      discarded++;
                    }
                    const std::shared_ptr<RuntimeLiveness> token =
                        std::move(liveness);
                    token->Leave();
                  }),
        "post");

  const auto start = std::chrono::steady_clock::now();
  RuntimeLiveness* raw = liveness.get();
  const bool waited =
      liveness->CloseAndDrain([&pool, raw] { pool.Discard(raw); });
  const auto elapsed = std::chrono::steady_clock::now() - start;
  releaseBlocker.Open();
  blockerDone.Wait();

  Check(waited, "the queued job held a section");
  Check(discarded.load() == 1 && ran.load() == 0, "discarded, not run");
  Check(elapsed < std::chrono::seconds(2),
        "the drain did not wait for the other owner's job");
}

// A job that runs after the token closed does no work and still leaves.
void TestJobAfterCloseSkipsWork() {
  CompilePool& pool = NewPool(1);
  auto liveness =
      std::make_shared<RuntimeLiveness>(nullptr, std::weak_ptr<Loop>());
  Latch release;
  Latch started;
  std::atomic<int> work{0};
  Check(liveness->Enter(), "section");
  pool.Post(liveness.get(), kStack, [&, liveness](bool run) mutable {
    started.Open();
    release.Wait();
    if (run && liveness->IsAlive()) {
      work++;
    }
    const std::shared_ptr<RuntimeLiveness> token = std::move(liveness);
    token->Leave();
  });
  started.Wait();
  // The service runs only once the token is closed, so the job sees it
  // closed whatever the scheduling.
  Check(liveness->CloseAndDrain([&] { release.Open(); }),
        "waited for the running job");
  Check(work.load() == 0, "no work once closed");
}

// Enter before the close, Post after the drain's first Discard: the next
// service round discards the job, and the drain waits for it.
void TestPostAfterFirstDiscard() {
  CompilePool& pool = NewPool(1);
  int other = 0;
  Latch blockerRunning;
  Latch releaseBlocker;
  Latch blockerDone;
  pool.Post(&other, kStack, [&](bool) {
    blockerRunning.Open();
    releaseBlocker.Wait();
    blockerDone.Open();
  });
  blockerRunning.Wait();

  auto liveness =
      std::make_shared<RuntimeLiveness>(nullptr, std::weak_ptr<Loop>());
  Check(liveness->Enter(), "section taken before the close");
  RuntimeLiveness* raw = liveness.get();
  Latch firstDiscardDone;
  std::atomic<int> discards{0};
  std::atomic<int> runs{0};
  std::atomic<bool> drainReturned{false};
  std::atomic<bool> leftBeforeDrainReturned{false};
  std::thread drain([&] {
    liveness->CloseAndDrain([&pool, raw, &firstDiscardDone] {
      pool.Discard(raw);
      firstDiscardDone.Open();
    });
    drainReturned = true;
  });
  firstDiscardDone.Wait();
  Check(pool.Post(raw, kStack,
                  [&, token = liveness](bool run) mutable {
                    (run ? runs : discards)++;
                    leftBeforeDrainReturned = !drainReturned.load();
                    const std::shared_ptr<RuntimeLiveness> moved =
                        std::move(token);
                    moved->Leave();
                  }),
        "late post");
  drain.join();
  releaseBlocker.Open();
  blockerDone.Wait();
  Check(discards.load() == 1 && runs.load() == 0,
        "the late job was discarded by a later round");
  Check(leftBeforeDrainReturned.load(),
        "the drain waited for the late job's section");
}

// A job the pool has taken off its queue but not yet run is out of
// Discard's reach: it runs with run == true, sees the token closed, and the
// drain waits for it.
void TestDiscardBetweenPopAndRun() {
  CompilePool& pool = NewPool(1);
  auto liveness =
      std::make_shared<RuntimeLiveness>(nullptr, std::weak_ptr<Loop>());
  RuntimeLiveness* raw = liveness.get();
  Latch popped;
  Latch releasePopped;
  fake_platform::SetRunJobHook([&] {
    popped.Open();
    releasePopped.Wait();
  });
  std::atomic<int> runs{0};
  std::atomic<int> discards{0};
  std::atomic<int> work{0};
  Check(liveness->Enter(), "section");
  Check(pool.Post(raw, kStack,
                  [&, token = liveness](bool run) mutable {
                    (run ? runs : discards)++;
                    if (run && token->IsAlive()) {
                      work++;
                    }
                    const std::shared_ptr<RuntimeLiveness> moved =
                        std::move(token);
                    moved->Leave();
                  }),
        "post");
  popped.Wait();
  fake_platform::SetRunJobHook(nullptr);
  int rounds = 0;
  const bool waited = liveness->CloseAndDrain([&] {
    pool.Discard(raw);
    if (rounds++ == 0) {
      releasePopped.Open();
    }
  });
  Check(waited, "the drain waited for the popped job");
  Check(runs.load() == 1 && discards.load() == 0,
        "the popped job ran rather than being discarded");
  Check(work.load() == 0, "and did no work on the closed token");
}

// Once CloseAndDrain returns, no thread is inside a section and none can
// enter: a transport thread hands sections to pool jobs and two more threads
// take short ones, while the isolate's thread closes the token at a random
// point.
void TestConcurrentCloseAndDrain() {
  // Sized for a few seconds under TSan. An Enter that checks the token
  // before taking its mutex shows hundreds of violations at this count.
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
  constexpr int kIterations = 5000;
#else
  constexpr int kIterations = 20000;
#endif
#else
  constexpr int kIterations = 20000;
#endif
  CompilePool& pool = NewPool(3);
  std::atomic<long> violations{0};
  std::mt19937 rng(7);
  for (int iteration = 0; iteration < kIterations; iteration++) {
    auto token =
        std::make_shared<RuntimeLiveness>(nullptr, std::weak_ptr<Loop>());
    auto dead = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; t++) {
      threads.emplace_back([&, t] {
        while (!stop.load(std::memory_order_relaxed)) {
          if (!token->Enter()) {
            continue;
          }
          if (t != 0) {
            if (dead->load()) {
              violations++;
            }
            token->Leave();
            continue;
          }
          const bool posted = pool.Post(
              token.get(), kStack,
              [token = token, dead, &violations](bool) mutable {
                if (dead->load()) {
                  violations++;
                }
                const std::shared_ptr<RuntimeLiveness> moved = std::move(token);
                moved->Leave();
              });
          if (!posted) {
            token->Leave();
          }
        }
      });
    }
    for (volatile unsigned spin = rng() % 3000; spin > 0; spin = spin - 1) {
    }
    RuntimeLiveness* raw = token.get();
    token->CloseAndDrain([&pool, raw] { pool.Discard(raw); });
    dead->store(true);
    stop = true;
    for (std::thread& thread : threads) {
      thread.join();
    }
  }
  Check(violations.load() == 0,
        "no section outlived the drain or started after it");
}

void TestFileJobSignal() {
  FileJobSignal signal;
  const uint64_t seen = signal.Generation();
  const auto start = std::chrono::steady_clock::now();
  signal.WaitForChange(seen, std::chrono::milliseconds(20));
  Check(
      std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(15),
      "times out without a change");
  std::thread notifier([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    signal.Notify();
  });
  signal.WaitForChange(seen, std::chrono::seconds(10));
  notifier.join();
  Check(signal.Generation() == seen + 1, "a notify bumps the generation");
  const auto again = std::chrono::steady_clock::now();
  signal.WaitForChange(seen, std::chrono::seconds(10));
  Check(
      std::chrono::steady_clock::now() - again < std::chrono::milliseconds(500),
      "a stale generation returns at once");
}

}  // namespace

int main() {
  TestLivenessSections();
  TestLivenessWaitsForSections();
  TestPoolRunsEveryJobOnce();
  TestPoolDiscardsOneOwner();
  TestDrainDoesNotWaitForOtherOwners();
  TestJobAfterCloseSkipsWork();
  TestPostAfterFirstDiscard();
  TestDiscardBetweenPopAndRun();
  TestConcurrentCloseAndDrain();
  TestFileJobSignal();
  if (failures > 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("all compile pool tests passed\n");
  return 0;
}
