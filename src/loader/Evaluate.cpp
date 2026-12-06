#include "ns/loader/Evaluate.h"

#include <memory>
#include <string>
#include <utility>

#include "loader/EvaluateInternal.h"
#include "ns/Deadline.h"
#include "ns/JsError.h"
#include "ns/Loop.h"
#include "ns/Platform.h"
#include "ns/Trace.h"
#include "ns/V8Helpers.h"
#include "ns/http/ModuleFetch.h"
#include "ns/loader/FileCompile.h"
#include "ns/loader/GraphLoad.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleImport.h"
#include "ns/loader/ModuleRegistry.h"
#include "ns/loader/RequireEsm.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

[[noreturn]] void ThrowAsyncGraphRefusal(const std::string& key) {
  NS_TRACE(TraceCategory::kEsm, "[evaluate][refused][async-graph] %s",
           key.c_str());
  throw JsError("require() cannot load ES module '" + key +
                "': the module graph contains top-level await. Use import() "
                "or createPumpingRequire from ns:module instead.");
}

// V8 skips a microtask checkpoint while the isolate is already running
// microtasks, so a pump started from one could never settle a graph whose
// top-level await resumes through a promise reaction.
[[noreturn]] void ThrowMicrotaskPumpRefusal(const std::string& key) {
  NS_TRACE(TraceCategory::kEsm, "[evaluate][refused][microtask-context] %s",
           key.c_str());
  throw JsError(
      "createPumpingRequire cannot settle module graph '" + key +
      "' from inside a microtask (after an await or inside a promise "
      "callback): the event loop cannot be pumped re-entrantly. Call it from "
      "a task context, or use import().");
}

[[noreturn]] void ThrowTerminated(const std::string& key, const char* phase) {
  NS_TRACE(TraceCategory::kEsm, "[%s][terminated] %s", phase, key.c_str());
  throw Terminated();
}

// Node's ERR_REQUIRE_CYCLE_MODULE.
[[noreturn]] void ThrowRequireCycle(v8::Isolate* isolate,
                                    const std::string& key) {
  const std::string message =
      "Cannot require() ES Module " + key + " in a cycle.";
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> error =
      v8::Exception::Error(ToV8String(isolate, message));
  (void)error.As<v8::Object>()->Set(
      context, ToV8String(isolate, "code"),
      ToV8String(isolate, "ERR_REQUIRE_CYCLE_MODULE"));
  NS_TRACE(TraceCategory::kEsm, "[load][cycle] %s", key.c_str());
  throw JsError::FromValue(isolate, error, message);
}

// What a load does with the module registered under its key.
enum class Step {
  kLoad,      // nothing usable is registered: walk, compile and register
  kLink,      // link it, then evaluate
  kEvaluate,  // linked or evaluated: evaluate under the caller's policy
  kDone,      // its namespace is the answer as it is
};

Step StepFor(v8::Isolate* isolate, v8::Local<v8::Module> module,
             const std::string& key, const ModuleEvaluationOptions& options) {
  switch (module->GetStatus()) {
    case v8::Module::kUninstantiated:
    case v8::Module::kInstantiating:
      return Step::kLink;
    case v8::Module::kInstantiated:
      return Step::kEvaluate;
    case v8::Module::kEvaluating:
      // Its evaluation is further up this stack.
      ThrowRequireCycle(isolate, key);
    case v8::Module::kEvaluated:
      // Also the status of a graph whose top-level await is still pending.
      // A pumping load waits for it, through V8's own evaluation promise.
      if (options.policy == ModuleEvaluationPolicy::kSyncStrict) {
        if (module->IsGraphAsync()) {
          ThrowAsyncGraphRefusal(key);
        }
        return Step::kDone;
      }
      return Step::kEvaluate;
    case v8::Module::kErrored:
      return Step::kLoad;
  }
  return Step::kLoad;
}

[[noreturn]] void ThrowIfTerminatingElse(v8::Isolate* isolate,
                                         const v8::TryCatch& tryCatch,
                                         const std::string& key,
                                         const char* phase,
                                         const std::string& message) {
  if (tryCatch.HasTerminated() ||
      IsTerminating(isolate, EvaluationLoop(isolate).get())) {
    ThrowTerminated(key, phase);
  }
  NS_TRACE(TraceCategory::kEsm, "[%s][fail] %s", phase, key.c_str());
  JsError::ThrowCaught(isolate, tryCatch, message);
}

