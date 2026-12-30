// The C call core against real V8, libffi and a real library: runs
// tests/native/calls.js, then what JS can't observe.
#include <dlfcn.h>
#include <v8.h>

#include <cstdio>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>

#include "V8Host.h"
#include "native/calls.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/native/Interop.h"
#include "ns/native/Library.h"

using namespace nativescript::common;
using v8host::HostRuntime;

namespace nativescript::common::platform {

void* LoadNativeLibrary(const std::string& name, std::string* error) {
  if (name != "libcalls.so") {
    *error = "not found";
    return nullptr;
  }
  void* handle = dlopen(NS_TEST_CALLS_LIBRARY, RTLD_NOW);
  if (handle == nullptr) {
    *error = dlerror();
  }
  return handle;
}

}  // namespace nativescript::common::platform

namespace {

#if defined(__aarch64__)
const std::string kMetadata = NS_TEST_FIXTURES "/calls-arm64-v8a.bin";
#elif defined(__arm__)
const std::string kMetadata = NS_TEST_FIXTURES "/calls-armeabi-v7a.bin";
#elif defined(__x86_64__)
const std::string kMetadata = NS_TEST_FIXTURES "/calls-x86_64.bin";
#elif defined(__i386__)
const std::string kMetadata = NS_TEST_FIXTURES "/calls-x86.bin";
#endif

int uncaught = 0;

std::string ReadFile(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  std::stringstream content;
  content << file.rdbuf();
  return content.str();
}

native::Library* OpenCalls(v8::Isolate* isolate) {
  return native::OpenLibrary(isolate, kMetadata, "android/calls");
}

// A stand-in for ns:native's resolve(), for a name that is absent.
void Resolve(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  const std::string name = ToString(isolate, info[0]);
  const native::Member member =
      native::GetMember(isolate->GetCurrentContext(), OpenCalls(isolate), name);
  JsError("'" + name + "' " + member.reason).ThrowToV8(isolate);
}

// A stand-in for a runtime's namespace object.
v8::Intercepted GetName(v8::Local<v8::Name> name,
                        const v8::PropertyCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  if (!name->IsString()) {
    return v8::Intercepted::kNo;
  }
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  // Constant members.
  auto known = info.Data().As<v8::Object>();
  if (known->HasOwnProperty(context, name).FromJust()) {
    info.GetReturnValue().Set(known->Get(context, name).ToLocalChecked());
    return v8::Intercepted::kYes;
  }
  try {
    const std::string text = ToString(isolate, name);
    native::Member member =
        native::GetMember(context, OpenCalls(isolate), text);
    switch (member.status) {
      case native::MemberStatus::kFound:
        if (member.isConstant) {
          known->CreateDataProperty(context, name, member.value).Check();
        }
        info.GetReturnValue().Set(member.value);
        break;
      default:
        return v8::Intercepted::kNo;
    }
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  }
  return v8::Intercepted::kYes;
}

v8::Local<v8::Object> NewNamespace(v8::Isolate* isolate,
                                   v8::Local<v8::Context> context) {
  v8::Local<v8::ObjectTemplate> result = v8::ObjectTemplate::New(isolate);
  result->SetHandler(v8::NamedPropertyHandlerConfiguration(
      GetName, nullptr, nullptr, nullptr, nullptr,
      v8::Object::New(isolate, v8::Null(isolate), nullptr, nullptr, 0),
      v8::PropertyHandlerFlags::kNonMasking));
  return result->NewInstance(context).ToLocalChecked();
}

v8::MaybeLocal<v8::Value> Evaluate(v8::Isolate* isolate,
                                   v8::Local<v8::Context> context,
                                   const std::string& source) {
  v8::Local<v8::Script> script;
  if (!v8::Script::Compile(context, ToV8String(isolate, source))
           .ToLocal(&script)) {
    return {};
  }
  return script->Run(context);
}

// `lib`, `interop` and `resolve` as globals.
void InstallGlobals(v8::Isolate* isolate, v8::Local<v8::Context> context) {
  v8::Local<v8::Object> interop = v8::Object::New(isolate);
  V8HOST_CHECK(native::InstallInterop(context, interop), "InstallInterop");
  context->Global()
      ->Set(context, ToV8String(isolate, "interop"), interop)
      .Check();
  context->Global()
      ->Set(context, ToV8String(isolate, "lib"), NewNamespace(isolate, context))
      .Check();
  context->Global()
      ->Set(context, ToV8String(isolate, "resolve"),
            v8::Function::New(context, Resolve).ToLocalChecked())
      .Check();
  V8HOST_CHECK(
      native::OpenLibrary(isolate, kMetadata, "android/fixture") == nullptr,
      "another module's file");
  V8HOST_CHECK(
      native::OpenLibrary(isolate, kMetadata + "x", "android/calls") == nullptr,
      "no file");
}

// Answers with a promise of the failures.
constexpr char kRunner[] = R"((async function (makeCases) {
  const failures = [];
  let where;
  const show = (v) => typeof v === "bigint" ? v + "n" : String(v);
  const fail = (what) => failures.push(where + ": " + what + "\n" + new Error().stack.split("\n").slice(3, 5).join("\n"));
  const t = {
    gc,
    resolve,
    equal(actual, expected) {
      if (!Object.is(actual, expected)) fail("expected " + show(expected) + ", got " + show(actual));
    },
    throws(body, type, pattern) {
      let result;
      try {
        result = body();
      } catch (e) {
        if (type === undefined ? e !== undefined : !(e instanceof type) || (pattern && !pattern.test(e.message))) fail("threw " + (e && e.stack));
        return;
      }
      fail("did not throw, returned " + show(result));
    },
  };
  const cases = makeCases(lib, interop, t);
  for (where of Object.keys(cases)) {
    try {
      await cases[where]();
    } catch (e) {
      fail("threw " + (e && e.stack));
    }
  }
  return Object.keys(cases).length + " cases, " + failures.length + " failures" + failures.map((f) => "\n" + f).join("");
}))";

