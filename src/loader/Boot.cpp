#include "ns/loader/Boot.h"

#include <cstdio>
#include <memory>
#include <string>

#include "loader/CommonJsInternal.h"
#include "loader/EvaluateInternal.h"
#include "loader/LoaderStateInternal.h"
#include "ns/Deadline.h"
#include "ns/JsError.h"
#include "ns/Loop.h"
#include "ns/Platform.h"
#include "ns/Trace.h"
#include "ns/loader/GraphLoad.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleRegistry.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

class BootScope {
 public:
  explicit BootScope(v8::Isolate* isolate) : state_(LoaderStateFor(isolate)) {
    if (state_ == nullptr || state_->closing) {
      throw JsError("The module loader is shutting down");
    }
    if (state_->booting) {
      throw JsError("A boot call is already running on this isolate");
    }
    state_->booting = true;
  }
  ~BootScope() { state_->booting = false; }
  BootScope(const BootScope&) = delete;
  BootScope& operator=(const BootScope&) = delete;

 private:
  ModuleLoaderState* state_;
};

std::string CommonJsEntryPath(v8::Isolate* isolate, const std::string& path) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (path.empty() || path[0] != '/' || state == nullptr) {
    throw JsError("A CommonJS entry must be an absolute file path: '" + path +
                  "'");
  }
  return CanonicalFilePath(path, *state->config);
}

std::string Seconds(double seconds) {
  char text[32];
  std::snprintf(text, sizeof(text), "%g", seconds);
  return text;
}

// `entry` may be empty (a CommonJS entry); `module` and `key` are its module
// and registry key. `owns`: the boot started the evaluation, so a termination
// or the deadline evicts it.
BootResult Hold(v8::Isolate* isolate, v8::Local<v8::Context> context,
                v8::Local<v8::Module> module, v8::Local<v8::Promise> entry,
                const std::string& key, bool owns, const BootOptions& options,
                const Deadline& deadline) {
  const auto state = [&entry] {
    return entry.IsEmpty() ? v8::Promise::kFulfilled : entry->State();
  };
  const auto settled = [&] {
    return state() != v8::Promise::kPending && !HasPendingGraphWork(isolate);
  };
  bool handedOff = false;
  const auto done = [&] {
    if (state() == v8::Promise::kRejected || settled() || IsClosing(isolate)) {
      return true;
    }
    handedOff = options.handOff != nullptr && options.handOff();
    return handedOff;
  };
  if (!entry.IsEmpty()) {
    // A rejection becomes this call's throw, and a hand-off's caller attaches
    // its own handler. Marked before pumping: a runtime's rejection tracker
    // drains inside the pump's slices.
    entry->MarkAsHandled();
  }

  const std::shared_ptr<Loop> loop = EvaluationLoop(isolate);
  const bool pumps = loop != nullptr && loop->IsOnHomeThread();
  bool terminated = false;
  {
    v8::TryCatch tryCatch(isolate);
    PumpResult pumped = PumpResult::kSettled;
    if (pumps) {
      pumped = loop->PumpUntil(deadline, done, PumpMode::kPlatformWork);
    } else {
      (void)done();
    }
    terminated = pumped == PumpResult::kTerminated ||
                 tryCatch.HasTerminated() || IsTerminating(isolate, loop.get());
  }

  if (terminated) {
    if (owns && state() == v8::Promise::kPending) {
      EvictInstance(isolate, key, module);
    }
    NS_TRACE(TraceCategory::kEsm, "[boot][terminated] %s", key.c_str());
    throw Terminated();
  }
  if (state() == v8::Promise::kRejected) {
    ThrowEvaluationRejection(isolate, context, module, entry, key);
  }
  if (settled()) {
    NS_TRACE(TraceCategory::kEsm, "[boot][settled] %s", key.c_str());
    return BootResult{};
  }
  if (handedOff) {
    NS_TRACE(TraceCategory::kEsm, "[boot][handed-off] %s", key.c_str());
    BootResult result;
    result.outcome = BootOutcome::kHandedOff;
    if (state() == v8::Promise::kPending) {
      result.pendingEntry = entry;
    }
    return result;
  }
  if (state() == v8::Promise::kPending) {
    if (IsClosing(isolate)) {
      throw JsError("The module loader is shutting down");
    }
    if (!pumps) {
      throw JsError("The main entry module '" + key +
                    "' is still evaluating, and a boot off the event loop's "
                    "home thread cannot wait for it");
    }
    NS_TRACE(TraceCategory::kEsm, "[boot][timeout] %s", key.c_str());
    if (owns) {
      EvictInstance(isolate, key, module);
    }
    throw JsError("The main entry module '" + key + "' never settled within " +
                  Seconds(options.deadlineSeconds) + "s");
  }
  // Only walks nobody awaits are left; each ends on its own transport
  // deadline and reports to its own importer.
  NS_TRACE(TraceCategory::kEsm, "[boot][walks-outlived-hold] %s", key.c_str());
  return BootResult{};
}

}  // namespace

