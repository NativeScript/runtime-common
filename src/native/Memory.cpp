#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

void Release(MemoryData* data) {
  data->object.Reset();
  if (data->ownsMemory) {
    std::free(data->address);
  }
  delete data;
}

void OnCollected(const v8::WeakCallbackInfo<MemoryData>& info) {
  MemoryData* data = info.GetParameter();
  data->state->memories.erase(data);
  Release(data);
}

// The low 48 bits, which a Number can hold: Android tags the high ones, and two
// allocations never differ in those alone.
v8::Local<v8::Value> KeyOf(v8::Isolate* isolate, const void* slot) {
  const auto address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(slot));
  return v8::Number::New(isolate,
                         static_cast<double>(address & 0xffffffffffff));
}

// Empty when there is none.
v8::Local<v8::Map> KeptMap(v8::Local<v8::Context> context, NativeState& state,
                           v8::Local<v8::Object> root) {
  v8::Local<v8::Value> map;
  if (!root->GetPrivate(context, state.keptKey.Get(state.isolate))
           .ToLocal(&map)) {
    throw Terminated();
  }
  return map->IsMap() ? map.As<v8::Map>() : v8::Local<v8::Map>();
}

// Calls visit(offset) for every pointer in a value of `type` at `offset`.
template <typename Visit>
void ForEachPointer(const Type& type, size_t offset, const Visit& visit) {
  switch (type.kind) {
    case TypeKind::kArray:
      if (HoldsAddress(*type.element)) {
        for (uint32_t i = 0; i < type.length; i++) {
          ForEachPointer(*type.element, offset + i * type.element->size, visit);
        }
      }
      return;
    case TypeKind::kRecord:
      for (const Field& field : type.record->fields) {
        ForEachPointer(*field.type, offset + field.offset, visit);
      }
      return;
    default:
      if (HoldsAddress(type)) {
        visit(offset);
      }
  }
}

void CopyKept(v8::Local<v8::Context> context, NativeState& state,
              const Type& type, v8::Local<v8::Object> root, const void* to,
              v8::Local<v8::Object> sourceRoot, const void* from) {
  if (!HoldsAddress(type)) {
    return;
  }
  const v8::Local<v8::Map> source = KeptMap(context, state, sourceRoot);
  if (source.IsEmpty() && KeptMap(context, state, root).IsEmpty()) {
    return;
  }
  std::vector<size_t> offsets;
  // All read before the first is written: the two may overlap.
  v8::LocalVector<v8::Value> values(state.isolate);
  ForEachPointer(type, 0, [&](size_t offset) {
    offsets.push_back(offset);
    values.push_back(KeptAt(context, state, sourceRoot,
                            static_cast<const char*>(from) + offset));
  });
  for (size_t i = 0; i < offsets.size(); i++) {
    SetKept(context, state, root, static_cast<const char*>(to) + offsets[i],
            values[i]->IsUndefined() ? v8::Local<v8::Value>() : values[i]);
  }
}

}  // namespace

void* AllocateZeroed(size_t size, size_t alignment) {
  size = size > 0 ? size : 1;
  void* memory = nullptr;
  if (alignment <= alignof(std::max_align_t)) {
    memory = std::calloc(1, size);
  } else if (posix_memalign(&memory, alignment, size) == 0) {
    std::memset(memory, 0, size);
  } else {
    memory = nullptr;
  }
  if (memory == nullptr) {
    throw BadValue("out of native memory", JsErrorType::kRangeError);
  }
  return memory;
}

MemoryData* AttachMemory(NativeState& state, v8::Local<v8::Object> object,
                         const Type* type, void* address, bool ownsMemory) {
  auto* data = new MemoryData{&state, type, address, ownsMemory, {}};
  object->SetAlignedPointerInInternalField(kMemoryData, data,
                                           v8::kEmbedderDataTypeTagDefault);
  data->object.Reset(state.isolate, object);
  data->object.SetWeak(data, OnCollected, v8::WeakCallbackType::kParameter);
  state.memories.insert(data);
  return data;
}

MemoryData* MemoryDataOf(v8::Local<v8::Object> object) {
  return static_cast<MemoryData*>(object->GetAlignedPointerFromInternalField(
      kMemoryData, v8::kEmbedderDataTypeTagDefault));
}

void ReleaseMemories(NativeState& state) {
  for (MemoryData* data : state.memories) {
    Release(data);
  }
  state.memories.clear();
}

