#include "ns/loader/ModuleImport.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "loader/CommonJsInternal.h"
#include "loader/ImportInternal.h"
#include "loader/LoaderStateInternal.h"
#include "loader/ModuleRunScope.h"
#include "ns/AppFiles.h"
#include "ns/JsError.h"
#include "ns/Loop.h"
#include "ns/RuntimeAccess.h"
#include "ns/Trace.h"
#include "ns/V8Helpers.h"
#include "ns/http/ModuleFetch.h"
#include "ns/loader/FileCompile.h"
#include "ns/loader/GraphLoad.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleRegistry.h"
#include "ns/loader/Resolver.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;
using Waiters = std::vector<ImportWaiter>;

// How long a file import()'s graph walk lets its http(s) fetches run.
constexpr double kFileImportFetchSeconds = 60.0;

// Null once Quiesce ran: no import starts or settles after it.
ModuleLoaderState* OpenStateFor(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr && !state->closing ? state : nullptr;
}

bool IsEvaluationInProgress(v8::Module::Status status) {
  return status == v8::Module::kInstantiating ||
         status == v8::Module::kEvaluating;
}

const char* StatusName(v8::Module::Status status) {
  switch (status) {
    case v8::Module::kUninstantiated:
      return "Uninstantiated";
    case v8::Module::kInstantiating:
      return "Instantiating";
    case v8::Module::kInstantiated:
      return "Instantiated";
    case v8::Module::kEvaluating:
      return "Evaluating";
    case v8::Module::kEvaluated:
      return "Evaluated";
    case v8::Module::kErrored:
      return "Errored";
  }
  return "Unknown";
}

