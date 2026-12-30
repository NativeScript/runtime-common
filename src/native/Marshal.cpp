#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

constexpr double kMaxSafeInteger = 9007199254740991.0;
constexpr char kUnsupportedType[] = "the runtime can't read or write this type";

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
// buffer. `value` becomes the object whose memory it is.
bool ToMemoryAddress(v8::Local<v8::Context> context, NativeState& state,
                     v8::Local<v8::Value>* value, const Type& element,
                     void** address) {
  if (!(*value)->IsObject()) {
    return false;
  }
  if (const PointerData* pointer = PointerOf(state.isolate, state, *value)) {
    *address = pointer->address;
    return true;
  }
  if (MemoryData* reference = ReferenceOf(state.isolate, state, *value)) {
    *address = ReferenceAddress(context, *reference, value->As<v8::Object>(),
                                element, value);
    return true;
  }
  if (const MemoryData* record = RecordOf(state, value)) {
    *address = RecordAddress(*record, element);
    return true;
  }
  return BufferAddress(*value, address);
}

// Whether `value` can only be an object with the fields of a struct. Memory is
// not, nor is what looks like a mistake.
bool IsLiteral(NativeState& state, v8::Local<v8::Value> value) {
  return value->IsObject() && !value->IsArray() && !value->IsFunction() &&
         !value->IsArrayBuffer() && !value->IsArrayBufferView() &&
         !value->IsSharedArrayBuffer() &&
         PointerOf(state.isolate, state, value) == nullptr &&
         ReferenceOf(state.isolate, state, value) == nullptr &&
         RecordOf(state, &value) == nullptr;
}

// The code of a function that has some without knowing the signature. `value`
// becomes what the code belongs to.
bool ToCodeAddress(v8::Local<v8::Context> context, NativeState& state,
                   v8::Local<v8::Value>* value, void** address) {
  if (!(*value)->IsFunction()) {
    return false;
  }
  if (const NativeFunction* function =
          NativeFunctionOf(context, state, *value)) {
    *address = function->address;
    const v8::Local<v8::Value> owner = CodeOwnerOf(context, state, *value);
    *value = owner.IsEmpty() ? *value : owner;
    return true;
  }
  const CallbackFunction* function = CallbackFunctionOf(context, state, *value);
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

v8::Local<v8::Value> GetProperty(v8::Local<v8::Context> context,
                                 v8::Local<v8::Object> object,
                                 v8::Local<v8::Value> key, const char* where) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::TryCatch tc(isolate);
  v8::Local<v8::Value> value;
  if (!object->Get(context, key).ToLocal(&value)) {
    JsError::ThrowCaught(isolate, tc, where);
  }
  return value;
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
                        const Type& type, void* slot,
                        v8::Local<v8::Value> value, Keeper& keeper) {
  if (const PointerData* pointer = PointerOf(state.isolate, state, value)) {
    keeper.Keep(slot, value);
    return pointer->address;
  }
  if (!value->IsFunction()) {
    Reject(state.isolate, "a function", value);
  }
  if (const NativeFunction* function =
          NativeFunctionOf(context, state, value)) {
    const v8::Local<v8::Value> owner = CodeOwnerOf(context, state, value);
    if (!owner.IsEmpty()) {
      keeper.Keep(slot, owner);
    }
    return function->address;
  }
  if (const char* problem = CallProblem(*type.signature)) {
    throw BadValue(std::string("the C type of this function ") + problem);
  }
  if (CallbackFunction* function = CallbackFunctionOf(context, state, value)) {
    void* code = function->For(*type.signature).code;
    keeper.Keep(slot, value);
    return code;
  }
  return keeper.Function(value.As<v8::Function>(), *type.signature);
}

v8::Local<v8::Value> PointerOrNull(v8::Local<v8::Context> context,
                                   NativeState& state, void* address,
                                   v8::Local<v8::Value> kept) {
  if (address == nullptr) {
    return v8::Null(state.isolate);
  }
  return NewPointer(context, state, address,
                    OwnerOf(context, state, kept, address));
}

v8::Local<v8::Value> ViewOrNull(v8::Local<v8::Context> context,
                                NativeState& state, const Type& element,
                                void* address, v8::Local<v8::Value> kept) {
  if (address == nullptr) {
    return v8::Null(state.isolate);
  }
  return NewReferenceView(context, state, element, address,
                          OwnerOf(context, state, kept, address));
}

