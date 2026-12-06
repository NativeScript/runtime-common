#include <array>
#include <exception>
#include <string>

#include "loader/ImportInternal.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/loader/ModuleRegistry.h"
#include "ns/loader/Transitional.h"

namespace nativescript::common::loader {

namespace {

v8::MaybeLocal<v8::Value> CommonJsModuleEvaluationSteps(
    v8::Local<v8::Context> context, v8::Local<v8::Module> module) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  const std::string key = FindKeyForModule(isolate, module);
  if (key.empty()) {
    isolate->ThrowException(v8::Exception::Error(ToV8String(
        isolate,
        "CommonJS module is no longer registered: it was invalidated or the "
        "loader was closed")));
    return v8::MaybeLocal<v8::Value>();
  }
  v8::Local<v8::Value> exports;
  try {
    if (!platform::RequireFileForImport(context,
                                        ModuleFilePathForKey(isolate, key))
             .ToLocal(&exports)) {
      return v8::MaybeLocal<v8::Value>();
    }
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
    return v8::MaybeLocal<v8::Value>();
  } catch (const Terminated& terminated) {
    terminated.ThrowToV8(isolate);
    return v8::MaybeLocal<v8::Value>();
  } catch (const std::exception& error) {
    JsError(std::string("C++ exception: ") + error.what()).ThrowToV8(isolate);
    return v8::MaybeLocal<v8::Value>();
  } catch (...) {
    JsError("C++ exception").ThrowToV8(isolate);
    return v8::MaybeLocal<v8::Value>();
  }
  for (const char* name : {"default", "module.exports"}) {
    if (module
            ->SetSyntheticModuleExport(isolate, ToV8String(isolate, name),
                                       exports)
            .IsNothing()) {
      return v8::MaybeLocal<v8::Value>();
    }
  }
  v8::Local<v8::Promise::Resolver> done;
  if (!v8::Promise::Resolver::New(context).ToLocal(&done) ||
      done->Resolve(context, v8::Undefined(isolate)).IsNothing()) {
    return v8::MaybeLocal<v8::Value>();
  }
  return done->GetPromise();
}

}  // namespace

v8::Local<v8::Module> CreateCommonJsModule(v8::Isolate* isolate,
                                           v8::Local<v8::String> url) {
  const std::array<v8::Local<v8::String>, 2> exportNames{
      ToV8String(isolate, "default"), ToV8String(isolate, "module.exports")};
  return v8::Module::CreateSyntheticModule(
      isolate, url,
      v8::MemorySpan<const v8::Local<v8::String>>(exportNames.data(),
                                                  exportNames.size()),
      CommonJsModuleEvaluationSteps);
}

}  // namespace nativescript::common::loader