bool EndsWith(std::string_view s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

v8::Local<v8::Value> NewError(v8::Isolate* isolate,
                              const std::string& message) {
  return v8::Exception::Error(ToV8String(isolate, message));
}

// The specifier as UTF-8; nullopt when it holds U+0000, which no module
// specifier may.
std::optional<std::string> SpecifierUtf8(v8::Isolate* isolate,
                                         v8::Local<v8::String> specifier) {
  v8::String::Utf8Value utf8(isolate, specifier);
  std::string spec =
      *utf8 != nullptr ? std::string(*utf8, static_cast<size_t>(utf8.length()))
                       : std::string();
  if (spec.find('\0') != std::string::npos) {
    return std::nullopt;
  }
  return spec;
}

std::string NulSpecifierMessage(v8::Isolate* isolate,
                                v8::Local<v8::String> specifier) {
  v8::String::Utf8Value utf8(isolate, specifier);
  std::string shown;
  if (*utf8 != nullptr) {
    for (size_t i = 0; i < static_cast<size_t>(utf8.length()); i++) {
      if ((*utf8)[i] == '\0') {
        shown += "\\u0000";
      } else {
        shown += (*utf8)[i];
      }
    }
  }
  return "Cannot resolve module specifier \"" + shown +
         "\": a module specifier must not contain U+0000";
}

// "message (line L:C)" for a caught exception, or empty.
std::string DescribeCaught(v8::Isolate* isolate, v8::Local<v8::Context> context,
                           const v8::TryCatch& tc) {
  if (!tc.HasCaught()) {
    return std::string();
  }
  v8::Local<v8::Message> message = tc.Message();
  if (message.IsEmpty()) {
    return std::string();
  }
  std::string described = ToString(isolate, message->Get());
  const int line = message->GetLineNumber(context).FromMaybe(0);
  if (line > 0) {
    described += " (line " + std::to_string(line) + ":" +
                 std::to_string(message->GetStartColumn()) + ")";
  }
  return described;
}

// "<stage>: <urlOrKey> — <V8's message>". A link or evaluation failure keeps
// the text V8 gave it ("The requested module ... does not provide an export
// named ..."), which a stage label alone would lose. `tc` is the TryCatch that
// was active around the failing call.
v8::Local<v8::Value> ModuleFailureReason(v8::Isolate* isolate,
                                         const v8::TryCatch& tc,
                                         const char* stage,
                                         const std::string& urlOrKey) {
  std::string message = std::string(stage) + ": " + urlOrKey;
  if (tc.HasCaught()) {
    v8::Local<v8::Message> caught = tc.Message();
    std::string text;
    if (!caught.IsEmpty()) {
      text = ToString(isolate, caught->Get());
    } else if (!tc.Exception().IsEmpty()) {
      text = ToString(isolate, tc.Exception());
    }
    if (!text.empty()) {
      message += " — " + text;
    }
  }
  NS_TRACE(TraceCategory::kEsm, "[dyn-import][failure] %s", message.c_str());
  return NewError(isolate, message);
}

// ── Waiters ─────────────────────────────────────────────────────────────────
//
// Every list is taken out of the state before any promise settles: a settle
// can run microtasks, and a reaction that imports the same URL again must
// find the registry, not a list that is about to be dropped.

Waiters TakeWaiters(ImportState& imports, const std::string& key) {
  Waiters waiters;
  auto it = imports.waiters.find(key);
  if (it != imports.waiters.end()) {
    waiters.swap(it->second);
    imports.waiters.erase(it);
  }
  imports.inFlight.erase(key);
  return waiters;
}

void RejectAll(v8::Isolate* isolate, v8::Local<v8::Context> context,
               Waiters& waiters, v8::Local<v8::Value> reason) {
  for (ImportWaiter& waiter : waiters) {
    v8::Local<v8::Promise::Resolver> resolver = waiter.resolver.Get(isolate);
    if (!resolver.IsEmpty()) {
      resolver->Reject(context, reason).FromMaybe(false);
    }
    waiter.resolver.Reset();
  }
}

void ResolveAll(v8::Isolate* isolate, v8::Local<v8::Context> context,
                Waiters& waiters, v8::Local<v8::Value> moduleNamespace) {
  for (ImportWaiter& waiter : waiters) {
    v8::Local<v8::Promise::Resolver> resolver = waiter.resolver.Get(isolate);
    if (!resolver.IsEmpty()) {
      resolver->Resolve(context, moduleNamespace).FromMaybe(false);
    }
    waiter.resolver.Reset();
  }
}

void AddWaiter(v8::Isolate* isolate, ImportState& imports,
               const std::string& key,
               v8::Local<v8::Promise::Resolver> resolver,
               std::optional<PendingAttributeCheck> check = std::nullopt) {
  ImportWaiter waiter;
  waiter.resolver.Reset(isolate, resolver);
  waiter.check = std::move(check);
  imports.waiters[key].push_back(std::move(waiter));
}

void ResolveWaiters(v8::Isolate* isolate, v8::Local<v8::Context> context,
                    const std::string& key, v8::Local<v8::Module> module) {
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (state == nullptr) {
    return;
  }
  Waiters waiters = TakeWaiters(state->imports, key);
  if (waiters.empty()) {
    return;
  }
  if (module.IsEmpty() || module->GetStatus() != v8::Module::kEvaluated) {
    RejectAll(isolate, context, waiters,
              NewError(isolate, "Module did not finish evaluation: " + key));
    return;
  }
  ResolveAll(isolate, context, waiters, module->GetModuleNamespace());
}

void RejectWaiters(v8::Isolate* isolate, v8::Local<v8::Context> context,
                   const std::string& key, v8::Local<v8::Value> reason) {
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (state == nullptr) {
    return;
  }
  Waiters waiters = TakeWaiters(state->imports, key);
  RejectAll(isolate, context, waiters, reason);
}

// Queues `resolver` behind the evaluation of the module under `key` that an
// import() already started.
bool QueueWaiterIfInFlight(v8::Isolate* isolate, ImportState& imports,
                           const std::string& key, v8::Local<v8::Module> module,
                           v8::Local<v8::Promise::Resolver> resolver) {
  if (key.empty() || module.IsEmpty() ||
      !IsEvaluationInProgress(module->GetStatus()) ||
      imports.inFlight.find(key) == imports.inFlight.end()) {
    return false;
  }
  AddWaiter(isolate, imports, key, resolver);
  NS_TRACE(TraceCategory::kEsm,
           "[dyn-import][http-await] queued waiter for %s status=%s",
           key.c_str(), StatusName(module->GetStatus()));
  return true;
}

// ── Import attributes ───────────────────────────────────────────────────────

// `attributes` as V8 hands them over: key, value, and for a static import
// (`stride` 3) the source offset. V8 has already refused non-string values.
ImportAttributes ReadImportAttributes(v8::Isolate* isolate,
                                      v8::Local<v8::FixedArray> attributes,
                                      int stride) {
  ImportAttributes result;
  if (attributes.IsEmpty()) {
    return result;
  }
  const int length = attributes->Length();
  for (int i = 0; i + 1 < length; i += stride) {
    v8::Local<v8::Data> key = attributes->Get(i);
    v8::Local<v8::Data> value = attributes->Get(i + 1);
    if (!key->IsValue() || !value->IsValue()) {
      continue;
    }
    std::string name = ToString(isolate, key.As<v8::Value>());
    if (name != "type") {
      if (!result.unsupportedKey) {
        result.unsupportedKey = std::move(name);
        result.unsupportedKeyValue = ToString(isolate, value.As<v8::Value>());
      }
      continue;
    }
    std::string type = ToString(isolate, value.As<v8::Value>());
    if (type == "json") {
      result.type = ImportAttributes::Type::kJson;
    } else {
      result.type = ImportAttributes::Type::kUnsupported;
      result.unsupportedType = std::move(type);
    }
  }
  return result;
}

// Whether the module `resolution` names is a JSON module: a file by its
// extension, an http(s) module once loaded (the loader's only synthetic
// modules there are JSON). Builtins and blobs are JavaScript.
bool IsJsonResolution(const ModuleResolution& resolution,
                      v8::Local<v8::Module> module) {
  switch (resolution.kind) {
    case ModuleResolution::Kind::kFile:
      return EndsWith(resolution.path, ".json");
    case ModuleResolution::Kind::kHttp:
      return !module.IsEmpty() && module->IsSyntheticModule();
    default:
      return false;
  }
}

// The URL attribute errors and warnings name the module by.
std::string AttributeModuleUrl(v8::Isolate* isolate,
                               const ModuleResolution& resolution) {
  switch (resolution.kind) {
    case ModuleResolution::Kind::kFile:
      return ReportedModuleUrl(resolution.key, LoaderConfigFor(isolate));
    case ModuleResolution::Kind::kHttp:
    case ModuleResolution::Kind::kBlob:
      return resolution.url;
    default:
      return resolution.specifier;
  }
}

enum class AttributeProblem {
  kNone,
  kUnsupportedKey,
  kUnsupported,
  kNotJson,
  kNeedsJson
};

// Node's order: an unsupported key first, then the type.
AttributeProblem AttributeProblemOf(const ImportAttributes& attributes,
                                    bool json) {
  if (attributes.unsupportedKey) {
    return AttributeProblem::kUnsupportedKey;
  }
  switch (attributes.type) {
    case ImportAttributes::Type::kUnsupported:
      return AttributeProblem::kUnsupported;
    case ImportAttributes::Type::kJson:
      return json ? AttributeProblem::kNone : AttributeProblem::kNotJson;
    case ImportAttributes::Type::kJavaScript:
      return json ? AttributeProblem::kNeedsJson : AttributeProblem::kNone;
  }
  return AttributeProblem::kNone;
}

// Node's wording.
std::string AttributeProblemMessage(AttributeProblem problem,
                                    const ImportAttributes& attributes,
                                    const std::string& url) {
  switch (problem) {
    case AttributeProblem::kUnsupportedKey:
      return "Import attribute \"" + *attributes.unsupportedKey +
             "\" with value \"" + attributes.unsupportedKeyValue +
             "\" is not supported in " + url;
    case AttributeProblem::kUnsupported:
      return "Import attribute \"type\" with value \"" +
             attributes.unsupportedType + "\" is not supported in " + url;
    case AttributeProblem::kNotJson:
      return "Module \"" + url + "\" is not of type \"json\"";
    case AttributeProblem::kNeedsJson:
      return "Module \"" + url +
             "\" needs an import attribute of \"type: json\"";
    case AttributeProblem::kNone:
      break;
  }
  return std::string();
}

// Checks an import of the module at `url` against its attributes. Empty
// when the import goes on; under enforceImportAttributes, the TypeError to
// reject it with. A debug build logs a mismatch it lets through, once per
// module whatever its query.
v8::Local<v8::Value> CheckImportAttributes(v8::Isolate* isolate,
                                           ImportState& imports,
                                           const ImportAttributes& attributes,
                                           bool json, const std::string& url,
                                           const std::string& specifier,
                                           const std::string& importer) {
  const AttributeProblem problem = AttributeProblemOf(attributes, json);
  if (problem == AttributeProblem::kNone) {
    return v8::Local<v8::Value>();
  }
  const std::string message = AttributeProblemMessage(problem, attributes, url);
  const LoaderConfig& config = LoaderConfigFor(isolate);
  if (config.enforceImportAttributes) {
    return v8::Exception::TypeError(ToV8String(isolate, message));
  }
  // Keyed without the query, so a dev server's cache-busting queries do not
  // grow the set with every reload.
  if (config.isDebug &&
      imports.attributeWarnings.insert(url.substr(0, url.find('?'))).second) {
    Logf(
        "NativeScript: %s (\"%s\" imported from %s). Import attributes will "
        "be enforced in a future release.",
        message.c_str(), specifier.c_str(), importer.c_str());
  }
  return v8::Local<v8::Value>();
}

// Rejects `resolver` when its import's attributes do not fit the module;
// true when it did.
bool RefuseImport(v8::Isolate* isolate, v8::Local<v8::Context> context,
                  ImportState& imports, const PendingAttributeCheck& check,
                  bool json, const std::string& url,
                  v8::Local<v8::Promise::Resolver> resolver) {
  v8::Local<v8::Value> error =
      CheckImportAttributes(isolate, imports, check.attributes, json, url,
                            check.specifier, check.importer);
  if (error.IsEmpty()) {
    return false;
  }
  resolver->Reject(context, error).FromMaybe(false);
  return true;
}

// The http(s) module under `key` has loaded as `module`: checks the import()s
// that queued before its type was known, rejecting those that do not fit.
// False when none is left waiting, and nothing is to link or evaluate.
bool CheckWaitingAttributes(v8::Isolate* isolate,
                            v8::Local<v8::Context> context,
                            const std::string& key,
                            v8::Local<v8::Module> module,
                            const std::string& url) {
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (state == nullptr) {
    return false;
  }
  auto it = state->imports.waiters.find(key);
  if (it == state->imports.waiters.end()) {
    return true;
  }
  const bool json = module->IsSyntheticModule();
  std::vector<std::pair<ImportWaiter, v8::Local<v8::Value>>> refused;
  std::vector<ImportWaiter>& waiting = it->second;
  for (auto waiter = waiting.begin(); waiter != waiting.end();) {
    if (!waiter->check) {
      ++waiter;
      continue;
    }
    v8::Local<v8::Value> error = CheckImportAttributes(
        isolate, state->imports, waiter->check->attributes, json, url,
        waiter->check->specifier, waiter->check->importer);
    waiter->check.reset();
    if (error.IsEmpty()) {
      ++waiter;
      continue;
    }
    refused.emplace_back(std::move(*waiter), error);
    waiter = waiting.erase(waiter);
  }
  const bool anyLeft = !waiting.empty();
  if (!anyLeft) {
    TakeWaiters(state->imports, key);
  }
  for (auto& [waiter, error] : refused) {
    v8::Local<v8::Promise::Resolver> resolver = waiter.resolver.Get(isolate);
    resolver->Reject(context, error).FromMaybe(false);
    waiter.resolver.Reset();
  }
  return anyLeft;
}

// ── Top-level await ─────────────────────────────────────────────────────────
//
// The reactions keep what they need in their function's data, so nothing
// outlives a promise that never settles.

enum WaitedField {
  kWaitedKey,
  kWaitedNamespace,
  kWaitedFallback,
  kWaitedRemoveOnReject,
  kWaitedFieldCount,
};

v8::Local<v8::Value> DataField(v8::Local<v8::Context> context,
                               const v8::FunctionCallbackInfo<v8::Value>& info,
                               uint32_t index) {
  v8::Local<v8::Value> value;
  if (!info.Data()->IsArray() ||
      !info.Data().As<v8::Array>()->Get(context, index).ToLocal(&value)) {
    return v8::Local<v8::Value>();
  }
  return value;
}

void OnWaitedEvaluationFulfilled(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> key = DataField(context, info, kWaitedKey);
  v8::Local<v8::Value> moduleNamespace =
      DataField(context, info, kWaitedNamespace);
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (key.IsEmpty() || moduleNamespace.IsEmpty() || state == nullptr) {
    return;
  }
  Waiters waiters = TakeWaiters(state->imports, ToString(isolate, key));
  ResolveAll(isolate, context, waiters, moduleNamespace);
}

void OnWaitedEvaluationRejected(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> keyValue = DataField(context, info, kWaitedKey);
  v8::Local<v8::Value> fallback = DataField(context, info, kWaitedFallback);
  v8::Local<v8::Value> removeOnReject =
      DataField(context, info, kWaitedRemoveOnReject);
  if (keyValue.IsEmpty() || fallback.IsEmpty() || removeOnReject.IsEmpty()) {
    return;
  }
  const std::string key = ToString(isolate, keyValue);
  v8::Local<v8::Value> reason =
      info.Length() > 0 ? info[0]
                        : NewError(isolate, ToString(isolate, fallback));
  NS_TRACE(TraceCategory::kEsm, "[dyn-import][tla] rejected %s", key.c_str());
  if (removeOnReject->BooleanValue(isolate)) {
    RemoveModuleFromRegistry(isolate, key);
  }
  RejectWaiters(isolate, context, key, reason);
}

// Settles the waiters on `key` once `evaluation`, the top-level await of
// `module`, settles. `fallback` is the reason when a rejection carries none.
void SettleWaitersAfter(v8::Isolate* isolate, v8::Local<v8::Context> context,
                        const std::string& key, v8::Local<v8::Module> module,
                        v8::Local<v8::Promise> evaluation, const char* fallback,
                        bool removeOnReject) {
  v8::Local<v8::Value> fields[kWaitedFieldCount];
  fields[kWaitedKey] = ToV8String(isolate, key);
  fields[kWaitedNamespace] = module->GetModuleNamespace();
  fields[kWaitedFallback] = ToV8String(isolate, fallback);
  fields[kWaitedRemoveOnReject] = v8::Boolean::New(isolate, removeOnReject);
  v8::Local<v8::Array> data =
      v8::Array::New(isolate, fields, kWaitedFieldCount);
  v8::Local<v8::Function> onFulfilled;
  v8::Local<v8::Function> onRejected;
  v8::Local<v8::Promise> chained;
  if (!v8::Function::New(context, OnWaitedEvaluationFulfilled, data)
           .ToLocal(&onFulfilled) ||
      !v8::Function::New(context, OnWaitedEvaluationRejected, data)
           .ToLocal(&onRejected) ||
      !evaluation->Then(context, onFulfilled, onRejected).ToLocal(&chained)) {
    NS_TRACE(TraceCategory::kEsm,
             "[dyn-import][tla] could not wait on the evaluation of %s",
             key.c_str());
  }
}

enum ImportField {
  kImportResolver,
  kImportNamespace,
  kImportFieldCount,
};

void OnImportEvaluationFulfilled(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> resolver = DataField(context, info, kImportResolver);
  v8::Local<v8::Value> moduleNamespace =
      DataField(context, info, kImportNamespace);
  if (resolver.IsEmpty() || moduleNamespace.IsEmpty()) {
    return;
  }
  resolver.As<v8::Promise::Resolver>()
      ->Resolve(context, moduleNamespace)
      .FromMaybe(false);
}

void OnImportEvaluationRejected(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> resolver = DataField(context, info, kImportResolver);
  if (resolver.IsEmpty()) {
    return;
  }
  v8::Local<v8::Value> reason =
      info.Length() > 0 ? info[0]
                        : NewError(isolate, "Evaluation failed (TLA)");
  resolver.As<v8::Promise::Resolver>()
      ->Reject(context, reason)
      .FromMaybe(false);
}

// Settles `resolver` with `module`'s namespace once `evaluation` fulfills, or
// with its reason.
void SettleImportAfter(v8::Isolate* isolate, v8::Local<v8::Context> context,
                       v8::Local<v8::Promise::Resolver> resolver,
                       v8::Local<v8::Module> module,
                       v8::Local<v8::Promise> evaluation) {
  v8::Local<v8::Value> fields[kImportFieldCount];
  fields[kImportResolver] = resolver;
  fields[kImportNamespace] = module->GetModuleNamespace();
  v8::Local<v8::Array> data =
      v8::Array::New(isolate, fields, kImportFieldCount);
  v8::Local<v8::Function> onFulfilled;
  v8::Local<v8::Function> onRejected;
  v8::Local<v8::Promise> chained;
  if (!v8::Function::New(context, OnImportEvaluationFulfilled, data)
           .ToLocal(&onFulfilled) ||
      !v8::Function::New(context, OnImportEvaluationRejected, data)
           .ToLocal(&onRejected) ||
      !evaluation->Then(context, onFulfilled, onRejected).ToLocal(&chained)) {
    NS_TRACE(TraceCategory::kEsm,
             "[dyn-import][tla] could not wait on an evaluation");
  }
}

// Delivers `error` through an import() promise. A terminating isolate builds
// no reason, and the promise stays pending.
void RejectWithJsError(v8::Isolate* isolate, v8::Local<v8::Context> context,
                       v8::Local<v8::Promise::Resolver> resolver,
                       const JsError& error) {
  v8::Local<v8::Value> reason = error.ToV8(isolate);
  if (!reason.IsEmpty()) {
    resolver->Reject(context, reason).FromMaybe(false);
  }
}

// Rejects with the error Terminated::ThrowToV8 builds while termination is
// only requested; once V8 is terminating it builds none.
void RejectWithTerminated(v8::Isolate* isolate, v8::Local<v8::Context> context,
                          v8::Local<v8::Promise::Resolver> resolver,
                          const Terminated& terminated) {
  v8::Local<v8::Value> reason;
  {
    v8::TryCatch tc(isolate);
    terminated.ThrowToV8(isolate);
    if (tc.HasCaught() && !tc.HasTerminated()) {
      reason = tc.Exception();
    }
    tc.Reset();
  }
  if (!reason.IsEmpty()) {
    resolver->Reject(context, reason).FromMaybe(false);
  }
}

// ── Loading what a resolution names ────────────────────────────────────────

v8::MaybeLocal<v8::Module> LoadJsonFileModule(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const ModuleResolution& resolution) {
  v8::Local<v8::Module> existing =
      FindRegisteredModule(isolate, resolution.key);
  if (!existing.IsEmpty() && existing->GetStatus() != v8::Module::kErrored) {
    return existing;
  }
  const std::string url =
      ReportedModuleUrl(resolution.key, LoaderConfigFor(isolate));
  if (resolution.key == resolution.path) {
    // Without a query, the value is require()'s, as in Node.
    if (!existing.IsEmpty()) {
      RemoveModuleFromRegistry(isolate, resolution.key);
    }
    v8::Local<v8::Value> value;
    try {
      value = RequireJsonFile(context, resolution.path, url);
    } catch (const JsError& error) {
      error.ThrowToV8(isolate);
      return v8::MaybeLocal<v8::Module>();
    } catch (const Terminated& terminated) {
      terminated.ThrowToV8(isolate);
      return v8::MaybeLocal<v8::Module>();
    }
    return CreateJsonModuleWithValue(isolate, value, resolution.key, url,
                                     resolution.path);
  }
  std::string text;
  if (!platform::ReadFile(resolution.path, text)) {
    isolate->ThrowException(
        NewError(isolate, "Cannot read module " + resolution.path));
    return v8::MaybeLocal<v8::Module>();
  }
  return CreateJsonModule(isolate, context, std::move(text), resolution.key,
                          url, resolution.path);
}

// The file module `resolution` names: its registry entry unless it errored,
// a finished file job's module, or the file compiled and registered now. A
// running job is not waited for: this may be V8's resolve callback, which
// cannot pump the loop. Never instantiates or evaluates.
v8::MaybeLocal<v8::Module> LoadFileModule(v8::Isolate* isolate,
                                          v8::Local<v8::Context> context,
                                          const ModuleResolution& resolution) {
  const std::string& path = resolution.path;
  const std::string& key = resolution.key;
  if (EndsWith(path, ".json")) {
    return LoadJsonFileModule(isolate, context, resolution);
  }

  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    if (existing->GetStatus() != v8::Module::kErrored) {
      NS_TRACE(TraceCategory::kEsm, "[resolver] cache hit %s (status=%s)",
               key.c_str(), StatusName(existing->GetStatus()));
      return existing;
    }
    RemoveModuleFromRegistry(isolate, key);
  }

  v8::Local<v8::Module> finished =
      FinalizeFinishedFileModule(isolate, context, key);
  if (!finished.IsEmpty()) {
    return finished;
  }

  NS_TRACE(TraceCategory::kEsm, "[resolver] compile-register %s", key.c_str());
  try {
    v8::Local<v8::Module> mod;
    if (!CompileFileModule(
             isolate, context, path,
             ModuleOrigin(path, resolution.query, LoaderConfigFor(isolate)))
             .ToLocal(&mod)) {
      return v8::MaybeLocal<v8::Module>();
    }
    SetRegisteredModule(isolate, key, mod, path);
    return mod;
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  } catch (const Terminated& terminated) {
    terminated.ThrowToV8(isolate);
  }
  return v8::MaybeLocal<v8::Module>();
}

