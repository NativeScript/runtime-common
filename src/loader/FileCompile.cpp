#include "ns/loader/FileCompile.h"

#include <algorithm>
#include <array>
#include <climits>
#include <optional>
#include <string_view>
#include <utility>

#include "loader/ImportInternal.h"
#include "loader/LoaderStateInternal.h"
#include "ns/AppFiles.h"
#include "ns/JsError.h"
#include "ns/LoaderConfig.h"
#include "ns/V8Helpers.h"
#include "ns/loader/CodeCacheQueue.h"
#include "ns/loader/LoaderState.h"

namespace nativescript::common::loader {

namespace {

// `text` as a V8 string; throws JsError, prefixed with `failure`, when V8
// cannot make one (too long, out of memory).
v8::Local<v8::String> NewString(v8::Isolate* isolate, std::string_view text,
                                const std::string& failure) {
  if (text.size() > INT_MAX) {
    throw JsError(failure + ": too large", JsErrorType::kRangeError);
  }
  v8::TryCatch tc(isolate);
  v8::Local<v8::String> out;
  if (!v8::String::NewFromUtf8(isolate, text.data(), v8::NewStringType::kNormal,
                               static_cast<int>(text.size()))
           .ToLocal(&out)) {
    JsError::ThrowCaught(isolate, tc, failure);
  }
  return out;
}

struct PreparedSource {
  v8::Local<v8::String> text;
  v8::Local<v8::String> origin;
  std::optional<CodeCacheEntry> cache;
  // A fresh cache for exactly the bytes in `text`, or null.
  std::unique_ptr<v8::ScriptCompiler::CachedData> cached;
};

FileInfo StatSource(const std::string& logicalPath) {
  std::optional<FileInfo> info = platform::Stat(logicalPath);
  if (!info || !info->isFile) {
    throw JsError("Cannot find module " + logicalPath);
  }
  return std::move(*info);
}

v8::Local<v8::String> ReadSource(v8::Isolate* isolate,
                                 const std::string& logicalPath,
                                 SourceWrap wrap) {
  std::string body;
  if (!platform::ReadFile(logicalPath, body)) {
    throw JsError("Cannot read module " + logicalPath);
  }
  const std::string failure = "Cannot read module " + logicalPath;
  if (wrap.prefix.empty() && wrap.suffix.empty()) {
    return NewString(isolate, body, failure);
  }
  std::string wrapped;
  wrapped.reserve(wrap.prefix.size() + body.size() + wrap.suffix.size());
  wrapped.append(wrap.prefix).append(body).append(wrap.suffix);
  body = std::string();
  return NewString(isolate, wrapped, failure);
}

PreparedSource Prepare(v8::Isolate* isolate, const std::string& logicalPath,
                       const std::string& scriptOrigin, SourceWrap wrap,
                       CodeCacheKind kind, const char* originFailure,
                       const FileInfo& info) {
  PreparedSource prepared;
  prepared.text = ReadSource(isolate, logicalPath, wrap);
  prepared.origin =
      NewString(isolate, scriptOrigin, originFailure + logicalPath);
  const LoaderConfig& config = LoaderConfigFor(isolate);
  prepared.cache = CodeCacheEntryFor(logicalPath, kind, info, config);
  if (prepared.cache) {
    std::optional<CodeCacheBytes> bytes = LoadCodeCache(*prepared.cache);
    // The cache matches the Stat taken before the read. Only a debug build
    // pays a second Stat to confirm the bytes read still match it; V8 checks
    // a cache against the source's length alone.
    if (bytes && (!config.isDebug ||
                  SourceUnchanged(logicalPath, prepared.cache->source))) {
      prepared.cached = ToCachedData(std::move(*bytes));
    }
  }
  return prepared;
}

constexpr const char* kEsModuleOriginFailure =
    "Failed to create URL string for ES module ";
constexpr const char* kScriptOriginFailure =
    "Failed to create URL string for script ";

std::array<v8::Local<v8::String>, kCommonJsParameters.size()>
CommonJsParameterNames(v8::Isolate* isolate) {
  std::array<v8::Local<v8::String>, kCommonJsParameters.size()> names;
  for (size_t i = 0; i < names.size(); i++) {
    names[i] = ToV8String(isolate, kCommonJsParameters[i]);
  }
  return names;
}

// The detection compile and CompileFileCommonJs share this, so a detected
// function is the one require() would compile.
v8::MaybeLocal<v8::Function> CompileCommonJsFunction(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    v8::ScriptCompiler::Source* source,
    v8::ScriptCompiler::CompileOptions options) {
  auto params = CommonJsParameterNames(isolate);
  return v8::ScriptCompiler::CompileFunction(
      context, source, params.size(), params.data(), 0, nullptr, options);
}

v8::ScriptOrigin ModuleScriptOrigin(v8::Local<v8::String> name) {
  return v8::ScriptOrigin(name, 0, 0, false, -1, v8::Local<v8::Value>(), false,
                          false, /*is_module=*/true);
}

v8::MaybeLocal<v8::Module> CompilePrepared(v8::Isolate* isolate,
                                           PreparedSource prepared) {
  v8::ScriptOrigin origin = ModuleScriptOrigin(prepared.origin);
  // The Source owns the cached data; `cached` stays valid for the verdict.
  v8::ScriptCompiler::CachedData* cached = prepared.cached.release();
  v8::ScriptCompiler::Source source(prepared.text, origin, cached);
  v8::Local<v8::Module> module;
  if (!v8::ScriptCompiler::CompileModule(
           isolate, &source,
           cached != nullptr ? v8::ScriptCompiler::kConsumeCodeCache
                             : v8::ScriptCompiler::kNoCompileOptions)
           .ToLocal(&module)) {
    return v8::MaybeLocal<v8::Module>();
  }
  if (prepared.cache && (cached == nullptr || cached->rejected)) {
    QueueCodeCache(isolate, module->GetUnboundModuleScript(),
                   std::move(*prepared.cache));
  }
  return module;
}

bool EndsWith(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

// Node's lists (node_contextify.cc), matched against V8's message the same
// way: a CommonJS compile that fails with one of the first is ES module
// syntax; with one of the others, the source may be valid only as a module.
constexpr std::array<std::string_view, 3> kEsModuleSyntaxErrors = {
    "Cannot use import statement outside a module",
    "Unexpected token 'export'",
    "Cannot use 'import.meta' outside a module",
};
constexpr std::array<std::string_view, 8> kMaybeEsModuleErrors = {
    "Identifier 'module' has already been declared",
    "Identifier 'exports' has already been declared",
    "Identifier 'require' has already been declared",
    "Identifier '__filename' has already been declared",
    "Identifier '__dirname' has already been declared",
    "await is only valid in async functions and the top level bodies of "
    "modules",
    "missing ) after argument list",
    "SyntaxError: Unexpected",
};

template <size_t N>
bool ContainsAny(std::string_view message,
                 const std::array<std::string_view, N>& needles) {
  for (std::string_view needle : needles) {
    if (message.find(needle) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

struct Detection {
  ModuleFormat format = ModuleFormat::kCommonJs;
  // The module the second compile made, when there was one.
  v8::Local<v8::Module> module;
  // The CommonJS function, when the first compile succeeded.
  v8::Local<v8::Function> function;
};

Detection DetectModuleFormat(v8::Isolate* isolate,
                             v8::Local<v8::Context> context,
                             v8::Local<v8::String> text,
                             v8::Local<v8::String> origin) {
  std::string message;
  {
    v8::TryCatch tc(isolate);
    v8::ScriptOrigin scriptOrigin(origin);
    v8::ScriptCompiler::Source source(text, scriptOrigin);
    v8::Local<v8::Function> function;
    if (CompileCommonJsFunction(isolate, context, &source,
                                v8::ScriptCompiler::kNoCompileOptions)
            .ToLocal(&function)) {
      return {ModuleFormat::kCommonJs, {}, function};
    }
    if (tc.HasTerminated() || isolate->IsExecutionTerminating()) {
      throw Terminated();
    }
    if (tc.Message().IsEmpty()) {
      return {};
    }
    message = ToString(isolate, tc.Message()->Get());
  }
  if (ContainsAny(message, kEsModuleSyntaxErrors)) {
    return {ModuleFormat::kEsModule, {}, {}};
  }
  if (!ContainsAny(message, kMaybeEsModuleErrors)) {
    return {};
  }
  v8::TryCatch tc(isolate);
  v8::ScriptOrigin scriptOrigin = ModuleScriptOrigin(origin);
  v8::ScriptCompiler::Source source(text, scriptOrigin);
  v8::Local<v8::Module> module;
  if (v8::ScriptCompiler::CompileModule(isolate, &source).ToLocal(&module)) {
    return {ModuleFormat::kEsModule, module, {}};
  }
  if (tc.HasTerminated() || isolate->IsExecutionTerminating()) {
    throw Terminated();
  }
  return {};
}

std::optional<ModuleFormat> RememberedFormat(ModuleLoaderState* state,
                                             const std::string& logicalPath,
                                             const FileInfo& info) {
  if (state == nullptr) {
    return std::nullopt;
  }
  auto it = state->detectedFormats.find(logicalPath);
  if (it == state->detectedFormats.end() || it->second.size != info.size ||
      it->second.freshnessToken != info.freshnessToken) {
    return std::nullopt;
  }
  return it->second.format;
}

void RememberFormat(ModuleLoaderState* state, const std::string& logicalPath,
                    const FileInfo& info, ModuleFormat format) {
  if (state == nullptr || info.freshnessToken.empty()) {
    return;
  }
  state->detectedFormats[logicalPath] =
      DetectedModuleFormat{info.size, info.freshnessToken, format};
}

void KeepDetectedFunction(ModuleLoaderState* state, v8::Isolate* isolate,
                          const std::string& logicalPath,
                          const std::string& scriptOrigin, const FileInfo& info,
                          v8::Local<v8::Function> function) {
  if (state == nullptr || state->closing || function.IsEmpty() ||
      info.freshnessToken.empty()) {
    return;
  }
  ForgetDetectedCommonJsFunction(*state, logicalPath);
  auto& kept = state->detectedCommonJsFunctions;
  while (kept.size() >= kMaxDetectedCommonJsFunctions) {
    kept.pop_front();
  }
  DetectedCommonJsFunction detected{
      logicalPath, info.size, info.freshnessToken, scriptOrigin, {}};
  detected.function.Reset(isolate, function);
  kept.push_back(std::move(detected));
}

// The function kept for `logicalPath`, removed; empty when there is none or
// it was compiled for another Stat, origin or context.
v8::Local<v8::Function> TakeDetectedFunction(ModuleLoaderState* state,
                                             v8::Isolate* isolate,
                                             v8::Local<v8::Context> context,
                                             const std::string& logicalPath,
                                             const std::string& scriptOrigin,
                                             const FileInfo& info) {
  if (state == nullptr) {
    return v8::Local<v8::Function>();
  }
  auto& kept = state->detectedCommonJsFunctions;
  auto it = std::find_if(kept.begin(), kept.end(),
                         [&](const DetectedCommonJsFunction& detected) {
                           return detected.path == logicalPath;
                         });
  if (it == kept.end()) {
    return v8::Local<v8::Function>();
  }
  const DetectedCommonJsFunction detected = std::move(*it);
  kept.erase(it);
  if (detected.size != info.size ||
      detected.freshnessToken != info.freshnessToken ||
      detected.origin != scriptOrigin) {
    return v8::Local<v8::Function>();
  }
  v8::Local<v8::Function> function = detected.function.Get(isolate);
  v8::Local<v8::Context> creation;
  if (!function->GetCreationContext(isolate).ToLocal(&creation) ||
      creation != context) {
    return v8::Local<v8::Function>();
  }
  return function;
}

v8::Local<v8::Module> CommonJsModuleFor(v8::Isolate* isolate,
                                        const std::string& logicalPath,
                                        const std::string& scriptOrigin) {
  return CreateCommonJsModule(
      isolate,
      NewString(isolate, scriptOrigin, kEsModuleOriginFailure + logicalPath));
}

v8::MaybeLocal<v8::Module> CompileJsFileModule(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin) {
  const FileInfo info = StatSource(logicalPath);
  ModuleLoaderState* state = LoaderStateFor(isolate);
  std::optional<CodeCacheEntry> cache = CodeCacheEntryFor(
      logicalPath, CodeCacheKind::kEsModule, info, LoaderConfigFor(isolate));
  std::optional<ModuleFormat> format =
      RememberedFormat(state, logicalPath, info);
  if (!format && cache) {
    format = FreshModuleFormat(*cache);
    if (format) {
      RememberFormat(state, logicalPath, info, *format);
    }
  }
  if (format == ModuleFormat::kCommonJs) {
    return CommonJsModuleFor(isolate, logicalPath, scriptOrigin);
  }
  if (format == ModuleFormat::kEsModule) {
    return CompilePrepared(isolate, Prepare(isolate, logicalPath, scriptOrigin,
                                            {}, CodeCacheKind::kEsModule,
                                            kEsModuleOriginFailure, info));
  }

  v8::Local<v8::String> text = ReadSource(isolate, logicalPath, {});
  v8::Local<v8::String> origin =
      NewString(isolate, scriptOrigin, kEsModuleOriginFailure + logicalPath);
  Detection detection = DetectModuleFormat(isolate, context, text, origin);
  RememberFormat(state, logicalPath, info, detection.format);
  if (detection.format == ModuleFormat::kCommonJs) {
    KeepDetectedFunction(state, isolate, logicalPath, scriptOrigin, info,
                         detection.function);
    if (cache) {
      cache->format = ModuleFormat::kCommonJs;
      PostCodeCacheWrite(std::move(*cache), nullptr, 0);
    }
    return CreateCommonJsModule(isolate, origin);
  }
  if (!detection.module.IsEmpty()) {
    if (cache) {
      QueueCodeCache(isolate, detection.module->GetUnboundModuleScript(),
                     std::move(*cache));
    }
    return detection.module;
  }
  PreparedSource prepared;
  prepared.text = text;
  prepared.origin = origin;
  prepared.cache = std::move(cache);
  return CompilePrepared(isolate, std::move(prepared));
}

}  // namespace

v8::MaybeLocal<v8::Module> CompileFileEsModule(
    v8::Isolate* isolate, const std::string& logicalPath,
    const std::string& scriptOrigin) {
  return CompilePrepared(
      isolate,
      Prepare(isolate, logicalPath, scriptOrigin, {}, CodeCacheKind::kEsModule,
              kEsModuleOriginFailure, StatSource(logicalPath)));
}

v8::MaybeLocal<v8::Module> CompileFileModule(v8::Isolate* isolate,
                                             v8::Local<v8::Context> context,
                                             const std::string& logicalPath,
                                             const std::string& scriptOrigin) {
  if (EndsWith(logicalPath, ".mjs")) {
    return CompileFileEsModule(isolate, logicalPath, scriptOrigin);
  }
  if (EndsWith(logicalPath, ".js")) {
    return CompileJsFileModule(isolate, context, logicalPath, scriptOrigin);
  }
  StatSource(logicalPath);
  return CommonJsModuleFor(isolate, logicalPath, scriptOrigin);
}

v8::MaybeLocal<v8::Script> CompileFileClassicScript(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin,
    SourceWrap wrap) {
  PreparedSource prepared = Prepare(
      isolate, logicalPath, scriptOrigin, wrap, CodeCacheKind::kClassicScript,
      kScriptOriginFailure, StatSource(logicalPath));
  v8::ScriptOrigin origin(prepared.origin);
  v8::ScriptCompiler::CachedData* cached = prepared.cached.release();
  v8::ScriptCompiler::Source source(prepared.text, origin, cached);
  v8::Local<v8::Script> script;
  if (!v8::ScriptCompiler::Compile(context, &source,
                                   cached != nullptr
                                       ? v8::ScriptCompiler::kConsumeCodeCache
                                       : v8::ScriptCompiler::kNoCompileOptions)
           .ToLocal(&script)) {
    return v8::MaybeLocal<v8::Script>();
  }
  if (prepared.cache && (cached == nullptr || cached->rejected)) {
    QueueCodeCache(isolate, script->GetUnboundScript(),
                   std::move(*prepared.cache));
  }
  return script;
}

namespace {

v8::MaybeLocal<v8::Function> CompileCommonJsFile(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin,
    const FileInfo& info) {
  v8::Local<v8::Function> detected =
      TakeDetectedFunction(LoaderStateFor(isolate), isolate, context,
                           logicalPath, scriptOrigin, info);
  if (!detected.IsEmpty()) {
    std::optional<CodeCacheEntry> cache =
        CodeCacheEntryFor(logicalPath, CodeCacheKind::kCommonJsFunction, info,
                          LoaderConfigFor(isolate));
    if (cache && !HasFreshCodeCache(*cache)) {
      QueueCodeCache(isolate, detected, std::move(*cache));
    }
    return detected;
  }
  PreparedSource prepared =
      Prepare(isolate, logicalPath, scriptOrigin, {},
              CodeCacheKind::kCommonJsFunction, kScriptOriginFailure, info);
  v8::ScriptOrigin origin(prepared.origin);
  v8::ScriptCompiler::CachedData* cached = prepared.cached.release();
  v8::ScriptCompiler::Source source(prepared.text, origin, cached);
  v8::Local<v8::Function> function;
  if (!CompileCommonJsFunction(isolate, context, &source,
                               cached != nullptr
                                   ? v8::ScriptCompiler::kConsumeCodeCache
                                   : v8::ScriptCompiler::kNoCompileOptions)
           .ToLocal(&function)) {
    return v8::MaybeLocal<v8::Function>();
  }
  if (prepared.cache && (cached == nullptr || cached->rejected)) {
    QueueCodeCache(isolate, function, std::move(*prepared.cache));
  }
  return function;
}

}  // namespace

v8::MaybeLocal<v8::Function> CompileFileCommonJs(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin) {
  return CompileCommonJsFile(isolate, context, logicalPath, scriptOrigin,
                             StatSource(logicalPath));
}

RequiredSource CompileFileForRequire(v8::Isolate* isolate,
                                     v8::Local<v8::Context> context,
                                     const std::string& logicalPath,
                                     const std::string& scriptOrigin) {
  const FileInfo info = StatSource(logicalPath);
  RequiredSource result;
  if (!EndsWith(logicalPath, ".js")) {
    (void)CompileCommonJsFile(isolate, context, logicalPath, scriptOrigin, info)
        .ToLocal(&result.function);
    return result;
  }
  ModuleLoaderState* state = LoaderStateFor(isolate);
  std::optional<ModuleFormat> format =
      RememberedFormat(state, logicalPath, info);
  if (!format) {
    std::optional<CodeCacheEntry> cache = CodeCacheEntryFor(
        logicalPath, CodeCacheKind::kEsModule, info, LoaderConfigFor(isolate));
    if (cache) {
      format = FreshModuleFormat(*cache);
    }
  }
  if (format == ModuleFormat::kEsModule) {
    result.esModule = true;
    return result;
  }
  if (format == ModuleFormat::kCommonJs) {
    (void)CompileCommonJsFile(isolate, context, logicalPath, scriptOrigin, info)
        .ToLocal(&result.function);
    return result;
  }
  v8::TryCatch tc(isolate);
  if (CompileCommonJsFile(isolate, context, logicalPath, scriptOrigin, info)
          .ToLocal(&result.function)) {
    RememberFormat(state, logicalPath, info, ModuleFormat::kCommonJs);
    return result;
  }
  if (tc.HasTerminated() || isolate->IsExecutionTerminating()) {
    throw Terminated();
  }
  const std::string message = tc.Message().IsEmpty()
                                  ? std::string()
                                  : ToString(isolate, tc.Message()->Get());
  bool esModule = ContainsAny(message, kEsModuleSyntaxErrors);
  if (!esModule && ContainsAny(message, kMaybeEsModuleErrors)) {
    v8::TryCatch moduleTc(isolate);
    v8::ScriptOrigin origin = ModuleScriptOrigin(
        NewString(isolate, scriptOrigin, kEsModuleOriginFailure + logicalPath));
    v8::ScriptCompiler::Source source(ReadSource(isolate, logicalPath, {}),
                                      origin);
    esModule = !v8::ScriptCompiler::CompileModule(isolate, &source).IsEmpty();
    if (moduleTc.HasTerminated() || isolate->IsExecutionTerminating()) {
      throw Terminated();
    }
  }
  if (esModule) {
    RememberFormat(state, logicalPath, info, ModuleFormat::kEsModule);
    result.esModule = true;
    return result;
  }
  tc.ReThrow();
  return result;
}

std::unique_ptr<v8::ScriptCompiler::CachedData> ToCachedData(
    CodeCacheBytes bytes) {
  return std::make_unique<v8::ScriptCompiler::CachedData>(
      bytes.data.release(), bytes.length,
      v8::ScriptCompiler::CachedData::BufferOwned);
}

}  // namespace nativescript::common::loader
