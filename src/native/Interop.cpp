#include "ns/native/Interop.h"

#include <climits>
#include <cstdlib>
#include <cstring>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

using Info = v8::FunctionCallbackInfo<v8::Value>;

enum TypeField { kTypeData, kTypeReserved, kTypeFields };

// Far more than an address space or a device has to give, and small enough
// that no sum with it overflows.
constexpr double kMaxAllocation =
    sizeof(void*) == 8 ? 0x1p34 : static_cast<double>(INT32_MAX);

const Type* TypeDataOf(v8::Local<v8::Object> object) {
  return static_cast<const Type*>(object->GetAlignedPointerFromInternalField(
      kTypeData, v8::kEmbedderDataTypeTagDefault));
}

// `types.int32(pointer)`.
void ReadAsType(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    const Type* type = TypeDataOf(info.This());
    NativeState& state = RequireState(isolate);
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    if (type->kind == TypeKind::kVoid) {
      throw BadValue("void has no value to read");
    }
    void* address;
    if (const PointerData* pointer = PointerOf(isolate, state, info[0])) {
      address = pointer->address;
    } else if (MemoryData* reference = ReferenceOf(isolate, state, info[0])) {
      address = ReferenceAddress(context, *reference, info[0].As<v8::Object>(),
                                 *type);
    } else {
      throw BadValue("expected a Pointer to read from, got " +
                     Describe(isolate, info[0]));
    }
    if (address == nullptr) {
      throw BadValue("can't read a value at the null pointer");
    }
    info.GetReturnValue().Set(
        ReadMemory(context, state, *type, address,
                   RootOf(state, info[0].As<v8::Object>())));
  });
}

void SizeOf(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    NativeState& state = RequireState(isolate);
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Value> value = info[0];
    if (const Type* type = TypeOf(context, state, value);
        type != nullptr && type->kind != TypeKind::kVoid) {
      info.GetReturnValue().Set(static_cast<double>(type->size));
      return;
    }
    if (const MemoryData* record = RecordOf(state, &value)) {
      info.GetReturnValue().Set(static_cast<double>(record->type->size));
      return;
    }
    const auto isConstructor = [&](v8::Global<v8::FunctionTemplate>& ctor) {
      v8::Local<v8::Function> function;
      return ctor.Get(isolate)->GetFunction(context).ToLocal(&function) &&
             value == function;
    };
    if (PointerOf(isolate, state, value) != nullptr ||
        ReferenceOf(isolate, state, value) != nullptr ||
        NativeFunctionOf(context, state, value) != nullptr ||
        CallbackFunctionOf(context, state, value) != nullptr ||
        isConstructor(state.pointerTemplate) ||
        isConstructor(state.referenceTemplate) ||
        value == state.functionReferenceConstructor.Get(isolate)) {
      info.GetReturnValue().Set(static_cast<int32_t>(sizeof(void*)));
      return;
    }
    throw BadValue("Unknown type");
  });
}

void Alloc(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    if (!info[0]->IsNumber()) {
      throw BadValue("alloc: expected a size in bytes, got " +
                     Describe(isolate, info[0]));
    }
    const double size = info[0].As<v8::Number>()->Value();
    if (!(size >= 0 && size <= kMaxAllocation) ||
        size != static_cast<double>(static_cast<uint64_t>(size))) {
      throw BadValue("alloc: not a size", JsErrorType::kRangeError);
    }
    NativeState& state = RequireState(isolate);
    const auto bytes = static_cast<size_t>(size);
    // calloc(0) may answer null, and the pointer has to be one of its own.
    void* memory = std::calloc(1, bytes > 0 ? bytes : 1);
    if (memory == nullptr) {
      throw BadValue("alloc: out of native memory", JsErrorType::kRangeError);
    }
    info.GetReturnValue().Set(
        NewAdoptedPointer(isolate->GetCurrentContext(), state, memory, bytes));
  });
}

void Free(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    NativeState& state = RequireState(isolate);
    const PointerData* pointer = PointerOf(isolate, state, info[0]);
    if (pointer == nullptr) {
      throw BadValue("free: expected a Pointer, got " +
                     Describe(isolate, info[0]));
    }
    if (pointer->isAdopted) {
      return;
    }
    if (!info[0]
             .As<v8::Object>()
             ->GetInternalField(kPointerOwner)
             .As<v8::Value>()
             ->IsUndefined()) {
      throw BadValue(
          "free: the pointer is into memory that a JS object owns, which "
          "frees it");
    }
    std::free(pointer->address);
  });
}