// What `resolution` names, compiled and registered, never evaluated. Empty
// with an exception pending when it cannot be loaded.
v8::MaybeLocal<v8::Module> LoadResolvedModule(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const ModuleResolution& resolution) {
  switch (resolution.kind) {
    case ModuleResolution::Kind::kBuiltin: {
      v8::Local<v8::Module> builtin;
      if (platform::BuiltinModule(context, resolution.specifier)
              .ToLocal(&builtin)) {
        return builtin;
      }
      return v8::MaybeLocal<v8::Module>();
    }
    case ModuleResolution::Kind::kHttp:
      return LoadHttpModuleForUrl(isolate, context, resolution.url);
    case ModuleResolution::Kind::kBlob:
    case ModuleResolution::Kind::kUnresolved:
      isolate->ThrowException(
          NewError(isolate, UnresolvedModuleMessage(resolution)));
      return v8::MaybeLocal<v8::Module>();
    case ModuleResolution::Kind::kFile:
      break;
  }
  return LoadFileModule(isolate, context, resolution);
}

// The registry key of the module or script whose origin is `origin`. A
// file's origin was written by ModuleOrigin and is read back as written,
// never as a URL from outside: under legacy origins a '#' or '%' in the path
// is part of the file name.
std::string ReferrerKeyFromOrigin(v8::Isolate* isolate,
                                  const std::string& origin) {
  const std::optional<std::string> path =
      OriginToPath(origin, LoaderConfigFor(isolate));
  if (!path) {
    return RegistryKeyFor(isolate, origin);
  }
  const size_t query = origin.find('?');
  return query == std::string::npos ? *path : *path + origin.substr(query);
}

