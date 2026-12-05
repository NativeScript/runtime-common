#ifndef NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
#define NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_

#include <v8.h>

// What the core needs to know about the runtime that owns an isolate.
namespace nativescript::common::platform {

// The isolate's main context. Isolate thread, under the Locker, while the
// runtime is alive (work that outlived a call checks its RuntimeLiveness).
v8::Local<v8::Context> MainContext(v8::Isolate* isolate);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
