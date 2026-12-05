#ifndef NATIVESCRIPT_COMMON_THREAD_H_
#define NATIVESCRIPT_COMMON_THREAD_H_

#include <cstddef>
#include <functional>

namespace nativescript::common {

enum class ThreadPriority {
  kUserInitiated,  // work the user is waiting on (module compiles)
  kUtility,        // deferred work nobody waits on (code-cache writes)
};

struct ThreadSpec {
  // At most 15 characters: Linux truncates longer names.
  const char* name;
  // 0 for the platform default, which on iOS and Android is too small for V8
  // background compiles (see BackgroundCompileStackBytes).
  size_t stackBytes;
  ThreadPriority priority;
};

// Starts a detached thread running `body`. False when the thread could not be
// created; the caller then has to run the work some other way. Each unit of
// work `body` runs goes through platform::RunJob.
bool StartThread(const ThreadSpec& spec, std::function<void()> body);

namespace platform {

// Called first on every thread StartThread creates.
void ApplyThreadPriority(ThreadPriority priority);

// Runs one unit of work on a core-owned thread (iOS: inside an autorelease
// pool, so a long-lived thread does not accumulate autoreleased objects).
void RunJob(const std::function<void()>& job);

}  // namespace platform

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_THREAD_H_