// ── File import() ──────────────────────────────────────────────────────────

// Links and evaluates `module` for an import() and settles `resolver` with
// its namespace once its evaluation, top-level await included, has finished,
// or with why it failed. `json` is whether it is a JSON module. Its
// evaluation must not be on the stack.
void LinkAndEvaluateForImport(v8::Isolate* isolate,
                              v8::Local<v8::Context> context,
                              v8::Local<v8::Module> module, bool json,
                              v8::Local<v8::Promise::Resolver> resolver,
                              const std::string& normalizedSpec) {
  v8::HandleScope handleScope(isolate);
  try {
    if (module->GetStatus() == v8::Module::kUninstantiated) {
      v8::TryCatch instantiateTc(isolate);
      if (!module->InstantiateModule(context, &ResolveModuleCallback)
               .FromMaybe(false)) {
        NS_TRACE(TraceCategory::kEsm, "[dyn-import] instantiate failed %s",
                 normalizedSpec.c_str());
        std::string message = "Failed to instantiate module: " + normalizedSpec;
        if (instantiateTc.HasCaught()) {
          const std::string text = ToString(isolate, instantiateTc.Exception());
          if (!text.empty()) {
            message += " — " + text;
          }
        }
        resolver->Reject(context, NewError(isolate, message)).FromMaybe(false);
        return;
      }
    }

    v8::TryCatch evaluateTc(isolate);
    // Evaluate() even when V8 reports kEvaluated: a module whose top-level
    // await is still pending reports that too, and Evaluate() hands back its
    // pending capability, so this import settles after that evaluation.
    v8::Local<v8::Value> evaluation;
    v8::MaybeLocal<v8::Value> evaluated;
    const LoaderConfig& config = LoaderConfigFor(isolate);
    InModuleRunScope(config,
                     config.moduleRunScope != nullptr
                         ? FindKeyForModule(isolate, module)
                         : std::string(),
                     [&] { evaluated = module->Evaluate(context); });
    if (!evaluated.ToLocal(&evaluation)) {
      NS_TRACE(TraceCategory::kEsm, "[dyn-import] evaluation failed %s",
               normalizedSpec.c_str());
      // A synthetic module's steps throw rather than reject: what a CommonJS
      // file throws is what its import() rejects with.
      const bool thrownByModule = module->IsSyntheticModule() && !json &&
                                  evaluateTc.HasCaught() &&
                                  !evaluateTc.HasTerminated();
      resolver
          ->Reject(context, thrownByModule ? evaluateTc.Exception()
                                           : ModuleFailureReason(
                                                 isolate, evaluateTc,
                                                 "Evaluation failed for module",
                                                 normalizedSpec))
          .FromMaybe(false);
      return;
    }
    if (evaluation->IsPromise()) {
      SettleImportAfter(isolate, context, resolver, module,
                        evaluation.As<v8::Promise>());
      return;
    }

    v8::Local<v8::Value> moduleNamespace = module->GetModuleNamespace();
    {
      v8::TryCatch readTc(isolate);
      v8::Local<v8::Value> unused;
      if (!moduleNamespace.As<v8::Object>()
               ->Get(context, ToV8String(isolate, "default"))
               .ToLocal(&unused)) {
        v8::Local<v8::Value> reason =
            readTc.HasCaught()
                ? readTc.Exception()
                : NewError(isolate, "TDZ on default after eval (generic)");
        readTc.Reset();
        resolver->Reject(context, reason).FromMaybe(false);
        return;
      }
    }
    // Resolving reads `then` off the namespace, which can throw in an import
    // cycle while that export is in its temporal dead zone.
    v8::TryCatch resolveNamespaceTc(isolate);
    if (resolver->Resolve(context, moduleNamespace).IsNothing()) {
      v8::Local<v8::Value> reason =
          resolveNamespaceTc.HasCaught()
              ? resolveNamespaceTc.Exception()
              : NewError(isolate,
                         "Cannot resolve the namespace of " + normalizedSpec);
      resolveNamespaceTc.Reset();
      resolver->Reject(context, reason).FromMaybe(false);
    }
  } catch (const JsError& error) {
    RejectWithJsError(isolate, context, resolver, error);
  } catch (const Terminated& terminated) {
    RejectWithTerminated(isolate, context, resolver, terminated);
  }
}

// How long parked imports wait before looking again at a module whose
// evaluation was still on the stack when their microtask ran, which happens
// only under a microtask checkpoint nested in that evaluation. Retrying from
// a microtask instead would keep that checkpoint from ever returning.
constexpr double kParkedImportRetryMs = 4.0;

void SettleParkedImports(v8::Isolate* isolate);

void PostParkedImportRetry(v8::Isolate* isolate, ImportState& imports) {
  if (imports.parkedRetryPosted) {
    return;
  }
  // The loop shuts down before the isolate is disposed. Without one, the
  // imports stay pending, as imports still loading at teardown do.
  std::shared_ptr<Loop> loop = platform::LoopFor(isolate);
  if (loop == nullptr) {
    return;
  }
  imports.parkedRetryPosted = loop->PostInternalDelayed(
      [isolate] {
        v8::Locker locker(isolate);
        v8::Isolate::Scope isolateScope(isolate);
        ModuleLoaderState* state = OpenStateFor(isolate);
        if (state == nullptr) {
          return;
        }
        state->imports.parkedRetryPosted = false;
        SettleParkedImports(isolate);
      },
      kParkedImportRetryMs);
}

// Settles the parked imports whose module's evaluation has returned and
// leaves the others to a loop task.
void SettleParkedImports(v8::Isolate* isolate) {
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (state == nullptr) {
    return;
  }
  v8::HandleScope handleScope(isolate);
  std::vector<ParkedImport> parked;
  parked.swap(state->imports.parkedImports);
  std::vector<ParkedImport> evaluating;
  for (ParkedImport& entry : parked) {
    v8::Local<v8::Module> module = entry.module.Get(isolate);
    if (IsEvaluationInProgress(module->GetStatus())) {
      evaluating.push_back(std::move(entry));
      continue;
    }
    v8::Local<v8::Context> context = entry.context.Get(isolate);
    v8::Context::Scope contextScope(context);
    LinkAndEvaluateForImport(isolate, context, module, entry.json,
                             entry.resolver.Get(isolate), entry.normalizedSpec);
  }
  if (evaluating.empty()) {
    return;
  }
  state = OpenStateFor(isolate);
  if (state == nullptr) {
    return;
  }
  for (ParkedImport& entry : evaluating) {
    state->imports.parkedImports.push_back(std::move(entry));
  }
  PostParkedImportRetry(isolate, state->imports);
}

