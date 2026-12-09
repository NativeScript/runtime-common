#include "ns/loader/CommonJs.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "loader/CallbackGuard.h"
#include "loader/CommonJsInternal.h"
#include "loader/ImportInternal.h"
#include "loader/LoaderStateInternal.h"
#include "loader/ModuleRunScope.h"
#include "ns/AppFiles.h"
#include "ns/Platform.h"
#include "ns/RuntimeAccess.h"
#include "ns/Trace.h"
#include "ns/V8Helpers.h"
#include "ns/loader/Evaluate.h"
#include "ns/loader/FileCompile.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleRegistry.h"
#include "ns/loader/Resolver.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

ModuleLoaderState& OpenState(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || state->closing) {
    throw JsError("The module loader is shutting down");
  }
  return *state;
}

// Node's determineSpecificType (lib/internal/errors.js), without running any
// getter or user toString.
std::string DescribeReceived(v8::Isolate* isolate, v8::Local<v8::Value> value) {
  if (value.IsEmpty() || value->IsUndefined()) {
    return "undefined";
  }
  if (value->IsNull()) {
    return "null";
  }
  if (value->IsFunction()) {
    const std::string name =
        ToString(isolate, value.As<v8::Function>()->GetName());
    return name.empty() ? "an instance of Function" : "function " + name;
  }
  if (value->IsObject()) {
    const std::string name =
        ToString(isolate, value.As<v8::Object>()->GetConstructorName());
    return name.empty() ? "an object" : "an instance of " + name;
  }
  const char* type = "object";
  std::string rendered;
  if (value->IsBoolean()) {
    type = "boolean";
    rendered = value->IsTrue() ? "true" : "false";
  } else if (value->IsNumber()) {
    type = "number";
    const double number = value.As<v8::Number>()->Value();
    rendered =
        number == 0 && std::signbit(number) ? "-0" : ToString(isolate, value);
  } else if (value->IsBigInt()) {
    type = "bigint";
    rendered = ToString(isolate, value) + "n";
  } else if (value->IsString()) {
    type = "string";
    rendered = "'" + ToString(isolate, value) + "'";
  } else if (value->IsSymbol()) {
    type = "symbol";
    v8::Local<v8::Value> description =
        value.As<v8::Symbol>()->Description(isolate);
    rendered = "Symbol(" +
               (description->IsUndefined() ? std::string()
                                           : ToString(isolate, description)) +
               ")";
  } else {
    rendered = ToString(isolate, value);
  }
  if (rendered.size() > 28) {
    rendered = rendered.substr(0, 25) + "...";
  }
  return "type " + std::string(type) + " (" + rendered + ")";
}

JsError CodedError(v8::Isolate* isolate, const std::string& message,
                   const char* code, JsErrorType type) {
  if (isolate->IsExecutionTerminating()) {
    return JsError(message, type);
  }
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::String> text = ToV8String(isolate, message);
  v8::Local<v8::Value> error = type == JsErrorType::kTypeError
                                   ? v8::Exception::TypeError(text)
                                   : v8::Exception::Error(text);
  static_cast<void>(error.As<v8::Object>()->CreateDataProperty(
      context, ToV8String(isolate, "code"), ToV8String(isolate, code)));
  return JsError::FromValue(isolate, error, message);
}

// Node's ERR_INVALID_ARG_TYPE for a string argument.
std::string StringArgument(v8::Isolate* isolate, const char* name,
                           v8::Local<v8::Value> value) {
  if (value.IsEmpty() || !value->IsString()) {
    throw CodedError(isolate,
                     std::string("The \"") + name +
                         "\" argument must be of type string. Received " +
                         DescribeReceived(isolate, value),
                     "ERR_INVALID_ARG_TYPE", JsErrorType::kTypeError);
  }
  return ToString(isolate, value);
}

v8::Local<v8::Value> Argument(const v8::FunctionCallbackInfo<v8::Value>& info,
                              int index) {
  return index < info.Length() ? info[index] : v8::Local<v8::Value>();
}

// Not relative, absolute, app-root or a URL: a package or a Node-API name.
bool IsBareName(std::string_view s) {
  return !s.empty() && s[0] != '.' && s[0] != '/' && s[0] != '~' &&
         s.find(':') == std::string_view::npos;
}

std::string DirName(std::string_view path) {
  const size_t slash = path.rfind('/');
  if (slash == std::string_view::npos || slash == 0) {
    return "/";
  }
  return std::string(path.substr(0, slash));
}

