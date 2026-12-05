#include "ns/JsError.h"

#include <utility>

#include "ns/V8Helpers.h"

namespace nativescript::common {

JsError::JsError(std::string message, JsErrorType type)
    : message_(std::move(message)), type_(type) {}

JsError JsError::FromValue(v8::Isolate* isolate, v8::Local<v8::Value> value,
                           std::string message) {
  JsError error(std::move(message));
  if (!value.IsEmpty()) {
    error.value_ = std::make_shared<v8::Global<v8::Value>>(isolate, value);
  }
  return error;
}

void JsError::ThrowCaught(v8::Isolate* isolate, const v8::TryCatch& tc,
                          const std::string& context) {
  if (tc.HasTerminated() || isolate->IsExecutionTerminating()) {
    throw Terminated();
  }
  v8::Local<v8::Value> exception = tc.Exception();
  std::string message = context;
  if (!exception.IsEmpty()) {
    const std::string detail = ToString(isolate, exception);
    if (!detail.empty()) {
      message = message.empty() ? detail : message + ": " + detail;
    }
  }
  throw FromValue(isolate, exception, std::move(message));
}

v8::Local<v8::Value> JsError::ToV8(v8::Isolate* isolate) const {
  if (isolate->IsExecutionTerminating()) {
    return v8::Local<v8::Value>();
  }
  if (value_ != nullptr && !value_->IsEmpty()) {
    return value_->Get(isolate);
  }
  v8::Local<v8::String> text = ToV8String(isolate, message_);
  switch (type_) {
    case JsErrorType::kTypeError:
      return v8::Exception::TypeError(text);
    case JsErrorType::kRangeError:
      return v8::Exception::RangeError(text);
    case JsErrorType::kReferenceError:
      return v8::Exception::ReferenceError(text);
    case JsErrorType::kSyntaxError:
      return v8::Exception::SyntaxError(text);
    case JsErrorType::kError:
      break;
  }
  return v8::Exception::Error(text);
}

void Terminated::ThrowToV8(v8::Isolate* isolate) const {
  if (!isolate->IsExecutionTerminating()) {
    isolate->ThrowException(v8::Exception::Error(ToV8String(isolate, what())));
  }
}

void JsError::ThrowToV8(v8::Isolate* isolate) const {
  v8::Local<v8::Value> value = ToV8(isolate);
  if (!value.IsEmpty()) {
    isolate->ThrowException(value);
  }
}

}  // namespace nativescript::common
