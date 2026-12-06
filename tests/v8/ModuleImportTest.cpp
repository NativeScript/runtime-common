// import(), static import and JSON modules against real V8, under the
// default configuration and under the iOS and Android configurations.
//
// Usage: ModuleImportTest [default|ios|android|code-cache|all] [-v]
//        ModuleImportTest bench [imports per sample]
// `bench` is never part of `all`: it times import() of a module that has
// evaluated already, under the Android configuration.
#include <unistd.h>
#include <v8.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "FakePlatform.h"
#include "V8Host.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/http/ModuleTransport.h"
#include "ns/loader/CodeCache.h"
#include "ns/loader/CommonJs.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleImport.h"
#include "ns/loader/ModuleRegistry.h"
#include "ns/loader/NsModuleBinding.h"
#include "ns/loader/RequireEsm.h"

using namespace nativescript::common;
using v8host::Clock;
using v8host::HostRuntime;

namespace {

struct Mode {
  const char* name;
  std::string root;
  // How a file under the app root appears in a JSON parse error.
  std::string jsonUrlPrefix;
};

HostRuntime* g_rt = nullptr;
Mode g_mode;
bool g_verbose = false;

std::string Run(const std::string& code) {
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  v8::Context::Scope contextScope(context);
  v8::TryCatch tryCatch(isolate);
  const std::string origin = loader::ModuleOrigin(
      g_mode.root + "/entry.js", "", loader::LoaderConfigFor(isolate));
  v8::ScriptOrigin scriptOrigin(ToV8String(isolate, origin));
  v8::Local<v8::Script> script;
  if (!v8::Script::Compile(context, ToV8String(isolate, code), &scriptOrigin)
           .ToLocal(&script)) {
    return "COMPILE FAIL " + ToString(isolate, tryCatch.Exception());
  }
  v8::Local<v8::Value> result;
  if (!script->Run(context).ToLocal(&result)) {
    return "THROW " + ToString(isolate, tryCatch.Exception());
  }
  return ToString(isolate, result);
}

void Pump(int ms) {
  const auto until = Clock::now() + std::chrono::milliseconds(ms);
  while (Clock::now() < until) {
    g_rt->loop->Turn();
    g_rt->isolate->PerformMicrotaskCheckpoint();
    if (Run("globalThis.__done === true") == "true") {
      return;
    }
    g_rt->loop->WaitForWork(1);
  }
}

// Awaits `expr` in an async function and reports "OK <value>" or
// "REJECT <constructor name>: <message>".
std::string Settle(const std::string& expr, int ms = 2000) {
  Run("globalThis.__done = false; globalThis.__out = 'PENDING';");
  Run("(async () => { try { const r = await (" + expr +
      "); __out = 'OK ' + (typeof r === 'string' ? r : JSON.stringify(r)); }"
      " catch (e) { __out = 'REJECT ' + (e && e.constructor &&"
      " e.constructor.name) + ': ' + (e && e.message); }"
      " finally { __done = true; } })(); 0");
  Pump(ms);
  return Run("__out");
}

std::string Expand(std::string text) {
  for (const auto& [from, to] :
       {std::pair<std::string, std::string>{"{json}", g_mode.jsonUrlPrefix},
        {"{root}", g_mode.root}}) {
    for (size_t at = text.find(from); at != std::string::npos;
         at = text.find(from, at + to.size())) {
      text.replace(at, from.size(), to);
    }
  }
  return text;
}

void Expect(const char* name, const std::string& expr,
            const std::string& expected, int ms = 2000) {
  const std::string actual = Settle(expr, ms);
  const std::string want = Expand(expected);
  if (g_verbose) {
    std::printf("[%s] %-48s %s\n", g_mode.name, name, actual.c_str());
  }
  if (actual != want) {
    std::fprintf(stderr, "[%s] %s\n  expected: %s\n  actual:   %s\n",
                 g_mode.name, name, want.c_str(), actual.c_str());
    V8HOST_CHECK(false, name);
  }
}

// Microtask turns from import(spec) to its settlement.
std::string TicksExpr(const char* spec) {
  return std::string(
             "(() => { let n = 0; let stop = false;"
             " const spin = () => { if (!stop && n < 100000) { n++;"
             " Promise.resolve().then(spin); } };"
             " Promise.resolve().then(spin); return import(") +
         spec + ").then(() => { stop = true; return n; }); })()";
}

std::string Ticks(const char* spec) { return Settle(TicksExpr(spec)); }

void ExpectSameTicks(const char* name, const char* a, const char* b) {
  const std::string ta = Ticks(a);
  const std::string tb = Ticks(b);
  if (ta != tb || ta.rfind("OK ", 0) != 0) {
    std::fprintf(stderr, "[%s] %s: %s took %s, %s took %s\n", g_mode.name, name,
                 a, ta.c_str(), b, tb.c_str());
    V8HOST_CHECK(false, name);
  }
}

// globalThis.__checkpoint() runs a microtask checkpoint from inside JS.
void InstallCheckpoint() {
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  v8::Context::Scope contextScope(context);
  v8::Local<v8::Function> checkpoint =
      v8::Function::New(context,
                        [](const v8::FunctionCallbackInfo<v8::Value>& info) {
                          info.GetIsolate()->PerformMicrotaskCheckpoint();
                        })
          .ToLocalChecked();
  context->Global()
      ->Set(context, ToV8String(isolate, "__checkpoint"), checkpoint)
      .Check();
}

// __facade(key): the require(esm) facade namespace of the module registered
// under `key`.
void FacadeCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const std::string key = ToString(isolate, info[0]);
  try {
    v8::Local<v8::Module> target = loader::FindRegisteredModule(isolate, key);
    if (target.IsEmpty()) {
      throw JsError("not registered: " + key);
    }
    info.GetReturnValue().Set(
        loader::GetOrCreateRequireFacade(context, target, key)
            ->GetModuleNamespace());
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  } catch (const Terminated& terminated) {
    terminated.ThrowToV8(isolate);
  }
}

// __requireFile(path): loader::RequireFile, as import of CommonJS runs it.
void RequireFileCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  try {
    info.GetReturnValue().Set(loader::RequireFile(isolate->GetCurrentContext(),
                                                  ToString(isolate, info[0])));
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  } catch (const Terminated& terminated) {
    terminated.ThrowToV8(isolate);
  }
}

void InstallFacadeFunction() {
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  context->Global()
      ->Set(context, ToV8String(isolate, "__facade"),
            v8::Function::New(context, FacadeCallback).ToLocalChecked())
      .Check();
  context->Global()
      ->Set(context, ToV8String(isolate, "__requireFile"),
            v8::Function::New(context, RequireFileCallback).ToLocalChecked())
      .Check();
}

