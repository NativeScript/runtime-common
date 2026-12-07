#ifndef NATIVESCRIPT_COMMON_LOADER_NS_MODULE_BINDING_H_
#define NATIVESCRIPT_COMMON_LOADER_NS_MODULE_BINDING_H_

#include <v8.h>

// The native halves of the `ns:module` builtin, loader mechanism for dev
// tooling, and of the loader-backed part of `ns:url`. HMR policy
// (import.meta.hot, reloads, the dev server protocol) stays in the JS dev
// client. Each runtime's ns-module.js and ns-url.js shape and freeze the
// exports.
namespace nativescript::common::loader {

// Adds to `binding`:
// - configureLoader(config): `config` may hold `importMap` (an object or a
//   JSON string), `volatilePatterns` (strings) and `canonicalization`
//   ({stripParams, forPathPrefixes, preserveQueryFor}, each strings). Any
//   other key, a wrong type or an invalid import map throws a TypeError and
//   changes nothing.
// - invalidateModules(urls), getLoadedModuleUrls();
// - setHttpCacheEnabled(enabled), clearHttpCache();
// - createRequire(base, pumping, deadlineSeconds, throwOnTimeout,
//   pumpRunLoop): RequireFunctionFor(dir, options). An absolute `base` is a
//   directory, and `dir` is FileUrlPathToPath(base), since ns-module.js
//   hands over a file: URL's path. An app: URL `base` names a file under
//   appRoot (FileUrlToPath), and `dir` is its directory, or the path itself
//   when the URL's path ends in '/'. `options` is Require(pumping ?
//   kSyncPumping : kSyncStrict) with each of the last three that is not
//   undefined applied. A deadline that is not a positive finite number
//   throws a TypeError, as a base that is neither does, or an app: URL that
//   names no path.
// With `diagnostics` (debug builds), test diagnostics too:
// canonicalizeHttpUrlKey(url), remoteUrlMatchesAllowlist(url, entries),
// httpFetchDiagnostics(url) and streamedCompileStats().
//
// No member lets a C++ exception reach V8. False, with an exception pending
// or a failed define, when `binding` could not be filled. Isolate thread.
bool BuildNsModuleBinding(v8::Local<v8::Context> context,
                          v8::Local<v8::Object> binding, bool diagnostics);

// Adds to `binding` fileUrlToPath(url): the path FileUrlToPath gives for a
// file: or app: URL string, so a URL the runtime spells for an app file
// (app:, appRootOrigin, a virtual root) gives the file's real path; undefined
// where it gives none. A non-string throws a TypeError. Same failure
// contract as BuildNsModuleBinding.
bool BuildNsUrlBinding(v8::Local<v8::Context> context,
                       v8::Local<v8::Object> binding);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_NS_MODULE_BINDING_H_
