#include "ns/Loop.h"

#include <utility>

#include "ns/RuntimeLiveness.h"

namespace nativescript::common {

namespace {

class FunctionTask : public v8::Task {
 public:
  explicit FunctionTask(std::function<void()> fn) : fn_(std::move(fn)) {}
  void Run() override { fn_(); }

 private:
  std::function<void()> fn_;
};

}  // namespace

bool RuntimeLiveness::Post(std::function<void()> task) {
  if (!Enter()) {
    return false;
  }
  bool posted = false;
  {
    // Released inside the section: once the last section leaves, teardown may
    // drop the runtime's own reference, and the loop must not be destroyed
    // on this thread.
    std::shared_ptr<Loop> loop = loop_.lock();
    if (loop != nullptr) {
      loop->PostV8Task(std::make_unique<FunctionTask>(
                           [self = shared_from_this(), task = std::move(task)] {
                             if (self->IsAlive()) {
                               task();
                             }
                           }),
                       /*nestable=*/true, /*delaySeconds=*/0);
      posted = true;
    }
  }
  Leave();
  return posted;
}

const char* PumpResultName(PumpResult result) {
  switch (result) {
    case PumpResult::kSettled:
      return "settled";
    case PumpResult::kDeadline:
      return "deadline";
    case PumpResult::kTerminated:
      return "terminated";
  }
  return "unknown";
}

}  // namespace nativescript::common