void WriteFiles() {
  auto file = [](const char* path, const char* text) {
    fake_platform::SetFile(g_mode.root + path, text, "1");
  };
  file("/good.json", "{\"a\": 1, \"b\": [true, null]}");
  file("/comma.json", "{\"a\": 1,}");
  file("/comment.json", "// c\n{\"a\": 1}");
  file("/inject.json", "{\"a\":1};globalThis.pwned=1");
  file("/empty.json", "");
  file("/proto.json", "{\"__proto__\": {\"x\": 1}}");
  file("/bom.json", "\xEF\xBB\xBF[1,2]");
  file("/arr.json", "[1,2]");
  file("/arr-inject.json", "[1];globalThis.pwned2=1");
  file("/static-good.mjs", "import d from './good.json'; export default d.a;");
  file("/static-bad.mjs", "import d from './comma.json'; export default d;");
  file("/static-arr.mjs", "import d from './arr.json'; export default d;");
  file("/static-arr-inject.mjs",
       "import d from './arr-inject.json'; export default d;");
  file("/esm-default.mjs", "export default {\"a\": 1};");
  file("/tla.mjs", "await null; export const v = 7;");
  file("/tla-reject.mjs",
       "await Promise.reject(new TypeError('boom')); export const v = 1;");
  file("/throws.mjs", "throw new RangeError('eval boom');");
  file(
      "/self.mjs",
      "globalThis.selfImport = import('./self.mjs'); export const v = 'self';");
  file("/self-await.mjs",
       "export const v = 1; await import('./self-await.mjs');");
  file("/self-throw.mjs",
       "globalThis.selfThrow = import('./self-throw.mjs');"
       " throw new RangeError('self boom');");
  file("/self-tla.mjs",
       "globalThis.selfTlaOrder = [];"
       " globalThis.selfTla = import('./self-tla.mjs')"
       ".then(m => { selfTlaOrder.push('import ' + m.v); return m; });"
       " await null; await null; selfTlaOrder.push('body');"
       " export const v = 'tla';");
  file("/self-tla-throw.mjs",
       "globalThis.selfTlaThrow = import('./self-tla-throw.mjs');"
       " await null; throw new RangeError('tla boom');");
  file("/self-checkpoint.mjs",
       "globalThis.selfCheckpoint = import('./self-checkpoint.mjs');"
       " __checkpoint(); export const v = 'checkpoint';");
  file("/cycle-a.mjs", "import './cycle-b.mjs'; export const a = 'A';");
  file("/cycle-b.mjs",
       "globalThis.cycleImport = import('./cycle-a.mjs'); export default 1;");
  file("/cycle-await-a.mjs",
       "import './cycle-await-b.mjs'; export const a = 'A';");
  file("/cycle-await-b.mjs",
       "await import('./cycle-await-a.mjs'); export default 1;");
  file("/linkfail.mjs",
       "import { nope } from './good2.mjs'; export default nope;");
  file("/good2.mjs", "export const yes = 1;");
  file("/scoped/app/a.mjs", "export { default } from 'scoped-dep';");
  file("/scoped/app/target.mjs", "export default 'app';");
  file("/scoped/tilde/a.mjs", "export { default } from 'scoped-dep';");
  file("/scoped/tilde/target.mjs", "export default 'tilde';");
  file("/syntax.mjs", "export default (;");
  file("/empty-static.mjs", "import x from ''; export default x;");
  file("/builtin.mjs",
       "import { builtin } from 'ns:test'; export default builtin;");
  file("/badbuiltin.mjs", "import x from 'ns:nope'; export default x;");
  file("/side.mjs", "globalThis.sideRan = 1; export default 1;");
  file("/side2.mjs", "globalThis.side2Ran = 1; export default 1;");
  file("/attr-none.mjs", "import d from './good.json'; export default d.a;");
  file(
      "/attr-json.mjs",
      "import d from './good.json' with { type: 'json' }; export default d.a;");
  file("/attr-js-as-json.mjs",
       "import d from './side.mjs' with { type: 'json' }; export default d;");
  file("/attr-css.mjs",
       "import d from './good.json' with { type: 'css' }; export default d.a;");
  file("/attr-two.mjs",
       "import d from './good.json' with { foo: 'bar', type: 'json' };"
       " export default d.a;");
  file(
      "/attr-assert.mjs",
      "import d from './good.json' assert { type: 'json' }; export default d;");
  file("/reenter-root.mjs", "import 'http://h.test/reenter-m.mjs';");
  file("/attr-http.mjs",
       "import d from 'http://h.test/good.json'; export default d.a;");
  for (const char* plain : {"/plain-k.mjs", "/plain-k2.mjs", "/plain-j.mjs",
                            "/plain-s.mjs", "/plain-sj.mjs"}) {
    file(plain, "export default 3;");
  }
  file("/sub/meta.mjs", "export default import.meta;");
  file("/sub/meta-cycle.mjs",
       "import m from './meta.mjs'; export default m === import.meta;");
  file("/cjs/plain.js",
       "globalThis.cjsRuns = (globalThis.cjsRuns || 0) + 1;"
       " module.exports = { n: 1, file: __filename };");
  file("/cjs/exports.js", "exports.a = 1; exports.b = 2;");
  file("/cjs/esm.js", "export const v = 'esm'; export default 9;");
  file("/cjs/trailing-export.js",
       "const x = 4;\nfunction f() { return x; }\nexport { x, f };");
  file("/cjs/import-meta.js", "globalThis.metaType = typeof import.meta;");
  file("/cjs/import-statement.js",
       "import { yes } from '../good2.mjs'; globalThis.importedYes = yes;");
  file("/cjs/tla.js", "await null; globalThis.tlaRan = 1;");
  file("/cjs/tla-argument.js",
       "f(await Promise.resolve(2)); function f(v) { globalThis.tlaArg = v; }");
  file("/cjs/tla-condition.js", "if (await 1) { globalThis.tlaCond = 1; }");
  file("/cjs/redeclare.js",
       "const require = 5; globalThis.redeclared = require;");
  file("/cjs/redeclare-cjs.js", "var require = 6; module.exports = require;");
  file("/cjs/dynamic-import.js",
       "module.exports = () => import('../good2.mjs').then(m => m.yes);");
  file("/cjs/return.js", "module.exports = 'r'; return; throw 0;");
  file("/cjs/await-identifier.js", "var await = 3; module.exports = await;");
  file("/cjs/syntax.js", "var x = (;");
  file("/cjs/both-fail.js", "const module = 1; export default (;");
  file("/cjs/throws.js", "throw new RangeError('cjs boom');");
  file("/cjs/self.js",
       "globalThis.cjsSelfRuns = (globalThis.cjsSelfRuns || 0) + 1;"
       " globalThis.cjsSelf = import('./self.js'); module.exports = 'self';");
  file("/cjs/self-throw.js",
       "globalThis.cjsSelfThrow = import('./self-throw.js');"
       " throw new RangeError('cjs self boom');");
  file("/cjs/named.mjs", "import { a } from './exports.js'; export default a;");
  file("/cjs/static-default.mjs",
       "import d from './exports.js'; export default d.b;");
  file("/cjs/cycle-a.mjs",
       "import b from './cycle-b.js'; export const a = 'A'; export default b;");
  file("/cjs/cycle-b.js", "require('./cycle-a.mjs'); module.exports = {};");
  file("/cjs/cycle-c.js",
       "exports.early = 1; const d = require('./cycle-d.js');"
       " exports.late = d.fromC;");
  file("/cjs/cycle-d.js",
       "const c = require('./cycle-c.js'); exports.fromC = c.early;"
       " exports.sawLate = 'late' in c;");
  file("/cjs/memo-cjs.js", "module.exports = 11;");
  file("/cjs/memo-esm.js", "export default 33;  ");
  file("/cjs/types.cjs", "module.exports = 'cjs-ext';");
  file("/cjs/esm.cjs", "export default 1;");
  file("/facade-target.mjs",
       "export let n = 1; export default 'd';"
       " export function bump() { n++; }");
  file("/attr-key.mjs",
       "import d from './plain-s.mjs' with { foo: 'bar' }; export default d;");
  file("/attr-javascript.mjs",
       "import d from './plain-sj.mjs' with { type: 'javascript' };"
       " export default d;");
}

void ServeHttp() {
  http::HttpLoaderConfig config;
  config.isDebug = true;
  config.allowRemoteModules = true;
  fake_platform::SetConfig(config);
  fake_platform::Transport().SetResponder([](const http::AttemptRequest& r) {
    const std::string path = r.url.substr(r.url.find('/', 8));
    auto ok = [&](const char* type, const char* body) {
      http::AttemptOutcome outcome = fake_platform::Ok(r.url, body);
      outcome.contentType = type;
      return outcome;
    };
    if (path == "/good.json" || path == "/c.json" || path == "/t.json") {
      return ok("application/json", "{\"a\": 1}");
    }
    if (path == "/bad.json") {
      return ok("application/json", "{\"a\": 1,}");
    }
    if (path == "/imports-bad.mjs") {
      return ok("text/javascript",
                "import d from './bad.json'; export default d;");
    }
    if (path == "/plain.mjs") {
      return ok("text/javascript", "export default 3;");
    }
    if (path == "/tla.mjs") {
      return ok("text/javascript", "await null; export const v = 7;");
    }
    if (path == "/tla-reject.mjs") {
      return ok("text/javascript",
                "await Promise.reject(new TypeError('boom'));"
                " export const v = 1;");
    }
    if (path == "/throws.mjs") {
      return ok("text/javascript", "throw new RangeError('eval boom');");
    }
    if (path == "/linkfail.mjs") {
      return ok("text/javascript",
                "import { nope } from './good2.mjs'; export default nope;");
    }
    if (path == "/good2.mjs") {
      return ok("text/javascript", "export const yes = 1;");
    }
    if (path == "/syntax.mjs") {
      return ok("text/javascript", "export default (;");
    }
    if (path == "/slow.mjs") {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      return ok("text/javascript", "export const v = 1;");
    }
    if (path == "/c2.json" || path == "/c3.json") {
      return ok("application/json", "{\"a\": 2}");
    }
    if (path == "/side.mjs") {
      return ok("text/javascript", "globalThis.httpSideRan = 1;");
    }
    if (path == "/reenter-m.mjs") {
      return ok("text/javascript",
                "import './reenter-d.mjs'; await null; await null;"
                " reenterOrder.push('body'); export const m = 'M';");
    }
    if (path == "/reenter-d.mjs") {
      return ok("text/javascript",
                "globalThis.reenterOrder = [];"
                " globalThis.reenter = import('http://h.test/reenter-m.mjs')"
                ".then(n => { reenterOrder.push('import ' + n.m); });");
    }
    if (path == "/meta.mjs") {
      return ok("text/javascript", "export default import.meta;");
    }
    if (path == "/t.mjs") {
      return ok("text/javascript", "export default {\"a\": 1};");
    }
    http::AttemptOutcome outcome;
    outcome.arrived = true;
    outcome.status = 404;
    outcome.finalUrl = r.url;
    return outcome;
  });
}

