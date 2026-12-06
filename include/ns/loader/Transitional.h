#ifndef NATIVESCRIPT_COMMON_LOADER_TRANSITIONAL_H_
#define NATIVESCRIPT_COMMON_LOADER_TRANSITIONAL_H_

#include <v8.h>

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

// Adds `createRequire` to the ns:module binding: the runtime's CommonJS
// require bound to a directory. False, with an exception pending, when it
// could not. Deleted by step 7, which moves the CommonJS loader.
bool InstallCreateRequireBinding(v8::Local<v8::Context> context,
                                 v8::Local<v8::Object> binding);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_LOADER_TRANSITIONAL_H_