std::string AbsoluteDir(std::string_view dir, const LoaderConfig& config) {
  if (dir.empty() || dir[0] != '/') {
    throw JsError("The \"dir\" argument must be an absolute path. Received '" +
                      std::string(dir) + "'",
                  JsErrorType::kTypeError);
  }
  std::string canonical = CanonicalFilePath(dir, config);
  return canonical.empty() ? "/" : canonical;
}

void Check(v8::Isolate* isolate, v8::Maybe<bool> done, const char* what) {
  if (done.FromMaybe(false)) {
    return;
  }
  if (isolate->IsExecutionTerminating()) {
    throw Terminated();
  }
  throw JsError(std::string("require(): cannot set ") + what);
}

void SetValue(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
              const char* name, v8::Local<v8::Value> value) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  Check(isolate,
        object->CreateDataProperty(context, ToV8String(isolate, name), value),
        name);
}

// `failure()` names what was being read; it runs only on a throw, which keeps
// a cached require() free of allocations.
template <typename Failure>
v8::Local<v8::Value> GetValue(v8::Local<v8::Context> context,
                              v8::Local<v8::Object> object, const char* name,
                              Failure&& failure) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::TryCatch tc(isolate);
  v8::Local<v8::Value> value;
  if (!object->Get(context, ToV8String(isolate, name)).ToLocal(&value)) {
    JsError::ThrowCaught(isolate, tc, failure());
  }
  return value;
}

v8::Local<v8::Value> ExportsOf(v8::Local<v8::Context> context,
                               v8::Local<v8::Object> module) {
  return GetValue(context, module, "exports",
                  [] { return std::string("Cannot read module.exports"); });
}

// `loaded` and `exports` are written as Node writes them, which a frozen
// module object refuses without a throw.
void SetQuietly(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
                const char* name, v8::Local<v8::Value> value) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::TryCatch tc(isolate);
  static_cast<void>(
      object->CreateDataProperty(context, ToV8String(isolate, name), value));
  if (tc.HasTerminated() || isolate->IsExecutionTerminating()) {
    throw Terminated();
  }
}

void Remember(ModuleLoaderState& state, v8::Isolate* isolate,
              const std::string& path, v8::Local<v8::Object> module) {
  state.requireCache[path].Reset(isolate, module);
}

// A failed load leaves the cache, unless the path was invalidated and loaded
// again meanwhile.
void Forget(v8::Isolate* isolate, const std::string& path,
            v8::Local<v8::Object> module) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return;
  }
  auto it = state->requireCache.find(path);
  if (it != state->requireCache.end() && it->second.Get(isolate) == module) {
    state->requireCache.erase(it);
  }
}

v8::Local<v8::Value> CachedExports(v8::Local<v8::Context> context,
                                   ModuleLoaderState& state,
                                   const std::string& path, bool* found) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  auto it = state.requireCache.find(path);
  *found = it != state.requireCache.end();
  if (!*found) {
    return v8::Local<v8::Value>();
  }
  return ExportsOf(context, it->second.Get(isolate));
}

void PathsGetter(v8::Local<v8::Name>,
                 const v8::PropertyCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope scope(isolate);
  ModuleLoaderState* state = LoaderStateFor(isolate);
  std::vector<std::string> paths;
  if (state != nullptr && state->config != nullptr) {
    paths = RequireLookupPaths(ToString(isolate, info.Data()), *state->config);
  }
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Array> array =
      v8::Array::New(isolate, static_cast<int>(paths.size()));
  for (uint32_t i = 0; i < paths.size(); i++) {
    if (array->Set(context, i, ToV8String(isolate, paths[i])).IsNothing()) {
      return;
    }
  }
  info.GetReturnValue().Set(array);
}

v8::Local<v8::Object> NewModuleObject(v8::Local<v8::Context> context,
                                      const std::string& path,
                                      const std::string& dir,
                                      v8::Local<v8::Function> require,
                                      bool main = false) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::Object> module = v8::Object::New(isolate);
  v8::Local<v8::String> pathString = ToV8String(isolate, path);
  v8::Local<v8::String> dirString = ToV8String(isolate, dir);
  Check(isolate,
        module->DefineOwnProperty(
            context, ToV8String(isolate, "id"),
            main ? ToV8String(isolate, ".") : pathString,
            static_cast<v8::PropertyAttribute>(v8::ReadOnly | v8::DontDelete)),
        "id");
  SetValue(context, module, "path", dirString);
  SetValue(context, module, "exports", v8::Object::New(isolate));
  SetValue(context, module, "filename", pathString);
  SetValue(context, module, "loaded", v8::False(isolate));
  Check(isolate,
        module->SetLazyDataProperty(context, ToV8String(isolate, "paths"),
                                    PathsGetter, dirString),
        "paths");
  SetValue(context, module, "require", require);
  return module;
}

