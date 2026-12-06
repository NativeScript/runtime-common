// The evaluation layer (ns/loader/Evaluate.h) against real V8, under the
// default configuration and under the iOS and Android configurations.
//
// Usage: EvaluateTest [default|ios|android|all] [-v]
#include <v8.h>

#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "FakePlatform.h"
#include "V8Host.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/http/ModuleTransport.h"
#include "ns/loader/Boot.h"
#include "ns/loader/Evaluate.h"
#include "ns/loader/FileCompile.h"
#include "ns/loader/GraphLoad.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleImport.h"
#include "ns/loader/ModuleRegistry.h"

using namespace nativescript::common;
using v8host::Clock;
using v8host::HostRuntime;
using Policy = loader::ModuleEvaluationPolicy;
using Options = loader::ModuleEvaluationOptions;

namespace {

struct Mode {
  const char* name;
  std::string root;
};

HostRuntime* g_rt = nullptr;
Mode g_mode;
bool g_verbose = false;

// Promises rejected with no handler that have not been handled since.
std::vector<v8::Global<v8::Promise>> g_unhandled;
// Every kPromiseRejectWithNoHandler, handled later or not: what a runtime's
// tracker that drains inside a pump slice would report.
int g_noHandlerEvents = 0;

void OnPromiseReject(v8::PromiseRejectMessage message) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::Promise> promise = message.GetPromise();
  if (message.GetEvent() == v8::kPromiseRejectWithNoHandler) {
    g_noHandlerEvents++;
    g_unhandled.emplace_back(isolate, promise);
    return;
  }
  if (message.GetEvent() == v8::kPromiseHandlerAddedAfterReject) {
    for (auto it = g_unhandled.begin(); it != g_unhandled.end(); ++it) {
      if (*it == promise) {
        g_unhandled.erase(it);
        return;
      }
    }
  }
}

void Check(bool ok, const std::string& name, const std::string& detail = "") {
  if (g_verbose || !ok) {
    std::fprintf(ok ? stdout : stderr, "[%s] %s%s%s\n", g_mode.name,
                 ok ? "" : "FAIL ", name.c_str(),
                 detail.empty() ? "" : (": " + detail).c_str());
  }
  if (!ok) {
    v8host::failures++;
  }
}

void ExpectEq(const std::string& name, const std::string& actual,
              const std::string& expected) {
  Check(actual == expected, name,
        actual == expected
            ? actual
            : "\n  expected: " + expected + "\n  actual:   " + actual);
}

std::string Key(const std::string& rel) { return g_mode.root + rel; }

void File(const std::string& rel, const std::string& text) {
  fake_platform::SetFile(Key(rel), text, "1");
}

std::string Run(const std::string& code) {
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  v8::Context::Scope contextScope(context);
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Script> script;
  if (!v8::Script::Compile(context, ToV8String(isolate, code))
           .ToLocal(&script)) {
    return "COMPILE FAIL " + ToString(isolate, tryCatch.Exception());
  }
  v8::Local<v8::Value> result;
  if (!script->Run(context).ToLocal(&result)) {
    return "THROW " + ToString(isolate, tryCatch.Exception());
  }
  return ToString(isolate, result);
}

// Turns of the loop, as the event loop runs them, for `ms`.
void Pump(int ms) {
  const auto until = Clock::now() + std::chrono::milliseconds(ms);
  while (Clock::now() < until) {
    g_rt->loop->Turn();
    g_rt->isolate->PerformMicrotaskCheckpoint();
    g_rt->loop->WaitForWork(1);
  }
}

// --- JS natives -------------------------------------------------------------

class FunctionTask : public v8::Task {
 public:
  FunctionTask(v8::Isolate* isolate, v8::Local<v8::Function> fn)
      : isolate_(isolate), fn_(isolate, fn) {}
  void Run() override {
    v8::HandleScope handleScope(isolate_);
    v8::Local<v8::Context> context = isolate_->GetCurrentContext();
    v8::TryCatch tryCatch(isolate_);
    (void)fn_.Get(isolate_)->Call(context, v8::Undefined(isolate_), 0, nullptr);
  }

 private:
  v8::Isolate* isolate_;
  v8::Global<v8::Function> fn_;
};

// __v8task(fn): fn as a nestable V8 task, which every pump mode runs.
void V8TaskCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  g_rt->loop->PostV8Task(
      std::make_unique<FunctionTask>(isolate, info[0].As<v8::Function>()), true,
      0);
}

// __setTimeout(fn, ms): fn as an internal task, which only kPlatformWork
// pumps and the event loop run.
void SetTimeoutCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  auto fn = std::make_shared<v8::Global<v8::Function>>(
      isolate, info[0].As<v8::Function>());
  const double ms = info.Length() > 1 ? info[1].As<v8::Number>()->Value() : 0;
  g_rt->loop->PostInternalDelayed(
      [isolate, fn] {
        v8::HandleScope handleScope(isolate);
        v8::TryCatch tryCatch(isolate);
        (void)fn->Get(isolate)->Call(isolate->GetCurrentContext(),
                                     v8::Undefined(isolate), 0, nullptr);
      },
      ms);
}

// __requestTermination(): the loop's termination flag only, as a runtime
// sets it before V8 is told.
void RequestTerminationCallback(const v8::FunctionCallbackInfo<v8::Value>&) {
  g_rt->loop->RequestTermination();
}

// __terminate(): the flag and V8's TerminateExecution.
void TerminateCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  g_rt->loop->RequestTermination();
  info.GetIsolate()->TerminateExecution();
}

// The outcome of a core call, as text: "empty", "promise <state>",
// "JsError <message> | <the thrown value>", or "Terminated".
struct Outcome {
  std::string text;
  v8::Global<v8::Value> thrown;
  v8::Global<v8::Promise> promise;
};

std::string StateName(v8::Promise::PromiseState state) {
  switch (state) {
    case v8::Promise::kPending:
      return "pending";
    case v8::Promise::kFulfilled:
      return "fulfilled";
    case v8::Promise::kRejected:
      return "rejected";
  }
  return "?";
}

Outcome Capture(const std::function<v8::MaybeLocal<v8::Promise>()>& call) {
  v8::Isolate* isolate = g_rt->isolate;
  Outcome outcome;
  try {
    v8::Local<v8::Promise> promise;
    if (call().ToLocal(&promise)) {
      outcome.text = "promise " + StateName(promise->State());
      outcome.promise.Reset(isolate, promise);
    } else {
      outcome.text = "empty";
    }
  } catch (const JsError& error) {
    v8::Local<v8::Value> value = error.ToV8(isolate);
    outcome.text = "JsError " + error.message();
    if (!value.IsEmpty()) {
      outcome.thrown.Reset(isolate, value);
      outcome.text += " | " + ToString(isolate, value);
    }
  } catch (const Terminated&) {
    outcome.text = "Terminated";
  }
  return outcome;
}

// The module at `rel`, compiled, registered and instantiated unless it is
// registered already.
v8::Local<v8::Module> Instantiated(const std::string& rel) {
  v8::Isolate* isolate = g_rt->isolate;
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const std::string key = Key(rel);
  v8::Local<v8::Module> module = loader::FindRegisteredModule(isolate, key);
  if (module.IsEmpty()) {
    v8::TryCatch tryCatch(isolate);
    if (!loader::CompileFileModule(
             isolate, context, key,
             loader::ModuleOrigin(key, "", loader::LoaderConfigFor(isolate)))
             .ToLocal(&module)) {
      Check(false, "compiles " + rel, ToString(isolate, tryCatch.Exception()));
      return module;
    }
    loader::SetRegisteredModule(isolate, key, module, key);
  }
  if (module->GetStatus() < v8::Module::kInstantiated) {
    v8::TryCatch tryCatch(isolate);
    Check(module->InstantiateModule(context, loader::ResolveModuleCallback)
              .FromMaybe(false),
          "links " + rel);
  }
  return module;
}

