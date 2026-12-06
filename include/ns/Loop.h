#ifndef NATIVESCRIPT_COMMON_LOOP_H_
#define NATIVESCRIPT_COMMON_LOOP_H_

#include <v8-platform.h>
#include <v8.h>

#include <functional>
#include <memory>

#include "ns/Deadline.h"

namespace nativescript::common {

enum class PumpMode {
  // Nestable V8 tasks only, with microtasks suppressed. Between slices the
  // pump calls `idle(waitMs)`, which must return within waitMs even if
  // nothing signals it. Without `idle`, the loop waits for its own work for
  // at most a few milliseconds.
  kNestableOnly,
  // Nestable V8 tasks plus a microtask checkpoint per slice. No timers. The
  // idle wait between slices is the loop's own and lasts at most 10 ms.
  kV8Tasks,
  // At least what kV8Tasks runs, plus the platform work a pending fetch or a
  // worker reply can depend on: plain internal posts, due ordered entries and
  // timers, and the worker inbox. A platform may deliver more (iOS runs a
  // CFRunLoop slice, which also runs non-nestable tasks), never less.
  kPlatformWork,
};

enum class PumpResult { kSettled, kDeadline, kTerminated };

const char* PumpResultName(PumpResult result);

// The per-isolate event loop. Methods are callable from any thread unless
// noted.
class Loop {
 public:
  virtual ~Loop() = default;

  // False when the loop has stopped and dropped the work.
  virtual bool PostInternal(std::function<void()> task) = 0;
  virtual bool PostInternalDelayed(std::function<void()> task,
                                   double delayMs) = 0;
  // V8's own task type, unwrapped. False when the loop has stopped and
  // dropped the task.
  virtual bool PostV8Task(std::unique_ptr<v8::Task> task, bool nestable,
                          double delaySeconds) = 0;

  // Runs the due nestable V8 tasks once. Home thread, under the Locker. Unlike
  // PumpUntil it runs on a terminated isolate too, which teardown relies on to
  // let background compiles that wait on the isolate finish.
  virtual void RunNestableV8Tasks() = 0;

  // Runs slices of `mode` until one of the results. Home thread, with the
  // Locker held and a HandleScope and the isolate's context entered.
  //
  // Each iteration checks, in this order:
  //   1. termination (TerminationRequested(), the isolate terminating, or the
  //      loop stopped) -> kTerminated;
  //   2. settled() -> kSettled;
  //   3. the deadline -> kDeadline;
  // then runs one slice and goes back to 1, so termination outranks a state
  // that settled during the slice.
  //
  // `settled` must not throw and must not run JS: a caller whose condition can
  // fail records the failure and acts on it after kSettled.
  //
  // A failure inside a task the pump runs is handled by the loop and never
  // reaches the caller; the caller learns only the result and its own state.
  // A pump never runs a hook that may not return (such as iOS's
  // UIApplicationMain): a boot hands off to it instead (ns/loader/Boot.h).
  virtual PumpResult PumpUntil(
      const Deadline& deadline, const std::function<bool()>& settled,
      PumpMode mode, const std::function<void(int waitMs)>& idle = nullptr) = 0;

  // Set before the isolate's TerminateExecution, so a pump stops even before
  // V8 notices.
  virtual bool TerminationRequested() const = 0;
  virtual bool IsStopped() = 0;
  virtual bool IsOnHomeThread() const = 0;
};

namespace platform {

// For a holder off the home thread; null once the loop is gone. Hot paths
// reach the loop through per-runtime state instead.
std::shared_ptr<Loop> LoopFor(v8::Isolate* isolate);

}  // namespace platform

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_LOOP_H_
