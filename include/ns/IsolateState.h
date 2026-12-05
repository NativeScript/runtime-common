#ifndef NATIVESCRIPT_COMMON_ISOLATE_STATE_H_
#define NATIVESCRIPT_COMMON_ISOLATE_STATE_H_

#include <v8.h>

#include "ns/IsolateStateBag.h"

namespace nativescript::common {

namespace platform {

// The bag of the runtime that owns `isolate`; null when no runtime owns it
// (yet, or any more). Called on every state lookup, so it should cost an
// isolate data-slot read. Any thread.
IsolateStateBag* StateBag(v8::Isolate* isolate);

}  // namespace platform

// Per-isolate state for core subsystems. The contract, on every platform:
// - For<T> creates on first use and keeps returning the same instance through
//   all of the runtime's teardown; it is null only once the runtime has closed
//   its bag, or for an isolate no runtime owns. Callers that must refuse new
//   work during teardown check that explicitly, not through For<T>.
// - ForExisting<T> never creates. It is the read for a thread other than the
//   isolate's, which must hold the isolate's Locker.
class IsolateState {
 public:
  template <typename T>
  static T* For(v8::Isolate* isolate) {
    IsolateStateBag* bag = platform::StateBag(isolate);
    return bag != nullptr ? bag->Get<T>() : nullptr;
  }

  template <typename T>
  static T* ForExisting(v8::Isolate* isolate) {
    IsolateStateBag* bag = platform::StateBag(isolate);
    return bag != nullptr ? bag->Existing<T>() : nullptr;
  }
};

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_ISOLATE_STATE_H_