Outcome Evaluate(const std::string& rel, const Options& options) {
  v8::Isolate* isolate = g_rt->isolate;
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  v8::Local<v8::Module> module = Instantiated(rel);
  if (module.IsEmpty()) {
    return Outcome{"no module", {}, {}};
  }
  return Capture([&] {
    return loader::EvaluateModuleGraph(context, module, Key(rel), options);
  });
}

Options Pumping(double seconds, bool throwOnTimeout = true,
                bool platformWork = false) {
  Options options = Options::Require(Policy::kSyncPumping);
  options.deadlineSeconds = seconds;
  options.timeoutBehavior = throwOnTimeout
                                ? Options::TimeoutBehavior::kThrow
                                : Options::TimeoutBehavior::kReturnPending;
  options.pumpPlatformWork = platformWork;
  return options;
}

Options Strict() { return Options::Require(Policy::kSyncStrict); }

// __evaluate(rel, policy, seconds, throwOnTimeout): EvaluateModuleGraph from
// JS; returns the outcome text, rethrowing nothing.
void EvaluateCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  const std::string rel = ToString(isolate, info[0]);
  Options options = Strict();
  if (info.Length() > 1 &&
      info[1]->Int32Value(isolate->GetCurrentContext()).FromMaybe(0) == 1) {
    options = Pumping(info.Length() > 2 ? info[2].As<v8::Number>()->Value() : 1,
                      info.Length() <= 3 || info[3]->IsTrue());
  }
  info.GetReturnValue().Set(ToV8String(isolate, Evaluate(rel, options).text));
}

// A path relative to the app root, or an http(s) URL as it is.
std::string Spec(const std::string& relOrUrl) {
  return relOrUrl.rfind("http", 0) == 0 ? relOrUrl : Key(relOrUrl);
}

// LoadEsModule, or RequireEsModule when `require`, of `relOrUrl`. The result
// lands in globalThis.__last; returns "ok", "JsError <message> | <thrown>"
// or "Terminated".
std::string Load(const std::string& relOrUrl, const Options& options,
                 bool require = false) {
  v8::Isolate* isolate = g_rt->isolate;
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  try {
    v8::Local<v8::Value> value =
        require ? loader::RequireEsModule(context, Spec(relOrUrl), options)
                : loader::LoadEsModule(context, Spec(relOrUrl), options)
                      .As<v8::Value>();
    context->Global()
        ->Set(context, ToV8String(isolate, "__last"), value)
        .Check();
    return "ok";
  } catch (const JsError& error) {
    v8::Local<v8::Value> value = error.ToV8(isolate);
    return "JsError " + error.message() +
           (value.IsEmpty() ? "" : " | " + ToString(isolate, value));
  } catch (const Terminated&) {
    return "Terminated";
  }
}

std::string Require(const std::string& rel, const Options& options) {
  return Load(rel, options, true);
}

bool StartsWith(const std::string& text, const std::string& prefix) {
  return text.rfind(prefix, 0) == 0;
}

void ExpectPrefix(const std::string& name, const std::string& actual,
                  const std::string& prefix) {
  Check(StartsWith(actual, prefix), name,
        "\n  expected prefix: " + prefix + "\n  actual:          " + actual);
}

Options OptionsFor(v8::Isolate* isolate, v8::Local<v8::Value> policy) {
  const int value =
      policy->Int32Value(isolate->GetCurrentContext()).FromMaybe(0);
  return value == 1 ? Pumping(5) : Options::Require(static_cast<Policy>(value));
}

// __load(rel, policy) / __require(rel, policy): the core call from JS,
// throwing what it throws.
void LoadOrRequire(const v8::FunctionCallbackInfo<v8::Value>& info,
                   bool require) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const std::string spec = Spec(ToString(isolate, info[0]));
  const Options options = OptionsFor(isolate, info[1]);
  try {
    info.GetReturnValue().Set(
        require ? loader::RequireEsModule(context, spec, options)
                : loader::LoadEsModule(context, spec, options).As<v8::Value>());
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  } catch (const Terminated& terminated) {
    terminated.ThrowToV8(isolate);
  }
}

void LoadCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  LoadOrRequire(info, false);
}

void RequireCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  LoadOrRequire(info, true);
}

// __quiesce(): loader::Quiesce from inside a pump.
void QuiesceCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  loader::Quiesce(info.GetIsolate());
}

// __evict(rel): drops the module from the registry.
void EvictCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  loader::RemoveModuleFromRegistry(isolate, Key(ToString(isolate, info[0])));
}

bool g_handOff = false;

loader::BootOptions HandOffWhenAsked(double seconds = 5) {
  loader::BootOptions options;
  options.handOff = [] { return g_handOff; };
  options.deadlineSeconds = seconds;
  return options;
}

loader::BootOptions StrictBoot(double seconds = 5) {
  loader::BootOptions options;
  options.deadlineSeconds = seconds;
  return options;
}

// The outcome of a boot call: "settled", "handed-off pending|empty",
// "JsError <message> | <thrown>" or "Terminated". A pending entry lands in
// `pending`.
std::string BootText(const std::function<loader::BootResult()>& call,
                     v8::Global<v8::Promise>* pending = nullptr) {
  v8::Isolate* isolate = g_rt->isolate;
  try {
    const loader::BootResult result = call();
    if (pending != nullptr && !result.pendingEntry.IsEmpty()) {
      pending->Reset(isolate, result.pendingEntry);
    }
    if (result.outcome == loader::BootOutcome::kSettled) {
      return result.pendingEntry.IsEmpty() ? "settled" : "settled pending?";
    }
    return std::string("handed-off ") +
           (result.pendingEntry.IsEmpty() ? "empty" : "pending");
  } catch (const JsError& error) {
    v8::Local<v8::Value> value = error.ToV8(isolate);
    return "JsError " + error.message() +
           (value.IsEmpty() ? "" : " | " + ToString(isolate, value));
  } catch (const Terminated&) {
    return "Terminated";
  }
}

std::string Boot(const std::string& relOrUrl,
                 const loader::BootOptions& options,
                 v8::Global<v8::Promise>* pending = nullptr) {
  return BootText(
      [&] {
        return loader::RunMainEntry(g_rt->context.Get(g_rt->isolate),
                                    Spec(relOrUrl), options);
      },
      pending);
}

std::string Hold(const loader::BootOptions& options) {
  return BootText([&] {
    loader::BootResult result;
    result.outcome =
        loader::HoldBoot(g_rt->context.Get(g_rt->isolate), options);
    return result;
  });
}

// __handOff(): the hand-off predicate turns true.
void HandOffCallback(const v8::FunctionCallbackInfo<v8::Value>&) {
  g_handOff = true;
}

// __runMain(rel) / __holdBoot(): a nested boot call, throwing what it throws.
void RunMainCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  try {
    (void)loader::RunMainEntry(isolate->GetCurrentContext(),
                               Spec(ToString(isolate, info[0])), StrictBoot());
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  }
}

void HoldBootCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  try {
    (void)loader::HoldBoot(isolate->GetCurrentContext(), StrictBoot());
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  }
}

void InstallNatives() {
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  const std::pair<const char*, v8::FunctionCallback> natives[] = {
      {"__v8task", V8TaskCallback},
      {"__setTimeout", SetTimeoutCallback},
      {"__requestTermination", RequestTerminationCallback},
      {"__terminate", TerminateCallback},
      {"__evaluate", EvaluateCallback},
      {"__load", LoadCallback},
      {"__require", RequireCallback},
      {"__evict", EvictCallback},
      {"__handOff", HandOffCallback},
      {"__runMain", RunMainCallback},
      {"__holdBoot", HoldBootCallback},
      {"__quiesce", QuiesceCallback},
  };
  for (const auto& [name, callback] : natives) {
    context->Global()
        ->Set(context, ToV8String(isolate, name),
              v8::Function::New(context, callback).ToLocalChecked())
        .Check();
  }
  isolate->SetPromiseRejectCallback(OnPromiseReject);
}

