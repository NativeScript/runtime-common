#include "ns/V8Helpers.h"

#include <cstdint>
#include <vector>

#include "ns/Utf8.h"

namespace nativescript::common {

namespace {

bool ToStringLocal(v8::Isolate* isolate, v8::Local<v8::Value> value,
                   v8::Local<v8::String>& out) {
  if (value.IsEmpty()) {
    return false;
  }
  if (value->IsString()) {
    out = value.As<v8::String>();
    return true;
  }
  if (value->IsStringObject()) {
    out = value.As<v8::StringObject>()->ValueOf();
    return true;
  }
  v8::TryCatch tc(isolate);
  return value->ToString(isolate->GetCurrentContext()).ToLocal(&out);
}

}  // namespace

std::string ToString(v8::Isolate* isolate, v8::Local<v8::Value> value) {
  v8::Local<v8::String> str;
  if (!ToStringLocal(isolate, value, str)) {
    return std::string();
  }
  {
    v8::String::ValueView view(isolate, str);
    if (view.is_one_byte()) {
      const uint8_t* data = view.data8();
      const uint32_t length = static_cast<uint32_t>(view.length());
      uint32_t i = 0;
      while (i < length && data[i] < 0x80) {
        i++;
      }
      // Latin-1 above 0x7F still needs widening, which the encode below does.
      if (i == length) {
        return std::string(reinterpret_cast<const char*>(data), length);
      }
    }
  }
  const size_t length = str->Utf8LengthV2(isolate);
  std::string result(length, '\0');
  if (length > 0) {
    str->WriteUtf8V2(isolate, result.data(), length,
                     v8::String::WriteFlags::kReplaceInvalidUtf8);
  }
  return result;
}

std::optional<std::string> ToExactUtf8(v8::Isolate* isolate,
                                       v8::Local<v8::String> value) {
  const uint32_t length = static_cast<uint32_t>(value->Length());
  std::vector<uint16_t> units(length);
  value->WriteV2(isolate, 0, length, units.data());
  return Utf16ToExactUtf8(units.data(), units.size());
}

}  // namespace nativescript::common
