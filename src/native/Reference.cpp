#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

using Info = v8::FunctionCallbackInfo<v8::Value>;

ReferenceData* DataOf(v8::Local<v8::Object> object) {
  return static_cast<ReferenceData*>(object->GetAlignedPointerFromInternalField(
      kReferenceData, v8::kEmbedderDataTypeTagDefault));
}

v8::Local<v8::Value> Field(v8::Local<v8::Object> object, ReferenceField field) {
  return object->GetInternalField(field).As<v8::Value>();
}

void Release(ReferenceData* data) {
  data->object.Reset();
  if (data->ownsMemory) {
    std::free(data->address);
  }
  delete data;
}

void OnReferenceCollected(const v8::WeakCallbackInfo<ReferenceData>& info) {
  ReferenceData* data = info.GetParameter();
  data->state->references.erase(data);
  Release(data);
}

ReferenceData* Initialize(NativeState& state, v8::Local<v8::Object> object) {
  auto* data = new ReferenceData{&state};
  object->SetAlignedPointerInInternalField(kReferenceData, data,
                                           v8::kEmbedderDataTypeTagDefault);
  data->object.Reset(state.isolate, object);
  data->object.SetWeak(data, OnReferenceCollected,
                       v8::WeakCallbackType::kParameter);
  state.references.insert(data);
  return data;
}

// What a value written to a reference's memory points at lives as long as the
// reference, or until the same place is written again.
class ReferenceKeeper final : public Keeper {
 public:
  explicit ReferenceKeeper(ReferenceData& data) : data_(data) {}

  char* String(void* slot, size_t bytes) override {
    auto& string = data_.strings[slot];
    string.reset(new char[bytes]);
    return string.get();
  }

  void* Function(v8::Local<v8::Function>, const Signature&) override {
    throw BadValue(
        "a function stored in memory must be a FunctionReference, which JS "
        "keeps for as long as native code may call it");
  }

 private:
  ReferenceData& data_;
};

void Write(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
           ReferenceData& data, uint32_t index, v8::Local<v8::Value> value) {
  ReferenceKeeper keeper(data);
  char* address =
      static_cast<char*>(data.address) + size_t{index} * data.type->size;
  WriteMemory(context, *data.state, *data.type, address, value, keeper);
  if (index == 0) {
    object->SetInternalField(kReferenceKept, value);
  }
}

// Gives a reference memory of its own, holding `value`.
void Allocate(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
              ReferenceData& data, const Type& type,
              v8::Local<v8::Value> value) {
  if (!HasMemoryForm(type)) {
    throw BadValue(NoMemoryForm(type));
  }
  void* memory = std::calloc(1, type.size);
  if (memory == nullptr) {
    throw BadValue("out of native memory", JsErrorType::kRangeError);
  }
  data.type = &type;
  data.address = memory;
  data.ownsMemory = true;
  try {
    Write(context, object, data, 0, value);
  } catch (const BadValue&) {
    // It stays the untyped reference it was.
    data.type = nullptr;
    data.address = nullptr;
    data.ownsMemory = false;
    data.strings.clear();
    std::free(memory);
    throw;
  }
  object->SetInternalField(kReferenceSource,
                           v8::Undefined(data.state->isolate));
}

void Construct(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    if (!info.IsConstructCall()) {
      throw BadValue("Reference is a constructor: call it with 'new'");
    }
    NativeState& state = RequireState(isolate);
    v8::Local<v8::Object> object = info.This();
    if (info.Length() < 2) {
      Initialize(state, object);
      object->SetInternalField(kReferenceSource, info[0]);
      return;
    }
    const Type* type = TypeOf(isolate, state, info[0]);
    if (type == nullptr) {
      throw BadValue("Reference: expected a type, got " +
                     Describe(isolate, info[0]));
    }
    if (type->size == 0) {
      throw BadValue("Reference: void has no value to refer to");
    }
    ReferenceData* data = Initialize(state, object);
    if (const PointerData* pointer = PointerOf(isolate, state, info[1])) {
      data->type = type;
      data->address = pointer->address;
      object->SetInternalField(kReferenceSource, info[1]);
      return;
    }
    try {
      Allocate(isolate->GetCurrentContext(), object, *data, *type, info[1]);
    } catch (const BadValue& error) {
      throw BadValue(std::string("Reference: ") + error.what(), error.type());
    }
  });
}