// Runs `body` on a fresh runtime, entered, with the natives installed.
void WithRuntime(const std::function<void()>& body) {
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  HostRuntime* previous = g_rt;
  g_rt = rt.get();
  g_handOff = false;
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    InstallNatives();
    v8::HandleScope handleScope(rt->isolate);
    v8::Context::Scope contextScope(rt->context.Get(rt->isolate));
    body();
    g_unhandled.clear();
    rt->isolate->CancelTerminateExecution();
  }
  g_rt = previous;
  v8host::DestroyRuntime(std::move(rt));
}

bool Registered(const std::string& rel) {
  return loader::IsModuleRegistered(g_rt->isolate, Key(rel));
}

v8::Module::Status StatusOf(const std::string& rel) {
  return loader::FindRegisteredModule(g_rt->isolate, Key(rel))->GetStatus();
}

// --- 7.1 EvaluateModuleGraph ------------------------------------------------

void WriteFiles() {
  File("/sync.mjs", "export const v = 1;");
  File("/tla-task.mjs",
       "await new Promise(r => __v8task(r)); export const v = 'task';");
  File("/tla-timer.mjs",
       "await new Promise(r => __setTimeout(r, 300)); export const v = 1;");
  File("/tla-timer-reject.mjs",
       "await new Promise((_, r) => __setTimeout("
       "() => r(new TypeError('late')), 100)); export const v = 1;");
  File("/tla-micro-reject.mjs",
       "await null; throw new TypeError('micro boom');");
  File("/throws.mjs",
       "globalThis.thrownByModule = new RangeError('eval boom');"
       " throw thrownByModule;");
  File("/throws-symbol.mjs", "throw Symbol('sym');");
  File("/throws-tostring.mjs",
       "throw { get message() { throw new Error('getter'); } };");
  File("/throws-primitive.mjs", "throw 42;");
  File("/self-evaluate.mjs",
       "globalThis.selfEvaluate = __evaluate('/self-evaluate.mjs');"
       " export const v = 1;");
  File("/tla-settle-terminate.mjs",
       "await new Promise(r => __v8task(() => { r(); __requestTermination(); "
       "}));"
       " export const v = 1;");
  File("/terminate-in-body.mjs", "__terminate(); for (;;) {}");
  File("/tla-imports-tla.mjs",
       "import { v } from './tla-task.mjs'; export const w = v;");

  File("/counted.mjs",
       "globalThis.countedRuns = (globalThis.countedRuns || 0) + 1;"
       " export const v = 'counted';");
  File("/imports-counted.mjs",
       "import { v } from './counted.mjs'; export const w = v + '!';");
  File("/link-fail.mjs", "import { nope } from './sync.mjs'; export { nope };");
  File("/syntax.mjs", "export default (;");
  File("/q?x.mjs", "export const v = 'literal ?';");
  File("/q.mjs", "export const v = 'q';");
  File("/shared-a.mjs", "export const o = {};");
  File("/shared-b.mjs", "export const o = {};");
  File("/released.mjs",
       "export const v = await new Promise(r => globalThis.release = r);");
  File("/self-load.mjs",
       "try { __load('/self-load.mjs', 1); } catch (e) {"
       " globalThis.selfLoad = e.code + ' ' + e.message; }"
       " export const v = 1;");
  File("/cycle-a.mjs", "import './cycle-b.mjs'; export const a = 1;");
  File("/cycle-b.mjs",
       "try { __require('/cycle-a.mjs', 2); } catch (e) {"
       " globalThis.cycleRequire = e.code + ' ' + e.message; }");
  File("/shape-named.mjs", "export const a = 1;");
  File("/shape-esmodule.mjs",
       "export default 5; export const __esModule = 'yes';");
  File("/shape-default.mjs", "export default 5; export const b = 2;");
  File("/shape-module-exports.mjs",
       "const x = { k: 1 }; export { x as 'module.exports' };"
       " export default 9;");
  File("/main-sync.mjs", "globalThis.mainRan = 1;");
  File("/main-throws.mjs",
       "globalThis.mainError = new RangeError('main boom'); throw mainError;");
  File("/main-late-reject.mjs",
       "await new Promise((_, r) => __setTimeout("
       "() => r(new TypeError('late main')), 50));");
  File("/main-forever.mjs", "await new Promise(() => {});");
  File("/main-timer.mjs",
       "await new Promise(r => __setTimeout(r, 100)); globalThis.mainTimer = "
       "1;");
  File("/main-handoff.mjs",
       "__handOff(); await new Promise(r => __setTimeout(r, 200));"
       " globalThis.mainHandedOff = 1;");
  File("/main-handoff-throws.mjs", "__handOff(); throw new Error('first');");
  File("/main-import.mjs", "import('http://h.test/slow.mjs');");
  File("/main-reenter.mjs",
       "try { __runMain('/main-sync.mjs'); } catch (e) {"
       " globalThis.reenterMain = e.message; }"
       " try { __holdBoot(); } catch (e) {"
       " globalThis.reenterHold = e.message; }");
  File("/released-runs.mjs",
       "globalThis.releasedRuns = (globalThis.releasedRuns || 0) + 1;"
       " export const v = await new Promise(r => globalThis.releaseRuns = r);");
  File("/reqterm-sync.mjs", "__requestTermination(); export const v = 1;");
  File("/reqterm-throw.mjs",
       "__requestTermination(); throw new Error('after term');");
  File("/reqterm-tla.mjs",
       "__requestTermination(); await new Promise(() => {});");
  File("/swap.mjs",
       "globalThis.swapRuns = (globalThis.swapRuns || 0) + 1;"
       " await new Promise((_, rej) => globalThis.swapReject = rej);");
  File("/tdz-default.mjs",
       "await new Promise(r => globalThis.tdzRelease = r); export default 7;");
  File("/dep-tla.mjs",
       "export const d = await new Promise(r => globalThis.depRelease = r);");
  File("/dep-mid.mjs",
       "import { d } from './dep-tla.mjs'; export const m = d + '!';");
  File("/dep-top.mjs",
       "import { m } from './dep-mid.mjs'; export const t = m;");
  File("/main-term-pending.mjs",
       "__v8task(() => __requestTermination()); await new Promise(() => {});");
  File("/awaits-import.mjs",
       "await import('http://h.test/slow.mjs'); export const v = 1;");
  File("/strict-cycle-a.mjs",
       "import './strict-cycle-b.mjs'; export const a = 1;");
  File("/strict-cycle-b.mjs",
       "try { __require('/strict-cycle-a.mjs', 0); } catch (e) {"
       " globalThis.strictCycle = e.code + ' ' + e.message; }");
  File("/main-quiesce.mjs",
       "__v8task(() => __quiesce()); await new Promise(() => {});");
  File("/main-quiesce-walk.mjs",
       "import('http://h.test/slow.mjs?q'); __v8task(() => __quiesce());");
  File("/tla-quiesce.mjs",
       "__v8task(() => __quiesce()); await new Promise(() => {});");
  File("/shape-evicts-itself.mjs",
       "__evict('/shape-evicts-itself.mjs'); export default 1;");
}