v8::Local<v8::Value> RequireBuiltin(v8::Local<v8::Context> context,
                                    const std::string& specifier) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::TryCatch tc(isolate);
  v8::Local<v8::Module> module;
  if (!platform::BuiltinModule(context, specifier).ToLocal(&module)) {
    if (tc.HasCaught() || tc.HasTerminated()) {
      JsError::ThrowCaught(isolate, tc, "require('" + specifier + "')");
    }
    throw JsError("No such built-in module: " + specifier);
  }
  return GetValue(context, module->GetModuleNamespace().As<v8::Object>(),
                  "default", [&] { return "require('" + specifier + "')"; });
}

// Empty when no addon claims `specifier`.
v8::Local<v8::Value> RequireNamedAddon(v8::Local<v8::Context> context,
                                       const std::string& specifier) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::TryCatch tc(isolate);
  std::optional<v8::MaybeLocal<v8::Value>> addon =
      platform::RequireNativeAddon(context, specifier, v8::Local<v8::Object>());
  if (!addon) {
    if (tc.HasCaught() || tc.HasTerminated()) {
      JsError::ThrowCaught(isolate, tc, "require('" + specifier + "')");
    }
    return v8::Local<v8::Value>();
  }
  v8::Local<v8::Value> exports;
  if (addon->ToLocal(&exports)) {
    return exports;
  }
  const std::string failure =
      "Failed to initialize Node-API module '" + specifier + "'";
  if (tc.HasCaught() || tc.HasTerminated()) {
    JsError::ThrowCaught(isolate, tc, failure);
  }
  throw JsError(failure);
}

v8::Local<v8::Object> NewThis(v8::Local<v8::Context> context,
                              const LoaderConfig& config,
                              const std::string& path) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::Object> self = v8::Object::New(isolate);
  if (config.commonJsThisHasExtends) {
    SetValue(context, self, "__extends",
             GetValue(context, context->Global(), "__extends", [&] {
               return "Cannot read '__extends' while loading " + path;
             }));
  }
  return self;
}

// Empty for a .js file with ES module syntax when `detect`.
std::optional<v8::Local<v8::Value>> LoadCommonJs(
    v8::Local<v8::Context> context, const std::string& path,
    const ModuleEvaluationOptions& options, bool detect, bool main) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState& state = OpenState(isolate);
  const std::shared_ptr<const LoaderConfig> config = state.config;
  const std::string origin = ModuleOrigin(path, "", *config);
  v8::Local<v8::Function> function;
  {
    v8::TryCatch tc(isolate);
    if (detect) {
      RequiredSource source =
          CompileFileForRequire(isolate, context, path, origin);
      if (source.esModule) {
        return std::nullopt;
      }
      function = source.function;
    } else {
      (void)CompileFileCommonJs(isolate, context, path, origin)
          .ToLocal(&function);
    }
    if (function.IsEmpty()) {
      JsError::ThrowCaught(isolate, tc, "Cannot compile " + path);
    }
  }
  const std::string dir = DirName(path);
  v8::Local<v8::Function> require = RequireFunctionFor(context, dir, options);
  v8::Local<v8::Object> module =
      NewModuleObject(context, path, dir, require, main);
  v8::Local<v8::Value> exports = ExportsOf(context, module);
  v8::Local<v8::Object> self = NewThis(context, *config, path);
  Remember(state, isolate, path, module);
  if (main) {
    state.mainModule.Reset(isolate, module);
  }
  NS_TRACE(TraceCategory::kEsm, "[require] run %s", path.c_str());
  std::array<v8::Local<v8::Value>, kCommonJsParameters.size()> args = {
      exports, require, module, ToV8String(isolate, path),
      ToV8String(isolate, dir)};
  {
    v8::TryCatch tc(isolate);
    bool ran = false;
    InModuleRunScope(*config, path, [&] {
      ran =
          !function
               ->Call(context, self, static_cast<int>(args.size()), args.data())
               .IsEmpty();
    });
    if (!ran) {
      Forget(isolate, path, module);
      JsError::ThrowCaught(isolate, tc,
                           "Error calling module function " + path);
    }
  }
  SetQuietly(context, module, "loaded", v8::True(isolate));
  return ExportsOf(context, module);
}

