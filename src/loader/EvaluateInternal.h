#ifndef NATIVESCRIPT_COMMON_LOADER_EVALUATE_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_EVALUATE_INTERNAL_H_

#include <v8.h>

#include <memory>
#include <string>

#include "ns/Loop.h"
#include "ns/loader/EvaluationPolicy.h"

namespace nativescript::common::loader {

struct LoadedModule {
  v8::Local<v8::Module> module;
  std::string key;
  // What EvaluateModuleGraph returned; empty when the load did not evaluate.
  v8::MaybeLocal<v8::Promise> promise;
};

// LoadEsModule, with the module, its key and its evaluation promise.
LoadedModule LoadModuleGraph(v8::Local<v8::Context> context,
                             const std::string& pathOrUrl,
                             const ModuleEvaluationOptions& options);

// The loop the isolate's walks post to; the platform's when no walk has
// made a liveness token yet. Null without a loop.
std::shared_ptr<Loop> EvaluationLoop(v8::Isolate* isolate);

// Termination as Loop::PumpUntil sees it: V8 unwinding one, a request V8 has
// not acted on yet, or a stopped loop.
bool IsTerminating(v8::Isolate* isolate, Loop* loop);

// The text a rejection reason is reported with: an object's string `message`,
// anything else converted with ToString. Empty when there is none or reading
// it throws. May run JS.
std::string RejectionReasonText(v8::Isolate* isolate,
                                v8::Local<v8::Context> context,
                                v8::Local<v8::Value> reason);

// Evicts `key`, marks the rejected `promise` handled, and throws its reason
// as JsError "Module evaluation promise rejected: <key> — <text>".
[[noreturn]] void ThrowEvaluationRejection(v8::Isolate* isolate,
                                           v8::Local<v8::Context> context,
                                           v8::Local<v8::Promise> promise,
                                           const std::string& key);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_EVALUATE_INTERNAL_H_