// Whether elements of `left` and `right` can be copied into each other's place.
bool IsSameElement(const Type& left, const Type& right) {
  if (&left == &right) {
    return true;
  }
  if (left.kind != right.kind || left.size != right.size) {
    return false;
  }
  switch (left.kind) {
    case TypeKind::kRecord:
      return IsSameRecord(left, right);
    case TypeKind::kArray:
      return IsSameElement(*left.element, *right.element);
    case TypeKind::kFunctionPointer:
      return IsSameSignature(*left.signature, *right.signature);
    default:
      return true;
  }
}

bool IsArrayOf(v8::Local<v8::Value> value, TypeKind element) {
  switch (element) {
    case TypeKind::kInt8:
      return value->IsInt8Array();
    case TypeKind::kUint8:
      return value->IsUint8Array() || value->IsUint8ClampedArray();
    case TypeKind::kInt16:
      return value->IsInt16Array();
    case TypeKind::kUint16:
      return value->IsUint16Array();
    case TypeKind::kInt32:
      return value->IsInt32Array();
    case TypeKind::kUint32:
      return value->IsUint32Array();
    case TypeKind::kInt64:
      return value->IsBigInt64Array();
    case TypeKind::kUint64:
      return value->IsBigUint64Array();
    case TypeKind::kFloat:
      return value->IsFloat32Array();
    case TypeKind::kDouble:
      return value->IsFloat64Array();
    default:
      return false;
  }
}

// Memory that JS can give back to the system at any time, even during a call,
// is not for native code.
void* FixedAddress(v8::Local<v8::ArrayBuffer> buffer) {
  if (buffer->IsResizableByUserJavaScript()) {
    throw BadValue(
        "a resizable ArrayBuffer has no lasting memory for native code; copy "
        "it, as in buffer.slice()");
  }
  return buffer->Data();
}

void WriteBitfield(v8::Local<v8::Context> context, NativeState& state,
                   const Field& field, void* record, v8::Local<v8::Value> value,
                   Keeper& keeper) {
  const Type& type = *field.type;
  uint64_t bits = 0;
  WriteValue(context, state, type, &bits, value, keeper);
  // Clamped, as an integer of any other width is.
  const uint64_t mask = ~uint64_t{0} >> (64 - field.bitWidth);
  switch (type.kind) {
    case TypeKind::kInt8:
    case TypeKind::kInt16:
    case TypeKind::kInt32:
    case TypeKind::kInt64: {
      const auto unused = static_cast<int>(64 - type.size * 8);
      const int64_t number = static_cast<int64_t>(bits << unused) >> unused;
      const auto highest = static_cast<int64_t>(mask >> 1);
      bits = static_cast<uint64_t>(std::clamp(number, -highest - 1, highest));
      break;
    }
    default:
      bits = std::min(bits, mask);
  }
  auto* bytes = static_cast<uint8_t*>(record) + field.offset;
  for (unsigned int done = 0; done < field.bitWidth;) {
    const unsigned int at = field.bitOffset + done;
    const unsigned int count = std::min(8 - at % 8, field.bitWidth - done);
    const unsigned int part = ((1u << count) - 1) << (at % 8);
    const auto shifted = static_cast<unsigned int>((bits >> done) & 0xff)
                         << (at % 8);
    bytes[at / 8] =
        static_cast<uint8_t>((bytes[at / 8] & ~part) | (shifted & part));
    done += count;
  }
}

void WriteRecord(v8::Local<v8::Context> context, NativeState& state,
                 const Type& type, void* slot, v8::Local<v8::Value> value,
                 Keeper& keeper) {
  v8::Isolate* isolate = state.isolate;
  if (const void* source = CopySource(state, type, &value)) {
    std::memmove(slot, source, type.size);
    keeper.Copied(slot, type, value.As<v8::Object>(), source);
    return;
  }
  if (!IsLiteral(state, value)) {
    Reject(isolate, "a struct or an object with its fields", value);
  }
  // A field `value` does not have is zero. Fields of a union share their
  // memory, so only the ones it has are written.
  std::memset(slot, 0, type.size);
  for (const Field& field : type.record->fields) {
    const v8::Local<v8::Value> member =
        GetProperty(context, value.As<v8::Object>(),
                    ToV8String(isolate, field.name), "reading a struct: ");
    if (member->IsUndefined()) {
      continue;
    }
    try {
      WriteField(context, state, field, slot, member, keeper);
    } catch (const BadValue& error) {
      throw BadValue(std::string(field.name) + ": " + error.what(),
                     error.type());
    }
  }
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
    case TypeKind::kUnsupported:
      return false;
    case TypeKind::kArray:
      return type.size > 0 && HasMemoryForm(*type.element);
    default:
      return type.size > 0;
  }
}