// The walk's work is done or abandoned; what follows would compile, fetch
// synchronously or evaluate, none of which may start on a terminating
// isolate.
void ThrowIfLoadTerminated(v8::Isolate* isolate, const std::string& key) {
  if (IsTerminating(isolate, EvaluationLoop(isolate).get())) {
    ThrowTerminated(key, "load");
  }
}

v8::Local<v8::Module> LoadHttpRoot(v8::Isolate* isolate,
                                   v8::Local<v8::Context> context,
                                   const std::string& url,
                                   const std::string& key) {
  RunModuleGraphLoadPumped(isolate, context, ModuleGraphRoot::HttpUrl(url),
                           kModuleSettleSeconds);
  ThrowIfLoadTerminated(isolate, key);
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Module> module;
  if (!LoadHttpModuleForUrl(isolate, context, url).ToLocal(&module)) {
    ThrowIfTerminatingElse(isolate, tryCatch, key, "load",
                           "Cannot load ES module " + key);
  }
  return module;
}

v8::Local<v8::Module> LoadFileRoot(v8::Isolate* isolate,
                                   v8::Local<v8::Context> context,
                                   const std::string& key) {
  RunModuleGraphLoadPumped(isolate, context, ModuleGraphRoot::FilePath(key),
                           kModuleSettleSeconds);
  ThrowIfLoadTerminated(isolate, key);
  v8::Local<v8::Module> module = FindRegisteredModule(isolate, key);
  if (!module.IsEmpty() && module->GetStatus() != v8::Module::kErrored) {
    return module;
  }
  // The walk leaves a module it could not compile to its importer, which is
  // this load.
  v8::TryCatch tryCatch(isolate);
  if (!CompileFileModule(isolate, context, key,
                         ModuleOrigin(key, "", LoaderConfigFor(isolate)))
           .ToLocal(&module)) {
    ThrowIfTerminatingElse(isolate, tryCatch, key, "compile",
                           "Cannot compile ES module " + key);
  }
  SetRegisteredModule(isolate, key, module, key);
  return module;
}

bool NamespaceHasOwn(v8::Isolate* isolate, v8::Local<v8::Context> context,
                     v8::Local<v8::Object> ns, const char* name,
                     const v8::TryCatch& tryCatch, const std::string& key) {
  bool has = false;
  if (!ns->HasOwnProperty(context, ToV8String(isolate, name)).To(&has)) {
    JsError::ThrowCaught(isolate, tryCatch,
                         "Cannot read the exports of " + key);
  }
  return has;
}

}  // namespace

std::shared_ptr<Loop> EvaluationLoop(v8::Isolate* isolate) {
  const std::shared_ptr<RuntimeLiveness> liveness = LivenessFor(isolate);
  return liveness != nullptr ? liveness->LockLoop()
                             : platform::LoopFor(isolate);
}

bool IsTerminating(v8::Isolate* isolate, Loop* loop) {
  return isolate->IsExecutionTerminating() ||
         (loop != nullptr &&
          (loop->TerminationRequested() || loop->IsStopped()));
}

std::string RejectionReasonText(v8::Isolate* isolate,
                                v8::Local<v8::Context> context,
                                v8::Local<v8::Value> reason) {
  if (reason.IsEmpty()) {
    return std::string();
  }
  v8::TryCatch tryCatch(isolate);
  if (reason->IsObject()) {
    v8::Local<v8::Value> message;
    if (reason.As<v8::Object>()
            ->Get(context, ToV8String(isolate, "message"))
            .ToLocal(&message) &&
        message->IsString()) {
      return ToString(isolate, message);
    }
    return std::string();
  }
  return ToString(isolate, reason);
}

void ThrowEvaluationRejection(v8::Isolate* isolate,
                              v8::Local<v8::Context> context,
                              v8::Local<v8::Promise> promise,
                              const std::string& key) {
  RemoveModuleFromRegistry(isolate, key);
  promise->MarkAsHandled();
  NS_TRACE(TraceCategory::kEsm, "[evaluate][promise-rejected] %s", key.c_str());
  const v8::Local<v8::Value> reason = promise->Result();
  std::string message = "Module evaluation promise rejected: " + key;
  const std::string text = RejectionReasonText(isolate, context, reason);
  if (!text.empty()) {
    message += " — " + text;
  }
  throw JsError::FromValue(isolate, reason, std::move(message));
}

