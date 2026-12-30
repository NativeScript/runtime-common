#include <cstring>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

using Info = v8::FunctionCallbackInfo<v8::Value>;

// The registers a small struct comes back in may be wider than it.
constexpr size_t kMinRecordSize = 16;

const Type& TypeFrom(v8::Local<v8::Value> data) {
  return *static_cast<const Type*>(
      data.As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault));
}

std::string NameOf(const Type& type) {
  if (!type.record->name.empty()) {
    return std::string(type.record->name);
  }
  return type.record->isUnion ? "union" : "struct";
}

void* AllocateRecord(const Type& type) {
  return AllocateZeroed(std::max(type.size, kMinRecordSize), type.alignment);
}

const Field& FieldOf(const MemoryData& data, v8::Local<v8::Value> index) {
  return data.type->record->fields[index.As<v8::Uint32>()->Value()];
}

[[noreturn]] void RethrowNamed(const MemoryData& data, const Field& field,
                               const BadValue& error) {
  throw BadValue(
      NameOf(*data.type) + "." + std::string(field.name) + ": " + error.what(),
      error.type());
}

void RequireMemory(const MemoryData& data) {
  if (data.address == nullptr) {
    throw BadValue("the struct is at the null pointer");
  }
}

// The view of a nested struct or array, which stays the same object.
v8::Local<v8::Value> ReadNested(v8::Local<v8::Context> context,
                                v8::Local<v8::Object> object,
                                const MemoryData& data, const Field& field,
                                uint32_t index) {
  v8::Isolate* isolate = data.state->isolate;
  v8::Local<v8::Value> views =
      object->GetInternalField(kRecordViews).As<v8::Value>();
  if (!views->IsObject()) {
    // Without a prototype, where JS could have put a value at the index.
    views = v8::Object::New(isolate, v8::Null(isolate), nullptr, nullptr, 0);
    object->SetInternalField(kRecordViews, views);
  }
  v8::Local<v8::Value> view;
  if (!views.As<v8::Object>()->Get(context, index).ToLocal(&view)) {
    throw Terminated();
  }
  if (!view->IsObject()) {
    view = ReadField(context, *data.state, field, data.address,
                     RootOf(*data.state, object));
    if (views.As<v8::Object>()
            ->CreateDataProperty(context, index, view)
            .IsNothing()) {
      throw Terminated();
    }
  }
  return view;
}

void GetField(v8::Local<v8::Name>,
              const v8::PropertyCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Object> object = info.Holder();
    const MemoryData& data = *MemoryDataOf(object);
    const Field& field = FieldOf(data, info.Data());
    try {
      RequireMemory(data);
      const TypeKind kind = field.type->kind;
      if (kind == TypeKind::kRecord || kind == TypeKind::kArray) {
        info.GetReturnValue().Set(
            ReadNested(context, object, data, field,
                       info.Data().As<v8::Uint32>()->Value()));
      } else {
        info.GetReturnValue().Set(ReadField(context, *data.state, field,
                                            data.address,
                                            RootOf(*data.state, object)));
      }
    } catch (const BadValue& error) {
      RethrowNamed(data, field, error);
    }
  });
}

void SetField(v8::Local<v8::Name>, v8::Local<v8::Value> value,
              const v8::PropertyCallbackInfo<v8::Boolean>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::Object> object = info.Holder();
    const MemoryData& data = *MemoryDataOf(object);
    const Field& field = FieldOf(data, info.Data());
    try {
      RequireMemory(data);
      const v8::Local<v8::Object> root = RootOf(*data.state, object);
      if (field.bitWidth != 0 ||
          field.type->kind == TypeKind::kIncompleteArray) {
        MemoryKeeper keeper(context, *data.state, root);
        WriteField(context, *data.state, field, data.address, value, keeper);
      } else {
        AssignMemory(context, *data.state, root, *field.type,
                     static_cast<char*>(data.address) + field.offset, value);
      }
    } catch (const BadValue& error) {
      RethrowNamed(data, field, error);
    }
  });
}

// The memory a struct's constructor takes as a function.
void* ViewedAddress(v8::Local<v8::Context> context, NativeState& state,
                    const Type& type, v8::Local<v8::Value> value) {
  void* address;
  if (const PointerData* pointer = PointerOf(state.isolate, state, value)) {
    address = pointer->address;
  } else if (MemoryData* reference = ReferenceOf(state.isolate, state, value)) {
    address =
        ReferenceAddress(context, *reference, value.As<v8::Object>(), type);
  } else if (BufferAddress(value, &address)) {
    size_t bytes = 0;
    if (value->IsArrayBufferView()) {
      bytes = value.As<v8::ArrayBufferView>()->ByteLength();
    } else if (value->IsArrayBuffer()) {
      bytes = value.As<v8::ArrayBuffer>()->ByteLength();
    } else {
      bytes = value.As<v8::SharedArrayBuffer>()->ByteLength();
    }
    if (bytes < type.size) {
      throw BadValue("a buffer of " + std::to_string(bytes) +
                         " bytes is smaller than the struct, which has " +
                         std::to_string(type.size),
                     JsErrorType::kRangeError);
    }
  } else {
    throw BadValue(
        "expected a Pointer, a Reference or an ArrayBuffer with the struct, "
        "got " +
        Describe(state.isolate, value) +
        "; to make a struct, call it with "
        "'new'");
  }
  if (address == nullptr) {
    throw BadValue("there is no struct at the null pointer");
  }
  PinBuffer(context, state, RootOf(state, value.As<v8::Object>()));
  return address;
}