void FileAndJsonCases() {
  Expect("json", "import('./good.json').then(m => m.default)",
         "OK {\"a\":1,\"b\":[true,null]}");
  Expect("json twice has one namespace",
         "Promise.all([import('./good.json'), import('./good.json')])"
         ".then(([a, b]) => a === b)",
         "OK true");
  Expect("json trailing comma", "import('./comma.json')",
         "REJECT SyntaxError: {json}comma.json: Expected double-quoted "
         "property name in JSON at position 8 (line 1 column 9)");
  Expect("json comment", "import('./comment.json')",
         "REJECT SyntaxError: {json}comment.json: Unexpected token '/', "
         "\"// c\n{\"a\": 1}\" is not valid JSON");
  Expect("json is never evaluated as JS",
         "import('./inject.json').then(m => String(globalThis.pwned))",
         "REJECT SyntaxError: {json}inject.json: Unexpected non-whitespace "
         "character after JSON at position 7 (line 1 column 8)");
  Expect("json injection did not run",
         "Promise.resolve(String(globalThis.pwned))", "OK undefined");
  Expect("json empty", "import('./empty.json')",
         "REJECT SyntaxError: {json}empty.json: Unexpected end of JSON input");
  Expect("json __proto__ is an own key",
         "import('./proto.json').then(m => [Object.getPrototypeOf(m.default)"
         " === Object.prototype, Object.keys(m.default)])",
         "OK [true,[\"__proto__\"]]");
  Expect("json BOM", "import('./bom.json').then(m => m.default)", "OK [1,2]");
  Expect("json failure is retried", "import('./comma.json')",
         "REJECT SyntaxError: {json}comma.json: Expected double-quoted "
         "property name in JSON at position 8 (line 1 column 9)");
  Expect("json namespace keys",
         "import('./good.json').then(m => Object.keys(m))", "OK [\"default\"]");
  Expect("static json", "import('./static-good.mjs').then(m => m.default)",
         "OK 1");
  Expect("static json bad", "import('./static-bad.mjs')",
         "REJECT Error: Failed to instantiate module: ./static-bad.mjs — "
         "SyntaxError: {json}comma.json: Expected double-quoted property name "
         "in JSON at position 8 (line 1 column 9)");
  Expect("static json array", "import('./static-arr.mjs').then(m => m.default)",
         "OK [1,2]");
  Expect("static json array injection", "import('./static-arr-inject.mjs')",
         "REJECT Error: Failed to instantiate module: ./static-arr-inject.mjs "
         "— SyntaxError: {json}arr-inject.json: Unexpected non-whitespace "
         "character after JSON at position 3 (line 1 column 4)");
  Expect("static json injection did not run",
         "Promise.resolve(String(globalThis.pwned2))", "OK undefined");

  Expect("top-level await", "import('./tla.mjs').then(m => m.v)", "OK 7");
  Expect("top-level await rejects", "import('./tla-reject.mjs')",
         "REJECT TypeError: boom");
  Expect("evaluation throws", "import('./throws.mjs')",
         "REJECT RangeError: eval boom");
  Expect("a module imports itself",
         "import('./self.mjs').then(m => Promise.all([m, selfImport]))"
         ".then(([m, n]) => m === n && n.v)",
         "OK self");
  Expect("a module awaits an import of itself", "import('./self-await.mjs')",
         "PENDING", 200);
  Expect("a throwing module imports itself",
         "Promise.allSettled([import('./self-throw.mjs')]).then(([r]) =>"
         " selfThrow.catch(e => e === r.reason && e.message))",
         "OK self boom");
  Expect("a module imports itself before its top-level await",
         "import('./self-tla.mjs').then(() => selfTla)"
         ".then(() => selfTlaOrder.join())",
         "OK body,import tla");
  Expect("a module imports itself and throws after its top-level await",
         "import('./self-tla-throw.mjs').catch(() => selfTlaThrow)",
         "REJECT RangeError: tla boom");
  Expect("a module imports itself under a nested microtask checkpoint",
         "import('./self-checkpoint.mjs').then(() => selfCheckpoint)"
         ".then(m => m.v)",
         "OK checkpoint");
  Expect("a module imports the module whose evaluation reached it",
         "import('./cycle-a.mjs').then(m => Promise.all([m, cycleImport]))"
         ".then(([m, n]) => m === n && n.a)",
         "OK A");
  Expect("a module awaits an import of the module whose evaluation reached it",
         "import('./cycle-await-a.mjs')", "PENDING", 200);
  Expect("link failure", "import('./linkfail.mjs')",
         "REJECT Error: Failed to instantiate module: ./linkfail.mjs — "
         "SyntaxError: The requested module './good2.mjs' does not provide an "
         "export named 'nope'");
  Expect("syntax error", "import('./syntax.mjs')",
         "REJECT SyntaxError: Unexpected token ';'");
  Expect("missing", "import('./missing.mjs')",
         "REJECT Error: Cannot find module './missing.mjs' (tried "
         "{root}/missing.mjs)");
  Expect("empty specifier", "import('')",
         "REJECT Error: Cannot find module '' (tried )");
  Expect("static empty specifier", "import('./empty-static.mjs')",
         "REJECT Error: Failed to instantiate module: ./empty-static.mjs — "
         "Error: Cannot find module '' (tried )");
  Expect("NUL in specifier", "import('./a\\u0000b')",
         "REJECT Error: Cannot resolve module specifier \"./a\\u0000b\": a "
         "module specifier must not contain U+0000");

  Expect("builtin", "import('ns:test').then(m => m.builtin)", "OK 42");
  Expect("unknown builtin", "import('ns:nope')",
         "REJECT Error: No such built-in module: ns:nope");
  Expect("static builtin", "import('./builtin.mjs').then(m => m.default)",
         "OK 42");
  Expect("static unknown builtin", "import('./badbuiltin.mjs')",
         "REJECT Error: Failed to instantiate module: ./badbuiltin.mjs — "
         "Error: No such built-in module: ns:nope");

  ExpectSameTicks("first JSON import takes as long as a module",
                  "'./good.json?t1'", "'./esm-default.mjs?t1'");
  ExpectSameTicks("cached JSON import takes as long as a module",
                  "'./good.json?t1'", "'./esm-default.mjs?t1'");
  ExpectSameTicks("an evaluated module settles as its first import did",
                  "'./esm-default.mjs?t2'", "'./esm-default.mjs?t2'");
  Expect("turns to import an evaluated module",
         TicksExpr("'./esm-default.mjs?t2'"), "OK 2");
  Expect("turns to import an evaluated module with top-level await",
         TicksExpr("'./tla.mjs'"), "OK 2");
}

void ImportMetaCases() {
  const std::string meta = "import('./sub/meta.mjs').then(m => m.default)";
  const std::string metaQuery =
      "import('./sub/meta.mjs?v=1').then(m => m.default)";
  const std::string name(g_mode.name);
  if (name == "default") {
    Expect("import.meta", meta,
           "OK {\"url\":\"file:///app/sub/meta.mjs\",\"filename\":"
           "\"/app/sub/meta.mjs\",\"dirname\":\"/app/sub\"}");
    Expect("import.meta with a query", metaQuery,
           "OK {\"url\":\"file:///app/sub/meta.mjs?v=1\",\"filename\":"
           "\"/app/sub/meta.mjs\",\"dirname\":\"/app/sub\"}");
  } else if (name == "ios") {
    Expect("import.meta", meta,
           "OK {\"url\":\"file:///app/sub/meta.mjs\",\"dirname\":"
           "\"/app/sub\"}");
    Expect("import.meta with a query", metaQuery,
           "OK {\"url\":\"file:///app/sub/meta.mjs?v=1\",\"dirname\":"
           "\"/app/sub\"}");
  } else {
    Expect("import.meta", meta,
           "OK {\"url\":\"file://{root}/sub/meta.mjs\",\"dirname\":"
           "\"{root}/sub\"}");
    Expect("import.meta with a query", metaQuery,
           "OK {\"url\":\"file://{root}/sub/meta.mjs?v=1\",\"dirname\":"
           "\"{root}/sub\"}");
  }
  Expect("import.meta is one object per module",
         "import('./sub/meta-cycle.mjs').then(m => m.default)", "OK false");
  Expect("import.meta of an http module",
         "import('http://h.test/meta.mjs').then(m => m.default)",
         "OK {\"url\":\"http://h.test/meta.mjs\"}");
}

