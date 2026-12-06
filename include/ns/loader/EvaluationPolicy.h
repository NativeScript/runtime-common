#ifndef NATIVESCRIPT_COMMON_LOADER_EVALUATION_POLICY_H_
#define NATIVESCRIPT_COMMON_LOADER_EVALUATION_POLICY_H_

#include <string_view>

// How the loader waits for a module graph's evaluation (ns/loader/Evaluate.h).
// V8-free.
namespace nativescript::common::loader {

// The limit of every module-graph settle wait: a pumping require(), the
// pumped graph walk, an http(s) entry's top-level await. Transport timeouts
// stay below it. Like every deadline here, it keeps counting while a debugger
// holds the isolate paused.
inline constexpr double kModuleSettleSeconds = 60.0;

// How long a local worker or tooling entry's top-level await may run inside
// the entry call. Past it the entry returns its pending evaluation promise
// and the event loop finishes it.
inline constexpr double kLocalEntryYieldSeconds = 1.0;

// The integer values cross into the require factory's JS and back: keep them.
enum class ModuleEvaluationPolicy {
  // Node's require(esm): a graph with top-level await is refused before it
  // evaluates, and the evaluation must have settled when Evaluate() returns.
  kSyncStrict = 0,
  // Pumps the isolate's loop in place until the evaluation settles or the
  // deadline passes.
  kSyncPumping = 1,
  // Evaluates and hands back the evaluation promise.
  kAsync = 2,
};

struct ModuleEvaluationOptions {
  enum class TimeoutBehavior { kReturnPending, kThrow };

  ModuleEvaluationPolicy policy = ModuleEvaluationPolicy::kSyncStrict;
  // kSyncPumping only: how long the evaluation gets to settle.
  double deadlineSeconds = 0.0;
  // kSyncPumping only: what a deadline that passed with the evaluation still
  // pending means.
  TimeoutBehavior timeoutBehavior = TimeoutBehavior::kReturnPending;
  // kSyncPumping only: pump PumpMode::kPlatformWork (timers, worker replies)
  // instead of kV8Tasks. Outside boot the platform's loop belongs to the app,
  // whose callbacks would then run under the JS frames that are waiting.
  bool pumpPlatformWork = false;

  // A require() under `policy`. kSyncPumping waits kModuleSettleSeconds and
  // throws at the deadline, without platform work.
  static ModuleEvaluationOptions Require(ModuleEvaluationPolicy policy);
};

// Whether an entry runs as an ES module (ns/loader/Boot.h): a path ending in
// .mjs, or an http(s) URL whatever its extension.
bool IsEsModuleEntry(std::string_view pathOrUrl);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_EVALUATION_POLICY_H_