void Construct(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    const Type& type = TypeFrom(info.Data());
    try {
      NativeState& state = RequireState(isolate);
      v8::Local<v8::Context> context = isolate->GetCurrentContext();
      if (!info.IsConstructCall()) {
        void* address = ViewedAddress(context, state, type, info[0]);
        info.GetReturnValue().Set(
            NewRecordView(context, state, type, address,
                          RootOf(state, info[0].As<v8::Object>())));
        return;
      }
      v8::Local<v8::Object> object = info.This();
      void* memory = AllocateRecord(type);
      AttachMemory(state, object, &type, memory, true);
      if (info[0]->IsNullOrUndefined()) {
        return;
      }
      MemoryKeeper keeper(context, state, object);
      if (const PointerData* pointer = PointerOf(isolate, state, info[0])) {
        if (pointer->address == nullptr) {
          throw BadValue("there is no struct at the null pointer");
        }
        std::memcpy(memory, pointer->address, type.size);
        keeper.Copied(memory, type, info[0].As<v8::Object>(), pointer->address);
        return;
      }
      WriteMemory(context, state, type, memory, info[0], keeper);
    } catch (const BadValue& error) {
      throw BadValue(NameOf(type) + ": " + error.what(), error.type());
    }
  });
}

// Field by field, because the bytes between them can be anything. All of a
// union's, because nothing says which one it holds.
bool AreEqual(const Type& type, const void* left, const void* right) {
  const auto* a = static_cast<const char*>(left);
  const auto* b = static_cast<const char*>(right);
  if (type.kind == TypeKind::kArray &&
      type.element->kind != TypeKind::kRecord &&
      type.element->kind != TypeKind::kArray) {
    return std::memcmp(a, b, type.size) == 0;
  }
  if (type.kind == TypeKind::kArray) {
    for (uint32_t i = 0; i < type.length; i++) {
      const size_t offset = i * type.element->size;
      if (!AreEqual(*type.element, a + offset, b + offset)) {
        return false;
      }
    }
    return true;
  }
  if (type.kind != TypeKind::kRecord) {
    return std::memcmp(a, b, type.size) == 0;
  }
  for (const Field& field : type.record->fields) {
    if (field.bitWidth == 0) {
      if (!AreEqual(*field.type, a + field.offset, b + field.offset)) {
        return false;
      }
      continue;
    }
    for (unsigned int i = 0; i < field.bitWidth; i++) {
      const unsigned int at = field.bitOffset + i;
      const size_t byte = field.offset + at / 8;
      if (((a[byte] ^ b[byte]) >> (at % 8) & 1) != 0) {
        return false;
      }
    }
  }
  return true;
}

void Equals(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    const Type& type = TypeFrom(info.Data());
    NativeState& state = RequireState(isolate);
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    const void* sides[2];
    for (int i = 0; i < 2; i++) {
      v8::Local<v8::Value> value = info[i];
      if (const MemoryData* record = RecordOf(state, &value)) {
        if (!IsSameRecord(*record->type, type) || record->address == nullptr) {
          info.GetReturnValue().Set(false);
          return;
        }
        sides[i] = record->address;
      } else if (value->IsObject()) {
        v8::Local<v8::Object> converted = NewRecord(context, state, type);
        void* memory = MemoryDataOf(converted)->address;
        MemoryKeeper keeper(context, state, converted);
        WriteMemory(context, state, type, memory, value, keeper);
        sides[i] = memory;
      } else {
        info.GetReturnValue().Set(false);
        return;
      }
    }
    info.GetReturnValue().Set(AreEqual(type, sides[0], sides[1]));
  });
}