v8::Local<v8::Value> LoadNativeAddon(v8::Local<v8::Context> context,
                                     const std::string& path,
                                     const ModuleEvaluationOptions& options) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState& state = OpenState(isolate);
  const std::string dir = DirName(path);
  v8::Local<v8::Object> module = NewModuleObject(
      context, path, dir, RequireFunctionFor(context, dir, options));
  Remember(state, isolate, path, module);
  v8::TryCatch tc(isolate);
  std::optional<v8::MaybeLocal<v8::Value>> addon =
      platform::RequireNativeAddon(context, path, module);
  v8::Local<v8::Value> exports;
  if (!addon || !addon->ToLocal(&exports)) {
    Forget(isolate, path, module);
    const std::string failure =
        "Cannot load native addon " + path +
        (addon ? std::string() : std::string(": this runtime loads none"));
    if (tc.HasCaught() || tc.HasTerminated()) {
      JsError::ThrowCaught(isolate, tc, failure);
    }
    throw JsError(failure);
  }
  SetQuietly(context, module, "exports", exports);
  SetQuietly(context, module, "loaded", v8::True(isolate));
  return exports;
}

[[noreturn]] void ThrowUrlRequire(const std::string& specifier) {
  throw JsError("NativeScript: require() of URL module is not supported: " +
                specifier + ". Use dynamic import() instead.");
}

v8::Local<v8::Value> RequireFrom(v8::Local<v8::Context> context,
                                 const std::string& specifier,
                                 const std::string& dir,
                                 const ModuleEvaluationOptions& options) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState& state = OpenState(isolate);
  if (IsBuiltinModuleSpecifier(specifier)) {
    return RequireBuiltin(context, specifier);
  }
  // Addons come before files. A name no addon claimed stays unclaimed, so
  // the up-call runs once per name; require.resolve() and ResolveRequireFor
  // remember files without asking it, so the memo alone does not tell.
  if (IsBareName(specifier) &&
      state.unclaimedAddonNames.count(specifier) == 0) {
    v8::Local<v8::Value> addon = RequireNamedAddon(context, specifier);
    if (!addon.IsEmpty()) {
      return addon;
    }
    state.unclaimedAddonNames.insert(specifier);
  }
  bool found = false;
  if (const RequireResolution* cached =
          CachedRequireResolution(isolate, specifier, dir)) {
    if (cached->format == RequireResolution::Format::kEsModule) {
      const std::string path = cached->path;
      return RequireEsModule(context, path, options);
    }
    v8::Local<v8::Value> exports =
        CachedExports(context, state, cached->path, &found);
    if (found) {
      return exports;
    }
  }
  if (!platform::NormalizeHttpModuleUrl(specifier).empty()) {
    ThrowUrlRequire(specifier);
  }
  const RequireResolution resolution =
      ResolveRequireFor(isolate, specifier, dir);
  if (resolution.kind != RequireResolution::Kind::kFile &&
      resolution.kind != RequireResolution::Kind::kNativeAddon) {
    throw RequireError(isolate, resolution);
  }
  v8::Local<v8::Value> exports =
      CachedExports(context, state, resolution.path, &found);
  if (found) {
    return exports;
  }
  if (resolution.kind == RequireResolution::Kind::kNativeAddon ||
      resolution.format == RequireResolution::Format::kNativeAddon) {
    return LoadNativeAddon(context, resolution.path, options);
  }
  switch (resolution.format) {
    case RequireResolution::Format::kJson:
      return RequireJsonFile(context, resolution.path, resolution.path);
    case RequireResolution::Format::kEsModule:
      return RequireEsModule(context, resolution.path, options);
    default:
      break;
  }
  std::optional<v8::Local<v8::Value>> loaded =
      LoadCommonJs(context, resolution.path, options, true, false);
  if (!loaded) {
    // Detected as an ES module: remembered as one, so the next require()
    // goes to the registry without probing or detecting again.
    RequireResolution esModule = resolution;
    esModule.format = RequireResolution::Format::kEsModule;
    state.requireResolutions.Remember(specifier, dir, esModule);
    return RequireEsModule(context, resolution.path, options);
  }
  return *loaded;
}

