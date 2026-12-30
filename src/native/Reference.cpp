#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

using Info = v8::FunctionCallbackInfo<v8::Value>;

v8::Local<v8::Value> Held(v8::Local<v8::Object> object) {
  return object->GetInternalField(kMemoryOwner).As<v8::Value>();
}

// Gives a reference memory of its own, holding `value`, unless a getter of
// `value` used it and so gave it some.
void Allocate(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
              MemoryData& data, const Type& type, v8::Local<v8::Value> value) {
  if (!HasMemoryForm(type)) {
    throw BadValue("the runtime can't read or write this type");
  }
  NativeState& state = *data.state;
  std::unique_ptr<void, decltype(&std::free)> memory(
      AllocateZeroed(type.size, type.alignment), std::free);
  MemoryKeeper keeper(context, state);
  WriteMemory(context, state, type, memory.get(), value, keeper);
  if (data.type != nullptr) {
    return;
  }
  if (!keeper.root().IsEmpty()) {
    MoveKept(context, state, keeper.root(), object);
  }
  data.type = &type;
  data.address = memory.release();
  data.ownsMemory = true;
  object->SetInternalField(kMemoryOwner, v8::Undefined(state.isolate));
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
      AttachMemory(state, object, nullptr, nullptr, false);
      object->SetInternalField(kMemoryOwner, info[0]);
      return;
    }
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    const Type* type = TypeOf(context, state, info[0]);
    if (type == nullptr) {
      throw BadValue("Reference: expected a type, got " +
                     Describe(isolate, info[0]));
    }
    if (!HasMemoryForm(*type)) {
      throw BadValue("Reference: the type has no value to refer to");
    }
    MemoryData* data = AttachMemory(state, object, nullptr, nullptr, false);
    if (const PointerData* pointer = PointerOf(isolate, state, info[1])) {
      data->type = type;
      data->address = pointer->address;
      object->SetInternalField(kMemoryOwner,
                               RootOf(state, info[1].As<v8::Object>()));
      return;
    }
    try {
      Allocate(context, object, *data, *type, info[1]);
    } catch (const BadValue& error) {
      throw BadValue(std::string("Reference: ") + error.what(), error.type());
    }
  });
}

// The address of an element of a typed reference.
void* ElementAddress(const MemoryData& data, uint32_t index) {
  // JS makes this mistake easily, with a function that answers NULL.
  if (data.address == nullptr) {
    throw BadValue("Reference: it refers to the null pointer");
  }
  if (!HasMemoryForm(*data.type)) {
    throw BadValue("Reference: the runtime can't read or write its type");
  }
  return static_cast<char*>(data.address) + size_t{index} * data.type->size;
}

void RequireIndex(const MemoryData& data, uint32_t index) {
  if (index > 0 && (data.type == nullptr || data.ownsMemory)) {
    throw BadValue("Reference: it holds one value; index " +
                       std::to_string(index) + " is outside it",
                   JsErrorType::kRangeError);
  }
  if (data.length != 0 && index >= data.length) {
    throw BadValue("Reference: it is an array of " +
                       std::to_string(data.length) + " values; index " +
                       std::to_string(index) + " is outside it",
                   JsErrorType::kRangeError);
  }
}

v8::Local<v8::Value> Get(v8::Local<v8::Context> context,
                         v8::Local<v8::Object> object, uint32_t index) {
  MemoryData* data = MemoryDataOf(object);
  RequireIndex(*data, index);
  if (data->type == nullptr) {
    return Held(object);
  }
  return ReadMemory(context, *data->state, *data->type,
                    ElementAddress(*data, index), RootOf(*data->state, object));
}

