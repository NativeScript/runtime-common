#include "ns/loader/RequireEsm.h"

#include <string>

#include "loader/LoaderStateInternal.h"
#include "loader/ModuleRunScope.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleRegistry.h"

namespace nativescript::common::loader {

namespace {

constexpr const char* kFacadeSpecifier = "original";
constexpr const char* kFacadeSource =
    "export * from 'original'; export { default } from 'original'; "
    "export const __esModule = true;";

// Only a facade's InstantiateModule is given this resolver, so no other
// module can reach the pending target.
v8::MaybeLocal<v8::Module> ResolveFacadeTarget(v8::Local<v8::Context>,
                                               v8::Local<v8::String> specifier,
                                               v8::Local<v8::FixedArray>,
                                               v8::Local<v8::Module>) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || state->pendingFacadeTarget.IsEmpty() ||
      ToString(isolate, specifier) != kFacadeSpecifier) {
    isolate->ThrowException(v8::Exception::Error(ToV8String(
        isolate,
        "require(esm) facade could not be linked to its target module")));
    return v8::MaybeLocal<v8::Module>();
  }
  return state->pendingFacadeTarget.Get(isolate);
}

}  // namespace

v8::Local<v8::Module> GetOrCreateRequireFacade(v8::Local<v8::Context> context,
                                               v8::Local<v8::Module> target,
                                               const std::string& label) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || state->closing) {
    throw JsError("The module loader is shutting down");
  }
  v8::Local<v8::Module> cached = FindRequireFacade(isolate, target);
  if (!cached.IsEmpty()) {
    return cached;
  }

  v8::EscapableHandleScope handleScope(isolate);
  const std::string url = "ns:require-facade:" + label;
  v8::ScriptOrigin origin(ToV8String(isolate, url), 0, 0, false, -1,
                          v8::Local<v8::Value>(), false, false, true);
  v8::ScriptCompiler::Source source(ToV8String(isolate, kFacadeSource), origin);
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Module> facade;
  if (!v8::ScriptCompiler::CompileModule(isolate, &source).ToLocal(&facade)) {
    JsError::ThrowCaught(isolate, tryCatch,
                         "Cannot compile the require() facade for " + label);
  }

  bool linked = false;
  {
    struct PendingTarget {
      ModuleLoaderState* state;
      ~PendingTarget() { state->pendingFacadeTarget.Reset(); }
    } pending{state};
    state->pendingFacadeTarget.Reset(isolate, target);
    linked = facade->InstantiateModule(context, ResolveFacadeTarget)
                 .FromMaybe(false);
  }
  if (!linked) {
    JsError::ThrowCaught(isolate, tryCatch,
                         "Cannot link the require() facade for " + label);
  }

  v8::Local<v8::Value> result;
  v8::MaybeLocal<v8::Value> evaluation;
  InModuleRunScope(LoaderConfigFor(isolate), label,
                   [&] { evaluation = facade->Evaluate(context); });
  if (!evaluation.ToLocal(&result)) {
    JsError::ThrowCaught(isolate, tryCatch,
                         "Cannot evaluate the require() facade for " + label);
  }
  if (result->IsPromise()) {
    v8::Local<v8::Promise> promise = result.As<v8::Promise>();
    if (promise->State() == v8::Promise::kRejected) {
      promise->MarkAsHandled();
      throw JsError::FromValue(
          isolate, promise->Result(),
          "Cannot evaluate the require() facade for " + label);
    }
    if (promise->State() == v8::Promise::kPending) {
      throw JsError("The require() facade for " + label +
                    " did not evaluate synchronously");
    }
  }

  // Not registered: nothing resolves to a facade by name, and its source has
  // no import.meta or import() for a host callback to look it up by.
  AddRequireFacade(isolate, target, facade);
  return handleScope.Escape(facade);
}

}  // namespace nativescript::common::loader