v8::Local<v8::Object> RootOf(NativeState& state, v8::Local<v8::Object> holder) {
  // References without a type can hold each other.
  for (int i = 0; i < 8; i++) {
    v8::Local<v8::Value> owner;
    v8::Local<v8::Value> value = holder;
    if (PointerOf(state.isolate, state, holder) != nullptr) {
      owner = holder->GetInternalField(kPointerOwner).As<v8::Value>();
    } else if (ReferenceOf(state.isolate, state, holder) != nullptr ||
               RecordOf(state, &value) != nullptr) {
      holder = value.As<v8::Object>();
      if (MemoryDataOf(holder)->ownsMemory) {
        return holder;
      }
      owner = holder->GetInternalField(kMemoryOwner).As<v8::Value>();
    } else if (holder->IsArrayBufferView()) {
      return holder.As<v8::ArrayBufferView>()->Buffer();
    }
    if (owner.IsEmpty() || !owner->IsObject()) {
      return holder;
    }
    holder = owner.As<v8::Object>();
  }
  return holder;
}

void SetKept(v8::Local<v8::Context> context, NativeState& state,
             v8::Local<v8::Object> root, const void* slot,
             v8::Local<v8::Value> value) {
  v8::Local<v8::Map> map = KeptMap(context, state, root);
  const v8::Local<v8::Value> key = KeyOf(state.isolate, slot);
  if (value.IsEmpty()) {
    if (!map.IsEmpty() && map->Delete(context, key).IsNothing()) {
      throw Terminated();
    }
    return;
  }
  if (map.IsEmpty()) {
    map = v8::Map::New(state.isolate);
    if (root->SetPrivate(context, state.keptKey.Get(state.isolate), map)
            .IsNothing()) {
      throw Terminated();
    }
  }
  if (map->Set(context, key, value).IsEmpty()) {
    throw Terminated();
  }
}

v8::Local<v8::Value> KeptAt(v8::Local<v8::Context> context, NativeState& state,
                            v8::Local<v8::Object> root, const void* slot) {
  const v8::Local<v8::Map> map = KeptMap(context, state, root);
  v8::Local<v8::Value> value = v8::Undefined(state.isolate);
  if (!map.IsEmpty() &&
      !map->Get(context, KeyOf(state.isolate, slot)).ToLocal(&value)) {
    throw Terminated();
  }
  return value;
}

void MoveKept(v8::Local<v8::Context> context, NativeState& state,
              v8::Local<v8::Object> from, v8::Local<v8::Object> to) {
  const v8::Local<v8::Map> map = KeptMap(context, state, from);
  if (!map.IsEmpty() &&
      to->SetPrivate(context, state.keptKey.Get(state.isolate), map)
          .IsNothing()) {
    throw Terminated();
  }
}

void HoldKept(v8::Local<v8::Context> context, NativeState& state,
              const Type& type, v8::Local<v8::Object> root,
              const void* address) {
  if (!HoldsAddress(type) || KeptMap(context, state, root).IsEmpty()) {
    return;
  }
  ForEachPointer(type, 0, [&](size_t offset) {
    (void)KeptAt(context, state, root,
                 static_cast<const char*>(address) + offset);
  });
}

void PinBuffer(v8::Local<v8::Context> context, NativeState& state,
               v8::Local<v8::Value> value) {
  if (!value->IsArrayBuffer()) {
    return;
  }
  v8::Local<v8::ArrayBuffer> buffer = value.As<v8::ArrayBuffer>();
  v8::Local<v8::Private> key = state.pinnedKey.Get(state.isolate);
  const v8::Maybe<bool> isPinned = buffer->HasPrivate(context, key);
  if (isPinned.IsNothing() ||
      (!isPinned.FromJust() && buffer->Data() != nullptr &&
       buffer
           ->SetPrivate(
               context, key,
               v8::ArrayBuffer::New(state.isolate, buffer->GetBackingStore()))
           .IsNothing())) {
    throw Terminated();
  }
}

