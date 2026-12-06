#ifndef NATIVESCRIPT_COMMON_LOADER_BOOT_H_
#define NATIVESCRIPT_COMMON_LOADER_BOOT_H_

#include <v8.h>

#include <functional>
#include <string>

#include "ns/loader/EvaluationPolicy.h"

// Running entry modules. Every function runs on the isolate's thread, under
// its Locker, inside a HandleScope with `context` entered, and throws JsError
// or Terminated (ns/JsError.h) in every build; none asserts, aborts or logs a
// fatal error. Whether a failure is fatal is the caller's decision.
namespace nativescript::common::loader {

enum class BootOutcome {
  // The entry settled and this isolate has no module graph walk running.
  kSettled,
  // BootOptions::handOff returned true first.
  kHandedOff,
};

struct BootOptions {
  // Asked before every pump slice, once the entry has neither settled nor
  // failed; true ends the hold with kHandedOff. It must not run JS or throw.
  // Null holds until the boot settles.
  std::function<bool()> handOff;
  // How long the boot gets to settle.
  double deadlineSeconds = kModuleSettleSeconds;
};

struct BootResult {
  BootOutcome outcome = BootOutcome::kSettled;
  // The entry's evaluation promise, still pending, when the hold was handed
  // off before it settled; otherwise empty. Nothing observes its rejection:
  // the caller attaches a handler.
  v8::Local<v8::Promise> pendingEntry;
};

// Loads, links and evaluates the app's main ES module entry at `pathOrUrl`
// (an absolute file path or an http(s) URL; see IsEsModuleEntry), then holds
// the thread, pumping PumpMode::kPlatformWork so timers run, until its
// evaluation settles and every module graph walk of this isolate has ended
// (an import() nobody awaited included), or until options.handOff.
//
// options.deadlineSeconds covers the load (an http(s) graph walk included)
// and the hold together. The entry's promise is marked handled before the
// hold pumps: a rejection is reported by the throw below, not as unhandled.
//
// Throws:
// - what LoadEsModule throws while loading;
// - JsError::FromValue(reason, "Module evaluation promise rejected: <key> —
//   <reason's message>") when the evaluation rejects, synchronously or later
//   during the hold, also when handOff is true by then; the root is evicted;
// - JsError "The main entry module '<key>' never settled within <N>s" when
//   the deadline passes with the evaluation pending; the root is evicted if
//   this call started its evaluation (not an earlier import()). A
//   deadline that passes with only graph walks running returns kSettled;
// - JsError "The main entry module '<key>' is still evaluating, and a boot
//   off the event loop's home thread cannot wait for it": the hold never
//   pumps off the loop's home thread;
// - JsError "The module loader is shutting down" after loader::Quiesce,
//   also when Quiesce ends the hold with the entry pending;
// - JsError "A boot call is already running on this isolate" when called
//   from inside RunMainEntry or HoldBoot;
// - Terminated when the isolate is terminating, which outranks a boot that
//   settled; a pending entry is evicted as at the deadline.
BootResult RunMainEntry(v8::Local<v8::Context> context,
                        const std::string& pathOrUrl,
                        const BootOptions& options);

// RunMainEntry's hold, for an entry the caller ran itself (a CommonJS main
// module): pumps until this isolate's module graph walks have ended or
// options.handOff. Off the loop's home thread it does not pump and returns
// kSettled. Throws JsError "The module loader is shutting down" after
// loader::Quiesce, the re-entrancy JsError, and Terminated.
BootOutcome HoldBoot(v8::Local<v8::Context> context,
                     const BootOptions& options);

// A worker's or a tool's ES module entry. A local file is evaluated without
// pumping: a top-level await still running returns its pending evaluation
// promise at once, unhandled, for the caller's event loop to settle and the
// caller to report. An http(s) entry is waited for, pumping platform work,
// with one kModuleSettleSeconds deadline for the fetch and the settle; its
// promise is marked handled and a rejection or the deadline throws. Empty
// when the evaluation fulfilled. Throws what LoadEsModule throws: a
// rejection that settled during the call (a body that throws before its
// first await, or a top-level await that resumes through microtasks alone),
// and Terminated when the isolate is terminating.
v8::MaybeLocal<v8::Promise> RunEsModuleEntry(v8::Local<v8::Context> context,
                                             const std::string& pathOrUrl);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_BOOT_H_
