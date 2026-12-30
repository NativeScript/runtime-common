#include "native/NativeState.h"

#include "native/LibraryInternal.h"
#include "ns/IsolateState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

NativeState::NativeState() = default;

NativeState::~NativeState() {
  ReleaseCallbacks(*this);
  ReleaseMemories(*this);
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
  state->recordTemplate.Reset(isolate, MakeRecordTemplate(isolate));
  state->typeTemplate.Reset(isolate, MakeTypeTemplate(isolate));
  const auto makeKey = [&](v8::Global<v8::Private>& key, const char* name) {
    key.Reset(isolate, v8::Private::New(isolate, ToV8String(isolate, name)));
  };
  makeKey(state->nativeFunctionKey, "nativeFunction");
  makeKey(state->callbackFunctionKey, "callbackFunction");
  makeKey(state->recordTypeKey, "recordType");
  makeKey(state->keptKey, "kept");
  makeKey(state->returnedKey, "returned");
  makeKey(state->pinnedKey, "pinned");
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
