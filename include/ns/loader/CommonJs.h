#ifndef NATIVESCRIPT_COMMON_LOADER_COMMON_JS_H_
#define NATIVESCRIPT_COMMON_LOADER_COMMON_JS_H_

#include <v8.h>

#include <string>
#include <string_view>

#include "ns/JsError.h"
#include "ns/loader/EvaluationPolicy.h"
#include "ns/loader/RequireResolver.h"

// require(), owned by the core: resolution (ns/loader/RequireResolver.h)
// through per-isolate memos, the require cache, module objects and the
// require functions themselves.
//
// The require cache holds one module object per canonical path, for
// CommonJS, JSON and native addon files; import of a CommonJS or a
// query-less JSON file reads the same entry. An ES module required is held
// by the module registry, never by the require cache. InvalidateModules
// drops the entries of the paths it names, and of a CommonJS file every
// import of it whatever its query, and clears the memos.
//
// Everything runs on the isolate's thread, under its Locker, inside a
// HandleScope with `context` entered, once loader::InstallLoader has run,
// and throws JsError or Terminated (ns/JsError.h) in every build: after
// loader::Quiesce, JsError "The module loader is shutting down".
namespace nativescript::common::loader {

// What `specifier` from `fromDir` (empty for appRoot) last resolved to,
// without touching the file system; null when it has not resolved to
// anything since the memos were last cleared. Valid until the next call into
// this header or InvalidateModules. The file may have gone since: a caller that
// no longer holds the module at its `path` resolves again with
// ResolveRequireFor.
const RequireResolution* CachedRequireResolution(v8::Isolate* isolate,
                                                 std::string_view specifier,
                                                 std::string_view fromDir);

// ResolveRequire, always probing; a resolution that found something is
// remembered for CachedRequireResolution.
RequireResolution ResolveRequireFor(v8::Isolate* isolate,
                                    std::string_view specifier,
                                    std::string_view fromDir);

// What require() throws for a resolution that found nothing: an Error whose
// message is RequireErrorMessage and whose `code` is RequireErrorCode, plus
// an empty `requireStack` for MODULE_NOT_FOUND, as in Node; a TypeError for
// kInvalidEntryPath and kInvalidEntryUrl.
JsError RequireError(v8::Isolate* isolate, const RequireResolution& resolution);

// Adds `require` to `context`'s global object:
// RequireFunctionFor(appRoot, Require(kSyncStrict)). Under
// LoaderConfig::isDebug it is a function of its own that resolves the same
// way and logs, once per ES module, a relative specifier an ES module outside
// the app root's own directory passes it.
void InstallCommonJs(v8::Local<v8::Context> context);

// The require function of a module in `dir` whose ES modules load under
// `options`: one per (dir, options) per isolate while anything holds it, so
// `module.require === require` within a module and two modules in one
// directory share it; one nothing holds any more is collected. A native
// function: `name` "require", `length` 1, not a constructor. `dir` is
// absolute and keyed as CanonicalFilePath spells it; a relative one throws a
// TypeError.
//
// Calling it with `id`:
// - a non-string `id` throws Node's TypeError ('The "id" argument must be
//   of type string. Received ...');
// - an ns: or node: name is the builtin's exports (platform::BuiltinModule's
//   `default`), or its failure;
// - a bare name a native addon registered is platform::RequireNativeAddon's;
//   an empty result without an exception throws "Failed to initialize
//   Node-API module '<id>'". A name it declined is never asked again;
// - a name that resolved before to a file still in the require cache is
//   that module's exports, without touching the file system, and one that
//   resolved to an ES module is RequireEsModule's;
// - an http(s) URL throws "NativeScript: require() of URL module is not
//   supported: <id>. Use dynamic import() instead.";
// - otherwise ResolveRequire from `dir`, throwing RequireError for nothing
//   found, and the module object's exports from the require cache, or:
//   - CommonJS (a .js file only when it has no ES module syntax, as
//     CompileFileForRequire detects it): compiled with CompileFileCommonJs
//     and called with kCommonJsParameters, `this` per
//     LoaderConfig::commonJsThisHasExtends, inside
//     LoaderConfig::moduleRunScope named by its path. Its module object is in
//     the cache while it runs, so a cycle sees the exports so far, and leaves
//     it when the call throws; the throw is rethrown as it is, as is a
//     compile error;
//   - JSON: read through platform::ReadFile and parsed, a BOM dropped; any
//     JSON value, primitives included; a SyntaxError "<path>: <message>";
//   - an ES module: RequireEsModule(context, path, options);
//   - a native addon path: platform::RequireNativeAddon with the module
//     object, which is cached first; nullopt throws "Cannot load native
//     addon <path>: this runtime loads none".
//
// The function has:
// - `resolve(request[, {paths}])`: the path require() would load, or the
//   builtin's name, throwing what require() throws when nothing is found.
//   Each of `paths` (absolute, or relative to `dir`) is a directory to
//   resolve from instead of `dir`, in order. Native addon names are not
//   resolved: only files are;
// - `resolve.paths(request)`: null for a builtin; [dir] for a request
//   starting with "./", "../" or equal to "." or ".."; [appRoot] for an
//   app-root (~ or app:) one; RequireLookupPaths(dir) otherwise, as Node's
//   _resolveLookupPaths;
// - `main`: the module object of the CommonJS main entry (RunMainEntry), or
//   until it runs, of the first RunCommonJsEntry; undefined before one ran or
//   for an ES module entry.
//
// A module object has `id` (read-only, non-configurable), `path` (its
// directory), `exports`, `filename`, `loaded` (true once its code returned),
// `paths` (RequireLookupPaths of its directory, computed when first read)
// and `require`. `filename` is the canonical path, and so is `id`, except
// "." for a module loaded as require.main, as in Node; a module that was in
// the require cache before it became require.main keeps its path.
v8::Local<v8::Function> RequireFunctionFor(
    v8::Local<v8::Context> context, std::string_view dir,
    const ModuleEvaluationOptions& options);

// module.exports of the CommonJS file at canonical `path`, through the
// require cache: what import of a CommonJS file evaluates to. Always
// CommonJS, without ES module syntax detection; its modules' requires use
// Require(kSyncStrict).
v8::Local<v8::Value> RequireFile(v8::Local<v8::Context> context,
                                 const std::string& path);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_COMMON_JS_H_