void Set(v8::Local<v8::Context> context, v8::Local<v8::Object> object,
         uint32_t index, v8::Local<v8::Value> value) {
  MemoryData* data = MemoryDataOf(object);
  RequireIndex(*data, index);
  if (data->type == nullptr) {
    object->SetInternalField(kMemoryOwner, value);
    return;
  }
  void* address = ElementAddress(*data, index);
  try {
    AssignMemory(context, *data->state, RootOf(*data->state, object),
                 *data->type, address, value);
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
  std::snprintf(
      buffer, sizeof(buffer), "<Reference: 0x%" PRIxPTR ">",
      reinterpret_cast<uintptr_t>(MemoryDataOf(info.This())->address));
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
  if (MemoryData* reference = ReferenceOf(isolate, state, value)) {
    // A chain of untyped references may be a loop.
    if (reference->type == nullptr) {
      return false;
    }
    *address =
        ReferenceAddress(context, *reference, value.As<v8::Object>(), element);
    return true;
  }
  if (const MemoryData* record = RecordOf(state, &value)) {
    *address = RecordAddress(*record, element);
    return true;
  }
  return BufferAddress(value, address);
}

v8::Local<v8::Object> NewInstance(v8::Local<v8::Context> context,
                                  NativeState& state) {
  v8::Local<v8::Object> object;
  // Not a construct call: Construct does not run.
  if (!state.referenceTemplate.Get(state.isolate)
           ->InstanceTemplate()
           ->NewInstance(context)
           .ToLocal(&object)) {
    throw Terminated();
  }
  return object;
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
                                       v8::Local<v8::Value> owner,
                                       uint32_t length) {
  v8::Local<v8::Object> object = NewInstance(context, state);
  AttachMemory(state, object, &type, address, false)->length = length;
  if (!owner.IsEmpty()) {
    object->SetInternalField(kMemoryOwner, owner);
  }
  return object;
}

v8::Local<v8::Object> NewOwningReference(v8::Local<v8::Context> context,
                                         NativeState& state, const Type& type) {
  v8::Local<v8::Object> object = NewInstance(context, state);
  AttachMemory(state, object, &type, AllocateZeroed(type.size, type.alignment),
               true);
  return object;
}

MemoryData* ReferenceOf(v8::Isolate* isolate, NativeState& state,
                        v8::Local<v8::Value> value) {
  return state.referenceTemplate.Get(isolate)->HasInstance(value)
             ? MemoryDataOf(value.As<v8::Object>())
             : nullptr;
}

void* ReferenceAddress(v8::Local<v8::Context> context, MemoryData& reference,
                       v8::Local<v8::Object> object, const Type& element,
                       v8::Local<v8::Value>* holder) {
  if (reference.type == nullptr) {
    NativeState& state = *reference.state;
    v8::Local<v8::Value> held = Held(object);
    // A struct has the memory already.
    if (element.kind == TypeKind::kRecord) {
      if (const MemoryData* record = RecordOf(state, &held)) {
        if (holder != nullptr) {
          *holder = held;
        }
        return RecordAddress(*record, element);
      }
    }
    if (HasMemoryForm(element)) {
      Allocate(context, object, reference, element, held);
      return ReferenceAddress(context, reference, object, element);
    }
    void* address;
    if (HeldAddress(context, state, held, element, &address)) {
      if (holder != nullptr) {
        *holder = held;
      }
      return address;
    }
    throw BadValue(
        "a Reference without a type can't tell how much memory it needs here; "
        "create it with one, as in new Reference(interop.types.int32, 0)");
  }
  if (reference.type->kind == TypeKind::kRecord) {
    return RecordAddress(reference, element);
  }
  const size_t size = reference.type->size;
  if (element.kind == TypeKind::kUnsupported || element.size == 0 ||
      size == 0 || element.size == size) {
    return reference.address;
  }
  throw BadValue("a Reference to a value of " + std::to_string(size) +
                 (size == 1 ? " byte" : " bytes") +
                 " where the function expects one of " +
                 std::to_string(element.size) +
                 "; pass interop.handleof(reference) if that is intended");
}

v8::Local<v8::Value> ReferenceHandle(v8::Local<v8::Context> context,
                                     MemoryData& reference,
                                     v8::Local<v8::Object> object) {
  NativeState& state = *reference.state;
  if (reference.type != nullptr) {
    return NewPointer(
        context, state, reference.address,
        reference.ownsMemory ? object.As<v8::Value>() : Held(object));
  }
  v8::Local<v8::Value> held = Held(object);
  void* address;
  if (!HeldAddress(context, state, held, *SimpleType(TypeKind::kVoid),
                   &address)) {
    return {};
  }
  v8::Local<v8::Object> root = RootOf(state, held.As<v8::Object>());
  PinBuffer(context, state, root);
  return NewPointer(context, state, address, root);
}

}  // namespace nativescript::common::native