void ServeHttp() {
  http::HttpLoaderConfig config;
  config.isDebug = true;
  config.allowRemoteModules = true;
  fake_platform::SetConfig(config);
  fake_platform::Transport().SetResponder([](const http::AttemptRequest& r) {
    const std::string path = r.url.substr(r.url.find('/', 8));
    auto ok = [&](const char* body) {
      http::AttemptOutcome outcome = fake_platform::Ok(r.url, body);
      outcome.contentType = "text/javascript";
      return outcome;
    };
    if (path == "/plain.mjs") {
      return ok("import { d } from './dep.mjs'; export default d;");
    }
    if (path == "/dep.mjs") {
      return ok("export const d = 3;");
    }
    if (path == "/syntax.mjs") {
      return ok("export default (;");
    }
    if (path.rfind("/slow.mjs", 0) == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      return ok("globalThis.slowRan = (globalThis.slowRan || 0) + 1;");
    }
    if (path == "/slow-tla.mjs") {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      return ok(
          "await new Promise(r => __setTimeout(r, 250));"
          " export const v = 1;");
    }
    http::AttemptOutcome outcome;
    outcome.arrived = true;
    outcome.status = 404;
    outcome.finalUrl = r.url;
    return outcome;
  });
}

void EvaluateCases() {
  WithRuntime([] {
    Outcome refused = Evaluate("/tla-task.mjs", Strict());
    ExpectEq("strict refuses an async graph", refused.text,
             "JsError require() cannot load ES module '" +
                 Key("/tla-task.mjs") +
                 "': the module graph contains top-level await. Use import() "
                 "or createPumpingRequire from ns:module instead. | Error: "
                 "require() cannot load ES module '" +
                 Key("/tla-task.mjs") +
                 "': the module graph contains top-level await. Use import() "
                 "or createPumpingRequire from ns:module instead.");
    Check(StatusOf("/tla-task.mjs") == v8::Module::kInstantiated,
          "the refused graph stays instantiated");
    Check(Registered("/tla-task.mjs"), "the refused graph stays registered");

    ExpectEq("strict evaluates a synchronous graph",
             Evaluate("/sync.mjs", Strict()).text, "empty");
    ExpectEq("an evaluated module evaluates again as settled",
             Evaluate("/sync.mjs", Pumping(1)).text, "empty");

    ExpectEq("pumping settles a top-level await on a nestable task",
             Evaluate("/tla-task.mjs", Pumping(5)).text, "empty");
    ExpectEq("a graph above a top-level await settles too",
             Evaluate("/tla-imports-tla.mjs", Pumping(5)).text, "empty");

    ExpectEq("kAsync returns the promise",
             Evaluate("/sync.mjs", Options{Policy::kAsync}).text,
             "promise fulfilled");
  });

  WithRuntime([] {
    const auto start = Clock::now();
    Outcome window = Evaluate("/tla-timer.mjs", Pumping(0.1, false));
    const double ms =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    ExpectEq("kReturnPending returns the promise still pending", window.text,
             "promise pending");
    Check(ms < 280, "kV8Tasks runs no timer",
          std::to_string(static_cast<int>(ms)) + " ms");
    Check(Registered("/tla-timer.mjs"), "a returned pending entry stays");
    Pump(400);
    Check(window.promise.Get(g_rt->isolate)->State() == v8::Promise::kFulfilled,
          "the event loop settles the returned promise");
  });

  WithRuntime([] {
    ExpectEq("kThrow at the deadline",
             Evaluate("/tla-timer.mjs", Pumping(0.1)).text,
             "JsError Top-level await timed out for ES module " +
                 Key("/tla-timer.mjs") +
                 " | Error: Top-level await timed out for ES module " +
                 Key("/tla-timer.mjs"));
    Check(!Registered("/tla-timer.mjs"), "a timed-out module is evicted");
    ExpectEq("kPlatformWork runs timers",
             Evaluate("/tla-timer.mjs", Pumping(5, true, true)).text, "empty");
  });

  WithRuntime([] {
    Outcome rejected = Evaluate("/throws.mjs", Strict());
    ExpectEq("a rejection throws its reason", rejected.text,
             "JsError Module evaluation promise rejected: " +
                 Key("/throws.mjs") + " — eval boom | RangeError: eval boom");
    v8::Isolate* isolate = g_rt->isolate;
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    Check(!rejected.thrown.IsEmpty() &&
              rejected.thrown.Get(isolate)->StrictEquals(
                  context->Global()
                      ->Get(context, ToV8String(isolate, "thrownByModule"))
                      .ToLocalChecked()),
          "the reason is thrown itself");
    Check(!Registered("/throws.mjs"), "a rejected module is evicted");
    Pump(20);
    Check(g_unhandled.empty(),
          "a rejection thrown to the caller is not also unhandled");

    ExpectEq("a late rejection under pumping",
             Evaluate("/tla-timer-reject.mjs", Pumping(5, true, true)).text,
             "JsError Module evaluation promise rejected: " +
                 Key("/tla-timer-reject.mjs") + " — late | TypeError: late");
    Pump(20);
    Check(g_unhandled.empty(), "a late rejection thrown is not unhandled");

    ExpectEq("a Symbol reason", Evaluate("/throws-symbol.mjs", Strict()).text,
             "JsError Module evaluation promise rejected: " +
                 Key("/throws-symbol.mjs") + " | ");
    ExpectEq("a reason whose message getter throws",
             Evaluate("/throws-tostring.mjs", Strict()).text,
             "JsError Module evaluation promise rejected: " +
                 Key("/throws-tostring.mjs") + " | [object Object]");
    ExpectEq("a primitive reason",
             Evaluate("/throws-primitive.mjs", Strict()).text,
             "JsError Module evaluation promise rejected: " +
                 Key("/throws-primitive.mjs") + " — 42 | 42");
    Pump(20);
    Check(g_unhandled.empty(), "no reason is left unhandled");
  });

  WithRuntime([] {
    ExpectEq("a module still evaluating is not evaluated again",
             Evaluate("/self-evaluate.mjs", Strict()).text, "empty");
    ExpectEq("from inside its own evaluation, empty", Run("selfEvaluate"),
             "empty");

    const std::string refusal =
        Run("globalThis.__micro = 'none'; Promise.resolve().then(() => {"
            " __micro = __evaluate('/tla-timer.mjs', 1, 5); }); 0");
    g_rt->isolate->PerformMicrotaskCheckpoint();
    ExpectEq("pumping from a microtask is refused", Run("__micro"),
             "JsError createPumpingRequire cannot settle module graph '" +
                 Key("/tla-timer.mjs") +
                 "' from inside a microtask (after an await or inside a "
                 "promise callback): the event loop cannot be pumped "
                 "re-entrantly. Call it from a task context, or use "
                 "import(). | Error: createPumpingRequire cannot settle module "
                 "graph '" +
                 Key("/tla-timer.mjs") +
                 "' from inside a microtask (after an await or inside a "
                 "promise callback): the event loop cannot be pumped "
                 "re-entrantly. Call it from a task context, or use import().");
    Check(StatusOf("/tla-timer.mjs") == v8::Module::kInstantiated,
          "the microtask refusal leaves the graph instantiated");
  });

  // Termination outranks a graph that has already settled.
  WithRuntime([] {
    Instantiated("/sync.mjs");
    g_rt->loop->RequestTermination();
    ExpectEq("termination before the pump, settled graph",
             Evaluate("/sync.mjs", Pumping(1)).text, "Terminated");
    Check(Registered("/sync.mjs"), "a settled module is not evicted");
  });

  WithRuntime([] {
    ExpectEq("termination during Evaluate()",
             Evaluate("/terminate-in-body.mjs", Strict()).text, "Terminated");
    Check(!Registered("/terminate-in-body.mjs"),
          "a module cut short by termination is evicted");
  });

  WithRuntime([] {
    Outcome outcome = Evaluate("/tla-settle-terminate.mjs", Pumping(5));
    ExpectEq("termination in the slice that settles", outcome.text,
             "Terminated");
    Check(Registered("/tla-settle-terminate.mjs"),
          "termination after settlement does not evict");
  });

  // Q12: off the loop's home thread nothing is pumped.
  WithRuntime([] {
    Instantiated("/tla-task.mjs");
    Instantiated("/sync.mjs");
  });
  {
    std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
    g_rt = rt.get();
    {
      v8::Locker locker(rt->isolate);
      v8::Isolate::Scope isolateScope(rt->isolate);
      InstallNatives();
    }
    std::string pending;
    std::string settled;
    double ms = 0;
    std::thread other([&] {
      v8::Locker locker(rt->isolate);
      v8::Isolate::Scope isolateScope(rt->isolate);
      v8::HandleScope handleScope(rt->isolate);
      v8::Context::Scope contextScope(rt->context.Get(rt->isolate));
      const auto start = Clock::now();
      pending = Evaluate("/tla-task.mjs", Pumping(5)).text;
      ms = std::chrono::duration<double, std::milli>(Clock::now() - start)
               .count();
      settled = Evaluate("/sync.mjs", Pumping(5)).text;
    });
    other.join();
    ExpectEq("off the home thread a pending graph times out at once", pending,
             "JsError Top-level await timed out for ES module " +
                 Key("/tla-task.mjs") +
                 " | Error: Top-level await timed out for ES module " +
                 Key("/tla-task.mjs"));
    Check(ms < 1000, "off the home thread nothing waits",
          std::to_string(static_cast<int>(ms)) + " ms");
    ExpectEq("off the home thread a synchronous graph settles", settled,
             "empty");
    g_rt = nullptr;
    v8host::DestroyRuntime(std::move(rt));
  }
}

