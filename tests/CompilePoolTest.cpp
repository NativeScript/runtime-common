#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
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
  std::thread closer([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    release.Open();
  });
  Check(liveness->CloseAndDrain(nullptr), "waited for the running job");
  closer.join();
  Check(work.load() == 0, "no work once closed");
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
  TestFileJobSignal();
  if (failures > 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("all compile pool tests passed\n");
  return 0;
}