void SettleParkedImportsMicrotask(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (state == nullptr) {
    return;
  }
  state->imports.parkedMicrotaskQueued = false;
  SettleParkedImports(isolate);
}

// An import() of a module whose evaluation is on the stack: the module
// itself, or a module its evaluation reached, imported it. V8 can neither
// evaluate it again nor give out that evaluation's promise before the
// evaluation returns, so the import waits for a microtask after it (a loop
// task under a nested checkpoint) and then settles as an import of a module
// whose evaluation has started does.
void ParkImport(v8::Isolate* isolate, v8::Local<v8::Context> context,
                ImportState& imports, v8::Local<v8::Module> module, bool json,
                v8::Local<v8::Promise::Resolver> resolver,
                const std::string& normalizedSpec) {
  ParkedImport entry;
  entry.context.Reset(isolate, context);
  entry.module.Reset(isolate, module);
  entry.resolver.Reset(isolate, resolver);
  entry.normalizedSpec = normalizedSpec;
  entry.json = json;
  imports.parkedImports.push_back(std::move(entry));
  if (imports.parkedMicrotaskQueued) {
    return;
  }
  v8::Local<v8::Function> settle;
  if (!v8::Function::New(context, SettleParkedImportsMicrotask)
           .ToLocal(&settle)) {
    PostParkedImportRetry(isolate, imports);
    return;
  }
  isolate->EnqueueMicrotask(settle);
  imports.parkedMicrotaskQueued = true;
}

// Links and evaluates the file module `resolution` names once its walk has
// ended, and settles `resolver`. The walk leaves JSON, and any module it
// could not compile, to the load here, whose failure is what the promise
// rejects with.
void SettleFileImport(v8::Isolate* isolate, v8::Local<v8::Context> context,
                      const ModuleResolution& resolution,
                      v8::Local<v8::Promise::Resolver> resolver,
                      const std::string& normalizedSpec) {
  v8::HandleScope handleScope(isolate);
  try {
    v8::TryCatch resolveTc(isolate);
    v8::Local<v8::Module> module;
    if (!LoadResolvedModule(isolate, context, resolution).ToLocal(&module)) {
      if (resolveTc.HasCaught()) {
        resolver->Reject(context, resolveTc.Exception()).FromMaybe(false);
        return;
      }
      resolver
          ->Reject(context,
                   NewError(isolate,
                            "Module resolution failed for dynamic import: " +
                                (normalizedSpec.empty() ? std::string("<empty>")
                                                        : normalizedSpec)))
          .FromMaybe(false);
      return;
    }

    const bool json = IsJsonResolution(resolution, module);
    if (IsEvaluationInProgress(module->GetStatus())) {
      if (ModuleLoaderState* state = OpenStateFor(isolate)) {
        ParkImport(isolate, context, state->imports, module, json, resolver,
                   normalizedSpec);
      }
      return;
    }
    LinkAndEvaluateForImport(isolate, context, module, json, resolver,
                             normalizedSpec);
  } catch (const JsError& error) {
    RejectWithJsError(isolate, context, resolver, error);
  } catch (const Terminated& terminated) {
    RejectWithTerminated(isolate, context, resolver, terminated);
  }
}

void ImportFile(v8::Isolate* isolate, v8::Local<v8::Context> context,
                ModuleLoaderState& state, ModuleResolution resolution,
                v8::Local<v8::Promise::Resolver> resolver,
                std::string normalizedSpec) {
  // A registered module past linking (and not errored) is where the walk
  // would stop at once, completing inside StartModuleGraphLoad: settle as
  // its completion would, without a walk.
  v8::Local<v8::Module> registered =
      FindRegisteredModule(isolate, resolution.key);
  if (!registered.IsEmpty() &&
      registered->GetStatus() != v8::Module::kUninstantiated &&
      registered->GetStatus() != v8::Module::kErrored) {
    v8::TryCatch tc(isolate);
    SettleFileImport(isolate, context, resolution, resolver, normalizedSpec);
    return;
  }
  const uint64_t importId = state.imports.nextFileImportId++;
  state.imports.fileImports[importId].Reset(isolate, resolver);
  // Built before the completion takes `resolution`.
  ModuleGraphRoot root = ModuleGraphRoot::FromResolution(resolution);
  StartModuleGraphLoad(
      isolate, context, std::move(root),
      std::chrono::steady_clock::now() +
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
              std::chrono::duration<double>(kFileImportFetchSeconds)),
      [isolate, importId, resolution = std::move(resolution),
       normalizedSpec = std::move(normalizedSpec)](
          bool ok, const std::string& errorMessage,
          v8::Local<v8::Value> exception,
          v8::Local<v8::Context> completionContext) {
        ModuleLoaderState* state = OpenStateFor(isolate);
        if (state == nullptr) {
          return;
        }
        auto pending = state->imports.fileImports.find(importId);
        if (pending == state->imports.fileImports.end()) {
          return;
        }
        v8::HandleScope handleScope(isolate);
        v8::Local<v8::Promise::Resolver> pendingResolver =
            pending->second.Get(isolate);
        state->imports.fileImports.erase(pending);
        if (!ok) {
          pendingResolver
              ->Reject(completionContext, exception.IsEmpty()
                                              ? NewError(isolate, errorMessage)
                                              : exception)
              .FromMaybe(false);
          return;
        }
        SettleFileImport(isolate, completionContext, resolution,
                         pendingResolver, normalizedSpec);
      });
}

// ── http(s) import() ───────────────────────────────────────────────────────

// Links and evaluates the module registered under `key` and settles the
// import()s waiting on it.
void LinkAndEvaluateForWaiters(
    v8::Isolate* isolate, v8::Local<v8::Context> context,
    const std::string& key, v8::Local<v8::Module> module,
    const std::string& reasonUrl, const char* instantiateStage,
    const char* evaluateStage, const char* tlaFallback) {
  if (module->GetStatus() == v8::Module::kUninstantiated) {
    v8::TryCatch instantiateTc(isolate);
    if (!module->InstantiateModule(context, &ResolveModuleCallback)
             .FromMaybe(false)) {
      RemoveModuleFromRegistry(isolate, key);
      v8::Local<v8::Value> reason = ModuleFailureReason(
          isolate, instantiateTc, instantiateStage, reasonUrl);
      instantiateTc.Reset();
      RejectWaiters(isolate, context, key, reason);
      return;
    }
  }
  // Whoever started this evaluation settles the waiters when it ends.
  if (IsEvaluationInProgress(module->GetStatus())) {
    NS_TRACE(TraceCategory::kEsm,
             "[dyn-import] waiting on the evaluation in progress of %s (%s)",
             key.c_str(), StatusName(module->GetStatus()));
    return;
  }
  if (module->GetStatus() != v8::Module::kEvaluated) {
    v8::Local<v8::Value> evaluation;
    {
      v8::TryCatch evaluateTc(isolate);
      v8::MaybeLocal<v8::Value> evaluated;
      InModuleRunScope(LoaderConfigFor(isolate), key,
                       [&] { evaluated = module->Evaluate(context); });
      if (!evaluated.ToLocal(&evaluation)) {
        RemoveModuleFromRegistry(isolate, key);
        v8::Local<v8::Value> reason =
            ModuleFailureReason(isolate, evaluateTc, evaluateStage, reasonUrl);
        evaluateTc.Reset();
        RejectWaiters(isolate, context, key, reason);
        return;
      }
    }
    if (evaluation->IsPromise()) {
      SettleWaitersAfter(isolate, context, key, module,
                         evaluation.As<v8::Promise>(), tlaFallback,
                         /*removeOnReject=*/false);
      return;
    }
  }
  ResolveWaiters(isolate, context, key, module);
}

// The walk for an http(s) import() ended: load what it registered (or fetch
// it now, if it missed it), then link and evaluate it for the waiters.
void FinishHttpImport(v8::Isolate* isolate, v8::Local<v8::Context> context,
                      const std::string& key, const std::string& requestUrl) {
  v8::TryCatch loadTc(isolate);
  v8::Local<v8::Module> module;
  if (!LoadHttpModuleForUrl(isolate, context, requestUrl).ToLocal(&module)) {
    v8::Local<v8::Value> reason =
        loadTc.HasCaught()
            ? loadTc.Exception()
            : NewError(isolate, "HTTP fetch/compile failed: " + requestUrl);
    loadTc.Reset();
    RejectWaiters(isolate, context, key, reason);
    return;
  }
  if (!CheckWaitingAttributes(isolate, context, key, module, requestUrl)) {
    return;
  }
  LinkAndEvaluateForWaiters(isolate, context, key, module, requestUrl,
                            "Instantiation failed (http-loader)",
                            "Evaluation failed (http-loader)",
                            "Evaluation failed (http-loader TLA)");
}

