#include "ns/loader/NsModuleBinding.h"

#include <cmath>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "loader/CallbackGuard.h"
#include "ns/JsError.h"
#include "ns/Platform.h"
#include "ns/Trace.h"
#include "ns/V8Helpers.h"
#include "ns/http/ModuleFetch.h"
#include "ns/http/ModuleTransport.h"
#include "ns/loader/CommonJs.h"
#include "ns/loader/GraphLoad.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleRegistry.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

void ThrowTypeError(v8::Isolate* isolate, const std::string& message) {
  isolate->ThrowException(
      v8::Exception::TypeError(ToV8String(isolate, message)));
}

constexpr const char* kLoaderConfigKeys[] = {"importMap", "volatilePatterns",
                                             "canonicalization"};

void ConfigureLoader(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  if (info.Length() < 1 || !info[0]->IsObject()) {
    ThrowTypeError(isolate, "configureLoader expects a config object");
    return;
  }
  v8::Local<v8::Object> config = info[0].As<v8::Object>();

  // Everything is read and checked before anything is applied, so a
  // rejected call changes nothing.
  v8::Local<v8::Array> keys;
  if (!config
           ->GetOwnPropertyNames(context, v8::PropertyFilter::ONLY_ENUMERABLE,
                                 v8::KeyConversionMode::kConvertToString)
           .ToLocal(&keys)) {
    return;
  }
  for (uint32_t i = 0; i < keys->Length(); i++) {
    v8::Local<v8::Value> keyValue;
    if (!keys->Get(context, i).ToLocal(&keyValue)) {
      return;
    }
    const std::string key = ToString(isolate, keyValue);
    bool known = false;
    for (const char* candidate : kLoaderConfigKeys) {
      known = known || key == candidate;
    }
    if (!known) {
      ThrowTypeError(isolate, "configureLoader: unknown option '" + key + "'");
      return;
    }
  }

  // False with an exception pending; `present` tells absent from valid.
  auto readStrings = [&](v8::Local<v8::Object> object, const char* key,
                         const std::string& label,
                         std::vector<std::string>& out, bool* present) {
    *present = false;
    v8::Local<v8::Value> value;
    if (!object->Get(context, ToV8String(isolate, key)).ToLocal(&value)) {
      return false;
    }
    if (value->IsUndefined()) {
      return true;
    }
    if (!value->IsArray()) {
      ThrowTypeError(isolate, "configureLoader: " + label +
                                  " must be an array of strings");
      return false;
    }
    v8::Local<v8::Array> array = value.As<v8::Array>();
    for (uint32_t i = 0; i < array->Length(); i++) {
      v8::Local<v8::Value> element;
      if (!array->Get(context, i).ToLocal(&element)) {
        return false;
      }
      if (!element->IsString()) {
        ThrowTypeError(isolate, "configureLoader: " + label + "[" +
                                    std::to_string(i) + "] must be a string");
        return false;
      }
      out.push_back(ToString(isolate, element));
    }
    *present = true;
    return true;
  };

  ParsedImportMap importMap;
  bool haveImportMap = false;
  size_t importMapBytes = 0;
  v8::Local<v8::Value> importMapValue;
  if (!config->Get(context, ToV8String(isolate, "importMap"))
           .ToLocal(&importMapValue)) {
    return;
  }
  if (!importMapValue->IsUndefined()) {
    std::string json;
    if (importMapValue->IsString()) {
      json = ToString(isolate, importMapValue);
    } else if (importMapValue->IsObject() && !importMapValue->IsFunction()) {
      // v8::JSON::Stringify, which an app cannot replace. It answers
      // "undefined" for an object whose toJSON returns undefined; a function
      // is excluded above for the same reason.
      v8::Local<v8::String> text;
      if (!v8::JSON::Stringify(context, importMapValue).ToLocal(&text)) {
        return;
      }
      std::string serialized = ToString(isolate, text);
      if (serialized != "undefined") {
        json = std::move(serialized);
      }
    }
    if (json.empty()) {
      ThrowTypeError(
          isolate,
          "configureLoader: importMap must be an object or a JSON string");
      return;
    }
    std::string error;
    if (!ParseImportMap(isolate, json, &importMap, &error)) {
      ThrowTypeError(isolate, "configureLoader: " + error);
      return;
    }
    haveImportMap = true;
    importMapBytes = json.size();
  }

  // A present array replaces the patterns, an empty one included.
  std::vector<std::string> patterns;
  bool havePatterns = false;
  if (!readStrings(config, "volatilePatterns", "volatilePatterns", patterns,
                   &havePatterns)) {
    return;
  }

  // A present object replaces the mechanical default, even when empty.
  http::CanonicalizationConfig canonicalization;
  bool haveCanonicalization = false;
  v8::Local<v8::Value> canonicalizationValue;
  if (!config->Get(context, ToV8String(isolate, "canonicalization"))
           .ToLocal(&canonicalizationValue)) {
    return;
  }
  if (!canonicalizationValue->IsUndefined()) {
    if (!canonicalizationValue->IsObject()) {
      ThrowTypeError(isolate,
                     "configureLoader: canonicalization must be an object");
      return;
    }
    v8::Local<v8::Object> object = canonicalizationValue.As<v8::Object>();
    bool ignored = false;
    if (!readStrings(object, "stripParams", "canonicalization.stripParams",
                     canonicalization.stripParams, &ignored) ||
        !readStrings(object, "forPathPrefixes",
                     "canonicalization.forPathPrefixes",
                     canonicalization.devPathPrefixes, &ignored) ||
        !readStrings(object, "preserveQueryFor",
                     "canonicalization.preserveQueryFor",
                     canonicalization.preserveQueryPrefixes, &ignored)) {
      return;
    }
    haveCanonicalization = true;
  }

  if (haveImportMap) {
    std::string error;
    if (!InstallImportMap(isolate, std::move(importMap), &error)) {
      ThrowTypeError(isolate, "configureLoader: " + error);
      return;
    }
    NS_TRACE(TraceCategory::kEsm,
             "[ns:module configureLoader] import map set (%zu bytes)",
             importMapBytes);
  }
  if (havePatterns) {
    NS_TRACE(TraceCategory::kEsm,
             "[ns:module configureLoader] %zu volatile patterns set",
             patterns.size());
    SetVolatilePatterns(isolate, std::move(patterns));
  }
  if (haveCanonicalization) {
    SetCanonicalizationConfig(isolate, std::move(canonicalization));
  }
}

void InvalidateModulesCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  if (info.Length() < 1 || !info[0]->IsArray()) {
    ThrowTypeError(isolate,
                   "invalidateModules expects an array of URL strings");
    return;
  }
  v8::Local<v8::Array> array = info[0].As<v8::Array>();
  std::vector<std::string> urls;
  urls.reserve(array->Length());
  for (uint32_t i = 0; i < array->Length(); i++) {
    v8::Local<v8::Value> value;
    if (!array->Get(context, i).ToLocal(&value)) {
      return;
    }
    if (!value->IsString()) {
      ThrowTypeError(isolate, "invalidateModules: urls[" + std::to_string(i) +
                                  "] must be a string");
      return;
    }
    urls.push_back(ToString(isolate, value));
  }
  if (platform::TraceEnabled(TraceCategory::kRegistry)) {
    constexpr size_t kShown = 32;
    Tracef(TraceCategory::kRegistry, "invalidate called urls.count=%zu",
           urls.size());
    for (size_t i = 0; i < urls.size() && i < kShown; i++) {
      Tracef(TraceCategory::kRegistry, "invalidate url[%zu]=%s", i,
             urls[i].c_str());
    }
    if (urls.size() > kShown) {
      Tracef(TraceCategory::kRegistry, "invalidate (hidden %zu more URL(s))",
             urls.size() - kShown);
    }
  }
  InvalidateModules(isolate, context, urls);
}

void GetLoadedModuleUrlsCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const std::vector<std::string> urls = GetLoadedModuleUrls(isolate);
  v8::Local<v8::Array> result =
      v8::Array::New(isolate, static_cast<int>(urls.size()));
  for (uint32_t i = 0; i < urls.size(); i++) {
    if (!result->Set(context, i, ToV8String(isolate, urls[i]))
             .FromMaybe(false)) {
      return;
    }
  }
  info.GetReturnValue().Set(result);
}

void SetHttpCacheEnabledCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  if (info.Length() < 1 || !info[0]->IsBoolean()) {
    ThrowTypeError(isolate, "setHttpCacheEnabled expects a boolean");
    return;
  }
  http::SetModuleHttpCacheEnabled(info[0]->BooleanValue(isolate));
}

void ClearHttpCacheCallback(const v8::FunctionCallbackInfo<v8::Value>&) {
  const http::CacheOpResult cleared = http::ClearModuleHttpCache();
  if (!cleared.ok) {
    throw JsError(cleared.error.empty()
                      ? std::string("Could not clear the HTTP module cache")
                      : cleared.error);
  }
}

void CanonicalizeHttpUrlKeyCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  if (info.Length() < 1 || !info[0]->IsString()) {
    ThrowTypeError(isolate, "canonicalizeHttpUrlKey expects a URL string");
    return;
  }
  const std::string url = ToString(isolate, info[0]);
  const std::string normalized = platform::NormalizeHttpModuleUrl(url);
  const std::string key =
      normalized.empty() ? url
                         : http::CanonicalizeNormalizedHttpUrlKey(
                               normalized, CanonicalizationConfigFor(isolate));
  info.GetReturnValue().Set(ToV8String(isolate, key));
}

// The release allowlist rule, which debug builds never apply to fetches.
// `entries` are read as the security.remoteModuleAllowlist config array is.
void RemoteUrlMatchesAllowlistCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  std::vector<std::optional<std::string>> entries;
  bool valid = info.Length() >= 2 && info[0]->IsString() && info[1]->IsArray();
  if (valid) {
    v8::Local<v8::Array> list = info[1].As<v8::Array>();
    for (uint32_t i = 0; valid && i < list->Length(); i++) {
      v8::Local<v8::Value> item;
      if (!list->Get(context, i).ToLocal(&item)) {
        return;
      }
      valid = item->IsString();
      if (valid) {
        entries.push_back(ToExactUtf8(isolate, item.As<v8::String>()));
      }
    }
  }
  if (!valid) {
    ThrowTypeError(isolate,
                   "remoteUrlMatchesAllowlist expects a URL string and an "
                   "array of strings");
    return;
  }
  const std::string raw = ToString(isolate, info[0]);
  const std::string url = platform::NormalizeHttpModuleUrl(raw);
  info.GetReturnValue().Set(http::RemoteUrlAllowedByAllowlist(
      url.empty() ? raw : url,
      http::RemoteModuleAllowlistFromConfig(std::move(entries))));
}

// How the loader would fetch `url`: the transport, the URL's host class and
// that class's concurrency cap.
void HttpFetchDiagnosticsCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  if (info.Length() < 1 || !info[0]->IsString()) {
    ThrowTypeError(isolate, "httpFetchDiagnostics expects a URL string");
    return;
  }
  const http::ModuleFetchHostClass hostClass =
      http::ModuleFetchHostClassOf(ToString(isolate, info[0]));
  v8::Local<v8::Object> result = v8::Object::New(isolate);
  if (!result
           ->CreateDataProperty(
               context, ToV8String(isolate, "transport"),
               ToV8String(isolate, platform::HttpTransport().Name()))
           .FromMaybe(false) ||
      !result
           ->CreateDataProperty(
               context, ToV8String(isolate, "hostClass"),
               ToV8String(isolate, http::ModuleFetchHostClassName(hostClass)))
           .FromMaybe(false) ||
      !result
           ->CreateDataProperty(
               context, ToV8String(isolate, "concurrency"),
               v8::Number::New(isolate,
                               static_cast<double>(
                                   http::ModuleFetchConcurrency(hostClass))))
           .FromMaybe(false)) {
    return;
  }
  info.GetReturnValue().Set(result);
}

void StreamedCompileStatsCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const StreamedCompileStats counters = GetStreamedCompileStats();
  const std::pair<const char*, double> fields[] = {
      {"finalized", static_cast<double>(counters.finalized)},
      {"discarded", static_cast<double>(counters.discarded)},
      {"fellBack", static_cast<double>(counters.fellBack)},
      {"running", static_cast<double>(counters.running)},
      {"teardownWaits", static_cast<double>(counters.teardownWaits)},
  };
  v8::Local<v8::Object> stats = v8::Object::New(isolate);
  for (const auto& [name, value] : fields) {
    if (!stats
             ->CreateDataProperty(context, ToV8String(isolate, name),
                                  v8::Number::New(isolate, value))
             .FromMaybe(false)) {
      return;
    }
  }
  info.GetReturnValue().Set(stats);
}

// The directory a require created for an app: URL resolves against: the URL's
// directory when its path ends in '/', else the directory holding the file it
// names.
std::string AppUrlRequireDir(const std::string& url,
                             const LoaderConfig& config) {
  const std::optional<platform::UrlParts> parts =
      platform::ParseUrl(url, std::string_view());
  const std::optional<std::string> path = FileUrlToPath(url, config);
  if (!parts || !path) {
    throw JsError(
        "The argument 'filename' must be a file URL object, file URL string, "
        "or absolute path string.",
        JsErrorType::kTypeError);
  }
  if (!parts->pathname.empty() && parts->pathname.back() == '/') {
    return *path;
  }
  const size_t slash = path->find_last_of('/');
  return slash == 0 || slash == std::string::npos ? std::string("/")
                                                  : path->substr(0, slash);
}

void CreateRequireCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  if (info.Length() < 1 || !info[0]->IsString()) {
    throw JsError("createRequire expects a base directory string",
                  JsErrorType::kTypeError);
  }
  const bool pumping = info.Length() > 1 && info[1]->BooleanValue(isolate);
  ModuleEvaluationOptions options = ModuleEvaluationOptions::Require(
      pumping ? ModuleEvaluationPolicy::kSyncPumping
              : ModuleEvaluationPolicy::kSyncStrict);
  if (info.Length() > 2 && info[2]->IsNumber()) {
    const double deadline = info[2].As<v8::Number>()->Value();
    if (!std::isfinite(deadline) || deadline <= 0) {
      throw JsError(
          "createRequire: 'deadlineSeconds' must be a positive finite number",
          JsErrorType::kTypeError);
    }
    options.deadlineSeconds = deadline;
  }
  if (info.Length() > 3 && info[3]->IsBoolean()) {
    options.timeoutBehavior =
        info[3]->IsTrue()
            ? ModuleEvaluationOptions::TimeoutBehavior::kThrow
            : ModuleEvaluationOptions::TimeoutBehavior::kReturnPending;
  }
  if (info.Length() > 4 && info[4]->IsBoolean()) {
    options.pumpPlatformWork = info[4]->IsTrue();
  }
  // ns-module.js hands over a file: URL's path, so a virtual root names the
  // app root here.
  std::string dir = ToString(isolate, info[0]);
  const LoaderConfig& config = LoaderConfigFor(isolate);
  if (!dir.empty() && dir[0] == '/') {
    dir = FileUrlPathToPath(dir, config);
  } else if (dir.rfind("app:", 0) == 0) {
    dir = AppUrlRequireDir(dir, config);
  }
  info.GetReturnValue().Set(RequireFunctionFor(context, dir, options));
}

void AppUrlToPathCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  if (info.Length() < 1 || !info[0]->IsString()) {
    throw JsError("appUrlToPath expects a URL string", JsErrorType::kTypeError);
  }
  const std::string url = ToString(isolate, info[0]);
  if (url.rfind("app:", 0) != 0) {
    return;
  }
  const std::optional<std::string> path =
      FileUrlToPath(url, LoaderConfigFor(isolate));
  if (path) {
    info.GetReturnValue().Set(ToV8String(isolate, *path));
  }
}

bool Install(v8::Local<v8::Context> context, v8::Local<v8::Object> binding,
             const char* name, v8::FunctionCallback callback) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::Function> function;
  if (!v8::Function::New(context, callback).ToLocal(&function)) {
    return false;
  }
  v8::Local<v8::String> key = ToV8String(isolate, name);
  function->SetName(key);
  return binding->CreateDataProperty(context, key, function).FromMaybe(false);
}

}  // namespace

bool BuildNsModuleBinding(v8::Local<v8::Context> context,
                          v8::Local<v8::Object> binding, bool diagnostics) {
  struct Member {
    const char* name;
    v8::FunctionCallback callback;
  };
  const Member members[] = {
      {"configureLoader", GuardedCallback<ConfigureLoader>},
      {"invalidateModules", GuardedCallback<InvalidateModulesCallback>},
      {"getLoadedModuleUrls", GuardedCallback<GetLoadedModuleUrlsCallback>},
      {"setHttpCacheEnabled", GuardedCallback<SetHttpCacheEnabledCallback>},
      {"clearHttpCache", GuardedCallback<ClearHttpCacheCallback>},
      {"createRequire", GuardedCallback<CreateRequireCallback>},
  };
  const Member diagnosticMembers[] = {
      {"canonicalizeHttpUrlKey",
       GuardedCallback<CanonicalizeHttpUrlKeyCallback>},
      {"remoteUrlMatchesAllowlist",
       GuardedCallback<RemoteUrlMatchesAllowlistCallback>},
      {"httpFetchDiagnostics", GuardedCallback<HttpFetchDiagnosticsCallback>},
      {"streamedCompileStats", GuardedCallback<StreamedCompileStatsCallback>},
  };
  for (const Member& member : members) {
    if (!Install(context, binding, member.name, member.callback)) {
      return false;
    }
  }
  if (diagnostics) {
    for (const Member& member : diagnosticMembers) {
      if (!Install(context, binding, member.name, member.callback)) {
        return false;
      }
    }
  }
  return true;
}

bool BuildNsUrlBinding(v8::Local<v8::Context> context,
                       v8::Local<v8::Object> binding) {
  return Install(context, binding, "appUrlToPath",
                 GuardedCallback<AppUrlToPathCallback>);
}

}  // namespace nativescript::common::loader