// A require function's data: its directory and the options it was minted
// with.
enum SiteSlot : uint32_t {
  kSiteDir,
  kSitePolicy,
  kSiteDeadline,
  kSiteTimeout,
  kSitePump,
  kSiteSlots,
};

struct Site {
  std::string dir;
  ModuleEvaluationOptions options;
};

v8::Local<v8::Array> SiteData(v8::Isolate* isolate, const std::string& dir,
                              const ModuleEvaluationOptions& options) {
  std::array<v8::Local<v8::Value>, kSiteSlots> slots = {
      ToV8String(isolate, dir),
      v8::Integer::New(isolate, static_cast<int>(options.policy)),
      v8::Number::New(isolate, options.deadlineSeconds),
      v8::Integer::New(isolate, static_cast<int>(options.timeoutBehavior)),
      v8::Boolean::New(isolate, options.pumpPlatformWork)};
  return v8::Array::New(isolate, slots.data(), slots.size());
}

Site ReadSite(v8::Local<v8::Context> context, v8::Local<v8::Value> data) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (data.IsEmpty() || !data->IsArray() ||
      data.As<v8::Array>()->Length() != kSiteSlots) {
    throw JsError("require() was called with no directory bound to it");
  }
  v8::Local<v8::Array> slots = data.As<v8::Array>();
  std::array<v8::Local<v8::Value>, kSiteSlots> values;
  for (uint32_t i = 0; i < kSiteSlots; i++) {
    if (!slots->Get(context, i).ToLocal(&values[i])) {
      throw Terminated();
    }
  }
  Site site;
  site.dir = ToString(isolate, values[kSiteDir]);
  const int policy = values[kSitePolicy]->Int32Value(context).FromMaybe(0);
  if (policy < 0 || policy > static_cast<int>(ModuleEvaluationPolicy::kAsync)) {
    throw JsError("require() was called with an unknown evaluation policy");
  }
  site.options.policy = static_cast<ModuleEvaluationPolicy>(policy);
  site.options.deadlineSeconds =
      values[kSiteDeadline]->NumberValue(context).FromMaybe(0.0);
  site.options.timeoutBehavior =
      values[kSiteTimeout]->Int32Value(context).FromMaybe(0) == 0
          ? ModuleEvaluationOptions::TimeoutBehavior::kReturnPending
          : ModuleEvaluationOptions::TimeoutBehavior::kThrow;
  site.options.pumpPlatformWork = values[kSitePump]->IsTrue();
  return site;
}

std::string FunctionKey(const std::string& dir,
                        const ModuleEvaluationOptions& options) {
  char suffix[64];
  std::snprintf(suffix, sizeof(suffix), "%d|%.17g|%d|%d",
                static_cast<int>(options.policy), options.deadlineSeconds,
                static_cast<int>(options.timeoutBehavior),
                options.pumpPlatformWork ? 1 : 0);
  std::string key;
  key.reserve(dir.size() + 1 + sizeof(suffix));
  key.append(dir).push_back('\0');
  key.append(suffix);
  return key;
}

void RequireCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const std::string specifier =
      StringArgument(isolate, "id", Argument(info, 0));
  const Site site = ReadSite(context, info.Data());
  info.GetReturnValue().Set(
      RequireFrom(context, specifier, site.dir, site.options));
}

// The specifiers require() joins onto its directory.
bool IsDirectoryRelative(std::string_view specifier) {
  return specifier == "." || specifier == ".." ||
         specifier.substr(0, 2) == "./" || specifier.substr(0, 3) == "../";
}

// Logs once per ES module that passes the global require a relative
// specifier, which resolves against the app root. Runs no JS.
void WarnOfRelativeGlobalRequire(v8::Isolate* isolate,
                                 const std::string& specifier) {
  if (!IsDirectoryRelative(specifier)) {
    return;
  }
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || state->closing) {
    return;
  }
  // The require function is native, so the top JS frame is its caller.
  const std::string key =
      FindKeyForScriptId(isolate, v8::StackTrace::CurrentScriptId(isolate));
  if (key.empty()) {
    return;
  }
  const std::string path = ModuleFilePathForKey(isolate, key);
  const std::shared_ptr<const LoaderConfig> config = state->config;
  // Both resolutions agree for a module directly in the app root.
  if (!path.empty() && path.substr(0, path.rfind('/')) ==
                           AbsoluteDir(config->appRoot, *config)) {
    return;
  }
  if (!state->globalRequireWarnings
           .insert(path.empty() ? key.substr(0, key.find('?')) : path)
           .second) {
    return;
  }
  const std::string url = ReportedModuleUrl(key, *config);
  Logf(
      "NativeScript: require(\"%s\") in ES module %s resolves against the app "
      "root, not the module's directory. %s",
      specifier.c_str(), url.c_str(),
      path.empty()
          ? "For a require relative to a directory on disk, use createRequire "
            "from \"node:module\" with that directory's path or app: URL."
          : "Use createRequire(import.meta.url) from \"node:module\" for a "
            "module-relative require.");
}

void DebugGlobalRequireCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  if (info.Length() > 0 && info[0]->IsString()) {
    WarnOfRelativeGlobalRequire(info.GetIsolate(),
                                ToString(info.GetIsolate(), info[0]));
  }
  RequireCallback(info);
}

std::vector<std::string> ResolveDirs(v8::Local<v8::Context> context,
                                     const std::string& dir,
                                     v8::Local<v8::Value> options,
                                     const LoaderConfig& config) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (options.IsEmpty() || !options->IsObject()) {
    return {dir};
  }
  v8::Local<v8::Value> paths =
      GetValue(context, options.As<v8::Object>(), "paths",
               [] { return std::string("Cannot read options.paths"); });
  if (paths->IsUndefined()) {
    return {dir};
  }
  const auto invalid = [&] {
    return CodedError(isolate,
                      "The property 'options.paths' is invalid. Received " +
                          DescribeReceived(isolate, paths),
                      "ERR_INVALID_ARG_VALUE", JsErrorType::kTypeError);
  };
  if (!paths->IsArray()) {
    throw invalid();
  }
  v8::Local<v8::Array> array = paths.As<v8::Array>();
  std::vector<std::string> dirs;
  for (uint32_t i = 0; i < array->Length(); i++) {
    v8::Local<v8::Value> element;
    if (!array->Get(context, i).ToLocal(&element)) {
      throw Terminated();
    }
    if (!element->IsString()) {
      throw invalid();
    }
    std::string path = ToString(isolate, element);
    if (path.empty() || path[0] != '/') {
      path = dir + "/" + path;
    }
    dirs.push_back(AbsoluteDir(path, config));
  }
  return dirs;
}

void ResolveCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const std::string request =
      StringArgument(isolate, "request", Argument(info, 0));
  const Site site = ReadSite(context, info.Data());
  ModuleLoaderState& state = OpenState(isolate);
  if (IsBuiltinModuleSpecifier(request)) {
    RequireBuiltin(context, request);
    info.GetReturnValue().Set(info[0]);
    return;
  }
  if (!platform::NormalizeHttpModuleUrl(request).empty()) {
    ThrowUrlRequire(request);
  }
  const std::shared_ptr<const LoaderConfig> config = state.config;
  RequireResolution resolution;
  resolution.specifier = request;
  for (const std::string& dir :
       ResolveDirs(context, site.dir, Argument(info, 1), *config)) {
    resolution = ResolveRequireFor(isolate, request, dir);
    if (resolution.kind == RequireResolution::Kind::kFile ||
        resolution.kind == RequireResolution::Kind::kNativeAddon) {
      info.GetReturnValue().Set(ToV8String(isolate, resolution.path));
      return;
    }
  }
  throw RequireError(isolate, resolution);
}

void ResolvePathsCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  const std::string request =
      StringArgument(isolate, "request", Argument(info, 0));
  const Site site = ReadSite(context, info.Data());
  const std::shared_ptr<const LoaderConfig> config = OpenState(isolate).config;
  if (IsBuiltinModuleSpecifier(request)) {
    info.GetReturnValue().SetNull();
    return;
  }
  std::vector<std::string> paths;
  if (request[0] == '~' || request.rfind("app:", 0) == 0) {
    paths = {config->appRoot};
  } else if (request[0] == '.' &&
             (request.size() == 1 || request[1] == '.' || request[1] == '/')) {
    paths = {site.dir};
  } else {
    paths = RequireLookupPaths(site.dir, *config);
  }
  v8::Local<v8::Array> array =
      v8::Array::New(isolate, static_cast<int>(paths.size()));
  for (uint32_t i = 0; i < paths.size(); i++) {
    if (array->Set(context, i, ToV8String(isolate, paths[i])).IsNothing()) {
      throw Terminated();
    }
  }
  info.GetReturnValue().Set(array);
}

