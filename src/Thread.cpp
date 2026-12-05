#include "ns/Thread.h"

#include <pthread.h>

#include <memory>
#include <string>

namespace nativescript::common {

namespace {

struct ThreadStart {
  std::string name;
  ThreadPriority priority;
  std::function<void()> body;
};

void* ThreadMain(void* arg) {
  std::unique_ptr<ThreadStart> start(static_cast<ThreadStart*>(arg));
#if defined(__APPLE__)
  pthread_setname_np(start->name.c_str());
#else
  pthread_setname_np(pthread_self(), start->name.substr(0, 15).c_str());
#endif
  platform::ApplyThreadPriority(start->priority);
  start->body();
  return nullptr;
}

}  // namespace

bool StartThread(const ThreadSpec& spec, std::function<void()> body) {
  auto start = std::make_unique<ThreadStart>(ThreadStart{
      spec.name != nullptr ? spec.name : "", spec.priority, std::move(body)});
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) {
    return false;
  }
  bool ok = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0;
  if (ok && spec.stackBytes > 0) {
    ok = pthread_attr_setstacksize(&attr, spec.stackBytes) == 0;
  }
  pthread_t thread;
  if (ok) {
    ok = pthread_create(&thread, &attr, ThreadMain, start.get()) == 0;
  }
  pthread_attr_destroy(&attr);
  if (ok) {
    start.release();
  }
  return ok;
}

}  // namespace nativescript::common