void CommonJsCases() {
  Expect("CommonJS .js", "import('./cjs/plain.js').then(m => m.default.n)",
         "OK 1");
  Expect("CommonJS .js runs through require",
         "import('./cjs/plain.js').then(m => m.default.file)",
         "OK {root}/cjs/plain.js");
  Expect("CommonJS .js shares require's cache",
         "import('./cjs/plain.js').then(m => [m.default === __requireFile('" +
             g_mode.root + "/cjs/plain.js'), globalThis.cjsRuns])",
         "OK [true,1]");
  Expect("CommonJS .js exports default and module.exports",
         "import('./cjs/exports.js').then(m => [Object.keys(m), m.default,"
         " m['module.exports'] === m.default])",
         "OK [[\"default\",\"module.exports\"],{\"a\":1,\"b\":2},true]");
  Expect("CommonJS .js static default import",
         "import('./cjs/static-default.mjs').then(m => m.default)", "OK 2");
  Expect("CommonJS .js has no named exports", "import('./cjs/named.mjs')",
         "REJECT Error: Failed to instantiate module: ./cjs/named.mjs — "
         "SyntaxError: The requested module './exports.js' does not provide "
         "an export named 'a'");
  Expect("CommonJS .js with import()",
         "import('./cjs/dynamic-import.js').then(m => m.default())", "OK 1");
  Expect("CommonJS .js with a top-level return",
         "import('./cjs/return.js').then(m => m.default)", "OK r");
  Expect("CommonJS .js with await as an identifier",
         "import('./cjs/await-identifier.js').then(m => m.default)", "OK 3");
  Expect("CommonJS .js redeclaring var require",
         "import('./cjs/redeclare-cjs.js').then(m => m.default)", "OK 6");
  Expect("CommonJS .js syntax error", "import('./cjs/syntax.js')",
         "REJECT SyntaxError: Unexpected token ';'");
  Expect("CommonJS .js that parses neither way", "import('./cjs/both-fail.js')",
         "REJECT SyntaxError: Identifier 'module' has already been declared");
  Expect("CommonJS .js imports itself",
         "import('./cjs/self.js').then(m => Promise.all([m, cjsSelf]))"
         ".then(([m, n]) => [m === n, n.default, cjsSelfRuns])",
         "OK [true,\"self\",1]");
  Expect("CommonJS .js imports itself and throws",
         "Promise.allSettled([import('./cjs/self-throw.js')]).then(([r]) =>"
         " cjsSelfThrow.catch(e => [r.reason instanceof RangeError,"
         " e === r.reason, e.message]))",
         "OK [true,true,\"cjs self boom\"]");
  Expect("CommonJS .js throws", "import('./cjs/throws.js')",
         "REJECT RangeError: cjs boom");
  Expect("CommonJS .js throws again", "import('./cjs/throws.js')",
         "REJECT RangeError: cjs boom");

  Expect("ES module .js", "import('./cjs/esm.js').then(m => [m.v, m.default])",
         "OK [\"esm\",9]");
  Expect("ES module .js with a trailing export",
         "import('./cjs/trailing-export.js').then(m => m.f())", "OK 4");
  Expect("ES module .js with import.meta",
         "import('./cjs/import-meta.js').then(() => globalThis.metaType)",
         "OK object");
  Expect(
      "ES module .js with an import statement",
      "import('./cjs/import-statement.js').then(() => globalThis.importedYes)",
      "OK 1");
  Expect("ES module .js with top-level await",
         "import('./cjs/tla.js').then(() => globalThis.tlaRan)", "OK 1");
  Expect("ES module .js with top-level await in an argument",
         "import('./cjs/tla-argument.js').then(() => globalThis.tlaArg)",
         "OK 2");
  Expect("ES module .js with top-level await in a condition",
         "import('./cjs/tla-condition.js').then(() => globalThis.tlaCond)",
         "OK 1");
  Expect("ES module .js redeclaring const require",
         "import('./cjs/redeclare.js').then(() => globalThis.redeclared)",
         "OK 5");

  Expect("ES module importing a CommonJS .js that requires it back",
         "import('./cjs/cycle-a.mjs').then(m => m.default)",
         "REJECT Error: Cannot require() ES Module " + g_mode.root +
             "/cjs/cycle-a.mjs in a cycle.");
  Expect("CommonJS cycle under import",
         "import('./cjs/cycle-c.js').then(m => m.default)",
         "OK {\"early\":1,\"late\":1}");
  Expect("CommonJS cycle partner saw partial exports",
         "Promise.resolve(__requireFile('" + g_mode.root +
             "/cjs/cycle-d.js').sawLate)",
         "OK false");

  Expect(".cjs is CommonJS",
         "import('./cjs/types.cjs').then(m => [m.default,"
         " m['module.exports']])",
         "OK [\"cjs-ext\",\"cjs-ext\"]");
  Expect(".cjs is never detected", "import('./cjs/esm.cjs')",
         "REJECT SyntaxError: Unexpected token 'export'");

  // The format is detected once per Stat: same size, same token, new text.
  Expect("detected CommonJS",
         "import('./cjs/memo-cjs.js').then(m => m.default)", "OK 11");
  Expect("detected ES module",
         "import('./cjs/memo-esm.js').then(m => m.default)", "OK 33");
  {
    v8::Isolate* isolate = g_rt->isolate;
    v8::HandleScope handleScope(isolate);
    v8::Local<v8::Context> context = g_rt->context.Get(isolate);
    v8::Context::Scope contextScope(context);
    loader::InvalidateModules(
        isolate, context,
        {g_mode.root + "/cjs/memo-cjs.js", g_mode.root + "/cjs/memo-esm.js"});
    fake_platform::SetFile(g_mode.root + "/cjs/memo-cjs.js",
                           "export default 22;  ", "1");
    fake_platform::SetFile(g_mode.root + "/cjs/memo-esm.js",
                           "module.exports = 44;", "1");
  }
  Expect("a remembered CommonJS format is not detected again",
         "import('./cjs/memo-cjs.js')",
         "REJECT SyntaxError: Unexpected token 'export'");
  Expect("a remembered ES module format is not detected again",
         "import('./cjs/memo-esm.js')",
         "REJECT ReferenceError: module is not defined");
  fake_platform::SetFile(g_mode.root + "/cjs/memo-cjs.js",
                         "export default 22;  ", "2");
  Expect("a changed file is detected again",
         "import('./cjs/memo-cjs.js').then(m => m.default)", "OK 22");
}

void FacadeCases() {
  const std::string target = "'" + g_mode.root + "/facade-target.mjs'";
  Expect("require(esm) facade",
         "import('./facade-target.mjs').then(() => { const f = __facade(" +
             target +
             "); return [f.default, f.__esModule, f.n, Object.keys(f)]; })",
         "OK [\"d\",true,1,[\"__esModule\",\"bump\",\"default\",\"n\"]]");
  Expect("require(esm) facade bindings are live",
         "Promise.resolve().then(() => { const f = __facade(" + target +
             "); f.bump(); return f.n; })",
         "OK 2");
  Expect(
      "require(esm) facade is cached",
      "Promise.resolve(__facade(" + target + ") === __facade(" + target + "))",
      "OK true");
  {
    v8::Isolate* isolate = g_rt->isolate;
    v8::HandleScope handleScope(isolate);
    v8::Local<v8::Context> context = g_rt->context.Get(isolate);
    v8::Context::Scope contextScope(context);
    Run("globalThis.__oldFacade = __facade(" + target + ");");
    loader::InvalidateModules(isolate, context,
                              {g_mode.root + "/facade-target.mjs"});
  }
  Expect("require(esm) facade is dropped with its target",
         "import('./facade-target.mjs').then(() => __facade(" + target +
             ") !== __oldFacade)",
         "OK true");
}

