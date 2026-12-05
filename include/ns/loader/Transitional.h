#ifndef NATIVESCRIPT_COMMON_LOADER_TRANSITIONAL_H_
#define NATIVESCRIPT_COMMON_LOADER_TRANSITIONAL_H_

#include <v8.h>

#include <string>
#include <string_view>

#include "ns/loader/FileCompile.h"

// Up-calls into each runtime's module code while step 6 moves that code into
// the core. Each one names the unit that deletes it. Implemented once by each
// runtime, like ns/Platform.h.
namespace nativescript::common::platform {

// The text a file module at `path` (canonical) is wrapped in before it
// compiles: none for an ES module. Q13, still open: iOS wraps a .js file
// reached through import in the CommonJS function wrapper; Android wraps
// nothing. The views refer to static storage. Isolate thread.
loader::SourceWrap FileModuleSourceWrap(std::string_view path);

// Compiles `jsonText` as a JSON module registered under `key` and reported as
// `url`, instantiated and evaluated: it has no imports. A registered module
// that has evaluated is returned as it is. Empty, with an exception pending,
// when it fails. Deleted by 6.5, which brings JSON modules into the core.
// Isolate thread, with `context` entered.
v8::MaybeLocal<v8::Module> CompileJsonModule(v8::Isolate* isolate,
                                             v8::Local<v8::Context> context,
                                             const std::string& jsonText,
                                             const std::string& key,
                                             const std::string& url);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_LOADER_TRANSITIONAL_H_
