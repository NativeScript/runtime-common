#ifndef NATIVESCRIPT_COMMON_LOADER_NS_MODULE_BINDING_H_
#define NATIVESCRIPT_COMMON_LOADER_NS_MODULE_BINDING_H_

#include <v8.h>

// The native half of the `ns:module` builtin: loader mechanism for dev
// tooling. HMR policy (import.meta.hot, reloads, the dev server protocol)
// stays in the JS dev client. Each runtime's ns-module.js shapes and freezes
// the exports.
namespace nativescript::common::loader {

// Adds to `binding`:
// - configureLoader(config): `config` may hold `importMap` (an object or a
//   JSON string), `volatilePatterns` (strings) and `canonicalization`
//   ({stripParams, forPathPrefixes, preserveQueryFor}, each strings). Any
//   other key, a wrong type or an invalid import map throws a TypeError and
//   changes nothing.
// - invalidateModules(urls), getLoadedModuleUrls();
// - setHttpCacheEnabled(enabled), clearHttpCache();
// - createRequire(baseDir, pumping, deadlineSeconds, throwOnTimeout,
//   pumpRunLoop): RequireFunctionFor(dir, options), `dir` being
//   FileUrlPathToPath(baseDir) since ns-module.js hands over a file: URL's
//   path, and `options` Require(pumping ? kSyncPumping : kSyncStrict) with
//   each of the last three that is not undefined applied. A deadline that is
//   not a positive finite number throws a TypeError, as a base directory that
//   is not an absolute path string does.
// With `diagnostics` (debug builds), test diagnostics too:
// canonicalizeHttpUrlKey(url), remoteUrlMatchesAllowlist(url, entries),
// httpFetchDiagnostics(url) and streamedCompileStats().
//
// No member lets a C++ exception reach V8. False, with an exception pending
// or a failed define, when `binding` could not be filled. Isolate thread.
bool BuildNsModuleBinding(v8::Local<v8::Context> context,
                          v8::Local<v8::Object> binding, bool diagnostics);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_NS_MODULE_BINDING_H_