v8::Local<v8::Value> OwnerOf(v8::Local<v8::Context> context, NativeState& state,
                             v8::Local<v8::Value> kept, const void* address) {
  if (kept.IsEmpty() || !kept->IsObject()) {
    return {};
  }
  v8::Local<v8::Object> root = RootOf(state, kept.As<v8::Object>());
  if (root->IsFunction()) {
    const CallbackFunction* function = CallbackFunctionOf(context, state, root);
    return function != nullptr && function->WithCode(address) != nullptr
               ? root.As<v8::Value>()
               : v8::Local<v8::Value>();
  }
  const void* start = nullptr;
  size_t size = 0;
  if (const PointerData* pointer = PointerOf(state.isolate, state, root)) {
    if (!pointer->isAdopted) {
      return {};
    }
    start = pointer->address;
    size = pointer->accountedBytes;
  } else if (ReferenceOf(state.isolate, state, root) != nullptr ||
             state.recordTemplate.Get(state.isolate)->HasInstance(root)) {
    const MemoryData* data = MemoryDataOf(root);
    if (!data->ownsMemory) {
      return {};
    }
    start = data->address;
    size = data->type->size;
  } else if (root->IsArrayBuffer()) {
    v8::Local<v8::Value> pinned;
    if (!root->GetPrivate(context, state.pinnedKey.Get(state.isolate))
             .ToLocal(&pinned)) {
      throw Terminated();
    }
    if (!pinned->IsArrayBuffer()) {
      return {};
    }
    start = pinned.As<v8::ArrayBuffer>()->Data();
    size = pinned.As<v8::ArrayBuffer>()->ByteLength();
  } else if (root->IsSharedArrayBuffer()) {
    start = root.As<v8::SharedArrayBuffer>()->Data();
    size = root.As<v8::SharedArrayBuffer>()->ByteLength();
  } else {
    return root;
  }
  // The end counts: C leaves a pointer there after it has read everything.
  const auto from = reinterpret_cast<uintptr_t>(start);
  const auto at = reinterpret_cast<uintptr_t>(address);
  return at >= from && at - from <= size ? root.As<v8::Value>()
                                         : v8::Local<v8::Value>();
}

void AssignMemory(v8::Local<v8::Context> context, NativeState& state,
                  v8::Local<v8::Object> root, const Type& type, void* address,
                  v8::Local<v8::Value> value) {
  if (type.kind != TypeKind::kRecord && type.kind != TypeKind::kArray) {
    MemoryKeeper keeper(context, state, root);
    WriteMemory(context, state, type, address, value, keeper);
    if (!keeper.HasKept() && HoldsAddress(type)) {
      SetKept(context, state, root, address, {});
    }
    return;
  }
  const void* source = CopySource(state, type, &value);
  if (source == nullptr) {
    // `value` may have views of the memory it replaces, as in
    // `s.inner = { ...s.inner, x: 1 }`.
    v8::Local<v8::Object> staged = NewOwningReference(context, state, type);
    void* memory = MemoryDataOf(staged)->address;
    MemoryKeeper keeper(context, state, staged);
    WriteMemory(context, state, type, memory, value, keeper);
    value = staged;
    source = memory;
  }
  std::memmove(address, source, type.size);
  CopyKept(context, state, type, root, address,
           RootOf(state, value.As<v8::Object>()), source);
}

char* MemoryKeeper::String(void* slot, size_t bytes) {
  void* memory = AllocateZeroed(bytes, 1);
  Keep(slot, NewAdoptedPointer(context_, state_, memory, bytes));
  return static_cast<char*>(memory);
}

void* MemoryKeeper::Snapshot(void* slot, const Type& type,
                             v8::Local<v8::Value> value) {
  v8::Local<v8::Object> record = NewRecord(context_, state_, type);
  void* memory = MemoryDataOf(record)->address;
  MemoryKeeper keeper(context_, state_, record);
  WriteMemory(context_, state_, type, memory, value, keeper);
  Keep(slot, record);
  return memory;
}

void* MemoryKeeper::Function(v8::Local<v8::Function>, const Signature&) {
  throw BadValue(
      "a function that native code can call later must be a "
      "FunctionReference, which JS keeps for as long as that may happen");
}

void MemoryKeeper::Keep(void* slot, v8::Local<v8::Value> value) {
  if (value->IsObject()) {
    PinBuffer(context_, state_, RootOf(state_, value.As<v8::Object>()));
  }
  if (root_.IsEmpty()) {
    root_ = v8::Object::New(state_.isolate);
  }
  SetKept(context_, state_, root_, slot, value);
  hasKept_ = true;
}

void MemoryKeeper::Copied(void* slot, const Type& type,
                          v8::Local<v8::Object> holder, const void* from) {
  if (!HoldsAddress(type)) {
    return;
  }
  if (root_.IsEmpty()) {
    root_ = v8::Object::New(state_.isolate);
  }
  CopyKept(context_, state_, type, root_, slot, RootOf(state_, holder), from);
}

}  // namespace nativescript::common::native