v8::MaybeLocal<v8::Promise> EvaluateModuleGraph(
    v8::Local<v8::Context> context, v8::Local<v8::Module> module,
    const std::string& key, const ModuleEvaluationOptions& options) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (module->GetStatus() == v8::Module::kEvaluating) {
    // V8 CHECK-fails an Evaluate() of a module whose evaluation is on the
    // stack.
    return v8::MaybeLocal<v8::Promise>();
  }
  if (options.policy == ModuleEvaluationPolicy::kSyncStrict &&
      module->IsGraphAsync()) {
    ThrowAsyncGraphRefusal(key);
  }
  if (options.policy == ModuleEvaluationPolicy::kSyncPumping &&
      module->IsGraphAsync() &&
      v8::MicrotasksScope::IsRunningMicrotasks(isolate)) {
    ThrowMicrotaskPumpRefusal(key);
  }

  NS_TRACE(TraceCategory::kEsm, "[evaluate][begin] %s", key.c_str());
  v8::Local<v8::Value> result;
  {
    v8::TryCatch tryCatch(isolate);
    if (!module->Evaluate(context).ToLocal(&result)) {
      RemoveModuleFromRegistry(isolate, key);
      if (tryCatch.HasTerminated() ||
          IsTerminating(isolate, EvaluationLoop(isolate).get())) {
        ThrowTerminated(key, "evaluate");
      }
      NS_TRACE(TraceCategory::kEsm, "[evaluate][fail] %s", key.c_str());
      JsError::ThrowCaught(isolate, tryCatch, "Cannot evaluate module " + key);
    }
  }
  if (!result->IsPromise()) {
    return v8::MaybeLocal<v8::Promise>();
  }
  const v8::Local<v8::Promise> promise = result.As<v8::Promise>();
  if (options.policy == ModuleEvaluationPolicy::kAsync) {
    return promise;
  }

  if (options.policy == ModuleEvaluationPolicy::kSyncStrict) {
    switch (promise->State()) {
      case v8::Promise::kRejected:
        ThrowEvaluationRejection(isolate, context, promise, key);
      case v8::Promise::kPending:
        // V8 settles the evaluation of a graph it reports as synchronous
        // before Evaluate() returns.
        throw JsError("ES module " + key +
                      " left its evaluation promise pending on a graph "
                      "reported as synchronous");
      case v8::Promise::kFulfilled:
        break;
    }
    return v8::MaybeLocal<v8::Promise>();
  }

  // Pumped even when the promise has settled: termination outranks a
  // settled evaluation, and the pump checks it first.
  const std::shared_ptr<Loop> loop = EvaluationLoop(isolate);
  PumpResult pumped;
  bool terminated = false;
  {
    v8::TryCatch tryCatch(isolate);
    const auto settled = [&promise] {
      return promise->State() != v8::Promise::kPending;
    };
    if (loop != nullptr && loop->IsOnHomeThread()) {
      pumped = loop->PumpUntil(
          DeadlineAfterSeconds(options.deadlineSeconds), settled,
          options.pumpPlatformWork ? PumpMode::kPlatformWork
                                   : PumpMode::kV8Tasks);
    } else {
      pumped = settled() ? PumpResult::kSettled : PumpResult::kDeadline;
    }
    terminated = pumped == PumpResult::kTerminated ||
                 tryCatch.HasTerminated() || IsTerminating(isolate, loop.get());
  }
  if (terminated) {
    if (promise->State() == v8::Promise::kPending) {
      RemoveModuleFromRegistry(isolate, key);
    }
    ThrowTerminated(key, "evaluate");
  }

  switch (promise->State()) {
    case v8::Promise::kRejected:
      ThrowEvaluationRejection(isolate, context, promise, key);
    case v8::Promise::kFulfilled:
      NS_TRACE(TraceCategory::kEsm, "[evaluate][promise-resolved] %s",
               key.c_str());
      return v8::MaybeLocal<v8::Promise>();
    case v8::Promise::kPending:
      break;
  }
  NS_TRACE(TraceCategory::kEsm, "[evaluate][promise-timeout] %s", key.c_str());
  if (options.timeoutBehavior ==
      ModuleEvaluationOptions::TimeoutBehavior::kThrow) {
    RemoveModuleFromRegistry(isolate, key);
    throw JsError("Top-level await timed out for ES module " + key);
  }
  return promise;
}