void WithRuntime(
    const std::function<void(HostRuntime&, v8::Local<v8::Context>)>& body) {
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    v8::HandleScope scope(rt->isolate);
    v8::Local<v8::Context> context = rt->context.Get(rt->isolate);
    v8::Context::Scope contextScope(context);
    InstallGlobals(rt->isolate, context);
    body(*rt, context);
  }
  v8host::DestroyRuntime(std::move(rt));
}

void RunCases() {
  WithRuntime([](HostRuntime& rt, v8::Local<v8::Context> context) {
    v8::Isolate* isolate = rt.isolate;
    v8::TryCatch tc(isolate);
    v8::Local<v8::Value> runner;
    v8::Local<v8::Value> cases;
    v8::Local<v8::Value> promise;
    if (!Evaluate(isolate, context, kRunner).ToLocal(&runner) ||
        !Evaluate(isolate, context,
                  "var module = {};" + ReadFile(NS_TEST_FIXTURES "/calls.js"))
             .ToLocal(&cases) ||
        !runner.As<v8::Function>()
             ->Call(context, v8::Undefined(isolate), 1, &cases)
             .ToLocal(&promise)) {
      V8HOST_CHECK(false, ToString(isolate, tc.Exception()).c_str());
      return;
    }
    auto result = promise.As<v8::Promise>();
    for (int i = 0; i < 1000 && result->State() == v8::Promise::kPending; i++) {
      isolate->PerformMicrotaskCheckpoint();
      rt.loop->Turn();
      if (result->State() == v8::Promise::kPending) {
        rt.loop->WaitForWork(5);
      }
    }
    if (result->State() == v8::Promise::kPending) {
      V8HOST_CHECK(false, "the cases did not finish");
      return;
    }
    const std::string summary = ToString(isolate, result->Result());
    std::printf("%s\n", summary.c_str());
    V8HOST_CHECK(summary.find(" 0 failures") != std::string::npos, "calls.js");
  });
}