void MainGetter(v8::Local<v8::Name>,
                const v8::PropertyCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || state->mainModule.IsEmpty()) {
    info.GetReturnValue().SetUndefined();
    return;
  }
  info.GetReturnValue().Set(state->mainModule.Get(isolate));
}

v8::Local<v8::Function> NewFunction(v8::Local<v8::Context> context,
                                    v8::FunctionCallback callback,
                                    v8::Local<v8::Value> data, int length,
                                    const char* name) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::TryCatch tc(isolate);
  v8::Local<v8::Function> function;
  if (!v8::Function::New(context, callback, data, length,
                         v8::ConstructorBehavior::kThrow)
           .ToLocal(&function)) {
    JsError::ThrowCaught(isolate, tc, std::string("Cannot create ") + name);
  }
  function->SetName(ToV8String(isolate, name));
  return function;
}

// A require function calling `callback`, with require.resolve,
// require.resolve.paths and require.main, all bound to the site `data`.
v8::Local<v8::Function> NewRequireFunction(v8::Local<v8::Context> context,
                                           v8::FunctionCallback callback,
                                           v8::Local<v8::Array> data) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::Function> require =
      NewFunction(context, callback, data, 1, "require");
  v8::Local<v8::Function> resolve = NewFunction(
      context, GuardedCallback<ResolveCallback>, data, 1, "resolve");
  SetValue(context, resolve, "paths",
           NewFunction(context, GuardedCallback<ResolvePathsCallback>, data, 1,
                       "paths"));
  SetValue(context, require, "resolve", resolve);
  Check(isolate,
        require->SetNativeDataProperty(context, ToV8String(isolate, "main"),
                                       MainGetter),
        "main");
  return require;
}

}  // namespace

const RequireResolution* CachedRequireResolution(v8::Isolate* isolate,
                                                 std::string_view specifier,
                                                 std::string_view fromDir) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return nullptr;
  }
  return state->requireResolutions.Find(
      specifier, fromDir.empty() ? state->config->appRoot : fromDir);
}

RequireResolution ResolveRequireFor(v8::Isolate* isolate,
                                    std::string_view specifier,
                                    std::string_view fromDir) {
  ModuleLoaderState& state = OpenState(isolate);
  const std::shared_ptr<const LoaderConfig> config = state.config;
  const std::string_view dir = fromDir.empty() ? config->appRoot : fromDir;
  RequireResolution resolution =
      ResolveRequire(specifier, dir, *config, state.packages);
  state.requireResolutions.Remember(specifier, dir, resolution);
  return resolution;
}

JsError RequireError(v8::Isolate* isolate,
                     const RequireResolution& resolution) {
  std::string message = RequireErrorMessage(resolution);
  if (isolate->IsExecutionTerminating()) {
    return JsError(std::move(message));
  }
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::String> text = ToV8String(isolate, message);
  v8::Local<v8::Object> error =
      (resolution.kind == RequireResolution::Kind::kInvalidEntryPath ||
               resolution.kind == RequireResolution::Kind::kInvalidEntryUrl
           ? v8::Exception::TypeError(text)
           : v8::Exception::Error(text))
          .As<v8::Object>();
  const std::string_view code = RequireErrorCode(resolution);
  static_cast<void>(
      error->CreateDataProperty(context, ToV8String(isolate, "code"),
                                ToV8String(isolate, std::string(code))));
  if (resolution.kind == RequireResolution::Kind::kUnresolved) {
    static_cast<void>(
        error->CreateDataProperty(context, ToV8String(isolate, "requireStack"),
                                  v8::Array::New(isolate, 0)));
  }
  return JsError::FromValue(isolate, error, std::move(message));
}

void InstallCommonJs(v8::Local<v8::Context> context) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::HandleScope scope(isolate);
  const std::shared_ptr<const LoaderConfig> config = OpenState(isolate).config;
  const ModuleEvaluationOptions options =
      ModuleEvaluationOptions::Require(ModuleEvaluationPolicy::kSyncStrict);
  // The debug global require gets a function of its own: the app root's
  // from RequireFunctionFor is also the one a CommonJS module there and
  // createRequire of the app root hand out, and those must not warn.
  v8::Local<v8::Function> require =
      config->isDebug
          ? NewRequireFunction(
                context, GuardedCallback<DebugGlobalRequireCallback>,
                SiteData(isolate, AbsoluteDir(config->appRoot, *config),
                         options))
          : RequireFunctionFor(context, config->appRoot, options);
  SetValue(context, context->Global(), "require", require);
}

