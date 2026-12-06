#ifndef NATIVESCRIPT_COMMON_TESTS_V8_HOST_H_
#define NATIVESCRIPT_COMMON_TESTS_V8_HOST_H_

#include <v8.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "ns/IsolateStateBag.h"
#include "ns/Loop.h"

// The V8-linked tests' runtime: a host Loop and the platform functions the
// fake platform cannot provide without V8 (ns/IsolateState.h, ns/Loop.h,
// ns/RuntimeAccess.h, ns/loader/Transitional.h). One HostRuntime per isolate,
// each on whichever thread creates it.
namespace v8host {

namespace ns = nativescript::common;
using Clock = std::chrono::steady_clock;

extern std::atomic<int> failures;

void Fail(const char* what, const char* file, int line);

#define V8HOST_CHECK(cond, what)                  \
  do {                                            \
    if (!(cond)) {                                \
      ::v8host::Fail((what), __FILE__, __LINE__); \
    }                                             \
  } while (0)

// The loop of one runtime: V8 tasks and internal tasks in one queue, run on
// the thread that created it, each under the Locker with the runtime's
// context entered, and V8's own foreground tasks after them. A stopped loop
// refuses new work and runs nothing, as both runtimes' loops do.
class HostLoop : public ns::Loop {
 public:
  explicit HostLoop(v8::Isolate* isolate);
  ~HostLoop() override;

  bool PostInternal(std::function<void()> task) override;
  bool PostInternalDelayed(std::function<void()> task, double delayMs) override;
  bool PostV8Task(std::unique_ptr<v8::Task> task, bool nestable,
                  double delaySeconds) override;
  void RunNestableV8Tasks() override;
  ns::PumpResult PumpUntil(const ns::Deadline& deadline,
                           const std::function<bool()>& settled,
                           ns::PumpMode mode,
                           const std::function<void(int)>& idle) override;
  bool TerminationRequested() const override { return termination_; }
  bool IsStopped() override;
  bool IsOnHomeThread() const override;

  // One turn: every due task, then V8's foreground tasks.
  void Turn();
  void WaitForWork(int ms);
  void RequestTermination() { termination_ = true; }
  // Home thread. Drops the queued work.
  void Shutdown();
  void SetContext(v8::Global<v8::Context>* context) { context_ = context; }

 private:
  struct Entry {
    std::unique_ptr<v8::Task> task;
    std::function<void()> fn;
    bool nestable = true;
    Clock::time_point due;
  };

  void Drain(bool nestableV8Only);
  void Run(Entry& entry);

  v8::Isolate* isolate_;
  const std::thread::id home_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Entry> queue_;
  bool stopped_ = false;
  std::atomic<bool> termination_{false};
  v8::Global<v8::Context>* context_ = nullptr;
};

struct HostRuntime {
  v8::Isolate* isolate = nullptr;
  v8::Global<v8::Context> context;
  ns::IsolateStateBag bag;
  bool bagClosed = false;
  std::shared_ptr<HostLoop> loop;
  // platform::RequireFileForImport's require cache: module objects by path.
  std::map<std::string, v8::Global<v8::Object>> requireCache;
};

// Once per process. `flags` goes to v8::V8::SetFlagsFromString first.
void InitializeV8(const std::string& flags);
v8::Platform* Platform();

// A runtime with its isolate, main context, loop and installed loader
// (platform::LoaderSnapshot() as the fake platform holds it now).
std::unique_ptr<HostRuntime> NewRuntime();

// Teardown in the order the runtimes use: loader::Quiesce, then the loop
// stops, then the state bag closes and the isolate is disposed. With the
// environment variable HOST_SHUTDOWN_FIRST set, the loop stops before
// loader::Quiesce instead.
void DestroyRuntime(std::unique_ptr<HostRuntime> rt);

// platform::MainContext returns empty while this is set.
extern std::atomic<bool> mainContextEmpty;
// Loops destroyed, and tasks dropped by a stopped loop, off their home thread.
extern std::atomic<int> loopDestroyedOffThread;
extern std::atomic<int> tasksDroppedOffThread;

// The process's exit status: 0 when no check failed.
int Finish();

}  // namespace v8host

#endif  // NATIVESCRIPT_COMMON_TESTS_V8_HOST_H_
