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
// `key` is the module's registry key. Only an evaluation this call started
// is evicted, and only while `key` still maps to `module`: on a failed
// Evaluate(), and on a termination or a kThrow deadline with the promise
// still pending. An evaluation started elsewhere (an import()) is waited for
// and left registered. A rejection evicts `module` whoever started it, while
// `key` still maps to it, so the next load evaluates it again. Under kThrow the
// promise is marked handled before pumping; under kReturnPending it is not,
// since the caller gets it back. Under kSyncPumping, options.deadlineSeconds
// bounds the wait, and loader::Quiesce ends it. Throws:
// - JsError "require() cannot load ES module '<key>': the module graph
//   contains top-level await. ..." under kSyncStrict, before evaluating, so
//   the graph stays loadable through import();
// - JsError "createPumpingRequire cannot settle module graph '<key>' from
//   inside a microtask ..." under kSyncPumping from a microtask, for a graph
//   with top-level await that is not evaluated yet (before evaluating) or
//   whose evaluation is still pending; a settled one is returned as usual;
// - JsError::FromValue(reason, "Module evaluation promise rejected: <key> —
//   <reason's message>") on a rejection, after marking the promise handled:
//   the throw is the one report of the failure;
// - JsError "Top-level await timed out for ES module <key>" under kThrow;
// - JsError "The module loader is shutting down" when loader::Quiesce ends
//   the wait;
// - JsError "Cannot evaluate module <key>: ..." when Evaluate() fails without
//   a termination;
// - Terminated when the isolate is terminating, checked before and after
//   Evaluate() under every policy, so it outranks an evaluation that settled
//   or rejected.
v8::MaybeLocal<v8::Promise> EvaluateModuleGraph(
    v8::Local<v8::Context> context, v8::Local<v8::Module> module,
    const std::string& key, const ModuleEvaluationOptions& options);

// Loads, links and evaluates the ES module graph rooted at `pathOrUrl`, an
// absolute file path or an http(s) URL, and returns its namespace. The root
// is keyed as the resolver keys it (CanonicalFilePath for a file, the
// canonical URL key for http(s)), so import() and a load of the same module
// share one instance.
//
// A registered root is reused: an errored one is evicted and loaded again,
// and an evaluated one whose top-level await is still running is waited for
// under kSyncPumping (refused under kSyncStrict, returned under kAsync).
// Under kAsync, or past a kReturnPending deadline, the namespace may belong
// to a module that has not finished evaluating. Under kSyncPumping,
// options.deadlineSeconds covers an http(s) graph walk and the settle
// together.
//
// Throws, besides what EvaluateModuleGraph throws:
// - JsError "The module loader is shutting down" after loader::Quiesce;
// - an Error "Cannot require() ES Module <key> in a cycle." with code
//   ERR_REQUIRE_CYCLE_MODULE, as Node's, under every policy, when the root
//   is still evaluating further up the stack;
// - JsError::ThrowCaught "Cannot load ES module <key>: ..." when an http(s)
//   root cannot be fetched or compiled;
// - JsError "Cannot find module <key>" for a file root that does not exist,
//   and JsError::ThrowCaught "Cannot compile ES module <key>: ..." for one
//   that does not compile;
// - JsError::ThrowCaught "Cannot instantiate module <key>: ..." when linking
//   fails, after evicting the root;
// - Terminated when the isolate is terminating at any step.
v8::Local<v8::Object> LoadEsModule(v8::Local<v8::Context> context,
                                   const std::string& pathOrUrl,
                                   const ModuleEvaluationOptions& options);

// require() of the ES module at `path`, as Node's require(esm) shapes it:
// the module's own `module.exports` export when it has one; otherwise the
// namespace, when it has no default export or exports `__esModule`;
// otherwise the namespace of a facade that adds `__esModule: true`
// (GetOrCreateRequireFacade). A module still evaluating (kAsync, or past a
// kReturnPending deadline) returns its namespace unshaped, since its exports
// cannot be read yet. Loads as LoadEsModule does and throws what it throws,
// plus JsError when an export cannot be read or the facade cannot be built.
v8::Local<v8::Value> RequireEsModule(v8::Local<v8::Context> context,
                                     const std::string& path,
                                     const ModuleEvaluationOptions& options);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_EVALUATE_H_
