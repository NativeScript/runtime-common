#ifndef NATIVESCRIPT_COMMON_LOADER_EVALUATE_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_EVALUATE_INTERNAL_H_

#include <v8.h>

#include <memory>
#include <string>

#include "ns/Deadline.h"
#include "ns/Loop.h"
#include "ns/loader/EvaluationPolicy.h"

namespace nativescript::common::loader {

struct LoadedModule {
  v8::Local<v8::Module> module;
  std::string key;
  // What EvaluateModuleGraph returned for the root.
  v8::MaybeLocal<v8::Promise> promise;
  // Whether this load called Evaluate() on the root, and so may evict it.
  bool started = false;
};

// LoadEsModule, with the module, its key and its evaluation promise. The walk
// and a kSyncPumping wait share `deadline`.
LoadedModule LoadModuleGraph(v8::Local<v8::Context> context,
                             const std::string& pathOrUrl,
                             const ModuleEvaluationOptions& options,
                             const Deadline& deadline);

// EvaluateModuleGraph, with a kSyncPumping wait that ends at `deadline`
// instead of options.deadlineSeconds from now.
v8::MaybeLocal<v8::Promise> EvaluateModuleGraphUntil(
    v8::Local<v8::Context> context, v8::Local<v8::Module> module,
    const std::string& key, const ModuleEvaluationOptions& options,
    const Deadline& deadline);

// The seconds left before `deadline`, for RunModuleGraphLoadPumped, which
// reads zero as its own default: a passed deadline gives a millisecond.
double SecondsLeft(const Deadline& deadline);

// Removes `key` from the registry only while it still holds `module`.
void EvictInstance(v8::Isolate* isolate, const std::string& key,
                   v8::Local<v8::Module> module);

// The loop of the isolate's liveness token (LivenessFor creates it), or the
// platform's once loader::Quiesce has closed the token. Null without a loop.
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

// Evicts `module` from `key` (EvictInstance), marks the rejected `promise`
// handled, and throws its reason as JsError "Module evaluation promise
// rejected: <key> — <text>".
[[noreturn]] void ThrowEvaluationRejection(v8::Isolate* isolate,
                                           v8::Local<v8::Context> context,
                                           v8::Local<v8::Module> module,
                                           v8::Local<v8::Promise> promise,
                                           const std::string& key);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_EVALUATE_INTERNAL_H_
