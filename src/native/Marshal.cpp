#include <cmath>
#include <cstring>
#include <limits>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

constexpr double kMaxSafeInteger = 9007199254740991.0;

template <typename T>
void Store(void* slot, T value) {
  std::memcpy(slot, &value, sizeof(value));
}

template <typename T>
T Load(const void* slot) {
  T value;
  std::memcpy(&value, slot, sizeof(value));
  return value;
}

[[noreturn]] void Reject(v8::Isolate* isolate, const char* expected,
                         v8::Local<v8::Value> value) {
  throw BadValue(std::string("expected ") + expected + ", got " +
                 Describe(isolate, value));
}

// `value` as a number, for the types that convert to one. False for a BigInt
// and for anything else.
bool ToNumber(v8::Local<v8::Value> value, double* out) {
  if (value->IsNumber()) {
    *out = value.As<v8::Number>()->Value();
  } else if (value->IsBoolean()) {
    *out = value.As<v8::Boolean>()->Value() ? 1 : 0;
  } else if (value->IsNumberObject()) {
    *out = value.As<v8::NumberObject>()->ValueOf();
  } else if (value->IsBooleanObject()) {
    *out = value.As<v8::BooleanObject>()->ValueOf() ? 1 : 0;
  } else {
    return false;
  }
  return true;
}

// Truncated, and clamped to what T holds. NaN is 0.
template <typename T>
T ClampNumber(double value) {
  // T's maximum may round up as a double, so compare with the first value past
  // it.
  constexpr double kEnd =
      2.0 * static_cast<double>(T{1} << (std::numeric_limits<T>::digits - 1));
  if (std::isnan(value)) {
    return 0;
  }
  if (value >= kEnd) {
    return std::numeric_limits<T>::max();
  }
  if (value <= static_cast<double>(std::numeric_limits<T>::min())) {
    return std::numeric_limits<T>::min();
  }
  return static_cast<T>(value);
}

template <typename T>
T ClampBigInt(v8::Local<v8::BigInt> value) {
  int isNegative = 0;
  int words = 1;
  uint64_t magnitude = 0;
  value->ToWordsArray(&isNegative, &words, &magnitude);
  if (words > 1) {
    magnitude = std::numeric_limits<uint64_t>::max();
  }
  if (isNegative == 0) {
    constexpr auto kMax = static_cast<uint64_t>(std::numeric_limits<T>::max());
    return static_cast<T>(magnitude < kMax ? magnitude : kMax);
  }
  if constexpr (std::numeric_limits<T>::is_signed) {
    constexpr uint64_t kMinMagnitude = uint64_t{1}
                                       << std::numeric_limits<T>::digits;
    if (magnitude < kMinMagnitude) {
      return static_cast<T>(-static_cast<int64_t>(magnitude));
    }
  }
  return std::numeric_limits<T>::min();
}

template <typename T>
void StoreInteger(v8::Isolate* isolate, void* slot,
                  v8::Local<v8::Value> value) {
  double number;
  if (ToNumber(value, &number)) {
    Store(slot, ClampNumber<T>(number));
  } else if (value->IsBigInt()) {
    Store(slot, ClampBigInt<T>(value.As<v8::BigInt>()));
  } else {
    Reject(isolate, "a number", value);
  }
}

// The address of a value that stands for memory: a Pointer, a Reference or a
// buffer.
bool ToMemoryAddress(v8::Local<v8::Context> context, NativeState& state,
                     v8::Local<v8::Value> value, const Type& element,
                     void** address) {
  if (!value->IsObject()) {
    return false;
  }
  if (const PointerData* pointer = PointerOf(state.isolate, state, value)) {
    *address = pointer->address;
    return true;
  }
  if (ReferenceData* reference = ReferenceOf(state.isolate, state, value)) {
    *address =
        ReferenceAddress(context, *reference, value.As<v8::Object>(), element);
    return true;
  }
  return BufferAddress(value, address);
}

// The code of a function that has some without knowing the signature.
bool ToCodeAddress(v8::Local<v8::Context> context, NativeState& state,
                   v8::Local<v8::Value> value, void** address) {
  if (!value->IsFunction()) {
    return false;
  }
  if (const NativeFunction* function =
          NativeFunctionOf(context, state, value)) {
    *address = function->address;
    return true;
  }
  const CallbackFunction* function = CallbackFunctionOf(context, state, value);
  if (function == nullptr) {
    return false;
  }
  if (function->callbacks.empty()) {
    throw BadValue(
        "the FunctionReference has no native signature yet; pass it where a "
        "function pointer is expected first");
  }
  *address = function->callbacks.front()->code;
  return true;
}