// --- 7.2 LoadEsModule and RequireEsModule ---------------------------------

void LoadCases() {
  WithRuntime([] {
    ExpectEq("a file root loads", Load("/imports-counted.mjs", Strict()), "ok");
    ExpectEq("its namespace", Run("__last.w"), "counted!");
    Check(Registered("/imports-counted.mjs") && Registered("/counted.mjs"),
          "the graph is registered under its canonical keys");
    ExpectEq("an evaluated root is reused", Load("/counted.mjs", Strict()),
             "ok");
    ExpectEq("and not evaluated again", Run("countedRuns"), "1");

    Run("import('./imports-counted.mjs').then(ns => globalThis.viaImport = "
        "ns)");
    Pump(20);
    ExpectEq("a spelling with dot segments",
             Load("/sub/../imports-counted.mjs", Strict(), true), "ok");
    ExpectEq("is the module import() loaded", Run("viaImport === __last"),
             "true");
    ExpectEq("evaluated once", Run("countedRuns"), "1");

    ExpectEq("a name containing '?' is one file", Load("/q?x.mjs", Strict()),
             "ok");
    ExpectEq("read as written", Run("__last.v"), "literal ?");
    Check(Registered("/q?x.mjs"), "keyed by its whole name");
    Check(!Registered("/q.mjs"), "no query is split off");
  });

  WithRuntime([] {
    v8::Isolate* isolate = g_rt->isolate;
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Module> module;
    {
      const std::string key = Key("/uninstantiated.mjs");
      fake_platform::SetFile(key, "export const v = 'u';", "1");
      v8::TryCatch tryCatch(isolate);
      module =
          loader::CompileFileModule(
              isolate, context, key,
              loader::ModuleOrigin(key, "", loader::LoaderConfigFor(isolate)))
              .ToLocalChecked();
      loader::SetRegisteredModule(isolate, key, module, key);
    }
    ExpectEq("a registered uninstantiated root is linked and evaluated",
             Load("/uninstantiated.mjs", Strict()), "ok");
    Check(loader::FindRegisteredModule(isolate, Key("/uninstantiated.mjs")) ==
              module,
          "the registered instance is the one used");
    ExpectEq("its namespace", Run("__last.v"), "u");

    Instantiated("/sync.mjs");
    ExpectEq("a registered instantiated root is evaluated",
             Load("/sync.mjs", Strict()), "ok");
    ExpectEq("its value", Run("__last.v"), "1");

    // An errored module stays registered when evaluated outside the loader.
    const std::string key = Key("/errored.mjs");
    fake_platform::SetFile(key, "throw new Error('first');", "1");
    v8::Local<v8::Module> errored = Instantiated("/errored.mjs");
    {
      v8::TryCatch tryCatch(isolate);
      (void)errored->Evaluate(context);
    }
    Check(StatusOf("/errored.mjs") == v8::Module::kErrored, "errored");
    fake_platform::SetFile(key, "export const v = 'second';", "2");
    ExpectEq("an errored root is evicted and loaded again",
             Load("/errored.mjs", Strict()), "ok");
    ExpectEq("from its current source", Run("__last.v"), "second");
  });

  // Q9: Node's ERR_REQUIRE_CYCLE_MODULE.
  WithRuntime([] {
    ExpectEq("a load of a root evaluating further up the stack",
             Load("/self-load.mjs", Pumping(5)), "ok");
    ExpectEq("throws ERR_REQUIRE_CYCLE_MODULE", Run("selfLoad"),
             "ERR_REQUIRE_CYCLE_MODULE Cannot require() ES Module " +
                 Key("/self-load.mjs") + " in a cycle.");
    ExpectEq("a require cycle through a static import",
             Load("/cycle-a.mjs", Strict(), true), "ok");
    ExpectEq("throws it under kAsync too", Run("cycleRequire"),
             "ERR_REQUIRE_CYCLE_MODULE Cannot require() ES Module " +
                 Key("/cycle-a.mjs") + " in a cycle.");
  });

  // Q8: a pumping load waits for a top-level await import() started.
  WithRuntime([] {
    Run("globalThis.imported = import('./released.mjs')");
    Pump(50);
    Check(StatusOf("/released.mjs") == v8::Module::kEvaluated,
          "import() left the top-level await pending");
    ExpectPrefix(
        "strict refuses the pending graph", Load("/released.mjs", Strict()),
        "JsError require() cannot load ES module '" + Key("/released.mjs") +
            "': the module graph contains top-level await.");
    ExpectEq("kAsync returns its namespace",
             Load("/released.mjs", Options{Policy::kAsync}), "ok");
    Run("__v8task(() => release('released'))");
    ExpectEq("a pumping load waits for it", Load("/released.mjs", Pumping(5)),
             "ok");
    ExpectEq("and sees its value", Run("__last.v"), "released");
    Run("imported.then(ns => globalThis.importedNs = ns)");
    Pump(20);
    ExpectEq("one instance for import() and the load",
             Run("importedNs === __last"), "true");
  });

  WithRuntime([] {
    Check(Load("/shared-a.mjs", Strict(), true) == "ok", "require first");
    Run("globalThis.requiredA = __last;"
        " import('./shared-a.mjs').then(ns => globalThis.importedA = ns)");
    Pump(20);
    ExpectEq("require then import share one instance",
             Run("importedA === requiredA"), "true");

    Run("import('./shared-b.mjs').then(ns => globalThis.importedB = ns)");
    Pump(20);
    Check(Require("/shared-b.mjs", Strict()) == "ok", "require after import");
    ExpectEq("import then require share one instance",
             Run("importedB === __last"), "true");
  });

  WithRuntime([] {
    ExpectPrefix("a link failure throws", Load("/link-fail.mjs", Strict()),
                 "JsError Cannot instantiate module " + Key("/link-fail.mjs"));
    Check(!Registered("/link-fail.mjs"), "a link failure evicts the root");
    ExpectPrefix("a syntax error throws", Load("/syntax.mjs", Strict()),
                 "JsError Cannot compile ES module " + Key("/syntax.mjs"));
    ExpectEq("a missing file throws", Load("/missing.mjs", Strict()),
             "JsError Cannot find module " + Key("/missing.mjs") +
                 " | Error: Cannot find module " + Key("/missing.mjs"));
  });

  WithRuntime([] {
    ExpectEq("an http root loads", Load("http://h.test/plain.mjs", Strict()),
             "ok");
    ExpectEq("with its graph", Run("__last.default"), "3");
    Check(loader::IsModuleRegistered(g_rt->isolate, "http://h.test/plain.mjs"),
          "keyed by its URL");
    const std::string missing = Load("http://h.test/missing.mjs", Strict());
    ExpectPrefix("an http failure throws", missing,
                 "JsError Cannot load ES module http://h.test/missing.mjs");
    Check(missing.find("status=404") != std::string::npos,
          "carrying the loader's reason", missing);
    ExpectPrefix("an http compile failure throws",
                 Load("http://h.test/syntax.mjs", Strict()),
                 "JsError Cannot load ES module http://h.test/syntax.mjs");
  });

  WithRuntime([] {
    Check(Require("/shape-named.mjs", Strict()) == "ok", "require named");
    ExpectEq("no default: the namespace",
             Run("Object.prototype.toString.call(__last) + __last.a"),
             "[object Module]1");
    Check(Require("/shape-esmodule.mjs", Strict()) == "ok", "require esm");
    ExpectEq("__esModule: the namespace",
             Run("Object.keys(__last).join() + ' ' + __last.default"),
             "__esModule,default 5");
    Check(Require("/shape-default.mjs", Strict()) == "ok", "require default");
    ExpectEq("a default: the facade",
             Run("[__last.__esModule, __last.default, __last.b].join()"),
             "true,5,2");
    Check(Require("/shape-module-exports.mjs", Strict()) == "ok",
          "require module.exports");
    ExpectEq("'module.exports': that value", Run("JSON.stringify(__last)"),
             "{\"k\":1}");
    ExpectEq("absent from the registry",
             Require("/shape-evicts-itself.mjs", Strict()),
             "JsError require() cannot build the exports facade for " +
                 Key("/shape-evicts-itself.mjs") +
                 ": the module evaluated but is absent from the registry under "
                 "its canonical key | Error: require() cannot build the "
                 "exports facade for " +
                 Key("/shape-evicts-itself.mjs") +
                 ": the module evaluated but is absent from the registry under "
                 "its canonical key");
  });

  WithRuntime([] {
    loader::Quiesce(g_rt->isolate);
    ExpectEq("after Quiesce", Load("/sync.mjs", Strict()),
             "JsError The module loader is shutting down | Error: The module "
             "loader is shutting down");
  });
}