v8::Local<v8::Function> RequireFunctionFor(
    v8::Local<v8::Context> context, std::string_view dir,
    const ModuleEvaluationOptions& options) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState& state = OpenState(isolate);
  const std::string canonical = AbsoluteDir(dir, *state.config);
  const std::string key = FunctionKey(canonical, options);
  auto it = state.requireFunctions.find(key);
  if (it != state.requireFunctions.end() && !it->second.IsEmpty()) {
    v8::Local<v8::Function> function = it->second.Get(isolate);
    v8::Local<v8::Context> creation;
    if (function->GetCreationContext(isolate).ToLocal(&creation) &&
        creation == context) {
      return function;
    }
  }
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::Function> require =
      NewRequireFunction(context, GuardedCallback<RequireCallback>,
                         SiteData(isolate, canonical, options));
  // Weak: a function nobody holds any more is collected and its entry
  // pruned, so minting one per (dir, options) stays bounded by the live ones.
  if (state.requireFunctions.size() >= state.requireFunctionsPruneAt) {
    std::erase_if(state.requireFunctions,
                  [](const auto& entry) { return entry.second.IsEmpty(); });
    state.requireFunctionsPruneAt = std::max<size_t>(
        kRequireFunctionsPruneFloor, 2 * state.requireFunctions.size());
  }
  v8::Global<v8::Function>& slot = state.requireFunctions[key];
  slot.Reset(isolate, require);
  slot.SetWeak();
  return scope.Escape(require);
}

v8::Local<v8::Value> RequireFile(v8::Local<v8::Context> context,
                                 const std::string& path) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::EscapableHandleScope scope(isolate);
  bool found = false;
  v8::Local<v8::Value> exports =
      CachedExports(context, OpenState(isolate), path, &found);
  if (found) {
    return scope.Escape(exports);
  }
  return scope.Escape(*LoadCommonJs(
      context, path,
      ModuleEvaluationOptions::Require(ModuleEvaluationPolicy::kSyncStrict),
      false, false));
}

v8::Local<v8::Value> RequireJsonFile(v8::Local<v8::Context> context,
                                     const std::string& path,
                                     const std::string& label) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::EscapableHandleScope scope(isolate);
  ModuleLoaderState& state = OpenState(isolate);
  bool found = false;
  v8::Local<v8::Value> exports = CachedExports(context, state, path, &found);
  if (found) {
    return scope.Escape(exports);
  }
  std::string text;
  if (!platform::ReadFile(path, text)) {
    throw JsError("Cannot read module " + path);
  }
  v8::Local<v8::Value> value;
  {
    v8::TryCatch tc(isolate);
    if (!ParseJsonText(isolate, context, std::move(text), label)
             .ToLocal(&value)) {
      JsError::ThrowCaught(isolate, tc, "Cannot parse JSON file " + path);
    }
  }
  const std::string dir = DirName(path);
  v8::Local<v8::Object> module = NewModuleObject(
      context, path, dir,
      RequireFunctionFor(context, dir,
                         ModuleEvaluationOptions::Require(
                             ModuleEvaluationPolicy::kSyncStrict)));
  SetValue(context, module, "exports", value);
  SetValue(context, module, "loaded", v8::True(isolate));
  Remember(state, isolate, path, module);
  return scope.Escape(value);
}

bool RunCommonJsEntryFile(v8::Local<v8::Context> context,
                          const std::string& path, bool mainEntry) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState& state = OpenState(isolate);
  switch (RequireFormatOf(path, *state.config)) {
    case RequireResolution::Format::kEsModule:
      return false;
    case RequireResolution::Format::kJson:
    case RequireResolution::Format::kNativeAddon:
      throw JsError("Cannot run " + path +
                    " as an entry: it is not a JavaScript module");
    case RequireResolution::Format::kCommonJs:
      break;
  }
  const bool main = mainEntry || state.mainModule.IsEmpty();
  auto cached = state.requireCache.find(path);
  if (cached != state.requireCache.end()) {
    if (main) {
      state.mainModule.Reset(isolate, cached->second.Get(isolate));
    }
    return true;
  }
  return LoadCommonJs(context, path,
                      ModuleEvaluationOptions::Require(
                          ModuleEvaluationPolicy::kSyncStrict),
                      true, main)
      .has_value();
}

}  // namespace nativescript::common::loader