char* CopyString(v8::Isolate* isolate, v8::Local<v8::String> string, void* slot,
                 Keeper& keeper) {
  const size_t length = string->Utf8LengthV2(isolate);
  char* copy = keeper.String(slot, length + 1);
  string->WriteUtf8V2(isolate, copy, length,
                      v8::String::WriteFlags::kReplaceInvalidUtf8);
  copy[length] = '\0';
  return copy;
}

void* ToFunctionPointer(v8::Local<v8::Context> context, NativeState& state,
                        const Type& type, v8::Local<v8::Value> value,
                        Keeper& keeper) {
  if (const PointerData* pointer = PointerOf(state.isolate, state, value)) {
    return pointer->address;
  }
  if (!value->IsFunction()) {
    Reject(state.isolate, "a function", value);
  }
  if (const NativeFunction* function =
          NativeFunctionOf(context, state, value)) {
    return function->address;
  }
  if (type.signature == nullptr || !IsCallable(*type.signature)) {
    throw BadValue(
        "native code calls this function with a type the runtime can't "
        "convert, such as a struct passed by value");
  }
  if (CallbackFunction* function = CallbackFunctionOf(context, state, value)) {
    return function->For(*type.signature).code;
  }
  return keeper.Function(value.As<v8::Function>(), *type.signature);
}

v8::Local<v8::Value> PointerOrNull(v8::Local<v8::Context> context,
                                   NativeState& state, void* address) {
  if (address == nullptr) {
    return v8::Null(state.isolate);
  }
  return NewPointer(context, state, address);
}

v8::Local<v8::Value> ViewOrNull(v8::Local<v8::Context> context,
                                NativeState& state, const Type& element,
                                void* address) {
  if (address == nullptr) {
    return v8::Null(state.isolate);
  }
  return NewReferenceView(context, state, element, address);
}

}  // namespace

std::string Describe(v8::Isolate* isolate, v8::Local<v8::Value> value) {
  if (value->IsNull()) {
    return "null";
  }
  if (value->IsArray()) {
    return "an array";
  }
  const std::string type = ToString(isolate, value->TypeOf(isolate));
  if (type == "undefined") {
    return type;
  }
  return (type == "object" ? "an " : "a ") + type;
}

bool HasMemoryForm(const Type& type) {
  switch (type.kind) {
    case TypeKind::kVoid:
    case TypeKind::kIncompleteArray:
    case TypeKind::kRecord:
    case TypeKind::kUnsupported:
      return false;
    case TypeKind::kArray:
      return type.size > 0 && HasMemoryForm(*type.element);
    default:
      return true;
  }
}

std::string NoMemoryForm(const Type& type) {
  switch (type.kind) {
    case TypeKind::kArray:
      if (type.size > 0) {
        return NoMemoryForm(*type.element);
      }
      break;
    case TypeKind::kVoid:
      return "void has no value";
    case TypeKind::kRecord:
      return "the runtime can't read or write a struct yet; "
             "interop.handleof(reference) gives its address";
    default:
      break;
  }
  return "the runtime can't read or write this type";
}

bool BufferAddress(v8::Local<v8::Value> value, void** address) {
  if (value->IsArrayBuffer()) {
    *address = value.As<v8::ArrayBuffer>()->Data();
  } else if (value->IsArrayBufferView()) {
    auto view = value.As<v8::ArrayBufferView>();
    // A small typed array lives in V8's heap, where it moves, until its buffer
    // is asked for.
    void* data = view->Buffer()->Data();
    *address = data == nullptr ? nullptr
                               : static_cast<char*>(data) + view->ByteOffset();
  } else if (value->IsSharedArrayBuffer()) {
    *address = value.As<v8::SharedArrayBuffer>()->Data();
  } else {
    return false;
  }
  return true;
}