void ImportHttp(v8::Isolate* isolate, v8::Local<v8::Context> context,
                ModuleLoaderState& state, const std::string& requestUrl,
                v8::Local<v8::Promise::Resolver> resolver,
                PendingAttributeCheck check) {
  ImportState& imports = state.imports;
  const std::string key = http::CanonicalizeNormalizedHttpUrlKey(
      requestUrl, CanonicalizationConfigFor(isolate));
  NS_TRACE(TraceCategory::kEsm, "[dyn-import][http-loader] %s key=%s",
           requestUrl.c_str(), key.c_str());
  // A volatile URL is fetched again on every import, through the HTTP cache.
  if (IsVolatileModuleUrl(isolate, requestUrl) &&
      IsModuleRegistered(isolate, key)) {
    NS_TRACE(TraceCategory::kEsm, "[dyn-import][http-cache] drop volatile %s",
             key.c_str());
    RemoveModuleFromRegistry(isolate, key);
  }
  // An unsupported key or type needs no fetch to be refused.
  if ((check.attributes.unsupportedKey ||
       check.attributes.type == ImportAttributes::Type::kUnsupported) &&
      RefuseImport(isolate, context, imports, check, /*json=*/false, requestUrl,
                   resolver)) {
    return;
  }
  if (imports.inFlight.find(key) != imports.inFlight.end()) {
    NS_TRACE(TraceCategory::kEsm, "[dyn-import][http] coalesce in-flight %s",
             key.c_str());
    v8::Local<v8::Module> loaded = FindRegisteredModule(isolate, key);
    if (loaded.IsEmpty()) {
      AddWaiter(isolate, imports, key, resolver, std::move(check));
      return;
    }
    if (!RefuseImport(isolate, context, imports, check,
                      loaded->IsSyntheticModule(), requestUrl, resolver)) {
      AddWaiter(isolate, imports, key, resolver);
    }
    return;
  }

  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    const v8::Module::Status status = existing->GetStatus();
    NS_TRACE(TraceCategory::kRegistry, "dyn-cache HIT %s status=%s",
             key.c_str(), StatusName(status));
    if (status != v8::Module::kErrored &&
        RefuseImport(isolate, context, imports, check,
                     existing->IsSyntheticModule(), requestUrl, resolver)) {
      return;
    }
    if (status == v8::Module::kErrored) {
      RemoveModuleFromRegistry(isolate, key);
    } else if (IsEvaluationInProgress(status)) {
      // Otherwise a static import is evaluating it.
      if (!QueueWaiterIfInFlight(isolate, imports, key, existing, resolver)) {
        ParkImport(isolate, context, imports, existing,
                   existing->IsSyntheticModule(), resolver, requestUrl);
      }
      return;
    } else if (status != v8::Module::kEvaluated) {
      imports.inFlight.insert(key);
      AddWaiter(isolate, imports, key, resolver);
      LinkAndEvaluateForWaiters(isolate, context, key, existing, key,
                                "Instantiation failed (http-cache hit)",
                                "Evaluation failed (http-cache hit)",
                                "Evaluation failed (http-cache TLA)");
      return;
    } else {
      resolver->Resolve(context, existing->GetModuleNamespace())
          .FromMaybe(false);
      return;
    }
  }

  imports.inFlight.insert(key);
  AddWaiter(isolate, imports, key, resolver, std::move(check));
  NS_TRACE(TraceCategory::kRegistry, "dyn-cache FRESH-FETCH %s", key.c_str());
  StartModuleGraphLoad(
      isolate, context, ModuleGraphRoot::HttpUrl(requestUrl),
      /*fetchDeadline=*/std::nullopt,
      [isolate, key, requestUrl](bool ok, const std::string& errorMessage,
                                 v8::Local<v8::Value> exception,
                                 v8::Local<v8::Context> completionContext) {
        if (!ok) {
          RejectWaiters(isolate, completionContext, key,
                        exception.IsEmpty() ? NewError(isolate, errorMessage)
                                            : exception);
          return;
        }
        FinishHttpImport(isolate, completionContext, key, requestUrl);
      });
}

// ── blob: import() ─────────────────────────────────────────────────────────

enum BlobField {
  kBlobUrl,
  kBlobKey,
  kBlobFieldCount,
};

// Compiles a blob's text as a module registered under `key`. A registered
// key is returned as it is.
v8::MaybeLocal<v8::Module> CompileBlobModule(v8::Isolate* isolate,
                                             v8::Local<v8::Context> context,
                                             const std::string& key,
                                             const std::string& url,
                                             const std::string& code) {
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    return scope.Escape(existing);
  }
  v8::Local<v8::String> name;
  v8::Local<v8::String> text;
  if (!v8::String::NewFromUtf8(isolate, url.data(), v8::NewStringType::kNormal,
                               static_cast<int>(url.size()))
           .ToLocal(&name) ||
      code.size() > static_cast<size_t>(v8::String::kMaxLength) ||
      !v8::String::NewFromUtf8(isolate, code.data(), v8::NewStringType::kNormal,
                               static_cast<int>(code.size()))
           .ToLocal(&text)) {
    isolate->ThrowException(v8::Exception::RangeError(
        ToV8String(isolate, "Module too large: " + url)));
    return v8::MaybeLocal<v8::Module>();
  }
  v8::ScriptOrigin origin(name, 0, 0, false, -1, v8::Local<v8::Value>(), false,
                          false, /*is_module=*/true);
  v8::ScriptCompiler::Source source(text, origin);
  v8::Local<v8::Module> module;
  {
    v8::TryCatch tc(isolate);
    if (!v8::ScriptCompiler::CompileModule(isolate, &source).ToLocal(&module)) {
      NS_TRACE(TraceCategory::kEsm, "[dyn-import][blob] compile failed %s %s",
               url.c_str(), DescribeCaught(isolate, context, tc).c_str());
      tc.ReThrow();
      return v8::MaybeLocal<v8::Module>();
    }
  }
  SetRegisteredModule(isolate, key, module);
  return scope.Escape(module);
}

void OnBlobText(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> urlValue = DataField(context, info, kBlobUrl);
  v8::Local<v8::Value> keyValue = DataField(context, info, kBlobKey);
  if (urlValue.IsEmpty() || keyValue.IsEmpty()) {
    return;
  }
  const std::string url = ToString(isolate, urlValue);
  const std::string key = ToString(isolate, keyValue);
  if (info.Length() < 1 || !info[0]->IsString()) {
    RejectWaiters(isolate, context, key,
                  NewError(isolate, "Blob text is not a string"));
    return;
  }
  const std::string code = ToString(isolate, info[0]);
  NS_TRACE(TraceCategory::kEsm,
           "[dyn-import][blob] compiling blob module, code length=%zu",
           code.size());

  v8::Local<v8::Module> module;
  std::string compileError;
  {
    // Rejecting the waiters is this path's failure channel: nothing may
    // escape into the promise machinery that called us.
    v8::TryCatch compileTc(isolate);
    if (!CompileBlobModule(isolate, context, key, url, code).ToLocal(&module)) {
      compileError = DescribeCaught(isolate, context, compileTc);
    }
  }
  if (module.IsEmpty()) {
    std::string message = "Failed to compile blob module";
    if (!compileError.empty()) {
      message += ": " + compileError;
    }
    RejectWaiters(isolate, context, key, NewError(isolate, message));
    return;
  }

  if (module->GetStatus() == v8::Module::kUninstantiated) {
    v8::TryCatch instantiateTc(isolate);
    if (!module->InstantiateModule(context, &ResolveModuleCallback)
             .FromMaybe(false)) {
      RemoveModuleFromRegistry(isolate, key);
      v8::Local<v8::Value> reason = ModuleFailureReason(
          isolate, instantiateTc, "Failed to instantiate blob module", key);
      instantiateTc.Reset();
      RejectWaiters(isolate, context, key, reason);
      return;
    }
  }
  if (IsEvaluationInProgress(module->GetStatus())) {
    NS_TRACE(TraceCategory::kEsm,
             "[dyn-import][blob] waiting on the evaluation in progress of %s",
             key.c_str());
    return;
  }
  if (module->GetStatus() != v8::Module::kEvaluated) {
    v8::Local<v8::Value> evaluation;
    {
      v8::TryCatch evaluateTc(isolate);
      v8::MaybeLocal<v8::Value> evaluated;
      InModuleRunScope(LoaderConfigFor(isolate), key,
                       [&] { evaluated = module->Evaluate(context); });
      if (!evaluated.ToLocal(&evaluation)) {
        RemoveModuleFromRegistry(isolate, key);
        v8::Local<v8::Value> reason = ModuleFailureReason(
            isolate, evaluateTc, "Failed to evaluate blob module", key);
        evaluateTc.Reset();
        RejectWaiters(isolate, context, key, reason);
        return;
      }
    }
    if (evaluation->IsPromise()) {
      SettleWaitersAfter(isolate, context, key, module,
                         evaluation.As<v8::Promise>(),
                         "Blob module evaluation failed",
                         /*removeOnReject=*/true);
      return;
    }
  }
  ResolveWaiters(isolate, context, key, module);
}