// Reading a view at address 0 is a mistake JS can make easily, with a function
// that answers NULL.
void RequireReadable(const ReferenceData& data) {
  if (data.address == nullptr) {
    throw BadValue("Reference: it refers to the null pointer");
  }
  if (!HasMemoryForm(*data.type)) {
    throw BadValue("Reference: " + NoMemoryForm(*data.type));
  }
}

// What keeps the memory of a value inside this reference's.
v8::Local<v8::Value> MemoryOwner(const ReferenceData& data,
                                 v8::Local<v8::Object> object) {
  return data.ownsMemory ? object.As<v8::Value>()
                         : Field(object, kReferenceSource);
}

v8::Local<v8::Value> Get(v8::Local<v8::Context> context,
                         v8::Local<v8::Object> object, uint32_t index) {
  ReferenceData* data = DataOf(object);
  if (index > 0 && (data->type == nullptr || data->ownsMemory)) {
    throw BadValue("Reference: it holds one value; index " +
                       std::to_string(index) + " is outside it",
                   JsErrorType::kRangeError);
  }
  if (data->type == nullptr) {
    return Field(object, kReferenceSource);
  }
  RequireReadable(*data);
  return ReadMemory(
      context, *data->state, *data->type,
      static_cast<char*>(data->address) + size_t{index} * data->type->size,
      MemoryOwner(*data, object));
}

void Set(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
         uint32_t index, v8::Local<v8::Value> value) {
  ReferenceData* data = DataOf(object);
  if (index > 0 && (data->type == nullptr || data->ownsMemory)) {
    throw BadValue("Reference: it holds one value; index " +
                       std::to_string(index) + " is outside it",
                   JsErrorType::kRangeError);
  }
  if (data->type == nullptr) {
    object->SetInternalField(kReferenceSource, value);
    return;
  }
  RequireReadable(*data);
  try {
    Write(context, object, *data, index, value);
  } catch (const BadValue& error) {
    throw BadValue(std::string("Reference: ") + error.what(), error.type());
  }
}

void GetValue(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    info.GetReturnValue().Set(
        Get(isolate->GetCurrentContext(), info.This(), 0));
  });
}

void SetValue(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate,
          [&] { Set(isolate->GetCurrentContext(), info.This(), 0, info[0]); });
}

v8::Intercepted GetIndex(uint32_t index,
                         const v8::PropertyCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    info.GetReturnValue().Set(
        Get(isolate->GetCurrentContext(), info.Holder(), index));
  });
  return v8::Intercepted::kYes;
}

v8::Intercepted SetIndex(uint32_t index, v8::Local<v8::Value> value,
                         const v8::PropertyCallbackInfo<v8::Boolean>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    Set(isolate->GetCurrentContext(), info.Holder(), index, value);
    info.GetReturnValue().Set(true);
  });
  return v8::Intercepted::kYes;
}

void ToString(const Info& info) {
  char buffer[48];
  std::snprintf(buffer, sizeof(buffer), "<Reference: 0x%" PRIxPTR ">",
                reinterpret_cast<uintptr_t>(DataOf(info.This())->address));
  info.GetReturnValue().Set(ToV8String(info.GetIsolate(), buffer));
}

// The address behind a value that already is one. False for any other value.
bool HeldAddress(v8::Local<v8::Context> context, NativeState& state,
                 v8::Local<v8::Value> value, const Type& element,
                 void** address) {
  v8::Isolate* isolate = state.isolate;
  if (const PointerData* pointer = PointerOf(isolate, state, value)) {
    *address = pointer->address;
    return true;
  }
  if (ReferenceData* reference = ReferenceOf(isolate, state, value)) {
    // A chain of untyped references may be a loop.
    if (reference->type == nullptr) {
      return false;
    }
    *address =
        ReferenceAddress(context, *reference, value.As<v8::Object>(), element);
    return true;
  }
  return BufferAddress(value, address);
}

}  // namespace