void HandleOf(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    NativeState& state = RequireState(isolate);
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Value> value = info[0];
    if (value->IsNull() || PointerOf(isolate, state, value) != nullptr) {
      info.GetReturnValue().Set(value);
      return;
    }
    v8::Local<v8::Value> handle;
    void* address;
    if (MemoryData* reference = ReferenceOf(isolate, state, value)) {
      handle = ReferenceHandle(context, *reference, value.As<v8::Object>());
    } else if (const MemoryData* record = RecordOf(state, &value)) {
      handle =
          NewPointer(context, state, record->address,
                     record->ownsMemory ? value
                                        : value.As<v8::Object>()
                                              ->GetInternalField(kMemoryOwner)
                                              .As<v8::Value>());
    } else if (const NativeFunction* function =
                   NativeFunctionOf(context, state, value)) {
      handle = NewPointer(context, state, function->address,
                          CodeOwnerOf(context, state, value));
    } else if (const CallbackFunction* callback =
                   CallbackFunctionOf(context, state, value)) {
      if (!callback->callbacks.empty()) {
        handle = NewPointer(context, state, callback->callbacks.front()->code,
                            value);
      }
    } else if (BufferAddress(value, &address)) {
      v8::Local<v8::Value> owner = value;
      if (value->IsArrayBufferView()) {
        owner = value.As<v8::ArrayBufferView>()->Buffer();
      }
      PinBuffer(context, state, owner);
      handle = NewPointer(context, state, address, owner);
    }
    if (handle.IsEmpty()) {
      throw BadValue("Unknown type");
    }
    info.GetReturnValue().Set(handle);
  });
}

void StringFromCString(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    NativeState& state = RequireState(isolate);
    const char* bytes;
    if (const PointerData* pointer = PointerOf(isolate, state, info[0])) {
      bytes = static_cast<const char*>(pointer->address);
    } else if (MemoryData* reference = ReferenceOf(isolate, state, info[0])) {
      bytes = static_cast<const char*>(ReferenceAddress(
          isolate->GetCurrentContext(), *reference, info[0].As<v8::Object>(),
          *SimpleType(TypeKind::kUint8)));
    } else {
      throw BadValue(
          "stringFromCString: expected a Pointer or a Reference, got " +
          Describe(isolate, info[0]));
    }
    if (bytes == nullptr) {
      throw BadValue("stringFromCString: the pointer is null");
    }
    size_t length;
    if (info[1]->IsUndefined()) {
      length = std::strlen(bytes);
    } else {
      const double given =
          info[1]->IsNumber() ? info[1].As<v8::Number>()->Value() : -1;
      if (!(given >= 0) || given != static_cast<double>(static_cast<uint64_t>(
                                        given < 0x1p53 ? given : 0))) {
        throw BadValue("stringFromCString: not a length",
                       JsErrorType::kRangeError);
      }
      length = static_cast<size_t>(given);
    }
    v8::Local<v8::String> string;
    // Every UTF-8 byte makes at most one UTF-16 unit.
    if (length > static_cast<size_t>(v8::String::kMaxLength) ||
        !v8::String::NewFromUtf8(isolate, bytes, v8::NewStringType::kNormal,
                                 static_cast<int>(length))
             .ToLocal(&string)) {
      throw BadValue("stringFromCString: the string is too long",
                     JsErrorType::kRangeError);
    }
    info.GetReturnValue().Set(string);
  });
}

void Define(v8::Local<v8::Context> context, v8::Local<v8::Object> target,
            const char* name, v8::Local<v8::Value> value) {
  if (target
          ->CreateDataProperty(
              context, ToV8String(v8::Isolate::GetCurrent(), name), value)
          .IsNothing()) {
    throw Terminated();
  }
}

template <typename T>
v8::Local<T> Unwrap(v8::MaybeLocal<T> maybe) {
  v8::Local<T> value;
  if (!maybe.ToLocal(&value)) {
    throw Terminated();
  }
  return value;
}