void HttpCases() {
  Expect("http json", "import('http://h.test/good.json').then(m => m.default)",
         "OK {\"a\":1}");
  Expect("http json bad root", "import('http://h.test/bad.json')",
         "REJECT SyntaxError: http://h.test/bad.json: Expected double-quoted "
         "property name in JSON at position 8 (line 1 column 9)");
  Expect("http json bad static", "import('http://h.test/imports-bad.mjs')",
         "REJECT Error: Instantiation failed (http-loader): "
         "http://h.test/imports-bad.mjs — Uncaught SyntaxError: "
         "http://h.test/bad.json: Expected double-quoted property name in "
         "JSON at position 8 (line 1 column 9)");
  Expect("http json coalesces",
         "Promise.all([import('http://h.test/c.json'),"
         " import('http://h.test/c.json')]).then(([a, b]) => a === b)",
         "OK true");
  Expect("http 404", "import('http://h.test/missing.mjs')",
         "REJECT Error: HTTP import failed: http://h.test/missing.mjs "
         "(status=404)");
  Expect("http top-level await",
         "import('http://h.test/tla.mjs').then(m => m.v)", "OK 7");
  Expect("http top-level await rejects",
         "import('http://h.test/tla-reject.mjs')", "REJECT TypeError: boom");
  Expect("http evaluation throws", "import('http://h.test/throws.mjs')",
         "REJECT RangeError: eval boom");
  Expect("http link failure", "import('http://h.test/linkfail.mjs')",
         "REJECT Error: Instantiation failed (http-loader): "
         "http://h.test/linkfail.mjs — Uncaught SyntaxError: The requested "
         "module './good2.mjs' does not provide an export named 'nope'");
  Expect("http syntax error", "import('http://h.test/syntax.mjs')",
         "REJECT Error: HTTP import compile failed: http://h.test/syntax.mjs "
         "— Uncaught SyntaxError: Unexpected token ';' (line 1:16)");
  Expect("an http module statically imported by a file imports itself back",
         "import('./reenter-root.mjs').then(() => reenter)"
         ".then(() => reenterOrder.join())",
         "OK body,import M");
  Expect("http cached", "import('http://h.test/tla.mjs').then(m => m.v)",
         "OK 7");
  ExpectSameTicks("cached http JSON import takes as long as a module",
                  "'http://h.test/t.json'", "'http://h.test/t.mjs'");

  Run("globalThis.__done = false; globalThis.__out = 'PENDING';"
      " import('http://h.test/slow.mjs').then(() => { __out = 'OK'; },"
      " e => { __out = 'REJECT ' + e.constructor.name + ': ' + e.message; })"
      ".finally(() => { __done = true; });");
  {
    v8::Isolate* isolate = g_rt->isolate;
    v8::HandleScope handleScope(isolate);
    v8::Local<v8::Context> context = g_rt->context.Get(isolate);
    v8::Context::Scope contextScope(context);
    loader::InvalidateModules(isolate, context, {"http://h.test/slow.mjs"});
  }
  Pump(2000);
  const std::string invalidated = Run("__out");
  V8HOST_CHECK(invalidated ==
                   "REJECT Error: Module invalidated during dev reload: "
                   "http://h.test/slow.mjs",
               "an import in flight rejects when its module is invalidated");
  Expect("http import after invalidation",
         "import('http://h.test/slow.mjs').then(m => m.v)", "OK 1");
}

void BindingCases() {
  {
    v8::Isolate* isolate = g_rt->isolate;
    v8::HandleScope handleScope(isolate);
    v8::Local<v8::Context> context = g_rt->context.Get(isolate);
    v8::Context::Scope contextScope(context);
    for (const auto& [name, diagnostics] :
         {std::pair<const char*, bool>{"__ns", true}, {"__nsRelease", false}}) {
      v8::Local<v8::Object> binding = v8::Object::New(isolate);
      V8HOST_CHECK(loader::BuildNsModuleBinding(context, binding, diagnostics),
                   "the ns:module binding builds");
      context->Global()
          ->Set(context, ToV8String(isolate, name), binding)
          .Check();
    }
  }
  Expect("ns:module members", "Promise.resolve(Object.keys(__ns))",
         "OK [\"configureLoader\",\"invalidateModules\","
         "\"getLoadedModuleUrls\",\"setHttpCacheEnabled\",\"clearHttpCache\","
         "\"createRequire\",\"canonicalizeHttpUrlKey\","
         "\"remoteUrlMatchesAllowlist\",\"httpFetchDiagnostics\","
         "\"streamedCompileStats\"]");
  Expect("ns:module members without diagnostics",
         "Promise.resolve(Object.keys(__nsRelease))",
         "OK [\"configureLoader\",\"invalidateModules\","
         "\"getLoadedModuleUrls\",\"setHttpCacheEnabled\",\"clearHttpCache\","
         "\"createRequire\"]");
  Expect("ns:module member names", "Promise.resolve(__ns.configureLoader.name)",
         "OK configureLoader");
  Expect("createRequire is the core's require",
         "Promise.resolve([__ns.createRequire('/d').name,"
         " __ns.createRequire('/d') === __ns.createRequire('/d/'),"
         " __ns.createRequire('/d') !== __ns.createRequire('/d', true)])",
         "OK [\"require\",true,true]");

  Expect("configureLoader without an object",
         "(async () => __ns.configureLoader(5))()",
         "REJECT TypeError: configureLoader expects a config object");
  Expect("configureLoader unknown option",
         "(async () => __ns.configureLoader({ importMaps: {} }))()",
         "REJECT TypeError: configureLoader: unknown option 'importMaps'");
  Expect("configureLoader function importMap",
         "(async () => __ns.configureLoader({ importMap() {} }))()",
         "REJECT TypeError: configureLoader: importMap must be an object or a "
         "JSON string");
  Expect("configureLoader importMap whose toJSON returns undefined",
         "(async () => __ns.configureLoader({ importMap: { toJSON() {} } }))()",
         "REJECT TypeError: configureLoader: importMap must be an object or a "
         "JSON string");
  Expect("configureLoader importMap whose toJSON throws",
         "(async () => __ns.configureLoader({ importMap: { toJSON() {"
         " throw new RangeError('tj'); } } }))()",
         "REJECT RangeError: tj");
  Expect("configureLoader bad pattern",
         "(async () => __ns.configureLoader({ importMap: { imports: {"
         " 'mapped-x': './good2.mjs' } }, volatilePatterns: [1] }))()",
         "REJECT TypeError: configureLoader: volatilePatterns[0] must be a "
         "string");
  Expect("a rejected configureLoader changes nothing", "import('mapped-x')",
         "REJECT Error: Cannot find module 'mapped-x' (tried {root}/mapped-x)");
  Expect("configureLoader installs an import map",
         "(async () => { __ns.configureLoader({ importMap: { imports: {"
         " 'mapped-x': './good2.mjs' } } }); return (await import('mapped-x'))"
         ".yes; })()",
         "OK 1");
  Expect("import-map scope keys spelled app:/// and ~/ match file importers",
         "(async () => { __ns.configureLoader({ importMap: { imports: {"
         " 'mapped-x': './good2.mjs' }, scopes: {"
         " 'app:///scoped/app/': { 'scoped-dep': './target.mjs' },"
         " '~/scoped/tilde/': { 'scoped-dep': './target.mjs' } } } });"
         " return [(await import('./scoped/app/a.mjs')).default,"
         " (await import('./scoped/tilde/a.mjs')).default].join(); })()",
         "OK app,tilde");
  Expect("configureLoader bad canonicalization",
         "(async () => __ns.configureLoader({ canonicalization: 1 }))()",
         "REJECT TypeError: configureLoader: canonicalization must be an "
         "object");

  Expect("invalidateModules without an array",
         "(async () => __ns.invalidateModules('x'))()",
         "REJECT TypeError: invalidateModules expects an array of URL strings");
  Expect("invalidateModules with a non-string",
         "(async () => __ns.invalidateModules(['a', 1]))()",
         "REJECT TypeError: invalidateModules: urls[1] must be a string");
  Expect("getLoadedModuleUrls lists http modules",
         "Promise.resolve(__ns.getLoadedModuleUrls()"
         ".includes('http://h.test/good.json'))",
         "OK true");
  Expect("invalidateModules drops a module",
         "Promise.resolve((__ns.invalidateModules(['http://h.test/good.json']),"
         " __ns.getLoadedModuleUrls().includes('http://h.test/good.json')))",
         "OK false");
  Expect("setHttpCacheEnabled without a boolean",
         "(async () => __ns.setHttpCacheEnabled(1))()",
         "REJECT TypeError: setHttpCacheEnabled expects a boolean");

  Expect(
      "canonicalizeHttpUrlKey",
      "Promise.resolve(__ns.canonicalizeHttpUrlKey('HTTP://H.test/a.mjs#f'))",
      "OK http://h.test/a.mjs");
  Expect("canonicalizeHttpUrlKey of a non-URL",
         "Promise.resolve(__ns.canonicalizeHttpUrlKey('nope'))", "OK nope");
  Expect("remoteUrlMatchesAllowlist",
         "Promise.resolve([__ns.remoteUrlMatchesAllowlist("
         "'https://h.test/a/b.mjs', ['https://h.test/a/']),"
         " __ns.remoteUrlMatchesAllowlist('https://h.test/c.mjs',"
         " ['https://h.test/a/'])])",
         "OK [true,false]");
  Expect(
      "remoteUrlMatchesAllowlist with a bad entry",
      "(async () => __ns.remoteUrlMatchesAllowlist('https://h.test/', [1]))()",
      "REJECT TypeError: remoteUrlMatchesAllowlist expects a URL string and "
      "an array of strings");
  Expect(
      "httpFetchDiagnostics",
      "Promise.resolve(__ns.httpFetchDiagnostics('http://localhost:5173/x'))",
      "OK {\"transport\":\"fake\",\"hostClass\":\"loopback\","
      "\"concurrency\":6}");
  Expect("streamedCompileStats",
         "Promise.resolve(Object.keys(__ns.streamedCompileStats()))",
         "OK [\"finalized\",\"discarded\",\"fellBack\",\"running\","
         "\"teardownWaits\"]");
}

