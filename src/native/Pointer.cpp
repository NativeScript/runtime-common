#include <v8-external-memory-accounter.h>

#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

using Info = v8::FunctionCallbackInfo<v8::Value>;

PointerData* DataOf(v8::Local<v8::Object> object) {
  return static_cast<PointerData*>(object->GetAlignedPointerFromInternalField(
      kPointerData, v8::kEmbedderDataTypeTagDefault));
}

// Second pass: V8 may be called again.
void OnPointerFreed(const v8::WeakCallbackInfo<PointerData>& info) {
  PointerData* data = info.GetParameter();
  v8::ExternalMemoryAccounter().Decrease(info.GetIsolate(),
                                         data->accountedBytes);
  delete data;
}

void OnPointerCollected(const v8::WeakCallbackInfo<PointerData>& info) {
  PointerData* data = info.GetParameter();
  data->object.Reset();
  data->state->pointers.erase(data->address);
  if (data->isAdopted) {
    std::free(data->address);
  }
  if (data->accountedBytes > 0) {
    info.SetSecondPassCallback(OnPointerFreed);
  } else {
    delete data;
  }
}

void Initialize(v8::Isolate* isolate, NativeState& state,
                v8::Local<v8::Object> object, void* address) {
  auto* data = new PointerData{&state, address};
  object->SetAlignedPointerInInternalField(kPointerData, data,
                                           v8::kEmbedderDataTypeTagDefault);
  data->object.Reset(isolate, object);
  data->object.SetWeak(data, OnPointerCollected,
                       v8::WeakCallbackType::kParameter);
  state.pointers.emplace(address, data);
}

// `value` as an address: a number wraps like a C cast from a signed or an
// unsigned integer of a pointer's size.
void* ToAddress(v8::Local<v8::Value> value) {
  uint64_t bits;
  if (value->IsBigInt()) {
    bits = value.As<v8::BigInt>()->Uint64Value();
  } else {
    double number;
    if (value->IsNumber()) {
      number = value.As<v8::Number>()->Value();
    } else if (value->IsNumberObject()) {
      number = value.As<v8::NumberObject>()->ValueOf();
    } else {
      throw BadValue("Pointer: expected an address as a number or a bigint");
    }
    // 2^64 itself is what toNumber() makes of the highest addresses.
    if (!(number >= -0x1p63 && number <= 0x1p64)) {
      throw BadValue("Pointer: not an address", JsErrorType::kRangeError);
    }
    if (number >= 0x1p64) {
      bits = UINT64_MAX;
    } else {
      bits = number < 0 ? static_cast<uint64_t>(static_cast<int64_t>(number))
                        : static_cast<uint64_t>(number);
    }
  }
  return reinterpret_cast<void*>(static_cast<uintptr_t>(bits));
}

void Construct(const Info& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    if (!info.IsConstructCall()) {
      throw BadValue("Pointer is a constructor: call it with 'new'");
    }
    NativeState& state = RequireState(isolate);
    void* address = info[0]->IsUndefined() ? nullptr : ToAddress(info[0]);
    auto it = state.pointers.find(address);
    if (it != state.pointers.end()) {
      info.GetReturnValue().Set(it->second->object.Get(isolate));
      return;
    }
    Initialize(isolate, state, info.This(), address);
  });
}

// `This` is always a Pointer in the methods below: their templates carry a
// signature.

void Move(const Info& info, int direction) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    if (!info[0]->IsNumber()) {
      throw BadValue("Pointer: expected an offset as a number");
    }
    const double offset = std::trunc(info[0].As<v8::Number>()->Value());
    if (!(std::fabs(offset) <= 0x1p53)) {
      throw BadValue("Pointer: not an offset", JsErrorType::kRangeError);
    }
    const PointerData* data = DataOf(info.This());
    const uintptr_t moved =
        reinterpret_cast<uintptr_t>(data->address) +
        static_cast<uintptr_t>(static_cast<int64_t>(offset) * direction);
    v8::Local<v8::Value> owner =
        data->isAdopted
            ? info.This().As<v8::Value>()
            : info.This()->GetInternalField(kPointerOwner).As<v8::Value>();
    info.GetReturnValue().Set(
        NewPointer(isolate->GetCurrentContext(), *data->state,
                   reinterpret_cast<void*>(moved), owner));
  });
}

void Add(const Info& info) { Move(info, 1); }
void Subtract(const Info& info) { Move(info, -1); }

uintptr_t AddressOf(const Info& info) {
  return reinterpret_cast<uintptr_t>(DataOf(info.This())->address);
}

