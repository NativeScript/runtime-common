#ifndef NATIVESCRIPT_COMMON_LOADER_COMMON_JS_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_COMMON_JS_INTERNAL_H_

#include <v8.h>

#include <string>

// Shared between require() (ns/loader/CommonJs.h), import and boot. Same
// threading and throws as that header.
namespace nativescript::common::loader {

// The JSON file at canonical `path`, one value for require() and a
// query-less import, as in Node: the exports of its require cache entry, or
// the file read, parsed (a SyntaxError names `label`) and cached.
v8::Local<v8::Value> RequireJsonFile(v8::Local<v8::Context> context,
                                     const std::string& path,
                                     const std::string& label);

// Runs the file at canonical `path` as require() does, under
// Require(kSyncStrict): nothing when the require cache already holds it. Its
// module object becomes require.main when `mainEntry` (the app's entry) or
// when no entry has yet. False, with nothing run, for a .js file with ES
// module syntax, which the caller runs as an ES module entry.
bool RunCommonJsEntryFile(v8::Local<v8::Context> context,
                          const std::string& path, bool mainEntry);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_COMMON_JS_INTERNAL_H_