LoadedModule LoadModuleGraph(v8::Local<v8::Context> context,
                             const std::string& pathOrUrl,
                             const ModuleEvaluationOptions& options) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (IsClosing(isolate)) {
    throw JsError("The module loader is shutting down");
  }
  const std::string url = platform::NormalizeHttpModuleUrl(pathOrUrl);
  LoadedModule loaded;
  loaded.key = url.empty()
                   ? CanonicalFilePath(pathOrUrl, LoaderConfigFor(isolate))
                   : http::CanonicalizeNormalizedHttpUrlKey(
                         url, CanonicalizationConfigFor(isolate));
  const std::string& key = loaded.key;

  v8::Local<v8::Module> module = FindRegisteredModule(isolate, key);
  Step step = Step::kLoad;
  if (!module.IsEmpty()) {
    NS_TRACE(TraceCategory::kEsm, "[load][registered] %s", key.c_str());
    step = StepFor(isolate, module, key, options);
    if (step == Step::kLoad) {
      RemoveModuleFromRegistry(isolate, key);
    }
  }
  if (step == Step::kDone) {
    loaded.module = module;
    return loaded;
  }

  SyncModuleLoadScope syncLoad(isolate);
  if (step == Step::kLoad) {
    module = url.empty() ? LoadFileRoot(isolate, context, key)
                         : LoadHttpRoot(isolate, context, url, key);
    step = StepFor(isolate, module, key, options);
    if (step == Step::kDone) {
      loaded.module = module;
      return loaded;
    }
  }
  if (step == Step::kLink) {
    v8::TryCatch tryCatch(isolate);
    if (!module->InstantiateModule(context, ResolveModuleCallback)
             .FromMaybe(false)) {
      RemoveModuleFromRegistry(isolate, key);
      ThrowIfTerminatingElse(isolate, tryCatch, key, "instantiate",
                             "Cannot instantiate module " + key);
    }
  }
  loaded.module = module;
  loaded.promise = EvaluateModuleGraph(context, module, key, options);
  return loaded;
}

v8::Local<v8::Object> LoadEsModule(v8::Local<v8::Context> context,
                                   const std::string& pathOrUrl,
                                   const ModuleEvaluationOptions& options) {
  return LoadModuleGraph(context, pathOrUrl, options)
      .module->GetModuleNamespace()
      .As<v8::Object>();
}

v8::Local<v8::Value> RequireEsModule(v8::Local<v8::Context> context,
                                     const std::string& path,
                                     const ModuleEvaluationOptions& options) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  const LoadedModule loaded = LoadModuleGraph(context, path, options);
  const v8::Local<v8::Object> ns =
      loaded.module->GetModuleNamespace().As<v8::Object>();
  const std::string& key = loaded.key;

  // Export names are arbitrary strings, hence the own-property reads.
  v8::TryCatch tryCatch(isolate);
  if (NamespaceHasOwn(isolate, context, ns, "module.exports", tryCatch, key)) {
    v8::Local<v8::Value> exports;
    if (!ns->Get(context, ToV8String(isolate, "module.exports"))
             .ToLocal(&exports)) {
      JsError::ThrowCaught(isolate, tryCatch,
                           "Cannot read the 'module.exports' export of " + key);
    }
    return exports;
  }
  if (!NamespaceHasOwn(isolate, context, ns, "default", tryCatch, key) ||
      NamespaceHasOwn(isolate, context, ns, "__esModule", tryCatch, key)) {
    return ns;
  }
  const v8::Local<v8::Module> target = FindRegisteredModule(isolate, key);
  if (target.IsEmpty()) {
    // A facade of an unregistered module would never be dropped.
    throw JsError("require() cannot build the exports facade for " + key +
                  ": the module evaluated but is absent from the registry "
                  "under its canonical key");
  }
  return GetOrCreateRequireFacade(context, target, key)->GetModuleNamespace();
}

}  // namespace nativescript::common::loader
