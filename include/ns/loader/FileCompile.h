#ifndef NATIVESCRIPT_COMMON_LOADER_FILE_COMPILE_H_
#define NATIVESCRIPT_COMMON_LOADER_FILE_COMPILE_H_

#include <v8.h>

#include <array>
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
                                               const std::string& scriptOrigin);

// The same for a classic script, compiled in `context`. `wrap` is the
// CommonJS function wrapper, or empty for a script that runs as it is.
v8::MaybeLocal<v8::Script> CompileFileClassicScript(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin,
    SourceWrap wrap);

// The parameters of a CommonJS function, in Node's order: callers pass the
// arguments in this order.
inline constexpr std::array<std::string_view, 5> kCommonJsParameters = {
    "exports", "require", "module", "__filename", "__dirname"};

// The CommonJS function for the file at `logicalPath`, compiled in `context`
// with ScriptCompiler::CompileFunction and kCommonJsParameters. No text is
// added to the source, so V8's lines and columns are the file's. Fails as
// CompileFileEsModule does; its cache is a kCommonJsFunction file.
// When CompileFileModule's detection compiled the file as CommonJS for the
// same Stat, `scriptOrigin` and `context`, returns that function without
// reading the file again; a detection compile serves one call. Isolate
// thread, under the Locker, inside a HandleScope.
v8::MaybeLocal<v8::Function> CompileFileCommonJs(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin);

struct RequiredSource {
  // Empty, with V8's exception pending, when the file did not compile.
  v8::Local<v8::Function> function;
  // The file is an ES module for require(esm); `function` is empty.
  bool esModule = false;
};

// require()'s compile of the file at `logicalPath`: CompileFileCommonJs,
// except that a .js file CompileFileModule would detect as an ES module (by
// the same rules, and the same remembered format) is reported as `esModule`
// instead of failing to compile. A .js file that compiles is remembered as
// CommonJS for import. Fails otherwise as CompileFileCommonJs does.
RequiredSource CompileFileForRequire(v8::Isolate* isolate,
                                     v8::Local<v8::Context> context,
                                     const std::string& logicalPath,
                                     const std::string& scriptOrigin);

// The file module import loads from `logicalPath`, by its extension:
// - .mjs: an ES module.
// - .js: an ES module when it has ES module syntax, otherwise CommonJS, as
//   Node detects it (containsModuleSyntax): it compiles as a CommonJS
//   function first, and is an ES module when that fails on an import or
//   export statement or import.meta, or on top-level await or a redeclared
//   CommonJS name and it then compiles as a module. A CommonJS file becomes a
//   synthetic module whose `default` and `module.exports` exports are
//   loader::RequireFile of the file, read when it evaluates; its
//   syntax errors surface there. The format is remembered for the file's
//   Stat: in the isolate, and across isolates and boots in the kEsModule code
//   cache file while the code cache is on.
// - anything else (.cjs included): CommonJS, as a .js file detected as
//   CommonJS is, without reading the source. .json files never come here.
// Fails as CompileFileEsModule does. Isolate thread, under the Locker, inside
// a HandleScope.
v8::MaybeLocal<v8::Module> CompileFileModule(v8::Isolate* isolate,
                                             v8::Local<v8::Context> context,
                                             const std::string& logicalPath,
                                             const std::string& scriptOrigin);

// Cached data that owns `bytes`, for a v8::ScriptCompiler::Source (release
// it) or ScriptCompiler::StartConsumingCodeCacheOnBackground.
std::unique_ptr<v8::ScriptCompiler::CachedData> ToCachedData(
    CodeCacheBytes bytes);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_FILE_COMPILE_H_
