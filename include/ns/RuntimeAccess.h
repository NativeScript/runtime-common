#ifndef NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
#define NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_

#include <v8.h>

// What the core needs to know about the runtime that owns an isolate.
namespace nativescript::common::platform {

// Whether a runtime still owns `isolate`. Work posted to an isolate checks it
// before taking the Locker, because the runtime may have been torn down while
// the work was queued. Any thread.
bool IsRuntimeAlive(v8::Isolate* isolate);

// The isolate's main context. Isolate thread, under the Locker, and only
// while IsRuntimeAlive(isolate).
v8::Local<v8::Context> MainContext(v8::Isolate* isolate);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