BootResult RunMainEntry(v8::Local<v8::Context> context,
                        const std::string& pathOrUrl,
                        const BootOptions& options) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  BootScope scope(isolate);
  const Deadline deadline = DeadlineAfterSeconds(options.deadlineSeconds);
  if (!IsEsModuleEntry(pathOrUrl) &&
      RunCommonJsEntryFile(context, CommonJsEntryPath(isolate, pathOrUrl),
                           true)) {
    return Hold(isolate, context, v8::Local<v8::Module>(),
                v8::Local<v8::Promise>(), "", false, options, deadline);
  }
  ModuleEvaluationOptions evaluation;
  evaluation.policy = ModuleEvaluationPolicy::kAsync;
  const LoadedModule loaded =
      LoadModuleGraph(context, pathOrUrl, evaluation, deadline);
  // Empty when nothing is left to settle.
  v8::Local<v8::Promise> promise;
  (void)loaded.promise.ToLocal(&promise);
  return Hold(isolate, context, loaded.module, promise, loaded.key,
              loaded.started, options, deadline);
}

v8::MaybeLocal<v8::Promise> RunCommonJsEntry(v8::Local<v8::Context> context,
                                             const std::string& path) {
  if (RunCommonJsEntryFile(
          context, CommonJsEntryPath(v8::Isolate::GetCurrent(), path), false)) {
    return v8::MaybeLocal<v8::Promise>();
  }
  return RunEsModuleEntry(context, path);
}

v8::MaybeLocal<v8::Promise> RunEsModuleEntry(v8::Local<v8::Context> context,
                                             const std::string& pathOrUrl) {
  const Deadline deadline = DeadlineAfterSeconds(kModuleSettleSeconds);
  ModuleEvaluationOptions options;
  if (!platform::NormalizeHttpModuleUrl(pathOrUrl).empty()) {
    // The dev client needs an http entry's failure synchronously.
    options.policy = ModuleEvaluationPolicy::kSyncPumping;
    options.deadlineSeconds = kModuleSettleSeconds;
    options.timeoutBehavior = ModuleEvaluationOptions::TimeoutBehavior::kThrow;
    options.pumpPlatformWork = true;
    return LoadModuleGraph(context, pathOrUrl, options, deadline).promise;
  }
  options.policy = ModuleEvaluationPolicy::kAsync;
  const LoadedModule loaded =
      LoadModuleGraph(context, pathOrUrl, options, deadline);
  v8::Local<v8::Promise> promise;
  if (!loaded.promise.ToLocal(&promise)) {
    return v8::MaybeLocal<v8::Promise>();
  }
  switch (promise->State()) {
    case v8::Promise::kFulfilled:
      return v8::MaybeLocal<v8::Promise>();
    case v8::Promise::kRejected:
      ThrowEvaluationRejection(v8::Isolate::GetCurrent(), context,
                               loaded.module, promise, loaded.key);
    case v8::Promise::kPending:
      break;
  }
  return promise;
}

}  // namespace nativescript::common::loader