// Native code with no JS under it calls a function that throws: the runtime
// hears of it.
void RunUncaught() {
  WithRuntime([](HostRuntime& rt, v8::Local<v8::Context> context) {
    v8::Isolate* isolate = rt.isolate;
    isolate->AddMessageListener(
        [](v8::Local<v8::Message>, v8::Local<v8::Value>) { uncaught++; });
    V8HOST_CHECK(!Evaluate(isolate, context,
                           "globalThis.listener = new "
                           "interop.FunctionReference((event) => { if (event "
                           "=== 1) throw new Error('uncaught'); });"
                           "globalThis.operation = new "
                           "interop.FunctionReference(() => 'text');"
                           "lib.set_listener(listener);"
                           "try { lib.apply(operation, 1, 1); } catch {}"
                           "globalThis.code = "
                           "interop.handleof(operation).toBigInt();")
                      .IsEmpty(),
                 "setup");
    bool lossless = false;
    auto operation = reinterpret_cast<int (*)(int, int)>(
        static_cast<uintptr_t>(Evaluate(isolate, context, "code")
                                   .ToLocalChecked()
                                   .As<v8::BigInt>()
                                   ->Uint64Value(&lossless)));
    void* library = dlopen(NS_TEST_CALLS_LIBRARY, RTLD_NOW);
    auto fire = reinterpret_cast<void (*)(int)>(dlsym(library, "fire"));
    fire(0);
    V8HOST_CHECK(uncaught == 0, "nothing thrown");
    fire(1);
    V8HOST_CHECK(uncaught == 1, "an uncaught error is reported once");
    V8HOST_CHECK(operation(1, 2) == 0, "a result that can't convert is 0");
    V8HOST_CHECK(uncaught == 2, "and is reported");
    V8HOST_CHECK(!isolate->HasPendingException(), "nothing is left pending");
    // As from a run loop: on the runtime's thread, with no isolate entered.
    isolate->Exit();
    {
      v8::Unlocker unlocker(isolate);
      fire(1);
    }
    isolate->Enter();
    V8HOST_CHECK(uncaught == 3, "the callback enters the isolate itself");
  });
  // The library still has the listener of a runtime that is gone.
  void* library = dlopen(NS_TEST_CALLS_LIBRARY, RTLD_NOW);
  auto fire = reinterpret_cast<void (*)(int)>(dlsym(library, "fire"));
  fire(1);
  std::thread(fire, 1).join();
  V8HOST_CHECK(uncaught == 3, "a call after teardown runs nothing");
}

// The isolate is terminated in a function that native code called.
void RunTerminated() {
  WithRuntime([](HostRuntime& rt, v8::Local<v8::Context> context) {
    v8::Isolate* isolate = rt.isolate;
    v8::TryCatch tc(isolate);
    context->Global()
        ->Set(context, ToV8String(isolate, "terminate"),
              v8::Function::New(
                  context,
                  [](const v8::FunctionCallbackInfo<v8::Value>& info) {
                    info.GetIsolate()->TerminateExecution();
                  })
                  .ToLocalChecked())
        .Check();
    V8HOST_CHECK(
        Evaluate(isolate, context,
                 "globalThis.ran = 0;"
                 "try { lib.each(new Int32Array(3), 3, () => { ran++; "
                 "terminate(); for (;;) {} }, null); } catch { ran += 10; } "
                 "ran += 100;")
            .IsEmpty(),
        "the script stops");
    V8HOST_CHECK(tc.HasTerminated(), "by the termination");
    isolate->CancelTerminateExecution();
    tc.Reset();
    V8HOST_CHECK(Evaluate(isolate, context, "ran")
                         .ToLocalChecked()
                         ->Int32Value(context)
                         .FromJust() == 1,
                 "no JS ran after it");
  });
}

// Two isolates on two threads share the library and nothing else.
void RunWorkers() {
  std::thread first(RunCases);
  first.join();
  RunCases();
}

}  // namespace

int main() {
  v8host::InitializeV8("--jitless --expose-gc");
  RunCases();
  RunUncaught();
  RunTerminated();
  RunWorkers();
  return v8host::Finish();
}
