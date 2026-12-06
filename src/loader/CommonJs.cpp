#include "ns/loader/CommonJs.h"

#include <string>

#include "loader/LoaderStateInternal.h"
#include "ns/V8Helpers.h"
#include "ns/loader/LoaderState.h"

namespace nativescript::common::loader {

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
  const LoaderConfig& config = LoaderConfigFor(isolate);
  ModuleLoaderState* state = LoaderStateFor(isolate);
  const std::string_view dir = fromDir.empty() ? config.appRoot : fromDir;
  RequireResolution resolution =
      ResolveRequire(specifier, dir, config, state->packages);
  state->requireResolutions.Remember(specifier, dir, resolution);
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
      (resolution.kind == RequireResolution::Kind::kInvalidEntryPath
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

}  // namespace nativescript::common::loader