void BlobCases() {
  Expect("blob without URL", "import('blob:nativescript/abc')",
         "REJECT Error: URL constructor not available");
  Run("globalThis.URL = function URL() {};"
      " URL.InternalAccessor = { getData(u) {"
      " const texts = { 'blob:nativescript/ok': \"export const name = 'blob'\","
      " 'blob:nativescript/syntax': 'export default (;',"
      " 'blob:nativescript/tla':"
      " 'await Promise.reject(new TypeError(\\'blob boom\\'));',"
      " 'blob:nativescript/json': '{\"a\":1}' };"
      " return u in texts ? { blob: { text() {"
      " return Promise.resolve(texts[u]); } } } : undefined; } };");
  Expect("blob", "import('blob:nativescript/ok').then(m => m.name)", "OK blob");
  Expect("blob with fragment",
         "import('blob:nativescript/ok#f').then(m => m.name)", "OK blob");
  Expect("blob coalesces",
         "Promise.all([import('blob:nativescript/ok'),"
         " import('blob:nativescript/ok')]).then(([a, b]) => a === b)",
         "OK true");
  Expect("blob not found", "import('blob:nativescript/zzz')",
         "REJECT Error: Blob not found: blob:nativescript/zzz");
  Expect("blob of another origin", "import('blob:other/zzz')",
         "REJECT Error: Blob not found: blob:other/zzz");
  Expect("blob syntax error", "import('blob:nativescript/syntax')",
         "REJECT Error: Failed to compile blob module: Uncaught SyntaxError: "
         "Unexpected token ';' (line 1:16)");
  Expect("blob top-level await rejects", "import('blob:nativescript/tla')",
         "REJECT TypeError: blob boom");
  Expect("blob JSON text is JS", "import('blob:nativescript/json')",
         "REJECT Error: Failed to compile blob module: Uncaught SyntaxError: "
         "Unexpected token ':' (line 1:4)");
}

// One import-attribute case: its result with enforceImportAttributes off
// (`permissive`) and on (`enforced`).
struct AttributeCase {
  const char* name;
  const char* expr;
  const char* permissive;
  const char* enforced;
};

const AttributeCase kAttributeCases[] = {
    {"json without type", "import('./good.json').then(m => m.default.a)",
     "OK 1",
     "REJECT TypeError: Module \"{json}good.json\" needs an import attribute "
     "of \"type: json\""},
    {"json with type",
     "import('./good.json', { with: { type: 'json' } }).then(m => m.default.a)",
     "OK 1", "OK 1"},
    {"js with type json",
     "import('./side2.mjs', { with: { type: 'json' } }).then(m => m.default)",
     "OK 1",
     "REJECT TypeError: Module \"{json}side2.mjs\" is not of type \"json\""},
    {"js with type json ran", "Promise.resolve(String(globalThis.side2Ran))",
     "OK 1", "OK undefined"},
    {"unsupported type",
     "import('./good.json', { with: { type: 'css' } }).then(m => m.default.a)",
     "OK 1",
     "REJECT TypeError: Import attribute \"type\" with value \"css\" is not "
     "supported in {json}good.json"},
    {"two attributes",
     "import('./good.json', { with: { foo: 'bar', type: 'json' } })"
     ".then(m => m.default.a)",
     "OK 1",
     "REJECT TypeError: Import attribute \"foo\" with value \"bar\" is not "
     "supported in {json}good.json"},
    {"unknown key",
     "import('./plain-k.mjs', { with: { foo: 'bar' } }).then(m => m.default)",
     "OK 3",
     "REJECT TypeError: Import attribute \"foo\" with value \"bar\" is not "
     "supported in {json}plain-k.mjs"},
    {"unknown key before an unsupported type",
     "import('./plain-k2.mjs', { with: { type: 'css', foo: 'bar' } })"
     ".then(m => m.default)",
     "OK 3",
     "REJECT TypeError: Import attribute \"foo\" with value \"bar\" is not "
     "supported in {json}plain-k2.mjs"},
    {"type javascript",
     "import('./plain-j.mjs', { with: { type: 'javascript' } })"
     ".then(m => m.default)",
     "OK 3",
     "REJECT TypeError: Import attribute \"type\" with value \"javascript\" "
     "is not supported in {json}plain-j.mjs"},
    {"assert option",
     "import('./good.json', { assert: { type: 'json' } })"
     ".then(m => m.default.a)",
     "OK 1",
     "REJECT TypeError: Module \"{json}good.json\" needs an import attribute "
     "of \"type: json\""},
    {"builtin with type json",
     "import('ns:test', { with: { type: 'json' } }).then(m => m.builtin)",
     "OK 42", "REJECT TypeError: Module \"ns:test\" is not of type \"json\""},
    {"static json without type",
     "import('./attr-none.mjs').then(m => m.default)", "OK 1",
     "REJECT Error: Failed to instantiate module: ./attr-none.mjs — TypeError: "
     "Module \"{json}good.json\" needs an import attribute of \"type: json\""},
    {"static json with type", "import('./attr-json.mjs').then(m => m.default)",
     "OK 1", "OK 1"},
    {"static js with type json",
     "import('./attr-js-as-json.mjs').then(m => m.default)", "OK 1",
     "REJECT Error: Failed to instantiate module: ./attr-js-as-json.mjs — "
     "TypeError: Module \"{json}side.mjs\" is not of type \"json\""},
    {"static js with type json ran",
     "Promise.resolve(String(globalThis.sideRan))", "OK 1", "OK undefined"},
    {"static unsupported type", "import('./attr-css.mjs').then(m => m.default)",
     "OK 1",
     "REJECT Error: Failed to instantiate module: ./attr-css.mjs — TypeError: "
     "Import attribute \"type\" with value \"css\" is not supported in "
     "{json}good.json"},
    {"static two attributes", "import('./attr-two.mjs').then(m => m.default)",
     "OK 1",
     "REJECT Error: Failed to instantiate module: ./attr-two.mjs — TypeError: "
     "Import attribute \"foo\" with value \"bar\" is not supported in "
     "{json}good.json"},
    {"static unknown key", "import('./attr-key.mjs').then(m => m.default)",
     "OK 3",
     "REJECT Error: Failed to instantiate module: ./attr-key.mjs — TypeError: "
     "Import attribute \"foo\" with value \"bar\" is not supported in "
     "{json}plain-s.mjs"},
    {"static type javascript",
     "import('./attr-javascript.mjs').then(m => m.default)", "OK 3",
     "REJECT Error: Failed to instantiate module: ./attr-javascript.mjs — "
     "TypeError: Import attribute \"type\" with value \"javascript\" is not "
     "supported in {json}plain-sj.mjs"},
    {"static assert", "import('./attr-assert.mjs')",
     "REJECT SyntaxError: Unexpected identifier 'assert'",
     "REJECT SyntaxError: Unexpected identifier 'assert'"},
    {"http json without type",
     "import('http://h.test/good.json').then(m => m.default.a)", "OK 1",
     "REJECT TypeError: Module \"http://h.test/good.json\" needs an import "
     "attribute of \"type: json\""},
    {"http json with type",
     "import('http://h.test/good.json', { with: { type: 'json' } })"
     ".then(m => m.default.a)",
     "OK 1", "OK 1"},
    {"http json waiters with and without type",
     "Promise.allSettled([import('http://h.test/c2.json',"
     " { with: { type: 'json' } }), import('http://h.test/c2.json')])"
     ".then(r => r.map(x => x.status).join())",
     "OK fulfilled,fulfilled", "OK fulfilled,rejected"},
    {"http json waiters all without type",
     "Promise.allSettled([import('http://h.test/c3.json'),"
     " import('http://h.test/c3.json')])"
     ".then(r => r.map(x => x.status).join())",
     "OK fulfilled,fulfilled", "OK rejected,rejected"},
    {"http json after refused waiters",
     "import('http://h.test/c3.json', { with: { type: 'json' } })"
     ".then(m => m.default.a)",
     "OK 2", "OK 2"},
    {"http js with type json",
     "import('http://h.test/side.mjs', { with: { type: 'json' } })"
     ".then(() => 'loaded')",
     "OK loaded",
     "REJECT TypeError: Module \"http://h.test/side.mjs\" is not of type "
     "\"json\""},
    {"http js with type json ran",
     "Promise.resolve(String(globalThis.httpSideRan))", "OK 1", "OK undefined"},
    {"http unsupported type",
     "import('http://h.test/tla.mjs', { with: { type: 'css' } })"
     ".then(m => m.v)",
     "OK 7",
     "REJECT TypeError: Import attribute \"type\" with value \"css\" is not "
     "supported in http://h.test/tla.mjs"},
    {"http unknown key",
     "import('http://h.test/plain.mjs', { with: { foo: 'bar' } })"
     ".then(m => m.default)",
     "OK 3",
     "REJECT TypeError: Import attribute \"foo\" with value \"bar\" is not "
     "supported in http://h.test/plain.mjs"},
    {"static http json without type",
     "import('./attr-http.mjs').then(m => m.default)", "OK 1",
     "REJECT Error: Failed to instantiate module: ./attr-http.mjs — "
     "TypeError: Module \"http://h.test/good.json\" needs an import attribute "
     "of \"type: json\""},
};