bool HoldsAddress(const Type& type) {
  switch (type.kind) {
    case TypeKind::kCString:
    case TypeKind::kPointer:
    case TypeKind::kFunctionPointer:
      return true;
    case TypeKind::kArray:
      return HoldsAddress(*type.element);
    case TypeKind::kRecord:
      return std::any_of(
          type.record->fields.begin(), type.record->fields.end(),
          [](const Field& field) { return HoldsAddress(*field.type); });
    default:
      return false;
  }
}

const void* CopySource(NativeState& state, const Type& type,
                       v8::Local<v8::Value>* value) {
  if (type.kind == TypeKind::kRecord) {
    const MemoryData* record = RecordOf(state, value);
    if (record == nullptr) {
      return nullptr;
    }
    if (!IsSameRecord(*record->type, type)) {
      throw BadValue("expected a " + std::string(type.record->name) +
                     ", got a " + std::string(record->type->record->name));
    }
    if (record->address == nullptr) {
      throw BadValue("the struct is at the null pointer");
    }
    return record->address;
  }
  const MemoryData* reference = ReferenceOf(state.isolate, state, *value);
  if (reference == nullptr) {
    return nullptr;
  }
  if (reference->type == nullptr ||
      !IsSameElement(*reference->type, *type.element) ||
      (reference->ownsMemory && type.length != 1)) {
    throw BadValue("expected an array, got a Reference to something else");
  }
  if (reference->length != 0 && reference->length != type.length) {
    throw BadValue("expected an array of " + std::to_string(type.length) +
                       " values, got a Reference to one of " +
                       std::to_string(reference->length),
                   JsErrorType::kRangeError);
  }
  if (reference->address == nullptr) {
    throw BadValue("the Reference refers to the null pointer");
  }
  return reference->address;
}

bool BufferAddress(v8::Local<v8::Value> value, void** address) {
  if (value->IsArrayBuffer()) {
    *address = FixedAddress(value.As<v8::ArrayBuffer>());
  } else if (value->IsArrayBufferView()) {
    auto view = value.As<v8::ArrayBufferView>();
    // A small typed array lives in V8's heap, where it moves, until its buffer
    // is asked for.
    void* data = FixedAddress(view->Buffer());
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
      } else if (!ToMemoryAddress(context, state, &value,
                                  *SimpleType(TypeKind::kUint8), &address)) {
        Reject(isolate, "a string or a pointer", value);
      } else {
        keeper.Keep(slot, value);
      }
      Store(slot, address);
      return;
    }
    case TypeKind::kPointer:
    case TypeKind::kArray:
    case TypeKind::kIncompleteArray: {
      void* address;
      const bool isRecord = type.element->kind == TypeKind::kRecord;
      if (isRecord && type.kind == TypeKind::kPointer &&
          IsLiteral(state, value)) {
        Store(slot, keeper.Snapshot(slot, *type.element, value));
        return;
      }
      if (!ToMemoryAddress(context, state, &value, *type.element, &address) &&
          !(type.element->kind == TypeKind::kVoid &&
            ToCodeAddress(context, state, &value, &address))) {
        Reject(isolate,
               isRecord ? "a struct, a Pointer or a Reference"
                        : "a Pointer, a Reference or an ArrayBuffer",
               value);
      }
      keeper.Keep(slot, value);
      Store(slot, address);
      return;
    }
    case TypeKind::kFunctionPointer:
      Store(slot, ToFunctionPointer(context, state, type, slot, value, keeper));
      return;
    case TypeKind::kRecord:
      return WriteRecord(context, state, type, slot, value, keeper);
    case TypeKind::kUnsupported:
      break;
  }
  throw BadValue(kUnsupportedType);
}

void WriteField(v8::Local<v8::Context> context, NativeState& state,
                const Field& field, void* record, v8::Local<v8::Value> value,
                Keeper& keeper) {
  if (field.type->kind == TypeKind::kIncompleteArray) {
    throw BadValue(
        "an array without a length can only be written through the pointer "
        "that reading it gives");
  }
  if (field.bitWidth != 0) {
    WriteBitfield(context, state, field, record, value, keeper);
    return;
  }
  WriteMemory(context, state, *field.type,
              static_cast<char*>(record) + field.offset, value, keeper);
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
  if (const void* source = CopySource(state, type, &value)) {
    std::memmove(slot, source, type.size);
    keeper.Copied(slot, type, value.As<v8::Object>(), source);
    return;
  }
  const bool isTyped = value->IsTypedArray();
  if (!value->IsArray() && !isTyped) {
    Reject(state.isolate, "an array", value);
  }
  const size_t length = isTyped ? value.As<v8::TypedArray>()->Length()
                                : value.As<v8::Array>()->Length();
  if (length > type.length) {
    throw BadValue("an array of " + std::to_string(length) +
                       " values does not fit in one of " +
                       std::to_string(type.length),
                   JsErrorType::kRangeError);
  }
  const Type& element = *type.element;
  auto* bytes = static_cast<char*>(slot);
  std::memset(bytes + length * element.size, 0,
              (type.length - length) * element.size);
  if (isTyped && IsArrayOf(value, element.kind)) {
    value.As<v8::ArrayBufferView>()->CopyContents(bytes, length * element.size);
    return;
  }
  // What a pointer was made from lives until the call returns only while its
  // handle does.
  const bool holdsAddress = HoldsAddress(element);
  for (uint32_t i = 0; i < length; i++) {
    std::optional<v8::HandleScope> scope;
    if (!holdsAddress) {
      scope.emplace(state.isolate);
    }
    WriteMemory(context, state, element, bytes + size_t{i} * element.size,
                GetProperty(context, value.As<v8::Object>(),
                            v8::Integer::NewFromUnsigned(state.isolate, i),
                            "reading an array: "),
                keeper);
  }
}

