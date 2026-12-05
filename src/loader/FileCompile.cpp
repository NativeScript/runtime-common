#include "ns/loader/FileCompile.h"

#include <climits>
#include <optional>
#include <utility>

#include "ns/AppFiles.h"
#include "ns/JsError.h"
#include "ns/LoaderConfig.h"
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

PreparedSource Prepare(v8::Isolate* isolate, const std::string& logicalPath,
                       const std::string& scriptOrigin, SourceWrap wrap,
                       CodeCacheKind kind, const char* originFailure) {
  const std::optional<FileInfo> info = platform::Stat(logicalPath);
  if (!info || !info->isFile) {
    throw JsError("Cannot find module " + logicalPath);
  }
  PreparedSource prepared;
  {
    std::string body;
    if (!platform::ReadFile(logicalPath, body)) {
      throw JsError("Cannot read module " + logicalPath);
    }
    const std::string failure = "Cannot read module " + logicalPath;
    if (wrap.prefix.empty() && wrap.suffix.empty()) {
      prepared.text = NewString(isolate, body, failure);
    } else {
      std::string wrapped;
      wrapped.reserve(wrap.prefix.size() + body.size() + wrap.suffix.size());
      wrapped.append(wrap.prefix).append(body).append(wrap.suffix);
      body = std::string();
      prepared.text = NewString(isolate, wrapped, failure);
    }
  }
  prepared.origin =
      NewString(isolate, scriptOrigin, originFailure + logicalPath);
  const LoaderConfig& config = LoaderConfigFor(isolate);
  prepared.cache = CodeCacheEntryFor(logicalPath, kind, *info, config);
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

}  // namespace

v8::MaybeLocal<v8::Module> CompileFileEsModule(v8::Isolate* isolate,
                                               const std::string& logicalPath,
                                               const std::string& scriptOrigin,
                                               SourceWrap wrap) {
  PreparedSource prepared = Prepare(
      isolate, logicalPath, scriptOrigin, wrap, CodeCacheKind::kEsModule,
      "Failed to create URL string for ES module ");
  v8::ScriptOrigin origin(prepared.origin, 0, 0, false, -1,
                          v8::Local<v8::Value>(), false, false,
                          /*is_module=*/true);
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

v8::MaybeLocal<v8::Script> CompileFileClassicScript(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& logicalPath, const std::string& scriptOrigin,
    SourceWrap wrap) {
  PreparedSource prepared = Prepare(isolate, logicalPath, scriptOrigin, wrap,
                                    CodeCacheKind::kClassicScript,
                                    "Failed to create URL string for script ");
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

std::unique_ptr<v8::ScriptCompiler::CachedData> ToCachedData(
    CodeCacheBytes bytes) {
  return std::make_unique<v8::ScriptCompiler::CachedData>(
      bytes.data.release(), bytes.length,
      v8::ScriptCompiler::CachedData::BufferOwned);
}

}  // namespace nativescript::common::loader