// --- 7.3 Boot ---------------------------------------------------------------

void BootCases() {
  WithRuntime([] {
    ExpectEq("a synchronous entry settles",
             Boot("/main-sync.mjs", StrictBoot()), "settled");
    ExpectEq("and ran", Run("mainRan"), "1");
    ExpectEq("timers run during boot", Boot("/main-timer.mjs", StrictBoot()),
             "settled");
    ExpectEq("the timer's continuation ran", Run("mainTimer"), "1");
  });

  WithRuntime([] {
    ExpectEq(
        "a rejection at the first poll", Boot("/main-throws.mjs", StrictBoot()),
        "JsError Module evaluation promise rejected: " +
            Key("/main-throws.mjs") + " — main boom | RangeError: main boom");
    Check(!Registered("/main-throws.mjs"), "a rejected entry is evicted");
    ExpectEq("a later rejection is observed",
             Boot("/main-late-reject.mjs", StrictBoot()),
             "JsError Module evaluation promise rejected: " +
                 Key("/main-late-reject.mjs") +
                 " — late main | TypeError: late main");
    ExpectEq("a rejection outranks a hand-off",
             Boot("/main-handoff-throws.mjs", HandOffWhenAsked()),
             "JsError Module evaluation promise rejected: " +
                 Key("/main-handoff-throws.mjs") + " — first | Error: first");
    Pump(20);
    Check(g_unhandled.empty(), "a boot rejection is not also unhandled");
  });

  WithRuntime([] {
    ExpectEq(
        "the deadline", Boot("/main-forever.mjs", StrictBoot(0.1)),
        "JsError The main entry module '" + Key("/main-forever.mjs") +
            "' never settled within 0.1s | Error: The main entry module '" +
            Key("/main-forever.mjs") + "' never settled within 0.1s");
    Check(!Registered("/main-forever.mjs"), "a timed-out entry is evicted");
  });

  WithRuntime([] {
    Run("import('./released-runs.mjs')");
    Pump(20);
    ExpectPrefix("the deadline on an entry an import() started",
                 Boot("/released-runs.mjs", StrictBoot(0.1)),
                 "JsError The main entry module '" + Key("/released-runs.mjs") +
                     "' never settled within 0.1s");
    Check(Registered("/released-runs.mjs"), "leaves it registered");
  });

  WithRuntime([] {
    ExpectEq("termination outranks settlement",
             Boot("/tla-settle-terminate.mjs", StrictBoot()), "Terminated");
    Check(Registered("/tla-settle-terminate.mjs"),
          "a settled entry is not evicted");
  });

  WithRuntime([] {
    g_rt->loop->RequestTermination();
    ExpectEq("termination before the boot",
             Boot("/main-sync.mjs", StrictBoot()), "Terminated");
  });

  WithRuntime([] {
    const long owners = g_rt->loop.use_count();
    v8::Global<v8::Promise> pending;
    const auto start = Clock::now();
    ExpectEq("a hand-off returns the pending entry",
             Boot("/main-handoff.mjs", HandOffWhenAsked(), &pending),
             "handed-off pending");
    const double ms =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    Check(ms < 150, "without waiting for it",
          std::to_string(static_cast<int>(ms)) + " ms");
    Check(Registered("/main-handoff.mjs"), "a handed-off entry stays");
    Check(g_rt->loop.use_count() == owners, "the boot holds no loop reference");
    ExpectEq("the boot is no longer running", Hold(StrictBoot()), "settled");
    Pump(300);
    Check(pending.Get(g_rt->isolate)->State() == v8::Promise::kFulfilled,
          "the event loop settles the handed-off entry");
    ExpectEq("its continuation ran", Run("mainHandedOff"), "1");
  });

  WithRuntime([] {
    ExpectEq("a null hand-off predicate holds until settled",
             Boot("/main-handoff.mjs", StrictBoot()), "settled");
    ExpectEq("its continuation ran", Run("mainHandedOff"), "1");
  });

  WithRuntime([] {
    ExpectEq("an import() nobody awaits holds the boot",
             Boot("/main-import.mjs", StrictBoot()), "settled");
    ExpectEq("until its module ran", Run("String(globalThis.slowRan)"), "1");
  });

  WithRuntime([] {
    Run("import('http://h.test/slow.mjs')");
    Check(loader::HasPendingGraphWork(g_rt->isolate),
          "the import() walk is running");
    ExpectEq("HoldBoot holds for graph walks", Hold(StrictBoot()), "settled");
    ExpectEq("until they ran", Run("String(globalThis.slowRan)"), "1");
  });

  WithRuntime([] {
    Run("import('http://h.test/slow.mjs')");
    g_handOff = true;
    ExpectEq("HoldBoot hands off", Hold(HandOffWhenAsked()),
             "handed-off empty");
    Run("import('http://h.test/slow.mjs?late')");
    ExpectEq("walks running past the deadline do not fail the boot",
             Hold(StrictBoot(0.05)), "settled");
    Pump(400);
  });

  WithRuntime([] {
    ExpectEq("a nested boot call", Boot("/main-reenter.mjs", StrictBoot()),
             "settled");
    ExpectEq("RunMainEntry throws", Run("reenterMain"),
             "A boot call is already running on this isolate");
    ExpectEq("HoldBoot throws", Run("reenterHold"),
             "A boot call is already running on this isolate");
  });

  WithRuntime([] {
    ExpectEq("a caught require of a throwing module",
             Require("/throws.mjs", Strict()),
             "JsError Module evaluation promise rejected: " +
                 Key("/throws.mjs") + " — eval boom | RangeError: eval boom");
    Pump(20);
    Check(g_unhandled.empty(), "is not also an unhandled rejection");
  });

  WithRuntime([] {
    v8::Isolate* isolate = g_rt->isolate;
    v8::Local<v8::Context> context = g_rt->context.Get(isolate);
    const auto entry = [&](const std::string& relOrUrl) {
      return Capture(
          [&] { return loader::RunEsModuleEntry(context, Spec(relOrUrl)); });
    };
    ExpectEq("a synchronous worker entry", entry("/sync.mjs").text, "empty");
    Outcome fast = entry("/tla-task.mjs");
    ExpectEq("a worker entry's top-level await is not pumped", fast.text,
             "promise pending");
    const auto start = Clock::now();
    Outcome parked = entry("/tla-timer.mjs");
    const double ms =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    ExpectEq("a worker entry returns its pending promise", parked.text,
             "promise pending");
    Check(ms < 100, "at once", std::to_string(static_cast<int>(ms)) + " ms");
    Pump(400);
    Check(fast.promise.Get(isolate)->State() == v8::Promise::kFulfilled &&
              parked.promise.Get(isolate)->State() == v8::Promise::kFulfilled,
          "the event loop settles both");
    ExpectEq("a worker entry that throws before its first await",
             entry("/throws.mjs").text,
             "JsError Module evaluation promise rejected: " +
                 Key("/throws.mjs") + " — eval boom | RangeError: eval boom");
    Check(!Registered("/throws.mjs"), "is evicted");
    ExpectEq("a worker entry whose top-level await rejects through microtasks",
             entry("/tla-micro-reject.mjs").text,
             "JsError Module evaluation promise rejected: " +
                 Key("/tla-micro-reject.mjs") +
                 " — micro boom | TypeError: micro boom");
    ExpectEq("an http worker entry", entry("http://h.test/plain.mjs").text,
             "empty");
  });
}

