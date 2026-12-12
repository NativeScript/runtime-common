// require() in the core (ns/loader/CommonJs.h) against real V8: the require
// cache and module objects, JSON shared with import, builtins and native
// addons, require(esm) and its detection, require.resolve and require.main,
// createRequire, the debug global require's warning, invalidation and
// teardown.
//
// Usage: RequireTest [-v]
#include <v8.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "FakePlatform.h"
#include "V8Host.h"
#include "loader/LoaderStateInternal.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/loader/Boot.h"
#include "ns/loader/CommonJs.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleRegistry.h"
#include "ns/loader/NsModuleBinding.h"

namespace {
// Per thread: V8's background threads allocate while the isolate's runs.
thread_local long allocations = 0;
}  // namespace

// Every unaligned form is replaced, so none pairs with the library's
// allocator; the std::align_val_t forms stay the library's and uncounted.
void* operator new(size_t size, const std::nothrow_t&) noexcept {
  allocations++;
  return std::malloc(size == 0 ? 1 : size);
}
void* operator new(size_t size) {
  void* p = operator new(size, std::nothrow);
  if (p == nullptr) {
    throw std::bad_alloc();
  }
  return p;
}
void* operator new[](size_t size) { return operator new(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept {
  return operator new(size, std::nothrow);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept {
  std::free(p);
}

using namespace nativescript::common;
using v8host::HostRuntime;

namespace {

bool g_verbose = false;
HostRuntime* g_rt = nullptr;
bool g_recordScopes = false;
bool g_debug = false;
std::vector<std::string> g_scopes;
int g_scopeDepth = 0;

// Records each module-run scope as its name, one '>' per enclosing scope.
void RecordScope(const char* name, void (*body)(void* data), void* data) {
  g_scopes.push_back(std::string(g_scopeDepth, '>') + std::string(name));
  g_scopeDepth++;
  body(data);
  g_scopeDepth--;
}

std::string Scopes() {
  std::string joined;
  for (const std::string& scope : g_scopes) {
    joined += (joined.empty() ? "" : " ") + scope;
  }
  g_scopes.clear();
  return joined;
}

void ExpectEq(const std::string& name, const std::string& actual,
              const std::string& expected) {
  if (g_verbose) {
    std::printf("%-60s %s\n", name.c_str(), actual.c_str());
  }
  if (actual != expected) {
    std::fprintf(stderr, "%s\n  expected: %s\n  actual:   %s\n", name.c_str(),
                 expected.c_str(), actual.c_str());
    V8HOST_CHECK(false, name.c_str());
  }
}

v8::Local<v8::Context> Context() { return g_rt->context.Get(g_rt->isolate); }

// A thrown value as "THROW <name>: <message> [<code>]".
const char* kDescribe =
    "globalThis.__describe = (e) => 'THROW ' + (e && e.constructor ?"
    " e.constructor.name : typeof e) + ': ' + (e && e.message) +"
    " (e && e.code ? ' [' + e.code + ']' : '');"
    "globalThis.__show = (v) => v === undefined ? 'undefined' :"
    " typeof v === 'function' ? 'function ' + v.name : JSON.stringify(v);";

// The script's completion value through __show (raw: as a string), or what
// it threw.
std::string Run(const std::string& code, bool raw = false) {
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> context = Context();
  v8::TryCatch tc(isolate);
  const std::string wrapped =
      std::string("(() => { try { return ") + (raw ? "String" : "__show") +
      "((() => { return " + code +
      "; })()); } catch (e) { return __describe(e); } })()";
  v8::Local<v8::Script> script;
  v8::Local<v8::Value> value;
  if (!v8::Script::Compile(context, ToV8String(isolate, wrapped))
           .ToLocal(&script) ||
      !script->Run(context).ToLocal(&value)) {
    return "UNCAUGHT " + (tc.HasCaught() ? ToString(isolate, tc.Exception())
                                         : std::string("nothing"));
  }
  return ToString(isolate, value);
}

void Exec(const std::string& code) {
  v8::Isolate* isolate = g_rt->isolate;
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> context = Context();
  v8::TryCatch tc(isolate);
  v8::Local<v8::Script> script;
  V8HOST_CHECK(v8::Script::Compile(context, ToV8String(isolate, code))
                       .ToLocal(&script) &&
                   !script->Run(context).IsEmpty(),
               code.c_str());
}

void Pump(int ms) {
  const auto until =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < until) {
    g_rt->loop->Turn();
    g_rt->isolate->PerformMicrotaskCheckpoint();
    g_rt->loop->WaitForWork(1);
  }
}

// Pumps until `code`'s promise settles: "OK <value>" or "REJECT <describe>".
std::string Await(const std::string& code) {
  Exec("globalThis.__settled = undefined; Promise.resolve().then(() => " +
       code +
       ").then(v => { globalThis.__settled = 'OK ' + __show(v); },"
       " e => { globalThis.__settled = 'REJECT ' + __describe(e); })");
  for (int i = 0; i < 200; i++) {
    Pump(5);
    const std::string settled = Run("globalThis.__settled", true);
    if (settled != "undefined") {
      return settled;
    }
  }
  return "PENDING";
}

void Configure(bool thisHasExtends) {
  LoaderConfig& config = fake_platform::MutableLoaderConfig();
  config = LoaderConfig();
  config.appRoot = "/app";
  config.virtualFileRoots = {"/app", "/virtual"};
  config.appRootAliases = {{"/alias/app", "/app"}};
  config.nativeAddonExtensions = {".node"};
  config.nativeLibraryScheme = "system_lib://";
  config.globalModuleRoots = {"/app/tns_modules"};
  config.commonJsThisHasExtends = thisHasExtends;
  config.moduleRunScope = g_recordScopes ? RecordScope : nullptr;
  config.isDebug = g_debug;
}

void Files() {
  fake_platform::ClearFiles();
  using fake_platform::SetFile;
  SetFile("/app/a.js",
          "globalThis.aRuns = (globalThis.aRuns || 0) + 1;"
          " exports.loadedDuring = module.loaded; exports.self = module;",
          "1");
  SetFile("/app/shape.js",
          "const d = Object.getOwnPropertyDescriptor(module, 'id');"
          " module.exports = { keys: Object.keys(module), id: module.id,"
          " idWritable: d.writable, idConfigurable: d.configurable,"
          " filename: module.filename, path: module.path,"
          " dirname: __dirname, file: __filename,"
          " sameRequire: module.require === require,"
          " thisKeys: Object.keys(this), thisIsExports: this === exports };",
          "1");
  SetFile("/app/sub/twin.js", "module.exports = require;", "1");
  SetFile("/app/sub/twin2.js", "module.exports = require;", "1");
  SetFile("/app/cycle-a.js",
          "exports.early = 1; const b = require('./cycle-b');"
          " exports.late = b.sawEarly;",
          "1");
  SetFile("/app/cycle-b.js",
          "const a = require('./cycle-a'); exports.sawEarly = a.early;"
          " exports.sawLate = 'late' in a;",
          "1");
  SetFile("/app/throws.js",
          "globalThis.throwRuns = (globalThis.throwRuns || 0) + 1;"
          " if (globalThis.throwRuns === 1) throw new RangeError('once');"
          " module.exports = 'second';",
          "1");
  SetFile("/app/syntax.js", "let x = ;", "1");
  SetFile("/app/data.json", "{\"a\": 1}", "1");
  SetFile("/app/prim.json", "\"str\"", "1");
  SetFile("/app/bom.json", "\xEF\xBB\xBF[1, 2]", "1");
  SetFile("/app/bad.json", "{oops}", "1");
  SetFile("/app/esm.mjs", "export const named = 1; export default 'd';", "1");
  SetFile("/app/esm-only-named.mjs", "export const named = 2;", "1");
  SetFile("/app/detected.js", "export const detected = 3;", "1");
  SetFile("/app/detected-tla.js", "await 0; export const late = 4;", "1");
  SetFile("/app/json-importer.mjs",
          "import d from './data.json' with { type: 'json' };"
          " export default d;",
          "1");
  SetFile("/app/imported.js", "module.exports = { imported: true };", "1");
  SetFile("/app/addon.node", "", "1");
  SetFile("/app/fails.node", "", "1");
  SetFile("/app/main.js",
          "globalThis.mainIsMain = require.main === module;"
          " globalThis.mainSeenFromOther = require('./sub/main-reader');",
          "1");
  SetFile("/app/sub/main-reader.js",
          "module.exports = [require.main.filename, module.id];", "1");
  SetFile("/app/tool.js",
          "globalThis.toolRuns = (globalThis.toolRuns || 0) + 1;"
          " globalThis.toolSawMain = require.main.filename;"
          " globalThis.toolId = module.id;",
          "1");
  SetFile("/app/esm-main.js", "globalThis.esmMainRan = 1; export const x = 1;",
          "1");
  SetFile("/app/node_modules/pkg/index.js", "module.exports = 'pkg';", "1");
  SetFile("/app/tns_modules/legacy/index.js", "module.exports = 'legacy';",
          "1");
  SetFile("/other/x.js", "module.exports = 'other';", "1");
  SetFile("/app/bad-main.js",
          "globalThis.badRuns = (globalThis.badRuns || 0) + 1;"
          " throw new Error('boom');",
          "1");
  SetFile("/app/imports-cjs.mjs",
          "import x from './imported.js'; export default x;", "1");
  SetFile("/app/term-outer.js",
          "globalThis.outerRuns = (globalThis.outerRuns || 0) + 1;"
          " exports.x = 1; require('./term-inner');",
          "1");
  SetFile("/app/term-inner.js",
          "globalThis.innerRuns = (globalThis.innerRuns || 0) + 1;"
          " if (globalThis.innerRuns === 1) { __terminate(); for (;;) {} }",
          "1");
  SetFile("/virtual/sub/real.js",
          "module.exports = [__dirname, require('./sib')];", "1");
  SetFile("/virtual/sub/sib.js", "module.exports = 'virtual sibling';", "1");
  SetFile("/app/sub/global.mjs", "export const call = (s) => require(s);", "1");
  SetFile("/app/sub/global-quiet.mjs",
          "export const call = (s) => require(s);"
          " export const created = (s) => __ns.createRequire('/app/')(s);",
          "1");
  SetFile("/app/root-global.mjs", "export const call = (s) => require(s);",
          "1");
  SetFile("/app/sub/cjs-global.js",
          "module.exports = (s) => globalThis.require(s);", "1");
}

void WithRuntime(bool thisHasExtends, const std::function<void()>& body) {
  Configure(thisHasExtends);
  Files();
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  g_rt = rt.get();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    v8::HandleScope handleScope(rt->isolate);
    v8::Local<v8::Context> context = Context();
    v8::Context::Scope contextScope(context);
    loader::InstallCommonJs(context);
    v8::Local<v8::Object> binding = v8::Object::New(rt->isolate);
    V8HOST_CHECK(loader::BuildNsModuleBinding(context, binding, false),
                 "ns:module binding");
    V8HOST_CHECK(context->Global()
                     ->Set(context, ToV8String(rt->isolate, "__ns"), binding)
                     .FromMaybe(false),
                 "__ns");
    v8::Local<v8::Object> urlBinding = v8::Object::New(rt->isolate);
    V8HOST_CHECK(loader::BuildNsUrlBinding(context, urlBinding),
                 "ns:url binding");
    V8HOST_CHECK(
        context->Global()
            ->Set(context, ToV8String(rt->isolate, "__nsUrl"), urlBinding)
            .FromMaybe(false),
        "__nsUrl");
    Exec(kDescribe);
    Exec("globalThis.__extends = function __extends() {}");
    body();
  }
  v8host::DestroyRuntime(std::move(rt));
  g_rt = nullptr;
}

void TestFunctionShape() {
  ExpectEq("global require", Run("[require.name, require.length]"),
           "[\"require\",1]");
  ExpectEq("not a constructor", Run("new require('./a')"),
           "THROW TypeError: require is not a constructor");
  ExpectEq("one function per directory and options",
           Run("require('./sub/twin') === require('./sub/twin2')"), "true");
  ExpectEq("module.require is the module's require",
           Run("require('./shape').sameRequire"), "true");
  ExpectEq(
      "non-string ids",
      Run("[undefined, null, 42, -0, {}, function f() {}, 12345678901234567890,"
          " Symbol('s'), 1n].map(v => { try { require(v); }"
          " catch (e) { return e.message.replace(/^.*Received /, '')"
          " + ' ' + e.code; } })"),
      "[\"undefined ERR_INVALID_ARG_TYPE\",\"null ERR_INVALID_ARG_TYPE\","
      "\"type number (42) ERR_INVALID_ARG_TYPE\","
      "\"type number (-0) ERR_INVALID_ARG_TYPE\","
      "\"an instance of Object ERR_INVALID_ARG_TYPE\","
      "\"function f ERR_INVALID_ARG_TYPE\","
      "\"type number (12345678901234567000) ERR_INVALID_ARG_TYPE\","
      "\"type symbol (Symbol(s)) ERR_INVALID_ARG_TYPE\","
      "\"type bigint (1n) ERR_INVALID_ARG_TYPE\"]");
  ExpectEq("no id", Run("require()"),
           "THROW TypeError: The \"id\" argument must be of type string. "
           "Received undefined [ERR_INVALID_ARG_TYPE]");
}

void TestModuleObject() {
  ExpectEq("module object", Run("require('./shape')"),
           "{\"keys\":[\"id\",\"path\",\"exports\",\"filename\",\"loaded\","
           "\"paths\",\"require\"],\"id\":\"/app/shape.js\",\"idWritable\":"
           "false,\"idConfigurable\":false,\"filename\":\"/app/shape.js\","
           "\"path\":\"/app\",\"dirname\":\"/app\",\"file\":\"/app/shape.js\","
           "\"sameRequire\":true,\"thisKeys\":[],\"thisIsExports\":false}");
  ExpectEq("loaded",
           Run("[require('./a').loadedDuring,"
               " require('./a').self.loaded]"),
           "[false,true]");
  ExpectEq("module.paths", Run("require('./a').self.paths"),
           "[\"/app/node_modules\",\"/app/tns_modules\"]");
}

void TestCache() {
  ExpectEq("cached by path, every spelling",
           Run("[require('./a') === require('./a.js'),"
               " require('./a') === require('/app/a.js'),"
               " require('./a') === require('/alias/app/a.js'),"
               " require('./a') === require('~/a'), globalThis.aRuns]"),
           "[true,true,true,true,1]");
  ExpectEq("a cycle sees the exports so far", Run("require('./cycle-a')"),
           "{\"early\":1,\"late\":1}");
  ExpectEq("a throw is rethrown as it is", Run("require('./throws')"),
           "THROW RangeError: once");
  ExpectEq("and leaves the cache", Run("require('./throws')"), "\"second\"");
  ExpectEq("a syntax error", Run("require('./syntax')"),
           "THROW SyntaxError: Unexpected token ';'");
  ExpectEq("not found", Run("require('./nope')"),
           "THROW Error: Cannot find module './nope' (tried /app/nope) "
           "[MODULE_NOT_FOUND]");
  ExpectEq("a package", Run("[require('pkg'), require('legacy')]"),
           "[\"pkg\",\"legacy\"]");
  ExpectEq("a URL", Run("require('https://h.test/x.js')"),
           "THROW Error: NativeScript: require() of URL module is not "
           "supported: https://h.test/x.js. Use dynamic import() instead.");
  Run("require('./a')");
  {
    v8::HandleScope scope(g_rt->isolate);
    loader::InvalidateModules(g_rt->isolate, Context(), {"/app/a.js"});
  }
  ExpectEq("InvalidateModules drops the require cache entry",
           Run("require('./a'), globalThis.aRuns"), "2");
}

void TestThis(bool hasExtends) {
  ExpectEq(hasExtends ? "this carries __extends" : "this is a new object",
           Run("require('./shape').thisKeys"),
           hasExtends ? "[\"__extends\"]" : "[]");
}

void TestJson() {
  ExpectEq("JSON", Run("require('./data.json')"), "{\"a\":1}");
  ExpectEq("JSON is cached",
           Run("require('./data') === require('./data.json')"), "true");
  ExpectEq("JSON primitives", Run("require('./prim.json')"), "\"str\"");
  ExpectEq("JSON BOM", Run("require('./bom.json')"), "[1,2]");
  ExpectEq("JSON syntax error", Run("require('./bad.json')"),
           "THROW SyntaxError: /app/bad.json: Expected property name or '}' in "
           "JSON at position 1 (line 1 column 2)");
  ExpectEq("import shares require's value",
           Await("import('./data.json', { with: { type: 'json' } })"
                 ".then(m => m.default === require('./data.json'))"),
           "OK true");
  ExpectEq("require shares import's value",
           Await("import('./prim.json', { with: { type: 'json' } })"
                 ".then(m => m.default === require('./prim.json'))"),
           "OK true");
  ExpectEq("a static import shares it too",
           Run("require('./json-importer.mjs').default === "
               "require('./data.json')"),
           "true");
  ExpectEq("a query is import's own",
           Await("import('./data.json?x', { with: { type: 'json' } })"
                 ".then(m => m.default === require('./data.json'))"),
           "OK false");
}

void TestBuiltinsAndAddons() {
  ExpectEq("builtin exports are import's default",
           Await("import('ns:test').then(m => m.default === require('ns:test')"
                 " && require('ns:test').builtin)"),
           "OK 42");
  ExpectEq("unknown builtin", Run("require('ns:nope')"),
           "THROW Error: No such built-in module: ns:nope");
  ExpectEq("a Node-API name",
           Run("[require('host-addon').request, require('host-addon').module]"),
           "[\"host-addon\",null]");
  ExpectEq("a Node-API name that fails", Run("require('host-addon-fails')"),
           "THROW Error: addon boom: host-addon-fails");
  ExpectEq("an addon path gets its module object",
           Run("(() => { const a = require('./addon.node');"
               " return [a.request, a.module.id, typeof a.module.require,"
               " a.module.loaded, a === require('/app/addon.node')]; })()"),
           "[\"/app/addon.node\",\"/app/addon.node\",\"function\",true,true]");
  ExpectEq("an addon path that fails", Run("require('./fails.node')"),
           "THROW Error: addon boom: /app/fails.node");
  ExpectEq("a native library name",
           Run("require('system_lib://libx.node').request"), "\"libx.node\"");
}

void TestEsModules() {
  ExpectEq("require(esm) with a default gets the facade",
           Run("(() => { const m = require('./esm.mjs');"
               " return [m.__esModule, m.default, m.named]; })()"),
           "[true,\"d\",1]");
  ExpectEq("require(esm) without a default gets the namespace",
           Run("require('./esm-only-named.mjs').named"), "2");
  ExpectEq("a .js with ES module syntax is required as one",
           Run("require('./detected').detected"), "3");
  ExpectEq("and import agrees",
           Await("import('./detected.js').then(m => m.detected)"), "OK 3");
  ExpectEq(
      "top-level await in a detected .js",
      Run("require('./detected-tla').late"),
      "THROW Error: require() cannot load ES module '/app/detected-tla.js': "
      "the module graph contains top-level await. Use import() or "
      "createPumpingRequire from ns:module instead.");
  ExpectEq("import of CommonJS shares the require cache",
           Await("import('./imported.js')"
                 ".then(m => m.default === require('./imported'))"),
           "OK true");
}

void TestResolve() {
  ExpectEq("resolve", Run("require.resolve('./a')"), "\"/app/a.js\"");
  ExpectEq("resolve a package", Run("require.resolve('pkg')"),
           "\"/app/node_modules/pkg/index.js\"");
  ExpectEq("resolve a builtin", Run("require.resolve('ns:test')"),
           "\"ns:test\"");
  ExpectEq("resolve an unknown builtin", Run("require.resolve('ns:nope')"),
           "THROW Error: No such built-in module: ns:nope");
  ExpectEq("resolve nothing", Run("require.resolve('./nope')"),
           "THROW Error: Cannot find module './nope' (tried /app/nope) "
           "[MODULE_NOT_FOUND]");
  ExpectEq("resolve with paths",
           Run("require.resolve('./x', { paths: ['/other', 'sub'] })"),
           "\"/other/x.js\"");
  ExpectEq("resolve with relative paths",
           Run("require.resolve('./twin', { paths: ['sub'] })"),
           "\"/app/sub/twin.js\"");
  ExpectEq("resolve with invalid paths",
           Run("require.resolve('./x', { paths: 'sub' })"),
           "THROW TypeError: The property 'options.paths' is invalid. "
           "Received type string ('sub') [ERR_INVALID_ARG_VALUE]");
  ExpectEq(
      "resolve.paths",
      Run("[require.resolve.paths('ns:test'), require.resolve.paths('./x'),"
          " require.resolve.paths('..'), require.resolve.paths('~/x'),"
          " require.resolve.paths('app:///x'), require.resolve.paths('pkg')]"),
      "[null,[\"/app\"],[\"/app\"],[\"/app\"],[\"/app\"],"
      "[\"/app/node_modules\",\"/app/tns_modules\"]]");
  ExpectEq("require of an app: URL",
           Run("[require('app:///sub/twin') === require('./sub/twin'),"
               " require.resolve('app:///sub/twin.js?v=1')]"),
           "[true,\"/app/sub/twin.js\"]");
  ExpectEq("require of an app: URL with a host",
           Run("require('app://sub/twin')"),
           "THROW Error: Cannot find module 'app://sub/twin' "
           "[MODULE_NOT_FOUND]");
  ExpectEq("require of a file: URL",
           Run("[require('file:///app/sub/twin') === require('./sub/twin'),"
               " require('file:///virtual/sub/twin') === require('./sub/twin'),"
               " require.resolve('file:///alias/app/sub/twin.js#h')]"),
           "[true,true,\"/app/sub/twin.js\"]");
  ExpectEq("fileUrlToPath",
           Run("[__nsUrl.fileUrlToPath('app:///sub/a%20b.js?x#y'),"
               " __nsUrl.fileUrlToPath('app://localhost/sub/'),"
               " __nsUrl.fileUrlToPath('app:///'),"
               " __nsUrl.fileUrlToPath('file:///virtual/sub/x.js'),"
               " __nsUrl.fileUrlToPath('file:///alias/app/x.js'),"
               " __nsUrl.fileUrlToPath('file:///other/x.js'),"
               " __nsUrl.fileUrlToPath('app://h/x'),"
               " __nsUrl.fileUrlToPath('app:x'),"
               " __nsUrl.fileUrlToPath('app:///a%2Fb'),"
               " __nsUrl.fileUrlToPath('http://h/x')]"),
           "[\"/app/sub/a b.js\",\"/app/sub\",\"/app\",\"/app/sub/x.js\","
           "\"/app/x.js\",\"/other/x.js\",null,null,null,null]");
  ExpectEq("fileUrlToPath of a non-string", Run("__nsUrl.fileUrlToPath(1)"),
           "THROW TypeError: fileUrlToPath expects a URL string");
  ExpectEq("no require.cache", Run("require.cache"), "undefined");
}

void TestCreateRequire() {
  ExpectEq("createRequire is the directory's require",
           Run("__ns.createRequire('/app/sub') === require('./sub/twin')"),
           "true");
  ExpectEq(
      "createRequire through an alias",
      Run("__ns.createRequire('/alias/app/sub') === require('./sub/twin')"),
      "true");
  ExpectEq("createRequire through a virtual root",
           Run("__ns.createRequire('/virtual/sub') === require('./sub/twin')"),
           "true");
  ExpectEq("createRequire of an app: URL names its file's directory",
           Run("__ns.createRequire('app:///sub/twin.js?x#y') === "
               "require('./sub/twin')"),
           "true");
  ExpectEq("createRequire of an app: URL ending in '/'",
           Run("__ns.createRequire('app:///sub/') === require('./sub/twin')"),
           "true");
  ExpectEq("createRequire of the app root's app: URL",
           Run("__ns.createRequire('app:///') === __ns.createRequire('/app')"),
           "true");
  ExpectEq("an app: URL that names no path", Run("__ns.createRequire('app:x')"),
           "THROW TypeError: The argument 'filename' must be a file URL "
           "object, file URL string, or absolute path string.");
  ExpectEq(
      "a pumping require is another function",
      Run("__ns.createRequire('/app/sub', true) !== require('./sub/twin')"),
      "true");
  ExpectEq("a bad deadline", Run("__ns.createRequire('/app', true, -1)"),
           "THROW TypeError: createRequire: 'deadlineSeconds' must be a "
           "positive finite number");
  ExpectEq("a relative base", Run("__ns.createRequire('app')"),
           "THROW TypeError: The \"dir\" argument must be an absolute path. "
           "Received 'app'");
  ExpectEq("no base", Run("__ns.createRequire(1)"),
           "THROW TypeError: createRequire expects a base directory string");
  ExpectEq("a base outside the app root",
           Run("__ns.createRequire('/other/')('./x')"), "\"other\"");
  ExpectEq("no __nativeRequire", Run("typeof __nativeRequire"),
           "\"undefined\"");
}

std::string Boot(const std::string& path) {
  try {
    loader::BootOptions options;
    options.deadlineSeconds = 2;
    loader::RunMainEntry(Context(), path, options);
    return "settled";
  } catch (const JsError& error) {
    return "JsError " + error.message();
  } catch (const Terminated&) {
    return "Terminated";
  }
}

void TestMain() {
  ExpectEq("no require.main before an entry", Run("require.main"), "undefined");
  ExpectEq("a CommonJS main entry", Boot("/app/main.js"), "settled");
  ExpectEq("is require.main",
           Run("[globalThis.mainIsMain, globalThis.mainSeenFromOther,"
               " require.main.id, require.main.filename]"),
           "[true,[\"/app/main.js\",\"/app/sub/main-reader.js\"],\".\","
           "\"/app/main.js\"]");
}

std::string Entry(const std::string& path) {
  v8::HandleScope scope(g_rt->isolate);
  try {
    return loader::RunCommonJsEntry(Context(), path).IsEmpty() ? "empty"
                                                               : "promise";
  } catch (const JsError& error) {
    return "JsError " + error.message();
  }
}

void TestLaterEntries() {
  ExpectEq("main entry", Boot("/app/main.js"), "settled");
  ExpectEq("a later entry", Entry("/app/tool.js"), "empty");
  ExpectEq("keeps the first require.main",
           Run("[globalThis.toolRuns, globalThis.toolSawMain,"
               " globalThis.toolId, require.main.id]"),
           "[1,\"/app/main.js\",\"/app/tool.js\",\".\"]");
  ExpectEq("the same entry again", Entry("/app/tool.js"), "empty");
  ExpectEq("runs once", Run("globalThis.toolRuns"), "1");
  ExpectEq("a required module", Run("require('./a'), globalThis.aRuns"), "1");
  ExpectEq("as an entry", Entry("/app/a.js"), "empty");
  ExpectEq("is not run again", Run("globalThis.aRuns"), "1");
}

void TestEntryBeforeMain() {
  ExpectEq("an entry before the main one", Entry("/app/tool.js"), "empty");
  ExpectEq("is require.main meanwhile",
           Run("[globalThis.toolSawMain, globalThis.toolId]"),
           "[\"/app/tool.js\",\".\"]");
  ExpectEq("a required module", Run("require('./a'), globalThis.aRuns"), "1");
  ExpectEq("as the main entry", Boot("/app/a.js"), "settled");
  ExpectEq("becomes require.main without running again",
           Run("[require.main.filename, require.main.id, globalThis.aRuns]"),
           "[\"/app/a.js\",\"/app/a.js\",1]");
}

void TestEsMainEntry() {
  ExpectEq("a .js main entry with ES module syntax", Boot("/app/esm-main.js"),
           "settled");
  ExpectEq("runs as an ES module", Run("[globalThis.esmMainRan, require.main]"),
           "[1,null]");
}

void TestWorkerEntry() {
  v8::HandleScope scope(g_rt->isolate);
  v8::MaybeLocal<v8::Promise> pending;
  std::string result;
  try {
    pending = loader::RunCommonJsEntry(Context(), "/app/main.js");
    result = pending.IsEmpty() ? "empty" : "promise";
  } catch (const JsError& error) {
    result = "JsError " + error.message();
  }
  ExpectEq("RunCommonJsEntry", result, "empty");
  ExpectEq("sets require.main", Run("[require.main.id, require.main.filename]"),
           "[\".\",\"/app/main.js\"]");
  try {
    pending = loader::RunCommonJsEntry(Context(), "/app/esm-main.js");
    result = pending.IsEmpty() ? "empty" : "promise";
  } catch (const JsError& error) {
    result = "JsError " + error.message();
  }
  ExpectEq("RunCommonJsEntry of a detected ES module", result, "empty");
  ExpectEq("ran it", Run("globalThis.esmMainRan"), "1");
  try {
    pending = loader::RunCommonJsEntry(Context(), "app/main.js");
    result = "no throw";
  } catch (const JsError& error) {
    result = "JsError " + error.message();
  }
  ExpectEq("a relative entry", result,
           "JsError A CommonJS entry must be an absolute file path: "
           "'app/main.js'");
}

loader::ModuleLoaderState* State() {
  return loader::LoaderStateFor(g_rt->isolate);
}

void Invalidate(const std::string& key) {
  v8::HandleScope scope(g_rt->isolate);
  loader::InvalidateModules(g_rt->isolate, Context(), {key});
}

void TestInvalidateImports() {
  ExpectEq("import with a query",
           Await("import('./a.js?v=1').then(() => globalThis.aRuns)"), "OK 1");
  Invalidate("/app/a.js?v=1");
  ExpectEq("invalidating it drops the require cache entry too",
           std::to_string(State()->requireCache.count("/app/a.js")), "0");
  ExpectEq(
      "so another query runs the file again",
      Await("import('./a.js?v=2')"
            ".then(m => [m.default === require('./a'), globalThis.aRuns])"),
      "OK [true,2]");
  Invalidate("/app/a.js");
  ExpectEq(
      "invalidating the file drops every query's import",
      Await("import('./a.js?v=2')"
            ".then(m => [m.default === require('./a'), globalThis.aRuns])"),
      "OK [true,3]");
}

void TestRunScopes() {
  Scopes();
  Run("require('./cycle-a')");
  ExpectEq("a scope per CommonJS module", Scopes(),
           "/app/cycle-a.js >/app/cycle-b.js");
  Run("require('./throws')");
  Run("require('./a')");
  ExpectEq("a throw leaves its scope", Scopes(), "/app/throws.js /app/a.js");
  Run("require('./cycle-a'), require('./data.json')");
  ExpectEq("none for a cached module or JSON", Scopes(), "");
  ExpectEq("import", Await("import('./imports-cjs.mjs').then(m => 1)"), "OK 1");
  ExpectEq("one scope per ES module evaluation, CommonJS nested", Scopes(),
           "/app/imports-cjs.mjs >/app/imported.js");
  Run("require('./esm-only-named.mjs')");
  ExpectEq("require(esm)", Scopes(), "/app/esm-only-named.mjs");
  ExpectEq("main entry", Boot("/app/main.js"), "settled");
  ExpectEq("the main entry's scopes", Scopes(),
           "/app/main.js >/app/sub/main-reader.js");
  ExpectEq("balanced", std::to_string(g_scopeDepth), "0");
}

void TestRequireFunctionBound() {
  Run("globalThis.held = __ns.createRequire('/app/sub', true, 0.5)");
  for (int round = 0; round < 30; round++) {
    Run("(() => { for (let i = 1; i <= 100; i++)"
        " __ns.createRequire('/app/sub', true, 1 + (" +
        std::to_string(round * 100) + " + i) / 7); })()");
    g_rt->isolate->LowMemoryNotification();
  }
  const size_t size = State()->requireFunctions.size();
  ExpectEq("require functions nobody holds are pruned",
           size < 300 ? "bounded" : std::to_string(size), "bounded");
  ExpectEq("one that is held keeps its identity",
           Run("__ns.createRequire('/app/sub', true, 0.5) === held"), "true");
  ExpectEq("so does a module's",
           Run("require('./sub/twin') === __ns.createRequire('/app/sub')"),
           "true");
}

// The debug global require's warnings logged since the last call.
std::string GlobalRequireWarnings() {
  std::string joined;
  for (const std::string& message : fake_platform::LoggedMessages()) {
    if (message.rfind("NativeScript: require(", 0) == 0) {
      joined += (joined.empty() ? "" : "\n") + message;
    }
  }
  fake_platform::ClearMessages();
  return joined;
}

void TestGlobalRequireWarning() {
  GlobalRequireWarnings();
  ExpectEq("the global require is its own function in a debug build",
           Run("require === __ns.createRequire('/app')"), "false");
  ExpectEq("an ES module's relative global require uses the app root",
           Await("import('./sub/global.mjs').then(m => [m.call('./a'),"
                 " m.call('./a'), m.call('../app/a.js')]"
                 ".every(e => e === require('./a')))"),
           "OK true");
  ExpectEq("warned once per module", GlobalRequireWarnings(),
           "NativeScript: require(\"./a\") in ES module app:///sub/global.mjs "
           "resolves against the app root, not the module's directory. Use "
           "createRequire(import.meta.url) from \"node:module\" for a "
           "module-relative require.");
  ExpectEq(
      "no warning for non-relative specifiers, createRequire, CommonJS,"
      " classic scripts or a module in the app root",
      Await("Promise.all([import('./sub/global-quiet.mjs'),"
            " import('./root-global.mjs')]).then(([quiet, root]) => {"
            " quiet.call('pkg'); quiet.call('~/a'); quiet.call('app:///a');"
            " quiet.created('./a'); require('./sub/cjs-global')('./a');"
            " require('./a'); root.call('./a'); return 'done'; })"),
      "OK \"done\"");
  ExpectEq("none of those warned", GlobalRequireWarnings(), "");
  ExpectEq("a failing relative require still warns",
           Await("import('./sub/global-quiet.mjs').then(m => m.call('..'))"),
           "REJECT THROW Error: Cannot find module '..' (tried /) "
           "[MODULE_NOT_FOUND]");
  ExpectEq("naming the module", GlobalRequireWarnings(),
           "NativeScript: require(\"..\") in ES module "
           "app:///sub/global-quiet.mjs resolves against the app root, not the "
           "module's directory. Use createRequire(import.meta.url) from "
           "\"node:module\" for a module-relative require.");
}

void TestNoGlobalRequireWarningInRelease() {
  GlobalRequireWarnings();
  ExpectEq("the global require is the app root's",
           Run("require === __ns.createRequire('/app')"), "true");
  ExpectEq("a relative global require from an ES module",
           Await("import('./sub/global.mjs')"
                 ".then(m => m.call('./a') === require('./a'))"),
           "OK true");
  ExpectEq("is not warned about", GlobalRequireWarnings(), "");
}

void TestCachedRequireCost() {
  const std::string kCached =
      "require('./a'), require('pkg'), require('./data.json'),"
      " require('./esm.mjs'), require('./detected'), require('host-addon')";
  Run(kCached);
  const int stats = fake_platform::statCalls.load();
  const int reads = fake_platform::readCalls.load();
  const int addons = v8host::nativeAddonCalls.load();
  Run(kCached);
  ExpectEq("a cached require reads and stats nothing",
           std::to_string(fake_platform::statCalls.load() - stats) + " " +
               std::to_string(fake_platform::readCalls.load() - reads),
           "0 0");
  ExpectEq("and asks the platform only about the addon's name",
           std::to_string(v8host::nativeAddonCalls.load() - addons), "1");
  fake_platform::SetFile("/app/node_modules/host-addon/index.js",
                         "module.exports = { request: 'a file' };", "1");
  ExpectEq(
      "an addon still comes before a file require.resolve found",
      Run("[require.resolve('host-addon'), require('host-addon').request]"),
      "[\"/app/node_modules/host-addon/index.js\",\"host-addon\"]");
  auto allocationsOf = [](int times) {
    const std::string loop = "(() => { for (let i = 0; i < " +
                             std::to_string(times) +
                             "; i++) require('./a'), require('pkg'); })()";
    Run(loop);
    const long before = allocations;
    Run(loop);
    return allocations - before;
  };
  const long extra = allocationsOf(1001) - allocationsOf(1);
  ExpectEq("and allocates next to nothing",
           extra < 100 ? "few" : std::to_string(extra) + " per 1000", "few");
}

void TestThrowingMain() {
  ExpectEq("a main entry that throws", Boot("/app/bad-main.js"),
           "JsError Error calling module function /app/bad-main.js: "
           "Error: boom");
  ExpectEq("stays require.main, not loaded",
           Run("[require.main.id, require.main.filename, require.main.loaded]"),
           "[\".\",\"/app/bad-main.js\",false]");
  ExpectEq("and leaves the cache",
           std::to_string(State()->requireCache.count("/app/bad-main.js")),
           "0");
  ExpectEq("a later entry", Entry("/app/tool.js"), "empty");
  ExpectEq("sees it as require.main",
           Run("[globalThis.toolSawMain, globalThis.toolId]"),
           "[\"/app/bad-main.js\",\"/app/tool.js\"]");
  ExpectEq("booting it again", Boot("/app/bad-main.js"),
           "JsError Error calling module function /app/bad-main.js: "
           "Error: boom");
  ExpectEq("runs it again", Run("globalThis.badRuns"), "2");
}

void Terminate(const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetIsolate()->TerminateExecution();
}

void TestTermination() {
  v8::Isolate* isolate = g_rt->isolate;
  {
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = Context();
    context->Global()
        ->Set(context, ToV8String(isolate, "__terminate"),
              v8::Function::New(context, Terminate).ToLocalChecked())
        .Check();
  }
  ExpectEq("termination while a module loads",
           Run("require('./term-outer')").rfind("UNCAUGHT", 0) == 0 ? "uncaught"
                                                                    : "caught",
           "uncaught");
  ExpectEq(
      "every module it was loading leaves the cache",
      std::to_string(State()->requireCache.count("/app/term-outer.js")) + " " +
          std::to_string(State()->requireCache.count("/app/term-inner.js")),
      "0 0");
  ExpectEq("and loads again",
           Run("[require('./term-outer').x, globalThis.outerRuns,"
               " globalThis.innerRuns]"),
           "[1,2,2]");
}

void TestNonLoadingAddons() {
  ExpectEq("a native library the runtime does not load",
           Run("require('system_lib://libz')"),
           "THROW Error: Cannot load native addon libz: this runtime loads "
           "none");
  ExpectEq("an addon that fails without an exception",
           Run("require('host-addon-silent')"),
           "THROW Error: Failed to initialize Node-API module "
           "'host-addon-silent'");
}

void TestOtherEntries() {
  fake_platform::SetFile("/app/entry.mjs",
                         "globalThis.mjsEntryRuns = (globalThis.mjsEntryRuns"
                         " || 0) + 1; export const x = 1;",
                         "1");
  ExpectEq("an .mjs entry", Entry("/app/entry.mjs"), "empty");
  ExpectEq("runs as an ES module",
           Run("[globalThis.mjsEntryRuns, require.main]"), "[1,null]");
  ExpectEq("a JSON entry", Entry("/app/data.json"),
           "JsError Cannot run /app/data.json as an entry: it is not a "
           "JavaScript module");
  ExpectEq("a JSON main entry", Boot("/app/data.json"),
           "JsError Cannot run /app/data.json as an entry: it is not a "
           "JavaScript module");
  ExpectEq("an addon entry", Entry("/app/addon.node"),
           "JsError Cannot run /app/addon.node as an entry: it is not a "
           "JavaScript module");
}

void TestRealDirectories() {
  ExpectEq("a file below a virtual root that exists there",
           Run("require('/virtual/sub/real.js')"),
           "[\"/virtual/sub\",\"virtual sibling\"]");
  ExpectEq("the app root alone",
           Run("(() => { try { require('~'); return 'loaded'; }"
               " catch (e) { return e.code; } })()"),
           "\"MODULE_NOT_FOUND\"");
  fake_platform::SetFile("/app.js", "module.exports = 'beside the root';", "1");
  fake_platform::SetFile("/app/index.js", "module.exports = 'root index';",
                         "1");
  ExpectEq("is a directory", Run("require('~')"), "\"root index\"");
  ExpectEq("resolve with no paths",
           Run("require.resolve('./a', { paths: [] })"),
           "THROW Error: Cannot find module './a' [MODULE_NOT_FOUND]");
}

void TestQuiesce() {
  Run("globalThis.lateRequire = require");
  loader::Quiesce(g_rt->isolate);
  ExpectEq("require after Quiesce", Run("lateRequire('./a')"),
           "THROW Error: The module loader is shutting down");
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  for (int i = 1; i < argc; i++) {
    g_verbose = g_verbose || std::strcmp(argv[i], "-v") == 0;
  }
  v8host::InitializeV8("");
  WithRuntime(false, [] {
    TestFunctionShape();
    TestModuleObject();
    TestCache();
    TestThis(false);
    TestJson();
    TestBuiltinsAndAddons();
    TestEsModules();
    TestResolve();
    TestCreateRequire();
  });
  WithRuntime(true, [] { TestThis(true); });
  WithRuntime(false, TestMain);
  WithRuntime(false, TestLaterEntries);
  WithRuntime(false, TestEntryBeforeMain);
  WithRuntime(false, TestEsMainEntry);
  WithRuntime(false, TestWorkerEntry);
  WithRuntime(false, TestQuiesce);
  WithRuntime(false, TestInvalidateImports);
  WithRuntime(false, TestRequireFunctionBound);
  WithRuntime(false, TestCachedRequireCost);
  WithRuntime(false, TestThrowingMain);
  WithRuntime(false, TestTermination);
  WithRuntime(false, TestNonLoadingAddons);
  WithRuntime(false, TestOtherEntries);
  WithRuntime(false, TestRealDirectories);
  WithRuntime(false, TestNoGlobalRequireWarningInRelease);
  g_debug = true;
  WithRuntime(false, TestGlobalRequireWarning);
  g_debug = false;
  g_recordScopes = true;
  WithRuntime(false, TestRunScopes);
  g_recordScopes = false;
  return v8host::Finish();
}