v8::Local<v8::Object> MakeTypes(v8::Local<v8::Context> context,
                                NativeState& state) {
  v8::Isolate* isolate = state.isolate;
  constexpr bool kLongIs64 = sizeof(long) == 8;
  const struct {
    const char* name;
    TypeKind kind;
  } types[] = {
      {"void", TypeKind::kVoid},
      {"bool", TypeKind::kBool},
      {"int8", TypeKind::kInt8},
      {"uint8", TypeKind::kUint8},
      {"int16", TypeKind::kInt16},
      {"uint16", TypeKind::kUint16},
      {"int32", TypeKind::kInt32},
      {"uint32", TypeKind::kUint32},
      {"int64", TypeKind::kInt64},
      {"uint64", TypeKind::kUint64},
      {"ulong", kLongIs64 ? TypeKind::kUint64 : TypeKind::kUint32},
      {"slong", kLongIs64 ? TypeKind::kInt64 : TypeKind::kInt32},
      {"float", TypeKind::kFloat},
      {"double", TypeKind::kDouble},
  };
  v8::Local<v8::ObjectTemplate> instance =
      state.typeTemplate.Get(isolate)->InstanceTemplate();
  v8::Local<v8::Object> result = v8::Object::New(isolate);
  for (const auto& type : types) {
    v8::Local<v8::Object> object = Unwrap(instance->NewInstance(context));
    object->SetAlignedPointerInInternalField(
        kTypeData, const_cast<Type*>(SimpleType(type.kind)),
        v8::kEmbedderDataTypeTagDefault);
    Define(context, result, type.name, object);
  }
  if (result->SetIntegrityLevel(context, v8::IntegrityLevel::kFrozen)
          .IsNothing()) {
    throw Terminated();
  }
  return result;
}

}  // namespace

v8::Local<v8::FunctionTemplate> MakeTypeTemplate(v8::Isolate* isolate) {
  v8::Local<v8::FunctionTemplate> result = v8::FunctionTemplate::New(
      isolate, [](const v8::FunctionCallbackInfo<v8::Value>& info) {
        JsError("Illegal constructor", JsErrorType::kTypeError)
            .ThrowToV8(info.GetIsolate());
      });
  result->SetClassName(ToV8String(isolate, "Type"));
  result->InstanceTemplate()->SetInternalFieldCount(kTypeFields);
  result->InstanceTemplate()->SetCallAsFunctionHandler(ReadAsType);
  return result;
}

const Type* TypeOf(v8::Local<v8::Context> context, NativeState& state,
                   v8::Local<v8::Value> value) {
  return state.typeTemplate.Get(state.isolate)->HasInstance(value)
             ? TypeDataOf(value.As<v8::Object>())
             : ConstructedType(context, state, value);
}

bool InstallInterop(v8::Local<v8::Context> context,
                    v8::Local<v8::Object> target) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::HandleScope scope(isolate);
  bool isInstalled = false;
  Guarded(isolate, [&] {
    NativeState& state = RequireState(isolate);
    Define(context, target, "Pointer",
           Unwrap(state.pointerTemplate.Get(isolate)->GetFunction(context)));
    Define(context, target, "Reference",
           Unwrap(state.referenceTemplate.Get(isolate)->GetFunction(context)));
    if (state.functionReferenceConstructor.IsEmpty()) {
      state.functionReferenceConstructor.Reset(
          isolate, MakeFunctionReferenceConstructor(context));
    }
    Define(context, target, "FunctionReference",
           state.functionReferenceConstructor.Get(isolate));
    const struct {
      const char* name;
      v8::FunctionCallback callback;
      int length;
    } functions[] = {
        {"sizeof", SizeOf, 1},
        {"alloc", Alloc, 1},
        {"free", Free, 1},
        {"handleof", HandleOf, 1},
        {"stringFromCString", StringFromCString, 1},
    };
    for (const auto& function : functions) {
      v8::Local<v8::Function> value = Unwrap(
          v8::Function::New(context, function.callback, {}, function.length,
                            v8::ConstructorBehavior::kThrow));
      value->SetName(ToV8String(isolate, function.name));
      Define(context, target, function.name, value);
    }
    Define(context, target, "types", MakeTypes(context, state));
    isInstalled = true;
  });
  return isInstalled;
}

}  // namespace nativescript::common::native
