#include "native/NativeState.h"

#include "native/LibraryInternal.h"
#include "ns/IsolateState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

NativeState::NativeState() = default;

NativeState::~NativeState() {
  ReleaseCallbacks(*this);
  ReleaseReferences(*this);
  ReleasePointers(*this);
}

NativeState* StateFor(v8::Isolate* isolate) {
  NativeState* state = IsolateState::For<NativeState>(isolate);
  if (state == nullptr || state->isolate != nullptr) [[likely]] {
    return state;
  }
  v8::HandleScope scope(isolate);
  state->isolate = isolate;
  state->pointerTemplate.Reset(isolate, MakePointerTemplate(isolate));
  state->referenceTemplate.Reset(isolate, MakeReferenceTemplate(isolate));
  state->typeTemplate.Reset(isolate, MakeTypeTemplate(isolate));
  state->nativeFunctionKey.Reset(
      isolate,
      v8::Private::New(isolate, ToV8String(isolate, "nativeFunction")));
  state->callbackFunctionKey.Reset(
      isolate,
      v8::Private::New(isolate, ToV8String(isolate, "callbackFunction")));
  return state;
}

NativeState& RequireState(v8::Isolate* isolate) {
  NativeState* state = StateFor(isolate);
  if (state == nullptr) {
    throw JsError("the runtime is shutting down");
  }
  return *state;
}

}  // namespace nativescript::common::native
