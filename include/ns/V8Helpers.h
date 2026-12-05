#ifndef NATIVESCRIPT_COMMON_V8_HELPERS_H_
#define NATIVESCRIPT_COMMON_V8_HELPERS_H_

#include <v8.h>

#include <optional>
#include <string>
#include <string_view>

namespace nativescript::common {

// Strings longer than V8's maximum string length abort (ToLocalChecked);
// nothing the loader builds comes near it.
inline v8::Local<v8::String> ToV8String(v8::Isolate* isolate,
                                        std::string_view value) {
  return v8::String::NewFromUtf8(isolate, value.data(),
                                 v8::NewStringType::kNormal,
                                 static_cast<int>(value.size()))
      .ToLocalChecked();
}

inline v8::Local<v8::String> ToV8String(v8::Isolate* isolate,
                                        const std::string& value) {
  return ToV8String(isolate, std::string_view(value));
}

// Null reads as "".
inline v8::Local<v8::String> ToV8String(v8::Isolate* isolate,
                                        const char* value) {
  if (value == nullptr) {
    return v8::String::Empty(isolate);
  }
  return v8::String::NewFromUtf8(isolate, value).ToLocalChecked();
}

// `value` as UTF-8, converting a non-string with JS ToString in the current
// context. Never leaves an exception pending: a ToString that throws gives "".
// A lone surrogate becomes U+FFFD.
std::string ToString(v8::Isolate* isolate, v8::Local<v8::Value> value);

// The exact UTF-8 of `value`; nullopt when it holds a lone surrogate (see
// ns/Utf8.h).
std::optional<std::string> ToExactUtf8(v8::Isolate* isolate,
                                       v8::Local<v8::String> value);

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_V8_HELPERS_H_