void OnBlobTextFailed(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> keyValue = DataField(context, info, kBlobKey);
  if (keyValue.IsEmpty()) {
    return;
  }
  v8::Local<v8::Value> reason =
      info.Length() > 0 ? info[0] : NewError(isolate, "Blob text() failed");
  RejectWaiters(isolate, context, ToString(isolate, keyValue), reason);
}

// A real promise for a thenable: V8's own promises as they are, anything
// else with a callable `then` adopted through a new promise.
v8::MaybeLocal<v8::Promise> AdoptThenable(v8::Local<v8::Context> context,
                                          v8::Local<v8::Value> value) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (value.IsEmpty() || !value->IsObject()) {
    return v8::MaybeLocal<v8::Promise>();
  }
  if (value->IsPromise()) {
    return value.As<v8::Promise>();
  }
  v8::Local<v8::Value> then;
  if (!value.As<v8::Object>()
           ->Get(context, ToV8String(isolate, "then"))
           .ToLocal(&then) ||
      !then->IsFunction()) {
    return v8::MaybeLocal<v8::Promise>();
  }
  v8::Local<v8::Promise::Resolver> adopter;
  if (!v8::Promise::Resolver::New(context).ToLocal(&adopter) ||
      adopter->Resolve(context, value).IsNothing()) {
    return v8::MaybeLocal<v8::Promise>();
  }
  return adopter->GetPromise();
}

// Reads `object[name]`; empty when the read throws or the value is not of
// the kind `accept` checks.
template <typename Accept>
v8::Local<v8::Value> ReadProperty(v8::Isolate* isolate,
                                  v8::Local<v8::Context> context,
                                  v8::Local<v8::Value> object, const char* name,
                                  Accept accept) {
  v8::Local<v8::Value> value;
  if (!object->IsObject() ||
      !object.As<v8::Object>()
           ->Get(context, ToV8String(isolate, name))
           .ToLocal(&value) ||
      !accept(value)) {
    return v8::Local<v8::Value>();
  }
  return value;
}

// Looks the blob up in the store URL.createObjectURL fills
// (URL.InternalAccessor.getData(url) -> {blob}) and reads its text, then
// compiles, links and evaluates it as a module for the waiters on `key`.
void ImportBlob(v8::Isolate* isolate, v8::Local<v8::Context> context,
                ModuleLoaderState& state, const std::string& url,
                v8::Local<v8::Promise::Resolver> resolver) {
  ImportState& imports = state.imports;
  const std::string key = RegistryKeyFor(isolate, url);
  NS_TRACE(TraceCategory::kEsm, "[dyn-import][blob] %s key=%s", url.c_str(),
           key.c_str());

  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    const v8::Module::Status status = existing->GetStatus();
    if (status == v8::Module::kErrored) {
      RemoveModuleFromRegistry(isolate, key);
    } else if (IsEvaluationInProgress(status)) {
      imports.inFlight.insert(key);
      AddWaiter(isolate, imports, key, resolver);
      return;
    } else {
      resolver->Resolve(context, existing->GetModuleNamespace())
          .FromMaybe(false);
      return;
    }
  }
  if (imports.inFlight.find(key) != imports.inFlight.end()) {
    AddWaiter(isolate, imports, key, resolver);
    return;
  }
  imports.inFlight.insert(key);
  AddWaiter(isolate, imports, key, resolver);

  auto reject = [&](const std::string& message) {
    NS_TRACE(TraceCategory::kEsm, "[dyn-import][blob] %s", message.c_str());
    RejectWaiters(isolate, context, key, NewError(isolate, message));
  };
  auto isFunction = [](v8::Local<v8::Value> v) { return v->IsFunction(); };
  auto isObject = [](v8::Local<v8::Value> v) { return v->IsObject(); };

  v8::TryCatch tc(isolate);
  v8::Local<v8::Value> urlConstructor =
      ReadProperty(isolate, context, context->Global(), "URL", isFunction);
  if (urlConstructor.IsEmpty()) {
    return reject("URL constructor not available");
  }
  v8::Local<v8::Value> accessor = ReadProperty(isolate, context, urlConstructor,
                                               "InternalAccessor", isObject);
  if (accessor.IsEmpty()) {
    return reject("URL.InternalAccessor not available");
  }
  v8::Local<v8::Value> getData =
      ReadProperty(isolate, context, accessor, "getData", isFunction);
  if (getData.IsEmpty()) {
    return reject("URL.InternalAccessor.getData not available");
  }
  v8::Local<v8::Value> urlArg = ToV8String(isolate, url);
  v8::Local<v8::Value> blobData;
  if (!getData.As<v8::Function>()
           ->Call(context, accessor, 1, &urlArg)
           .ToLocal(&blobData) ||
      blobData->IsNullOrUndefined()) {
    return reject("Blob not found: " + url);
  }
  if (!blobData->IsObject()) {
    return reject("Invalid blob data");
  }
  v8::Local<v8::Value> blob =
      ReadProperty(isolate, context, blobData, "blob", isObject);
  if (blob.IsEmpty()) {
    return reject("Blob object not found");
  }
  v8::Local<v8::Value> textFunction =
      ReadProperty(isolate, context, blob, "text", isFunction);
  if (textFunction.IsEmpty()) {
    return reject("Blob.text() not available");
  }
  tc.Reset();

  v8::Local<v8::Value> textResult;
  {
    v8::TryCatch textTc(isolate);
    if (!textFunction.As<v8::Function>()
             ->Call(context, blob, 0, nullptr)
             .ToLocal(&textResult)) {
      std::string failure = "Blob.text() threw";
      if (textTc.HasCaught()) {
        const std::string thrown = ToString(isolate, textTc.Exception());
        if (!thrown.empty()) {
          failure += ": " + thrown;
        }
      }
      textTc.Reset();
      return reject(failure);
    }
  }
  v8::Local<v8::Promise> textPromise;
  if (!AdoptThenable(context, textResult).ToLocal(&textPromise)) {
    tc.Reset();
    return reject("Blob.text() did not return a thenable");
  }

  v8::Local<v8::Value> fields[kBlobFieldCount];
  fields[kBlobUrl] = urlArg;
  fields[kBlobKey] = ToV8String(isolate, key);
  v8::Local<v8::Array> data = v8::Array::New(isolate, fields, kBlobFieldCount);
  v8::Local<v8::Function> onText;
  v8::Local<v8::Function> onTextFailed;
  v8::Local<v8::Promise> chained;
  if (!v8::Function::New(context, OnBlobText, data).ToLocal(&onText) ||
      !v8::Function::New(context, OnBlobTextFailed, data)
           .ToLocal(&onTextFailed) ||
      !textPromise->Then(context, onText, onTextFailed).ToLocal(&chained)) {
    NS_TRACE(TraceCategory::kEsm,
             "[dyn-import][blob] could not wait on the text of %s",
             url.c_str());
  }
}

v8::MaybeLocal<v8::Promise> RejectedPromise(v8::Isolate* isolate,
                                            v8::Local<v8::Context> context,
                                            v8::Local<v8::Value> reason) {
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::Promise::Resolver> resolver;
  if (!v8::Promise::Resolver::New(context).ToLocal(&resolver)) {
    return v8::MaybeLocal<v8::Promise>();
  }
  resolver->Reject(context, reason).FromMaybe(false);
  return scope.Escape(resolver->GetPromise());
}

}  // namespace

