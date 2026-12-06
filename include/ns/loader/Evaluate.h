#ifndef NATIVESCRIPT_COMMON_LOADER_EVALUATE_H_
#define NATIVESCRIPT_COMMON_LOADER_EVALUATE_H_

#include <v8.h>

#include <string>

#include "ns/loader/EvaluationPolicy.h"

// Evaluating module graphs. Every function runs on the isolate's thread, under
// its Locker, inside a HandleScope, and throws JsError or Terminated
// (ns/JsError.h) in every build; none asserts on what JS can reach.
//
// Pumping means Loop::PumpUntil on the isolate's loop. It happens only on the
// loop's home thread: elsewhere the caller holds the Locker the loop needs,
// so the wait ends at once, as a deadline that has passed.
namespace nativescript::common::loader {

// Evaluates the instantiated graph `module` under `options` and returns the
// evaluation promise for kAsync, and for kSyncPumping with kReturnPending when
// the deadline passed with it still pending; otherwise empty, and the caller
// reads the namespace from `module`. A module that is still evaluating
// further up the stack (a cycle) is not evaluated again: empty, and its
// namespace holds what has run so far.
//
// `key` is the module's registry key: a failed evaluation evicts it, as does
// a termination or a kThrow deadline while the promise is still pending.
// Throws:
// - JsError "require() cannot load ES module '<key>': the module graph
//   contains top-level await. ..." under kSyncStrict, before evaluating, so
//   the graph stays loadable through import();
// - JsError "createPumpingRequire cannot settle module graph '<key>' from
//   inside a microtask ..." under kSyncPumping from a microtask, also before
//   evaluating;
// - JsError::FromValue(reason, "Module evaluation promise rejected: <key> —
//   <reason's message>") on a rejection, after marking the promise handled:
//   the throw is the one report of the failure;
// - JsError "Top-level await timed out for ES module <key>" under kThrow;
// - JsError "Cannot evaluate module <key>: ..." when Evaluate() fails without
//   a termination;
// - Terminated when the isolate is terminating, which outranks an evaluation
//   that settled.
v8::MaybeLocal<v8::Promise> EvaluateModuleGraph(
    v8::Local<v8::Context> context, v8::Local<v8::Module> module,
    const std::string& key, const ModuleEvaluationOptions& options);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_EVALUATE_H_