// --- Ownership, termination and deadlines ----------------------------------

double MsSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

std::string Ms(double ms) {
  return std::to_string(static_cast<int>(ms)) + " ms";
}

void OwnershipCases() {
  // A pumping load of a module whose top-level await waits on an import()
  // walk already in flight.
  for (const bool platformWork : {false, true}) {
    WithRuntime([platformWork] {
      Run("import('./awaits-import.mjs')");
      Check(loader::HasPendingGraphWork(g_rt->isolate), "a walk is in flight");
      const auto start = Clock::now();
      ExpectEq(std::string("a pumping load waits for the walk it awaits") +
                   (platformWork ? " (platform work)" : ""),
               Load("/awaits-import.mjs", Pumping(2, true, platformWork)),
               "ok");
      Check(MsSince(start) < 1000, "not the deadline", Ms(MsSince(start)));
    });
  }

  // A deadline or termination does not drop an evaluation another call
  // started.
  WithRuntime([] {
    Run("globalThis.first = import('./released-runs.mjs');"
        " first.then(ns => globalThis.firstNs = ns)");
    Pump(50);
    ExpectEq("a pumping load past its deadline",
             Load("/released-runs.mjs", Pumping(0.05)),
             "JsError Top-level await timed out for ES module " +
                 Key("/released-runs.mjs") +
                 " | Error: Top-level await timed out for ES module " +
                 Key("/released-runs.mjs"));
    Check(Registered("/released-runs.mjs"),
          "keeps an evaluation import() started");
    Run("__v8task(() => __requestTermination())");
    ExpectEq("a pumping load cut short by termination",
             Load("/released-runs.mjs", Pumping(2)), "Terminated");
    Check(Registered("/released-runs.mjs"), "keeps it too");
    g_rt->isolate->CancelTerminateExecution();
  });
  WithRuntime([] {
    Run("import('./released-runs.mjs').then(ns => globalThis.firstNs = ns)");
    Pump(50);
    (void)Load("/released-runs.mjs", Pumping(0.05));
    Run("releaseRuns('x');"
        " import('./released-runs.mjs').then(ns => globalThis.secondNs = ns)");
    Pump(50);
    ExpectEq("the next import() gets the same instance",
             Run("[firstNs === secondNs, releasedRuns].join()"), "true,1");
  });

  // An evaluated graph that already settled is not refused from a microtask.
  WithRuntime([] {
    Check(Load("/tla-task.mjs", Pumping(5)) == "ok", "first load");
    Run("globalThis.again = 'none'; Promise.resolve().then(() => {"
        " try { __load('/tla-task.mjs', 1); again = 'ok'; }"
        " catch (e) { again = 'threw ' + e.message; } }); 0");
    g_rt->isolate->PerformMicrotaskCheckpoint();
    ExpectEq("a pumping load from a microtask of a settled graph", Run("again"),
             "ok");
  });
  WithRuntime([] {
    Run("import('./tla-task.mjs').then(() => {"
        " try { __load('/tla-task.mjs', 1); globalThis.afterImport = 'ok'; }"
        " catch (e) { globalThis.afterImport = 'threw ' + e.message; } })");
    Pump(100);
    ExpectEq("a pumping load inside import().then",
             Run("String(globalThis.afterImport)"), "ok");
  });

  // Termination outranks settlement where nothing pumps.
  const std::pair<const char*, std::function<std::string()>> terminating[] = {
      {"strict, the body completes",
       [] { return Evaluate("/reqterm-sync.mjs", Strict()).text; }},
      {"strict, the body throws",
       [] { return Evaluate("/reqterm-throw.mjs", Strict()).text; }},
      {"kAsync",
       [] {
         return Evaluate("/reqterm-sync.mjs", Options{Policy::kAsync}).text;
       }},
      {"a worker entry that completes",
       [] {
         return Capture([] {
                  return loader::RunEsModuleEntry(
                      g_rt->context.Get(g_rt->isolate),
                      Spec("/reqterm-sync.mjs"));
                })
             .text;
       }},
      {"a worker entry that awaits",
       [] {
         return Capture([] {
                  return loader::RunEsModuleEntry(
                      g_rt->context.Get(g_rt->isolate),
                      Spec("/reqterm-tla.mjs"));
                })
             .text;
       }},
      {"a worker entry that throws",
       [] {
         return Capture([] {
                  return loader::RunEsModuleEntry(
                      g_rt->context.Get(g_rt->isolate),
                      Spec("/reqterm-throw.mjs"));
                })
             .text;
       }},
  };
  for (const auto& [name, call] : terminating) {
    WithRuntime([&] {
      ExpectEq(std::string("termination requested by the body: ") + name,
               call(), "Terminated");
    });
  }
  WithRuntime([] {
    Instantiated("/counted.mjs");
    Run("globalThis.countedRuns = 0");
    g_rt->loop->RequestTermination();
    ExpectEq("a registered root on a terminating isolate",
             Load("/counted.mjs", Strict()), "Terminated");
    g_rt->isolate->CancelTerminateExecution();
    ExpectEq("is not evaluated", Run("countedRuns"), "0");
  });

  // Eviction drops the instance the call saw, not whatever holds the key.
  WithRuntime([] {
    Run("import('./swap.mjs').catch(() => {})");
    Pump(20);
    Run("__v8task(() => { __evict('/swap.mjs'); const old = swapReject;"
        " import('./swap.mjs').catch(() => {});"
        " __v8task(() => old(new Error('old instance'))); })");
    ExpectPrefix(
        "a rejection of a replaced instance", Load("/swap.mjs", Pumping(2)),
        "JsError Module evaluation promise rejected: " + Key("/swap.mjs") +
            " — old instance");
    ExpectEq("ran twice", Run("swapRuns"), "2");
    Check(Registered("/swap.mjs"), "leaves the new instance registered");
  });

  // A require of a module still evaluating reads no binding.
  WithRuntime([] {
    ExpectEq("require under kAsync of a pending default export",
             Require("/tdz-default.mjs", Options{Policy::kAsync}), "ok");
    ExpectEq("gives the namespace",
             Run("Object.prototype.toString.call(__last)"), "[object Module]");
    ExpectEq("require past a kReturnPending deadline",
             Require("/tdz-default.mjs", Pumping(0.05, false)), "ok");
    Run("tdzRelease()");
    Pump(20);
    ExpectEq("once settled, the facade",
             Require("/tdz-default.mjs", Pumping(1)), "ok");
    ExpectEq("with __esModule", Run("[__last.__esModule, __last.default]"),
             "true,7");
  });

  // A rejection the core throws is never reported as unhandled first.
  WithRuntime([] {
    g_noHandlerEvents = 0;
    (void)Evaluate("/tla-timer-reject.mjs", Pumping(5, true, true));
    Check(g_noHandlerEvents == 0, "a pumped late rejection",
          std::to_string(g_noHandlerEvents) + " no-handler events");
    g_noHandlerEvents = 0;
    (void)Boot("/main-late-reject.mjs", StrictBoot());
    Check(g_noHandlerEvents == 0, "a boot late rejection",
          std::to_string(g_noHandlerEvents) + " no-handler events");
  });

  // One deadline across the walk and the settle: the fetch takes 150 ms and
  // the top-level await 250 ms.
  WithRuntime([] {
    ExpectPrefix("a pumping load's walk and settle share its deadline",
                 Load("http://h.test/slow-tla.mjs", Pumping(0.3, true, true)),
                 "JsError Top-level await timed out for ES module "
                 "http://h.test/slow-tla.mjs");
  });
  WithRuntime([] {
    ExpectPrefix("a boot's walk and hold share its deadline",
                 Boot("http://h.test/slow-tla.mjs", StrictBoot(0.3)),
                 "JsError The main entry module 'http://h.test/slow-tla.mjs' "
                 "never settled within 0.3s");
  });
  WithRuntime([] {
    ExpectEq("and settle inside it",
             Boot("http://h.test/slow-tla.mjs", StrictBoot(2)), "settled");
  });

  // A pumping load of a module below another graph's root.
  WithRuntime([] {
    Run("import('./dep-top.mjs').then(ns => globalThis.top = ns)");
    Pump(20);
    Run("__v8task(() => depRelease('D'))");
    ExpectEq("a synchronous module above a pending top-level await",
             Load("/dep-mid.mjs", Pumping(2)), "ok");
    ExpectEq("its value", Run("__last.m"), "D!");
  });
  WithRuntime([] {
    Run("import('./dep-top.mjs').then(ns => globalThis.top = ns)");
    Pump(20);
    Run("__v8task(() => depRelease('D'))");
    ExpectEq("the pending module itself", Load("/dep-tla.mjs", Pumping(2)),
             "ok");
    ExpectEq("its value", Run("__last.d"), "D");
    Pump(20);
    ExpectEq("the graph above settles", Run("top.t"), "D!");
  });

  WithRuntime([] {
    ExpectEq("a strict require cycle",
             Load("/strict-cycle-a.mjs", Strict(), true), "ok");
    ExpectEq("throws ERR_REQUIRE_CYCLE_MODULE", Run("strictCycle"),
             "ERR_REQUIRE_CYCLE_MODULE Cannot require() ES Module " +
                 Key("/strict-cycle-a.mjs") + " in a cycle.");
  });
}