v8::MaybeLocal<v8::Module> ResolveModuleCallback(
    v8::Local<v8::Context> context, v8::Local<v8::String> specifier,
    v8::Local<v8::FixedArray> importAttributes,
    v8::Local<v8::Module> referrer) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (OpenStateFor(isolate) == nullptr) {
    isolate->ThrowException(
        NewError(isolate, "The module loader is shutting down"));
    return v8::MaybeLocal<v8::Module>();
  }
  const std::optional<std::string> spec = SpecifierUtf8(isolate, specifier);
  if (!spec.has_value()) {
    isolate->ThrowException(
        NewError(isolate, NulSpecifierMessage(isolate, specifier)));
    return v8::MaybeLocal<v8::Module>();
  }
  const std::string referrerKey = FindKeyForModule(isolate, referrer);
  const ModuleResolution resolution =
      ResolveModuleSpecifier(isolate, *spec, referrerKey);
  v8::Local<v8::Module> module;
  if (!LoadResolvedModule(isolate, context, resolution).ToLocal(&module)) {
    return v8::MaybeLocal<v8::Module>();
  }
  const ImportAttributes attributes =
      ReadImportAttributes(isolate, importAttributes, 3);
  const bool json = IsJsonResolution(resolution, module);
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (state != nullptr &&
      AttributeProblemOf(attributes, json) != AttributeProblem::kNone) {
    v8::Local<v8::Value> error = CheckImportAttributes(
        isolate, state->imports, attributes, json,
        AttributeModuleUrl(isolate, resolution), *spec,
        ReportedModuleUrl(referrerKey, LoaderConfigFor(isolate)));
    if (!error.IsEmpty()) {
      isolate->ThrowException(error);
      return v8::MaybeLocal<v8::Module>();
    }
  }
  return module;
}

v8::MaybeLocal<v8::Promise> ImportModuleDynamicallyCallback(
    v8::Local<v8::Context> context, v8::Local<v8::Data> /*hostDefinedOptions*/,
    v8::Local<v8::Value> resourceName, v8::Local<v8::String> specifier,
    v8::Local<v8::FixedArray> importAttributes) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  ModuleLoaderState* state = OpenStateFor(isolate);
  if (state == nullptr) {
    v8::Local<v8::Promise::Resolver> never;
    if (!v8::Promise::Resolver::New(context).ToLocal(&never)) {
      return v8::MaybeLocal<v8::Promise>();
    }
    return never->GetPromise();
  }
  const std::optional<std::string> spec = SpecifierUtf8(isolate, specifier);
  if (!spec.has_value()) {
    return RejectedPromise(
        isolate, context,
        NewError(isolate, NulSpecifierMessage(isolate, specifier)));
  }
  const std::string& rawSpec = *spec;
  NS_TRACE(TraceCategory::kEsm, "[dyn-import] -> %s", rawSpec.c_str());

  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::Promise::Resolver> resolver;
  if (!v8::Promise::Resolver::New(context).ToLocal(&resolver)) {
    return v8::MaybeLocal<v8::Promise>();
  }

  // The import's one resolution, against the key a static import from the
  // same module resolves against. Everything below loads what it names and
  // never resolves the specifier again.
  std::string referrerKey;
  PendingAttributeCheck check;
  check.attributes = ReadImportAttributes(isolate, importAttributes, 2);
  check.specifier = rawSpec;
  if (!resourceName.IsEmpty() && resourceName->IsString()) {
    check.importer = ToString(isolate, resourceName);
    referrerKey = ReferrerKeyFromOrigin(isolate, check.importer);
    NS_TRACE(TraceCategory::kEsm, "[dyn-import][referrer] %s",
             referrerKey.c_str());
  } else {
    check.importer = "a script without a name";
  }
  ModuleResolution resolution =
      ResolveModuleSpecifier(isolate, rawSpec, referrerKey);
  if (!resolution.blocked.empty()) {
    resolver
        ->Reject(context,
                 NewError(isolate, UnresolvedModuleMessage(resolution)))
        .FromMaybe(false);
    return scope.Escape(resolver->GetPromise());
  }

  const std::string* normalizedFrom = &rawSpec;
  if (!resolution.specifier.empty() && resolution.specifier != rawSpec) {
    NS_TRACE(TraceCategory::kEsm, "[dyn-import][import-map] %s -> %s",
             rawSpec.c_str(), resolution.specifier.c_str());
    normalizedFrom = &resolution.specifier;
  }
  if (resolution.kind == ModuleResolution::Kind::kHttp ||
      resolution.kind == ModuleResolution::Kind::kBlob) {
    normalizedFrom = &resolution.url;
  }
  std::string normalizedSpec = *normalizedFrom;

  try {
    switch (resolution.kind) {
      case ModuleResolution::Kind::kBuiltin: {
        v8::TryCatch tc(isolate);
        v8::Local<v8::Module> builtin;
        if (platform::BuiltinModule(context, resolution.specifier)
                .ToLocal(&builtin)) {
          if (!RefuseImport(isolate, context, state->imports, check,
                            /*json=*/false, resolution.specifier, resolver)) {
            resolver->Resolve(context, builtin->GetModuleNamespace())
                .FromMaybe(false);
          }
        } else {
          v8::Local<v8::Value> error =
              tc.HasCaught() ? tc.Exception()
                             : NewError(isolate, "No such built-in module: " +
                                                     resolution.specifier);
          // Reject must not run with the exception pending.
          tc.Reset();
          resolver->Reject(context, error).FromMaybe(false);
        }
        break;
      }
      case ModuleResolution::Kind::kBlob:
        if (!RefuseImport(isolate, context, state->imports, check,
                          /*json=*/false, normalizedSpec, resolver)) {
          ImportBlob(isolate, context, *state, normalizedSpec, resolver);
        }
        break;
      case ModuleResolution::Kind::kHttp:
        ImportHttp(isolate, context, *state, normalizedSpec, resolver,
                   std::move(check));
        break;
      case ModuleResolution::Kind::kFile: {
        const bool json = IsJsonResolution(resolution, {});
        if (AttributeProblemOf(check.attributes, json) !=
                AttributeProblem::kNone &&
            RefuseImport(isolate, context, state->imports, check, json,
                         AttributeModuleUrl(isolate, resolution), resolver)) {
          break;
        }
        ImportFile(isolate, context, *state, std::move(resolution), resolver,
                   std::move(normalizedSpec));
        break;
      }
      case ModuleResolution::Kind::kUnresolved:
        SettleFileImport(isolate, context, resolution, resolver,
                         normalizedSpec);
        break;
    }
  } catch (const JsError& error) {
    RejectWithJsError(isolate, context, resolver, error);
  } catch (const Terminated& terminated) {
    RejectWithTerminated(isolate, context, resolver, terminated);
  }
  return scope.Escape(resolver->GetPromise());
}

void InitializeImportMetaObject(v8::Local<v8::Context> context,
                                v8::Local<v8::Module> module,
                                v8::Local<v8::Object> meta) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (LoaderStateFor(isolate) == nullptr) {
    return;
  }
  v8::HandleScope handleScope(isolate);
  const std::string key = FindKeyForModule(isolate, module);
  const ImportMetaStrings strings = ImportMetaFor(
      key, key.empty() ? std::string() : ModuleFilePathForKey(isolate, key),
      LoaderConfigFor(isolate));
  auto set = [&](const char* name, const std::string& value) {
    meta->CreateDataProperty(context, ToV8String(isolate, name),
                             ToV8String(isolate, value))
        .FromMaybe(false);
  };
  set("url", strings.url);
  if (strings.filename) {
    set("filename", *strings.filename);
  }
  if (strings.dirname) {
    set("dirname", *strings.dirname);
  }
}

void InstallHostCallbacks(v8::Isolate* isolate) {
  isolate->SetHostImportModuleDynamicallyCallback(
      ImportModuleDynamicallyCallback);
  isolate->SetHostInitializeImportMetaObjectCallback(
      InitializeImportMetaObject);
}

void RejectInvalidatedImports(v8::Isolate* isolate,
                              v8::Local<v8::Context> context,
                              ModuleLoaderState& state,
                              const std::string& key) {
  Waiters waiters = TakeWaiters(state.imports, key);
  if (!waiters.empty()) {
    RejectAll(
        isolate, context, waiters,
        NewError(isolate, "Module invalidated during dev reload: " + key));
  }
  NS_TRACE(TraceCategory::kEsm,
           "[resolver][invalidate-state] cleared in-flight state for %s",
           key.c_str());
}

}  // namespace nativescript::common::loader