v8::Local<v8::Value> IntegerValue(v8::Isolate* isolate, int64_t value,
                                  bool isUnsigned) {
  if (isUnsigned) {
    const auto bits = static_cast<uint64_t>(value);
    if (bits <= static_cast<uint64_t>(kMaxSafeInteger)) {
      return v8::Number::New(isolate, static_cast<double>(bits));
    }
    return v8::BigInt::NewFromUnsigned(isolate, bits);
  }
  if (std::fabs(static_cast<double>(value)) <= kMaxSafeInteger) {
    return v8::Number::New(isolate, static_cast<double>(value));
  }
  return v8::BigInt::New(isolate, value);
}

void WriteValue(v8::Local<v8::Context> context, NativeState& state,
                const Type& type, void* slot, v8::Local<v8::Value> value,
                Keeper& keeper) {
  v8::Isolate* isolate = state.isolate;
  const bool isArray =
      type.kind == TypeKind::kArray || type.kind == TypeKind::kIncompleteArray;
  if (value->IsNullOrUndefined()) {
    std::memset(slot, 0, isArray ? sizeof(void*) : type.size);
    return;
  }
  switch (type.kind) {
    case TypeKind::kVoid:
      return;
    case TypeKind::kBool: {
      double number;
      if (ToNumber(value, &number)) {
        Store<uint8_t>(slot, number != 0 && !std::isnan(number));
      } else if (value->IsBigInt()) {
        Store<uint8_t>(slot, value->BooleanValue(isolate));
      } else {
        Reject(isolate, "a boolean", value);
      }
      return;
    }
    case TypeKind::kInt8:
      return StoreInteger<int8_t>(isolate, slot, value);
    case TypeKind::kUint8:
      return StoreInteger<uint8_t>(isolate, slot, value);
    case TypeKind::kInt16:
      return StoreInteger<int16_t>(isolate, slot, value);
    case TypeKind::kUint16:
      return StoreInteger<uint16_t>(isolate, slot, value);
    case TypeKind::kInt32:
      return StoreInteger<int32_t>(isolate, slot, value);
    case TypeKind::kUint32:
      return StoreInteger<uint32_t>(isolate, slot, value);
    case TypeKind::kInt64:
      return StoreInteger<int64_t>(isolate, slot, value);
    case TypeKind::kUint64:
      return StoreInteger<uint64_t>(isolate, slot, value);
    case TypeKind::kFloat:
    case TypeKind::kDouble: {
      double number;
      if (!ToNumber(value, &number)) {
        Reject(isolate, "a number", value);
      }
      if (type.kind == TypeKind::kFloat) {
        Store(slot, static_cast<float>(number));
      } else {
        Store(slot, number);
      }
      return;
    }
    case TypeKind::kUnichar:
      if (value->IsString()) {
        auto string = value.As<v8::String>();
        if (string->Length() != 1) {
          throw BadValue("expected a string of one UTF-16 unit, got " +
                         std::to_string(string->Length()));
        }
        uint16_t unit;
        string->WriteV2(isolate, 0, 1, &unit);
        Store(slot, unit);
        return;
      }
      return StoreInteger<uint16_t>(isolate, slot, value);
    case TypeKind::kCString: {
      void* address;
      if (value->IsString()) {
        address = CopyString(isolate, value.As<v8::String>(), slot, keeper);
      } else if (!ToMemoryAddress(context, state, value,
                                  *SimpleType(TypeKind::kUint8), &address)) {
        Reject(isolate, "a string or a pointer", value);
      }
      Store(slot, address);
      return;
    }
    case TypeKind::kPointer:
    case TypeKind::kArray:
    case TypeKind::kIncompleteArray: {
      void* address;
      if (!ToMemoryAddress(context, state, value, *type.element, &address) &&
          !(type.element->kind == TypeKind::kVoid &&
            ToCodeAddress(context, state, value, &address))) {
        Reject(isolate, "a Pointer, a Reference or an ArrayBuffer", value);
      }
      Store(slot, address);
      return;
    }
    case TypeKind::kFunctionPointer:
      Store(slot, ToFunctionPointer(context, state, type, value, keeper));
      return;
    case TypeKind::kRecord:
    case TypeKind::kUnsupported:
      break;
  }
  throw BadValue(NoMemoryForm(type));
}

