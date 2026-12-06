#include "ns/loader/Evaluate.h"

#include <memory>
#include <string>
#include <utility>

#include "loader/EvaluateInternal.h"
#include "ns/Deadline.h"
#include "ns/JsError.h"
#include "ns/Loop.h"
#include "ns/Trace.h"
#include "ns/V8Helpers.h"
#include "ns/loader/GraphLoad.h"
#include "ns/loader/ModuleRegistry.h"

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

}  // namespace nativescript::common::loader