// Runs every attribute case in a runtime of its own. Permissive runs with
// isDebug set, and checks that each module mismatched is logged once.
void RunAttributeCases(bool enforce) {
  LoaderConfig& config = fake_platform::MutableLoaderConfig();
  const LoaderConfig saved = config;
  config.isDebug = !enforce;
  config.enforceImportAttributes = enforce;
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  config = saved;
  g_rt = rt.get();
  fake_platform::ClearMessages();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    for (const AttributeCase& c : kAttributeCases) {
      const std::string name =
          std::string(enforce ? "enforced: " : "permissive: ") + c.name;
      Expect(name.c_str(), c.expr, enforce ? c.enforced : c.permissive);
    }
  }
  g_rt = nullptr;
  v8host::DestroyRuntime(std::move(rt));
  std::vector<std::string> warnings;
  for (const std::string& message : fake_platform::LoggedMessages()) {
    if (message.find("Import attributes will be enforced") !=
        std::string::npos) {
      warnings.push_back(message);
    }
  }
  if (enforce) {
    V8HOST_CHECK(warnings.empty(), "enforcement logs no warning");
    return;
  }
  const std::string expected[] = {
      "Module \"{json}good.json\" needs an import attribute of \"type: "
      "json\" (\"./good.json\" imported from {json}entry.js)",
      "Module \"{json}side2.mjs\" is not of type \"json\" (\"./side2.mjs\" "
      "imported from {json}entry.js)",
      "Module \"ns:test\" is not of type \"json\" (\"ns:test\" imported "
      "from {json}entry.js)",
      "Module \"{json}side.mjs\" is not of type \"json\" (\"./side.mjs\" "
      "imported from {json}attr-js-as-json.mjs)",
      "Module \"http://h.test/good.json\" needs an import attribute of "
      "\"type: json\" (\"http://h.test/good.json\" imported from "
      "{json}entry.js)",
      "Module \"http://h.test/c2.json\" needs an import attribute of \"type: "
      "json\" (\"http://h.test/c2.json\" imported from {json}entry.js)",
      "Module \"http://h.test/c3.json\" needs an import attribute of \"type: "
      "json\" (\"http://h.test/c3.json\" imported from {json}entry.js)",
      "Module \"http://h.test/side.mjs\" is not of type \"json\" "
      "(\"http://h.test/side.mjs\" imported from {json}entry.js)",
      "Import attribute \"foo\" with value \"bar\" is not supported in "
      "{json}plain-k.mjs (\"./plain-k.mjs\" imported from {json}entry.js)",
      "Import attribute \"foo\" with value \"bar\" is not supported in "
      "{json}plain-k2.mjs (\"./plain-k2.mjs\" imported from {json}entry.js)",
      "Import attribute \"type\" with value \"javascript\" is not supported "
      "in {json}plain-j.mjs (\"./plain-j.mjs\" imported from {json}entry.js)",
      "Import attribute \"foo\" with value \"bar\" is not supported in "
      "{json}plain-s.mjs (\"./plain-s.mjs\" imported from "
      "{json}attr-key.mjs)",
      "Import attribute \"type\" with value \"javascript\" is not supported "
      "in {json}plain-sj.mjs (\"./plain-sj.mjs\" imported from "
      "{json}attr-javascript.mjs)",
      "Import attribute \"foo\" with value \"bar\" is not supported in "
      "http://h.test/plain.mjs (\"http://h.test/plain.mjs\" imported from "
      "{json}entry.js)",
      "Import attribute \"type\" with value \"css\" is not supported in "
      "http://h.test/tla.mjs (\"http://h.test/tla.mjs\" imported from "
      "{json}entry.js)",
  };
  for (const std::string& line : expected) {
    const std::string want = "NativeScript: " + Expand(line) +
                             ". Import attributes will be enforced in a "
                             "future release.";
    const auto count = std::count(warnings.begin(), warnings.end(), want);
    if (count != 1) {
      std::fprintf(stderr, "[%s] warning logged %d times: %s\n", g_mode.name,
                   static_cast<int>(count), want.c_str());
      V8HOST_CHECK(false, "each mismatched module is logged once");
    }
  }
  if (warnings.size() != std::size(expected)) {
    for (const std::string& warning : warnings) {
      std::fprintf(stderr, "[%s] logged: %s\n", g_mode.name, warning.c_str());
    }
    V8HOST_CHECK(false, "no other attribute warning");
  }
}