void ToNumber(const Info& info) {
  info.GetReturnValue().Set(static_cast<double>(AddressOf(info)));
}

void ToBigInt(const Info& info) {
  info.GetReturnValue().Set(
      v8::BigInt::NewFromUnsigned(info.GetIsolate(), AddressOf(info)));
}

template <typename Value>
void ReturnFormatted(const Info& info, const char* format, Value value) {
  char buffer[48];
  std::snprintf(buffer, sizeof(buffer), format, value);
  info.GetReturnValue().Set(ToV8String(info.GetIsolate(), buffer));
}

void ToHexString(const Info& info) {
  ReturnFormatted(info, "0x%" PRIxPTR, AddressOf(info));
}

// Signed, as on iOS, so that Number(...) and back gives the same pointer.
void ToDecimalString(const Info& info) {
  ReturnFormatted(info, "%" PRIdPTR, static_cast<intptr_t>(AddressOf(info)));
}

void ToString(const Info& info) {
  ReturnFormatted(info, "<Pointer: 0x%" PRIxPTR ">", AddressOf(info));
}

}  // namespace

v8::Local<v8::FunctionTemplate> MakePointerTemplate(v8::Isolate* isolate) {
  v8::Local<v8::FunctionTemplate> result =
      v8::FunctionTemplate::New(isolate, Construct);
  result->SetClassName(ToV8String(isolate, "Pointer"));
  result->InstanceTemplate()->SetInternalFieldCount(kPointerFields);
  const struct {
    const char* name;
    v8::FunctionCallback callback;
    int length;
  } methods[] = {
      {"add", Add, 1},
      {"subtract", Subtract, 1},
      {"toNumber", ToNumber, 0},
      {"toBigInt", ToBigInt, 0},
      {"toHexString", ToHexString, 0},
      {"toDecimalString", ToDecimalString, 0},
      {"toString", ToString, 0},
  };
  v8::Local<v8::Signature> signature = v8::Signature::New(isolate, result);
  for (const auto& method : methods) {
    result->PrototypeTemplate()->Set(
        ToV8String(isolate, method.name),
        v8::FunctionTemplate::New(
            isolate, method.callback, v8::Local<v8::Value>(), signature,
            method.length, v8::ConstructorBehavior::kThrow),
        v8::DontEnum);
  }
  return result;
}

v8::Local<v8::Object> NewPointer(v8::Local<v8::Context> context,
                                 NativeState& state, void* address,
                                 v8::Local<v8::Value> owner) {
  v8::Isolate* isolate = state.isolate;
  v8::Local<v8::Object> object;
  auto it = state.pointers.find(address);
  if (it != state.pointers.end()) {
    object = it->second->object.Get(isolate);
  } else {
    if (!state.pointerTemplate.Get(isolate)
             ->InstanceTemplate()
             ->NewInstance(context)
             .ToLocal(&object)) {
      throw Terminated();
    }
    Initialize(isolate, state, object, address);
  }
  // An adopted pointer needs no owner, and giving it one could make a cycle
  // that reads as two owners.
  if (!owner.IsEmpty() && !owner->IsUndefined() && owner != object &&
      !DataOf(object)->isAdopted &&
      object->GetInternalField(kPointerOwner).As<v8::Value>()->IsUndefined()) {
    object->SetInternalField(kPointerOwner, owner);
  }
  return object;
}

v8::Local<v8::Object> NewAdoptedPointer(v8::Local<v8::Context> context,
                                        NativeState& state, void* address,
                                        size_t bytes) {
  // An object for this address may exist already, from before the memory was
  // allocated.
  v8::Local<v8::Object> object = NewPointer(context, state, address);
  PointerData* data = DataOf(object);
  data->isAdopted = true;
  data->accountedBytes = bytes;
  object->SetInternalField(kPointerOwner, v8::Undefined(state.isolate));
  if (bytes > 0) {
    v8::ExternalMemoryAccounter().Increase(state.isolate, bytes);
  }
  return object;
}

PointerData* PointerOf(v8::Isolate* isolate, NativeState& state,
                       v8::Local<v8::Value> value) {
  return state.pointerTemplate.Get(isolate)->HasInstance(value)
             ? DataOf(value.As<v8::Object>())
             : nullptr;
}

void ReleasePointers(NativeState& state) {
  for (auto& [address, data] : state.pointers) {
    data->object.Reset();
    if (data->isAdopted) {
      std::free(address);
    }
    if (data->accountedBytes > 0) {
      v8::ExternalMemoryAccounter().Decrease(state.isolate,
                                             data->accountedBytes);
    }
    delete data;
  }
  state.pointers.clear();
}

}  // namespace nativescript::common::native