void BootEdgeCases() {
  {
    std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
    g_rt = rt.get();
    {
      v8::Locker locker(rt->isolate);
      v8::Isolate::Scope isolateScope(rt->isolate);
      InstallNatives();
    }
    std::string text;
    std::thread other([&] {
      v8::Locker locker(rt->isolate);
      v8::Isolate::Scope isolateScope(rt->isolate);
      v8::HandleScope handleScope(rt->isolate);
      v8::Context::Scope contextScope(rt->context.Get(rt->isolate));
      text = Boot("/main-timer.mjs", StrictBoot(5));
    });
    other.join();
    ExpectEq("a boot off the home thread", text,
             "JsError The main entry module '" + Key("/main-timer.mjs") +
                 "' is still evaluating, and a boot off the event loop's home "
                 "thread cannot wait for it | Error: The main entry module '" +
                 Key("/main-timer.mjs") +
                 "' is still evaluating, and a boot off the event loop's home "
                 "thread cannot wait for it");
    g_rt = nullptr;
    v8host::DestroyRuntime(std::move(rt));
  }

  WithRuntime([] {
    loader::Quiesce(g_rt->isolate);
    const std::string closing =
        "JsError The module loader is shutting down | Error: The module "
        "loader is shutting down";
    ExpectEq("HoldBoot after Quiesce", Hold(StrictBoot()), closing);
    ExpectEq("RunMainEntry after Quiesce", Boot("/main-sync.mjs", StrictBoot()),
             closing);
  });

  WithRuntime([] {
    ExpectEq("termination with the entry pending",
             Boot("/main-term-pending.mjs", StrictBoot()), "Terminated");
    Check(!Registered("/main-term-pending.mjs"), "evicts the entry");
  });

  WithRuntime([] {
    ExpectEq("an http main entry",
             Boot("http://h.test/plain.mjs", StrictBoot()), "settled");
    ExpectPrefix("an http main entry that is missing",
                 Boot("http://h.test/missing.mjs", StrictBoot()),
                 "JsError Cannot load ES module http://h.test/missing.mjs");
  });

  const std::string closing =
      "JsError The module loader is shutting down | Error: The module loader "
      "is shutting down";
  WithRuntime([&] {
    const auto start = Clock::now();
    ExpectEq("Quiesce inside the boot hold, entry pending",
             Boot("/main-quiesce.mjs", StrictBoot(2)), closing);
    Check(MsSince(start) < 1000, "ends the hold", Ms(MsSince(start)));
  });
  WithRuntime([] {
    const auto start = Clock::now();
    ExpectEq("Quiesce inside the boot hold, a walk running",
             Boot("/main-quiesce-walk.mjs", StrictBoot(2)), "settled");
    Check(MsSince(start) < 1000, "ends the hold", Ms(MsSince(start)));
  });
  WithRuntime([&] {
    const auto start = Clock::now();
    ExpectEq("Quiesce inside a pumping load",
             Load("/tla-quiesce.mjs", Pumping(2)), closing);
    Check(MsSince(start) < 1000, "ends the wait", Ms(MsSince(start)));
  });
}

void RunMode(const Mode& mode) {
  g_mode = mode;
  LoaderConfig& config = fake_platform::MutableLoaderConfig();
  config = LoaderConfig();
  config.appRoot = mode.root;
  if (std::string(mode.name) == "ios") {
    config.virtualFileRoots = {"/app"};
    config.appRootOrigin = "file:///app";
    config.legacyOrigins = true;
  } else if (std::string(mode.name) == "android") {
    config.appRootOrigin = "file://" + mode.root;
    config.legacyOrigins = true;
    config.virtualFileRoots = {"/app", "/android_asset/app"};
  } else {
    config.virtualFileRoots = {"/app"};
  }
  WriteFiles();
  EvaluateCases();
  LoadCases();
  BootCases();
  OwnershipCases();
  BootEdgeCases();
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  const std::string which = argc > 1 ? argv[1] : "all";
  g_verbose = argc > 2 && std::string(argv[2]) == "-v";
  v8host::InitializeV8("");
  ServeHttp();
  const Mode modes[] = {
      {"default", "/app"},
      {"ios", "/base/app"},
      {"android", "/data/user/0/pkg/files/app"},
  };
  for (const Mode& mode : modes) {
    if (which == "all" || which == mode.name) {
      RunMode(mode);
    }
  }
  return v8host::Finish();
}