void ImportAfterQuiesce() {
  Run("globalThis.__preQuiesce = import('./side2.mjs');");
  Pump(100);
  loader::Quiesce(g_rt->isolate);
  V8HOST_CHECK(Run("try { __facade('" + g_mode.root +
                   "/side2.mjs'); 'built' } catch (e) { e.message }") ==
                   "The module loader is shutting down",
               "no require(esm) facade after Quiesce");
  const std::string returned =
      Run("globalThis.__q = 'pending'; const p = import('./good.json');"
          " p.then(() => { __q = 'resolved'; }, () => { __q = 'rejected'; });"
          " p instanceof Promise");
  V8HOST_CHECK(returned == "true", "import() after Quiesce returns a promise");
  Pump(100);
  const std::string settled = Run("__q");
  V8HOST_CHECK(settled == "pending", "import() after Quiesce never settles");

  // A runtime that instantiates a module itself after Quiesce.
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = g_rt->context.Get(isolate);
  v8::Context::Scope contextScope(context);
  v8::TryCatch tryCatch(isolate);
  v8::ScriptOrigin origin(ToV8String(isolate, "late.mjs"), 0, 0, false, -1,
                          v8::Local<v8::Value>(), false, false, true);
  v8::ScriptCompiler::Source source(
      ToV8String(isolate, "import d from './good2.mjs'; export default d;"),
      origin);
  v8::Local<v8::Module> module;
  V8HOST_CHECK(
      v8::ScriptCompiler::CompileModule(isolate, &source).ToLocal(&module),
      "a module compiles after Quiesce");
  const bool linked =
      module->InstantiateModule(context, loader::ResolveModuleCallback)
          .FromMaybe(false);
  V8HOST_CHECK(!linked, "a static import after Quiesce fails to link");
  V8HOST_CHECK(
      tryCatch.HasCaught() && ToString(isolate, tryCatch.Exception()) ==
                                  "Error: The module loader is shutting down",
      "a static import after Quiesce throws");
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
    config.reportedPathPrefix = "/base";
  } else if (std::string(mode.name) == "android") {
    config.appRootOrigin = "file://" + mode.root;
    config.legacyOrigins = true;
    config.virtualFileRoots = {"/app", "/android_asset/app"};
  } else {
    config.virtualFileRoots = {"/app"};
  }
  WriteFiles();
  fake_platform::ClearMessages();
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  g_rt = rt.get();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    InstallCheckpoint();
    FileAndJsonCases();
    ImportMetaCases();
    InstallFacadeFunction();
    CommonJsCases();
    FacadeCases();
    HttpCases();
    BindingCases();
    BlobCases();
    ImportAfterQuiesce();
  }
  g_rt = nullptr;
  v8host::DestroyRuntime(std::move(rt));
  for (const std::string& message : fake_platform::LoggedMessages()) {
    V8HOST_CHECK(message.find("Import attributes") == std::string::npos,
                 "a release build logs no attribute warning");
  }
  RunAttributeCases(/*enforce=*/false);
  RunAttributeCases(/*enforce=*/true);
}

// The format a .js file was detected in outlives the isolate, in its
// kEsModule code cache file.
void RunCodeCacheCases() {
  g_mode = {"code-cache", "/app", "app:///"};
  std::string dir =
      (std::filesystem::temp_directory_path() / "ns-mit-XXXXXX").string();
  V8HOST_CHECK(mkdtemp(dir.data()) != nullptr, "a temporary directory");
  LoaderConfig& config = fake_platform::MutableLoaderConfig();
  config = LoaderConfig();
  config.appRoot = g_mode.root;
  config.virtualFileRoots = {"/app"};
  config.codeCacheEnabled = true;
  config.codeCacheDir = dir;
  fake_platform::SetFile("/app/cc/cjs.js", "module.exports = 1;", "1");
  fake_platform::SetFile("/app/cc/esm.js", "const v = 2;\nexport { v };", "1");
  auto formatOf = [&](const char* path, uint64_t size) {
    std::optional<loader::CodeCacheEntry> entry =
        loader::CodeCacheEntryFor(path, loader::CodeCacheKind::kEsModule,
                                  FileInfo{true, size, "1"}, config);
    return entry ? loader::FreshModuleFormat(*entry) : std::nullopt;
  };

  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  g_rt = rt.get();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    Expect("cached: CommonJS .js", "import('./cc/cjs.js').then(m => m.default)",
           "OK 1");
    Expect("cached: ES module .js", "import('./cc/esm.js').then(m => m.v)",
           "OK 2");
    const auto until = Clock::now() + std::chrono::seconds(10);
    while (
        Clock::now() < until &&
        (formatOf("/app/cc/cjs.js", 19) != loader::ModuleFormat::kCommonJs ||
         formatOf("/app/cc/esm.js", 26) != loader::ModuleFormat::kEsModule)) {
      g_rt->loop->Turn();
      g_rt->isolate->PerformMicrotaskCheckpoint();
      g_rt->loop->WaitForWork(10);
    }
  }
  g_rt = nullptr;
  v8host::DestroyRuntime(std::move(rt));
  V8HOST_CHECK(
      formatOf("/app/cc/cjs.js", 19) == loader::ModuleFormat::kCommonJs,
      "a CommonJS .js leaves a CommonJS marker");
  V8HOST_CHECK(
      formatOf("/app/cc/esm.js", 26) == loader::ModuleFormat::kEsModule,
      "an ES module .js leaves an ES module cache");
  std::optional<loader::CodeCacheEntry> function = loader::CodeCacheEntryFor(
      "/app/cc/cjs.js", loader::CodeCacheKind::kCommonJsFunction,
      FileInfo{true, 19, "1"}, config);
  V8HOST_CHECK(function && loader::HasFreshCodeCache(*function),
               "a CommonJS .js leaves a function cache, queued before the "
               "ES module's");

  // Same size and token: only a remembered format explains the outcome, and
  // V8 checks the function's cache against the source's length alone.
  fake_platform::SetFile("/app/cc/cjs.js", "export default 3;  ", "1");
  rt = v8host::NewRuntime();
  g_rt = rt.get();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    Expect("cached: a new isolate reads the CommonJS marker",
           "import('./cc/cjs.js').then(m => m.default)", "OK 1");
    Expect("cached: a new isolate consumes the ES module cache",
           "import('./cc/esm.js').then(m => m.v)", "OK 2");
  }
  g_rt = nullptr;
  v8host::DestroyRuntime(std::move(rt));
  std::filesystem::remove_all(dir);
}

// Microseconds per import(), the median of 15 samples of `n` sequential
// awaited imports each, after one import that evaluates the module.
void RunBench(int n) {
  g_mode = {"android", "/data/user/0/pkg/files/app",
            "file:///data/user/0/pkg/files/app/"};
  LoaderConfig& config = fake_platform::MutableLoaderConfig();
  config = LoaderConfig();
  config.appRoot = g_mode.root;
  config.appRootOrigin = "file://" + g_mode.root;
  config.legacyOrigins = true;
  config.virtualFileRoots = {"/app", "/android_asset/app"};
  fake_platform::SetFile(g_mode.root + "/bench/m.mjs", "export default 1;",
                         "1");
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  g_rt = rt.get();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    {
      v8::HandleScope handleScope(rt->isolate);
      v8::Local<v8::Context> context = rt->context.Get(rt->isolate);
      v8::Context::Scope contextScope(context);
      v8::Local<v8::Object> binding = v8::Object::New(rt->isolate);
      V8HOST_CHECK(loader::BuildNsModuleBinding(context, binding, false),
                   "the ns:module binding builds");
      context->Global()
          ->Set(context, ToV8String(rt->isolate, "__ns"), binding)
          .Check();
    }
    Run("__ns.configureLoader({ importMap: { imports: {"
        " 'bench-mapped': './bench/m.mjs' } } })");
    const std::pair<const char*, std::string> rows[] = {
        {"bare mapped", "bench-mapped"},
        {"app-relative", "./bench/m.mjs"},
        {"file URL", "file://" + g_mode.root + "/bench/m.mjs"},
    };
    for (const auto& [name, spec] : rows) {
      V8HOST_CHECK(
          Settle("import('" + spec + "').then(m => m.default)") == "OK 1",
          "the bench module imports");
      std::vector<double> samples;
      for (int sample = 0; sample < 15; sample++) {
        const auto start = Clock::now();
        const std::string out =
            Settle("(async () => { for (let i = 0; i < " + std::to_string(n) +
                       "; i++) await import('" + spec + "'); return 1; })()",
                   60000);
        const auto end = Clock::now();
        V8HOST_CHECK(out == "OK 1", "the bench loop settles");
        samples.push_back(
            std::chrono::duration<double, std::micro>(end - start).count() / n);
      }
      std::sort(samples.begin(), samples.end());
      std::printf("bench %-14s %.3f us/import (min %.3f, max %.3f)\n", name,
                  samples[7], samples.front(), samples.back());
    }
  }
  g_rt = nullptr;
  v8host::DestroyRuntime(std::move(rt));
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  const std::string which = argc > 1 ? argv[1] : "all";
  g_verbose = argc > 2 && std::string(argv[2]) == "-v";
  if (which == "bench") {
    v8host::InitializeV8("");
    RunBench(argc > 2 ? std::atoi(argv[2]) : 20000);
    return v8host::Finish();
  }
  v8host::InitializeV8("");
  ServeHttp();
  const Mode modes[] = {
      {"default", "/app", "app:///"},
      {"ios", "/base/app", "file:///app/"},
      {"android", "/data/user/0/pkg/files/app",
       "file:///data/user/0/pkg/files/app/"},
  };
  for (const Mode& mode : modes) {
    if (which == "all" || which == mode.name) {
      RunMode(mode);
    }
  }
  if (which == "all" || which == "code-cache") {
    RunCodeCacheCases();
  }
  return v8host::Finish();
}
