#include <array>
#include <string>
#include <utility>

#include "loader/ImportInternal.h"
#include "loader/LoaderStateInternal.h"
#include "ns/Trace.h"
#include "ns/V8Helpers.h"
#include "ns/loader/ModuleRegistry.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

bool IsSyntaxError(v8::Isolate* isolate, v8::Local<v8::Value> exception) {
  if (!exception->IsNativeError()) {
    return false;
  }
  v8::Local<v8::String> name = exception.As<v8::Object>()->GetConstructorName();
  return ToString(isolate, name) == "SyntaxError";
}

std::string ErrorMessage(v8::Isolate* isolate, v8::Local<v8::Context> context,
                         v8::Local<v8::Value> exception) {
  v8::Local<v8::Value> message;
  if (!exception.As<v8::Object>()
           ->Get(context, ToV8String(isolate, "message"))
           .ToLocal(&message)) {
    return std::string();
  }
  return ToString(isolate, message);
}

v8::MaybeLocal<v8::Value> JsonModuleEvaluationSteps(
    v8::Local<v8::Context> context, v8::Local<v8::Module> module) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState* state = LoaderStateFor(isolate);
  v8::Local<v8::Value> value;
  if (state != nullptr) {
    auto& pending = state->imports.pendingJson;
    auto [begin, end] = pending.equal_range(module->GetIdentityHash());
    for (auto it = begin; it != end; ++it) {
      if (it->second.module == module) {
        value = it->second.value.Get(isolate);
        pending.erase(it);
        break;
      }
    }
  }
  if (value.IsEmpty()) {
    isolate->ThrowException(v8::Exception::Error(ToV8String(
        isolate, "JSON module has no parsed value: the loader was closed")));
    return v8::MaybeLocal<v8::Value>();
  }
  if (module
          ->SetSyntheticModuleExport(isolate, ToV8String(isolate, "default"),
                                     value)
          .IsNothing()) {
    return v8::MaybeLocal<v8::Value>();
  }
  v8::Local<v8::Promise::Resolver> done;
  if (!v8::Promise::Resolver::New(context).ToLocal(&done) ||
      done->Resolve(context, v8::Undefined(isolate)).IsNothing()) {
    return v8::MaybeLocal<v8::Value>();
  }
  return done->GetPromise();
}

}  // namespace

v8::MaybeLocal<v8::Value> ParseJsonText(v8::Isolate* isolate,
                                        v8::Local<v8::Context> context,
                                        std::string text,
                                        const std::string& label) {
  if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0) {
    text.erase(0, 3);
  }
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::String> source;
  if (text.size() > static_cast<size_t>(v8::String::kMaxLength) ||
      !v8::String::NewFromUtf8(isolate, text.data(), v8::NewStringType::kNormal,
                               static_cast<int>(text.size()))
           .ToLocal(&source)) {
    isolate->ThrowException(v8::Exception::RangeError(
        ToV8String(isolate, "Module too large: " + label)));
    return v8::MaybeLocal<v8::Value>();
  }
  v8::Local<v8::Value> value;
  std::string syntaxError;
  {
    v8::TryCatch tc(isolate);
    if (!v8::JSON::Parse(context, source).ToLocal(&value)) {
      if (!tc.HasCaught() || tc.HasTerminated() ||
          !IsSyntaxError(isolate, tc.Exception())) {
        if (tc.HasCaught()) {
          tc.ReThrow();
        }
        return v8::MaybeLocal<v8::Value>();
      }
      syntaxError =
          label + ": " + ErrorMessage(isolate, context, tc.Exception());
    }
  }
  // Thrown once the parse's TryCatch is gone, which would catch it.
  if (value.IsEmpty()) {
    NS_TRACE(TraceCategory::kEsm, "[json] %s", syntaxError.c_str());
    isolate->ThrowException(
        v8::Exception::SyntaxError(ToV8String(isolate, syntaxError)));
    return v8::MaybeLocal<v8::Value>();
  }
  return scope.Escape(value);
}

v8::MaybeLocal<v8::Module> CreateJsonModuleWithValue(v8::Isolate* isolate,
                                                     v8::Local<v8::Value> value,
                                                     const std::string& key,
                                                     const std::string& url,
                                                     std::string filePath) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return v8::MaybeLocal<v8::Module>();
  }
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::String> name;
  if (!v8::String::NewFromUtf8(isolate, url.data(), v8::NewStringType::kNormal,
                               static_cast<int>(url.size()))
           .ToLocal(&name)) {
    isolate->ThrowException(v8::Exception::RangeError(
        ToV8String(isolate, "Module too large: " + url)));
    return v8::MaybeLocal<v8::Module>();
  }
  const std::array<v8::Local<v8::String>, 1> exportNames{
      ToV8String(isolate, "default")};
  v8::Local<v8::Module> module = v8::Module::CreateSyntheticModule(
      isolate, name,
      v8::MemorySpan<const v8::Local<v8::String>>(exportNames.data(),
                                                  exportNames.size()),
      JsonModuleEvaluationSteps);
  state->imports.pendingJson.emplace(
      module->GetIdentityHash(),
      PendingJsonModule{v8::Global<v8::Module>(isolate, module),
                        v8::Global<v8::Value>(isolate, value)});
  NS_TRACE(TraceCategory::kEsm, "[json] parsed %s", url.c_str());
  SetRegisteredModule(isolate, key, module, std::move(filePath));
  return scope.Escape(module);
}

v8::MaybeLocal<v8::Module> CreateJsonModule(
    v8::Isolate* isolate, v8::Local<v8::Context> context, std::string text,
    const std::string& key, const std::string& url, std::string filePath) {
  if (LoaderStateFor(isolate) == nullptr) {
    return v8::MaybeLocal<v8::Module>();
  }
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    if (existing->GetStatus() != v8::Module::kErrored) {
      return scope.Escape(existing);
    }
    RemoveModuleFromRegistry(isolate, key);
  }
  v8::Local<v8::Value> value;
  v8::Local<v8::Module> module;
  if (!ParseJsonText(isolate, context, std::move(text), url).ToLocal(&value) ||
      !CreateJsonModuleWithValue(isolate, value, key, url, std::move(filePath))
           .ToLocal(&module)) {
    return v8::MaybeLocal<v8::Module>();
  }
  return scope.Escape(module);
}

void ForgetPendingJson(v8::Isolate* isolate, ModuleLoaderState& state,
                       const std::string& key) {
  auto& pending = state.imports.pendingJson;
  if (pending.empty()) {
    return;
  }
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Module> module = state.registry.Find(isolate, key);
  if (module.IsEmpty() || !module->IsSyntheticModule()) {
    return;
  }
  auto [begin, end] = pending.equal_range(module->GetIdentityHash());
  for (auto it = begin; it != end; ++it) {
    if (it->second.module == module) {
      pending.erase(it);
      return;
    }
  }
}

}  // namespace nativescript::common::loader