RecordClass& ClassOf(v8::Local<v8::Context> context, NativeState& state,
                     const Type& type) {
  RecordClass& result = state.recordClasses[type.record];
  if (!result.constructor.IsEmpty()) {
    return result;
  }
  v8::Isolate* isolate = state.isolate;
  v8::HandleScope scope(isolate);
  v8::Local<v8::External> data = v8::External::New(
      isolate, const_cast<Type*>(&type), v8::kExternalPointerTypeTagDefault);
  v8::Local<v8::FunctionTemplate> constructor =
      v8::FunctionTemplate::New(isolate, Construct, data);
  constructor->SetClassName(ToV8String(isolate, NameOf(type)));
  constructor->Inherit(state.recordTemplate.Get(isolate));
  constructor->ReadOnlyPrototype();
  constructor->Set(ToV8String(isolate, "equals"),
                   v8::FunctionTemplate::New(isolate, Equals, data,
                                             v8::Local<v8::Signature>(), 2,
                                             v8::ConstructorBehavior::kThrow),
                   v8::DontEnum);
  v8::Local<v8::ObjectTemplate> instance = constructor->InstanceTemplate();
  instance->SetInternalFieldCount(kRecordFields);
  const std::vector<Field>& fields = type.record->fields;
  // V8 enumerates native data properties from the last one defined.
  for (size_t i = fields.size(); i-- > 0;) {
    if (!fields[i].name.empty()) {
      instance->SetNativeDataProperty(
          ToV8String(isolate, fields[i].name).As<v8::Name>(), GetField,
          SetField,
          v8::Integer::NewFromUnsigned(isolate, static_cast<uint32_t>(i)),
          v8::DontDelete);
    }
  }
  v8::Local<v8::Function> function;
  if (!constructor->GetFunction(context).ToLocal(&function) ||
      function->SetPrivate(context, state.recordTypeKey.Get(isolate), data)
          .IsNothing()) {
    throw Terminated();
  }
  result.constructorTemplate.Reset(isolate, constructor);
  result.constructor.Reset(isolate, function);
  return result;
}

v8::Local<v8::Object> NewInstance(v8::Local<v8::Context> context,
                                  NativeState& state, const Type& type) {
  v8::Local<v8::Object> object;
  // Not a construct call: Construct does not run.
  if (!ClassOf(context, state, type)
           .constructorTemplate.Get(state.isolate)
           ->InstanceTemplate()
           ->NewInstance(context)
           .ToLocal(&object)) {
    throw Terminated();
  }
  return object;
}

}  // namespace

v8::Local<v8::FunctionTemplate> MakeRecordTemplate(v8::Isolate* isolate) {
  // JS can reach it as the prototype of a struct's prototype.
  v8::Local<v8::FunctionTemplate> result = v8::FunctionTemplate::New(
      isolate, [](const v8::FunctionCallbackInfo<v8::Value>& info) {
        JsError("Illegal constructor", JsErrorType::kTypeError)
            .ThrowToV8(info.GetIsolate());
      });
  result->SetClassName(ToV8String(isolate, "Struct"));
  return result;
}

v8::Local<v8::Function> RecordConstructor(v8::Local<v8::Context> context,
                                          NativeState& state,
                                          const Type& type) {
  return ClassOf(context, state, type).constructor.Get(state.isolate);
}

const Type* ConstructedType(v8::Local<v8::Context> context, NativeState& state,
                            v8::Local<v8::Value> value) {
  v8::Local<v8::Value> data;
  if (!value->IsFunction() ||
      !value.As<v8::Object>()
           ->GetPrivate(context, state.recordTypeKey.Get(state.isolate))
           .ToLocal(&data) ||
      !data->IsExternal()) {
    return nullptr;
  }
  return &TypeFrom(data);
}

v8::Local<v8::Object> NewRecordView(v8::Local<v8::Context> context,
                                    NativeState& state, const Type& type,
                                    void* address, v8::Local<v8::Value> owner) {
  v8::Local<v8::Object> object = NewInstance(context, state, type);
  AttachMemory(state, object, &type, address, false);
  if (!owner.IsEmpty()) {
    object->SetInternalField(kMemoryOwner, owner);
  }
  return object;
}

v8::Local<v8::Object> NewRecord(v8::Local<v8::Context> context,
                                NativeState& state, const Type& type) {
  v8::Local<v8::Object> object = NewInstance(context, state, type);
  AttachMemory(state, object, &type, AllocateRecord(type), true);
  return object;
}

MemoryData* RecordOf(NativeState& state, v8::Local<v8::Value>* value) {
  v8::Local<v8::Value> target = *value;
  while (target->IsProxy()) {
    target = target.As<v8::Proxy>()->GetTarget();
  }
  if (!state.recordTemplate.Get(state.isolate)->HasInstance(target)) {
    return nullptr;
  }
  *value = target;
  return MemoryDataOf(target.As<v8::Object>());
}

void* RecordAddress(const MemoryData& record, const Type& element) {
  switch (element.kind) {
    case TypeKind::kRecord:
      if (IsSameRecord(*record.type, element)) {
        return record.address;
      }
      throw BadValue("a pointer to " + NameOf(*record.type) + " where one to " +
                     NameOf(element) +
                     " is expected; pass interop.handleof(struct) if that is "
                     "intended");
    case TypeKind::kVoid:
    case TypeKind::kUnsupported:
      return record.address;
    default:
      throw BadValue("a pointer to " + NameOf(*record.type) +
                     " where one to something else is expected; pass "
                     "interop.handleof(struct) if that is intended");
  }
}

}  // namespace nativescript::common::native
