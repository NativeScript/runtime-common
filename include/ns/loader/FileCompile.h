#ifndef NATIVESCRIPT_COMMON_LOADER_FILE_COMPILE_H_
#define NATIVESCRIPT_COMMON_LOADER_FILE_COMPILE_H_

#include <v8.h>

#include <memory>
#include <string>
#include <string_view>

#include "ns/loader/CodeCache.h"

// Compiling an app file with the code cache: read it through
// platform::ReadFile, consume a fresh cache, compile, and queue creation of a
// cache when there was none or V8 rejected it (ns/loader/CodeCacheQueue.h).
namespace nativescript::common::loader {

// Text put around the file's contents before V8 compiles them.
struct SourceWrap {
  std::string_view prefix;
  std::string_view suffix;
};

// Compiles the file at `logicalPath` as an ES module. Never registers,
// instantiates or evaluates it.
// - Throws JsError "Cannot find module <path>" when platform::Stat finds no
//   file there, and "Cannot read module <path>" when platform::ReadFile fails.
// - A compile error returns empty, with V8's exception pending for the
//   caller's TryCatch.
// `scriptOrigin` is the resource name V8 reports; the cache is keyed on
// `logicalPath`. Isolate thread, under the Locker, inside a HandleScope.
v8::MaybeLocal<v8::Module> CompileFileEsModule(v8::Isolate* isolate,
                                               const std::string& logicalPath,
                                               const std::string& scriptOrigin,
                                               SourceWrap wrap = {});

// The same for a classic script, compiled in `context`. `wrap` is the
// CommonJS function wrapper, or empty for a script that runs as it is.
v8::MaybeLocal<v8::Script> CompileFileClassicScript(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin,
    SourceWrap wrap);

// Cached data that owns `bytes`, for a v8::ScriptCompiler::Source (release
// it) or ScriptCompiler::StartConsumingCodeCacheOnBackground.
std::unique_ptr<v8::ScriptCompiler::CachedData> ToCachedData(
    CodeCacheBytes bytes);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_FILE_COMPILE_H_