v8::Local<v8::FunctionTemplate> MakeReferenceTemplate(v8::Isolate* isolate) {
  v8::Local<v8::FunctionTemplate> result =
      v8::FunctionTemplate::New(isolate, Construct);
  result->SetClassName(ToV8String(isolate, "Reference"));
  v8::Local<v8::ObjectTemplate> instance = result->InstanceTemplate();
  instance->SetInternalFieldCount(kReferenceFields);
  instance->SetHandler(
      v8::IndexedPropertyHandlerConfiguration(GetIndex, SetIndex));
  v8::Local<v8::Signature> signature = v8::Signature::New(isolate, result);
  const auto method = [&](v8::FunctionCallback callback, int length) {
    return v8::FunctionTemplate::New(isolate, callback, v8::Local<v8::Value>(),
                                     signature, length,
                                     v8::ConstructorBehavior::kThrow);
  };
  result->PrototypeTemplate()->SetAccessorProperty(
      ToV8String(isolate, "value"), method(GetValue, 0), method(SetValue, 1));
  result->PrototypeTemplate()->Set(ToV8String(isolate, "toString"),
                                   method(ToString, 0), v8::DontEnum);
  return result;
}

v8::Local<v8::Object> NewReferenceView(v8::Local<v8::Context> context,
                                       NativeState& state, const Type& type,
                                       void* address,
                                       v8::Local<v8::Value> owner) {
  v8::Local<v8::Object> object;
  // Not a construct call: Construct does not run.
  if (!state.referenceTemplate.Get(state.isolate)
           ->InstanceTemplate()
           ->NewInstance(context)
           .ToLocal(&object)) {
    throw Terminated();
  }
  ReferenceData* data = Initialize(state, object);
  data->type = &type;
  data->address = address;
  if (!owner.IsEmpty()) {
    object->SetInternalField(kReferenceSource, owner);
  }
  return object;
}

ReferenceData* ReferenceOf(v8::Isolate* isolate, NativeState& state,
                           v8::Local<v8::Value> value) {
  return state.referenceTemplate.Get(isolate)->HasInstance(value)
             ? DataOf(value.As<v8::Object>())
             : nullptr;
}

void* ReferenceAddress(v8::Local<v8::Context> context, ReferenceData& reference,
                       v8::Local<v8::Object> object, const Type& element) {
  if (reference.type == nullptr) {
    if (HasMemoryForm(element)) {
      Allocate(context, object, reference, element,
               Field(object, kReferenceSource));
      return reference.address;
    }
    void* address;
    if (HeldAddress(context, *reference.state, Field(object, kReferenceSource),
                    element, &address)) {
      return address;
    }
    throw BadValue(
        "a Reference without a type can't tell how much memory it needs here; "
        "create it with one, as in new Reference(interop.types.int32, 0)");
  }
  const size_t size = reference.type->size;
  if (element.size == 0 || size == 0 || element.size == size) {
    return reference.address;
  }
  throw BadValue("a Reference to a value of " + std::to_string(size) +
                 (size == 1 ? " byte" : " bytes") +
                 " where the function expects one of " +
                 std::to_string(element.size) +
                 "; pass interop.handleof(reference) if that is intended");
}

v8::Local<v8::Value> ReferenceHandle(v8::Local<v8::Context> context,
                                     ReferenceData& reference,
                                     v8::Local<v8::Object> object) {
  if (reference.type != nullptr) {
    return NewPointer(context, *reference.state, reference.address,
                      MemoryOwner(reference, object));
  }
  v8::Local<v8::Value> held = Field(object, kReferenceSource);
  void* address;
  if (!HeldAddress(context, *reference.state, held,
                   *SimpleType(TypeKind::kVoid), &address)) {
    return {};
  }
  return NewPointer(context, *reference.state, address, held);
}

void ReleaseReferences(NativeState& state) {
  for (ReferenceData* data : state.references) {
    Release(data);
  }
  state.references.clear();
}

}  // namespace nativescript::common::native