void WriteMemory(v8::Local<v8::Context> context, NativeState& state,
                 const Type& type, void* slot, v8::Local<v8::Value> value,
                 Keeper& keeper) {
  if (type.kind != TypeKind::kArray) {
    WriteValue(context, state, type, slot, value, keeper);
    return;
  }
  if (value->IsNullOrUndefined()) {
    std::memset(slot, 0, type.size);
    return;
  }
  if (!value->IsArray()) {
    Reject(state.isolate, "an array", value);
  }
  auto array = value.As<v8::Array>();
  if (array->Length() > type.length) {
    throw BadValue("an array of " + std::to_string(array->Length()) +
                       " values does not fit in one of " +
                       std::to_string(type.length),
                   JsErrorType::kRangeError);
  }
  const uint32_t length = array->Length();
  for (uint32_t i = 0; i < type.length; i++) {
    v8::HandleScope scope(state.isolate);
    v8::Local<v8::Value> element = v8::Undefined(state.isolate);
    if (i < length) {
      v8::TryCatch tc(state.isolate);
      if (!array->Get(context, i).ToLocal(&element)) {
        JsError::ThrowCaught(state.isolate, tc, "reading an array: ");
      }
    }
    WriteMemory(context, state, *type.element,
                static_cast<char*>(slot) + size_t{i} * type.element->size,
                element, keeper);
  }
}

v8::Local<v8::Value> ReadValue(v8::Local<v8::Context> context,
                               NativeState& state, const Type& type,
                               const void* slot) {
  v8::Isolate* isolate = state.isolate;
  switch (type.kind) {
    case TypeKind::kVoid:
      break;
    case TypeKind::kBool:
      return v8::Boolean::New(isolate, Load<uint8_t>(slot) != 0);
    case TypeKind::kInt8:
      return v8::Integer::New(isolate, Load<int8_t>(slot));
    case TypeKind::kUint8:
      return v8::Integer::New(isolate, Load<uint8_t>(slot));
    case TypeKind::kInt16:
      return v8::Integer::New(isolate, Load<int16_t>(slot));
    case TypeKind::kUint16:
      return v8::Integer::New(isolate, Load<uint16_t>(slot));
    case TypeKind::kInt32:
      return v8::Integer::New(isolate, Load<int32_t>(slot));
    case TypeKind::kUint32:
      return v8::Integer::NewFromUnsigned(isolate, Load<uint32_t>(slot));
    case TypeKind::kInt64:
      return IntegerValue(isolate, Load<int64_t>(slot), false);
    case TypeKind::kUint64:
      return IntegerValue(isolate, Load<int64_t>(slot), true);
    case TypeKind::kFloat:
      return v8::Number::New(isolate, Load<float>(slot));
    case TypeKind::kDouble:
      return v8::Number::New(isolate, Load<double>(slot));
    case TypeKind::kUnichar: {
      const auto unit = Load<uint16_t>(slot);
      return v8::String::NewFromTwoByte(isolate, &unit,
                                        v8::NewStringType::kNormal, 1)
          .ToLocalChecked();
    }
    case TypeKind::kCString:
      return ViewOrNull(context, state, *SimpleType(TypeKind::kUint8),
                        Load<void*>(slot));
    case TypeKind::kPointer:
    case TypeKind::kArray:
    case TypeKind::kIncompleteArray:
      if (type.element->kind == TypeKind::kVoid ||
          type.element->kind == TypeKind::kUnsupported) {
        return PointerOrNull(context, state, Load<void*>(slot));
      }
      return ViewOrNull(context, state, *type.element, Load<void*>(slot));
    case TypeKind::kFunctionPointer: {
      void* address = Load<void*>(slot);
      if (address == nullptr || type.signature == nullptr ||
          !IsCallable(*type.signature)) {
        return PointerOrNull(context, state, address);
      }
      return NewNativeFunction(context, state, address, *type.signature, "");
    }
    case TypeKind::kRecord:
    case TypeKind::kUnsupported:
      throw BadValue(NoMemoryForm(type));
  }
  return v8::Undefined(isolate);
}

v8::Local<v8::Value> ReadMemory(v8::Local<v8::Context> context,
                                NativeState& state, const Type& type,
                                void* address, v8::Local<v8::Value> owner) {
  if (type.kind == TypeKind::kArray) {
    return NewReferenceView(context, state, *type.element, address, owner);
  }
  if (type.kind == TypeKind::kIncompleteArray) {
    return NewPointer(context, state, address, owner);
  }
  return ReadValue(context, state, type, address);
}

}  // namespace nativescript::common::native
