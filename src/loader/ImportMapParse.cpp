#include <optional>
#include <string>
#include <utility>

#include "ns/V8Helpers.h"
#include "ns/loader/LoaderState.h"

namespace nativescript::common::loader {

namespace {

// A plain object: JSON gives no other kind, but arrays are objects to V8.
bool IsJsonObject(v8::Local<v8::Value> value) {
  return value->IsObject() && !value->IsArray();
}

// The caught JSON error's message and position.
std::string DescribeJsonError(v8::Isolate* isolate,
                              v8::Local<v8::Context> context,
                              const v8::TryCatch& tryCatch) {
  if (!tryCatch.HasCaught()) {
    return std::string();
  }
  v8::Local<v8::Message> message = tryCatch.Message();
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

// The object's own enumerable string keys. An index-like key ("404") is a
// string to JSON too, so it is not kept as a number.
bool OwnKeys(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
             v8::Local<v8::Array>* keys) {
  return object
      ->GetOwnPropertyNames(context,
                            static_cast<v8::PropertyFilter>(
                                v8::ONLY_ENUMERABLE | v8::SKIP_SYMBOLS),
                            v8::KeyConversionMode::kConvertToString)
      .ToLocal(keys);
}

// An own key as exact UTF-8; nullopt for a non-string or a lone surrogate,
// which JSON.parse accepts but no file path or URL can hold.
std::optional<std::string> KeyAt(v8::Isolate* isolate,
                                 v8::Local<v8::Context> context,
                                 v8::Local<v8::Array> keys, uint32_t index,
                                 v8::Local<v8::Value>* key) {
  if (!keys->Get(context, index).ToLocal(key) || !(*key)->IsString()) {
    return std::nullopt;
  }
  return ToExactUtf8(isolate, key->As<v8::String>());
}

bool ParseSection(v8::Isolate* isolate, v8::Local<v8::Context> context,
                  v8::Local<v8::Object> source, const std::string& label,
                  ImportMapSection* out, std::string* error) {
  v8::Local<v8::Array> keys;
  if (!OwnKeys(context, source, &keys)) {
    *error = label + ": could not be read";
    return false;
  }
  for (uint32_t i = 0; i < keys->Length(); i++) {
    v8::Local<v8::Value> key;
    const std::optional<std::string> specifier =
        KeyAt(isolate, context, keys, i, &key);
    if (!specifier) {
      *error = label + ": every key must be a string";
      return false;
    }
    v8::Local<v8::Value> value;
    std::optional<std::string> target;
    if (source->Get(context, key).ToLocal(&value) && value->IsString()) {
      target = ToExactUtf8(isolate, value.As<v8::String>());
    }
    if (!specifier->empty() && !target) {
      *error = label + ": the target for '" + *specifier + "' must be a string";
      return false;
    }
    if (!AddImportMapEntry(*out, label, *specifier, target.value_or(""),
                           error)) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool ParseImportMap(v8::Isolate* isolate, std::string_view json,
                    ParsedImportMap* out, std::string* error) {
  if (json.empty()) {
    *error = "an import map must be a non-empty JSON object";
    return false;
  }
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Value> parsed;
  if (!v8::JSON::Parse(context, ToV8String(isolate, json)).ToLocal(&parsed)) {
    const std::string detail = DescribeJsonError(isolate, context, tryCatch);
    *error = "an import map must be valid JSON" +
             (detail.empty() ? std::string() : ": " + detail);
    return false;
  }
  if (!IsJsonObject(parsed)) {
    *error = "an import map must be a JSON object";
    return false;
  }
  v8::Local<v8::Object> top = parsed.As<v8::Object>();

  // Own keys only: a polluted Object.prototype must not add a section.
  v8::Local<v8::Array> sections;
  if (!OwnKeys(context, top, &sections)) {
    *error = "an import map must be a JSON object";
    return false;
  }
  v8::Local<v8::Value> imports;
  v8::Local<v8::Value> scopes;
  // Built aside: a rejection leaves `out` as the caller had it.
  ParsedImportMap map;
  for (uint32_t i = 0; i < sections->Length(); i++) {
    v8::Local<v8::Value> key;
    const std::string name =
        KeyAt(isolate, context, sections, i, &key).value_or(std::string());
    v8::Local<v8::Value>* slot = name == "imports"  ? &imports
                                 : name == "scopes" ? &scopes
                                                    : nullptr;
    if (slot == nullptr) {
      *error = "unsupported import-map section '" + name +
               "'; only \"imports\" and \"scopes\" are supported";
      return false;
    }
    if (!top->Get(context, key).ToLocal(slot)) {
      *error = "an import map must be a JSON object";
      return false;
    }
  }

  if (!imports.IsEmpty()) {
    if (!IsJsonObject(imports)) {
      *error = "the \"imports\" section must be an object";
      return false;
    }
    if (!ParseSection(isolate, context, imports.As<v8::Object>(), "imports",
                      &map.imports, error)) {
      return false;
    }
  }

  if (!scopes.IsEmpty()) {
    if (!IsJsonObject(scopes)) {
      *error = "the \"scopes\" section must be an object";
      return false;
    }
    v8::Local<v8::Object> scopesObject = scopes.As<v8::Object>();
    v8::Local<v8::Array> scopeKeys;
    if (!OwnKeys(context, scopesObject, &scopeKeys)) {
      *error = "the \"scopes\" section must be an object";
      return false;
    }
    for (uint32_t i = 0; i < scopeKeys->Length(); i++) {
      v8::Local<v8::Value> key;
      const std::optional<std::string> scopeKey =
          KeyAt(isolate, context, scopeKeys, i, &key);
      if (!scopeKey) {
        *error = "scopes: every scope key must be a string";
        return false;
      }
      if (scopeKey->empty()) {
        *error = "scopes: a scope key must not be empty";
        return false;
      }
      v8::Local<v8::Value> scopeMap;
      if (!scopesObject->Get(context, key).ToLocal(&scopeMap) ||
          !IsJsonObject(scopeMap)) {
        *error =
            "scopes: the map for scope '" + *scopeKey + "' must be an object";
        return false;
      }
      ImportMapSection section;
      if (!ParseSection(isolate, context, scopeMap.As<v8::Object>(),
                        "scope '" + *scopeKey + "'", &section, error)) {
        return false;
      }
      map.scopes.emplace_back(
          ImportMapScopePrefix(*scopeKey, LoaderConfigFor(isolate)),
          std::move(section));
    }
  }

  FinishImportMap(map);
  *out = std::move(map);
  return true;
}

}  // namespace nativescript::common::loader