v8::Local<v8::Value> ReadValue(v8::Local<v8::Context> context,
                               NativeState& state, const Type& type,
                               const void* slot, v8::Local<v8::Value> kept) {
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
                        Load<void*>(slot), kept);
    case TypeKind::kPointer:
    case TypeKind::kArray:
    case TypeKind::kIncompleteArray:
      if (type.element->kind == TypeKind::kVoid ||
          type.element->kind == TypeKind::kUnsupported) {
        return PointerOrNull(context, state, Load<void*>(slot), kept);
      }
      return ViewOrNull(context, state, *type.element, Load<void*>(slot), kept);
    case TypeKind::kFunctionPointer: {
      void* address = Load<void*>(slot);
      if (address == nullptr || !IsCallable(*type.signature)) {
        return PointerOrNull(context, state, address, kept);
      }
      const v8::Local<v8::Value> owner = OwnerOf(context, state, kept, address);
      if (owner.IsEmpty()) {
        return NewNativeFunction(context, state, address, *type.signature, "");
      }
      if (const CallbackFunction* function =
              CallbackFunctionOf(context, state, owner);
          function != nullptr &&
          IsSameSignature(function->WithCode(address)->signature,
                          *type.signature)) {
        return owner;
      }
      v8::Local<v8::Function> function =
          NewNativeFunction(context, state, address, *type.signature, "");
      SetKept(context, state, function, address, owner);
      return function;
    }
    case TypeKind::kRecord: {
      v8::Local<v8::Object> record = NewRecord(context, state, type);
      std::memcpy(MemoryDataOf(record)->address, slot, type.size);
      return record;
    }
    case TypeKind::kUnsupported:
      throw BadValue(kUnsupportedType);
  }
  return v8::Undefined(isolate);
}

v8::Local<v8::Value> ReadField(v8::Local<v8::Context> context,
                               NativeState& state, const Field& field,
                               void* record, v8::Local<v8::Object> root) {
  if (field.bitWidth == 0) {
    return ReadMemory(context, state, *field.type,
                      static_cast<char*>(record) + field.offset, root);
  }
  const auto* bytes = static_cast<const uint8_t*>(record) + field.offset;
  uint64_t bits = 0;
  for (unsigned int done = 0; done < field.bitWidth;) {
    const unsigned int at = field.bitOffset + done;
    const unsigned int count = std::min(8 - at % 8, field.bitWidth - done);
    const unsigned int part = (bytes[at / 8] >> (at % 8)) & ((1u << count) - 1);
    bits |= uint64_t{part} << done;
    done += count;
  }
  switch (field.type->kind) {
    case TypeKind::kInt8:
    case TypeKind::kInt16:
    case TypeKind::kInt32:
    case TypeKind::kInt64: {
      const int unused = 64 - field.bitWidth;
      bits =
          static_cast<uint64_t>(static_cast<int64_t>(bits << unused) >> unused);
      break;
    }
    default:
      break;
  }
  return ReadValue(context, state, *field.type, &bits);
}

v8::Local<v8::Value> ReadMemory(v8::Local<v8::Context> context,
                                NativeState& state, const Type& type,
                                void* address, v8::Local<v8::Object> root) {
  switch (type.kind) {
    case TypeKind::kRecord:
      return NewRecordView(context, state, type, address, root);
    case TypeKind::kArray:
      return NewReferenceView(context, state, *type.element, address, root,
                              type.length);
    case TypeKind::kIncompleteArray:
      return NewPointer(context, state, address, root);
    default:
      return ReadValue(context, state, type, address,
                       HoldsAddress(type) && !root.IsEmpty()
                           ? KeptAt(context, state, root, address)
                           : v8::Local<v8::Value>());
  }
}

}  // namespace nativescript::common::native
