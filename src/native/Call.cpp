#include <array>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <vector>

#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

namespace {

// What one call's arguments point at.
class CallKeeper final : public Keeper {
 public:
  explicit CallKeeper(NativeState& state) : state_(state) {}
  ~CallKeeper() {
    for (CallbackFunction* function : functions_) {
      RetireCallbacks(function);
    }
  }

  char* String(void*, size_t bytes) override {
    return static_cast<char*>(Allocate(bytes, 1));
  }

  void* Snapshot(void*, const Type& type, v8::Local<v8::Value> value) override {
    void* memory = Allocate(type.size, type.alignment);
    WriteMemory(v8::Isolate::GetCurrent()->GetCurrentContext(), state_, type,
                memory, value, *this);
    return memory;
  }

  void* Function(v8::Local<v8::Function> function,
                 const Signature& signature) override {
    CallbackFunction* temporary = NewTemporaryCallback(state_, function);
    functions_.push_back(temporary);
    return temporary->For(signature).code;
  }

  // Its handle keeps `value`, but JS that runs before the native code is done
  // can transfer a buffer.
  void Keep(void*, v8::Local<v8::Value> value) override {
    if (value->IsArrayBufferView()) {
      value = value.As<v8::ArrayBufferView>()->Buffer();
    }
    if (!value->IsArrayBuffer()) {
      return;
    }
    std::shared_ptr<v8::BackingStore> store =
        value.As<v8::ArrayBuffer>()->GetBackingStore();
    if (buffer_ == nullptr) {
      buffer_ = std::move(store);
    } else {
      moreBuffers_.push_back(std::move(store));
    }
  }

  void Copied(void*, const Type& type, v8::Local<v8::Object> holder,
              const void* from) override {
    HoldKept(v8::Isolate::GetCurrent()->GetCurrentContext(), state_, type,
             RootOf(state_, holder), from);
  }

 private:
  struct Free {
    void operator()(void* memory) const { std::free(memory); }
  };

  void* Allocate(size_t size, size_t alignment) {
    const size_t start = (used_ + alignment - 1) / alignment * alignment;
    if (alignment <= alignof(std::max_align_t) && start <= inline_.size() &&
        size <= inline_.size() - start) {
      used_ = start + size;
      return inline_.data() + start;
    }
    return more_.emplace_back(AllocateZeroed(size, alignment)).get();
  }

  NativeState& state_;
  alignas(std::max_align_t) std::array<char, 256> inline_;
  size_t used_ = 0;
  std::vector<std::unique_ptr<void, Free>> more_;
  std::vector<CallbackFunction*> functions_;
  std::shared_ptr<v8::BackingStore> buffer_;
  std::vector<std::shared_ptr<v8::BackingStore>> moreBuffers_;
};

constexpr size_t kInlineArguments = 16;

void Call(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  auto& function =
      *static_cast<NativeFunction*>(info.Data().As<v8::External>()->Value(
          v8::kExternalPointerTypeTagDefault));
  Guarded(isolate, [&] {
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    NativeState& state = *function.state;
    const std::vector<const Type*>& types = function.signature.parameters;
    const size_t count = types.size();

    uint64_t inlineWords[kInlineArguments];
    void* inlinePointers[kInlineArguments];
    std::vector<uint64_t> moreWords;
    std::vector<void*> morePointers;
    uint64_t* words = inlineWords;
    void** pointers = inlinePointers;
    if (function.interface.ArgumentWords() > kInlineArguments) {
      moreWords.resize(function.interface.ArgumentWords());
      words = moreWords.data();
    }
    if (count > kInlineArguments) {
      morePointers.resize(count);
      pointers = morePointers.data();
    }

    CallKeeper keeper(state);
    for (size_t i = 0; i < count; i++) {
      pointers[i] = words + function.interface.ArgumentWord(i);
      try {
        // A missing argument reads as undefined.
        WriteValue(context, state, *types[i], pointers[i],
                   info[static_cast<int>(i)], keeper);
      } catch (const BadValue& error) {
        throw BadValue(
            (function.name.empty() ? "a C function" : function.name) +
                ": argument " + std::to_string(i + 1) + ": " + error.what(),
            error.type());
      }
    }

    const Type& resultType = *function.signature.result;
    ValueSlot slot{};
    void* result = &slot;
    v8::Local<v8::Object> record;
    if (resultType.kind == TypeKind::kRecord) {
      record = NewRecord(context, state, resultType);
      result = MemoryDataOf(record)->address;
    }
    {
      CallFrame frame(&state);
      ffi_call(function.interface.cif(), FFI_FN(function.address), result,
               pointers);
      if (frame.Rethrow(isolate)) {
        return;
      }
    }
    if (!record.IsEmpty()) {
      info.GetReturnValue().Set(record);
    } else if (resultType.kind != TypeKind::kVoid) {
      info.GetReturnValue().Set(ReadValue(context, state, resultType, result));
    }
  });
}

}  // namespace

CallFrame::CallFrame(NativeState* state)
    : state_(state), previous_(state->frame) {
  state->frame = this;
}

CallFrame::~CallFrame() { state_->frame = previous_; }

void CallFrame::Record(v8::Isolate* isolate, const v8::TryCatch& tc) {
  if (tc.HasTerminated() || !tc.CanContinue()) {
    isTerminated_ = true;
  } else {
    exception_.Reset(isolate, tc.Exception());
  }
}

bool CallFrame::Rethrow(v8::Isolate* isolate) {
  if (isTerminated_) {
    // V8 drops a termination when the outermost JS call it interrupted
    // returns; the JS under this frame has to stop too.
    if (!isolate->IsExecutionTerminating()) {
      isolate->TerminateExecution();
    }
    return true;
  }
  if (exception_.IsEmpty()) {
    return false;
  }
  isolate->ThrowException(exception_.Get(isolate));
  return true;
}

v8::Local<v8::Function> NewNativeFunction(v8::Local<v8::Context> context,
                                          NativeState& state, void* address,
                                          const Signature& signature,
                                          std::string_view name) {
  v8::Isolate* isolate = state.isolate;
  std::unique_ptr<NativeFunction>& native =
      state.functions[{address, &signature}];
  if (native == nullptr) {
    try {
      native = std::make_unique<NativeFunction>(&state, address, signature,
                                                std::string(name));
    } catch (...) {
      state.functions.erase({address, &signature});
      throw;
    }
  } else if (!native->function.IsEmpty()) {
    return native->function.Get(isolate);
  }
  v8::Local<v8::External> data = v8::External::New(
      isolate, native.get(), v8::kExternalPointerTypeTagDefault);
  v8::Local<v8::Function> function;
  if (!v8::Function::New(context, Call, data,
                         static_cast<int>(signature.parameters.size()),
                         v8::ConstructorBehavior::kThrow)
           .ToLocal(&function) ||
      function->SetPrivate(context, state.nativeFunctionKey.Get(isolate), data)
          .IsNothing()) {
    throw Terminated();
  }
  function->SetName(ToV8String(isolate, name));
  native->function.Reset(isolate, function);
  native->function.SetWeak();
  return function;
}

NativeFunction* NativeFunctionOf(v8::Local<v8::Context> context,
                                 NativeState& state,
                                 v8::Local<v8::Value> value) {
  if (!value->IsFunction()) {
    return nullptr;
  }
  v8::Local<v8::Value> data;
  if (!value.As<v8::Object>()
           ->GetPrivate(context, state.nativeFunctionKey.Get(state.isolate))
           .ToLocal(&data) ||
      !data->IsExternal()) {
    return nullptr;
  }
  return static_cast<NativeFunction*>(
      data.As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault));
}

v8::Local<v8::Value> CodeOwnerOf(v8::Local<v8::Context> context,
                                 NativeState& state,
                                 v8::Local<v8::Value> value) {
  v8::Local<v8::Value> owner =
      KeptAt(context, state, value.As<v8::Object>(),
             NativeFunctionOf(context, state, value)->address);
  return owner->IsUndefined() ? v8::Local<v8::Value>() : owner;
}

}  // namespace nativescript::common::native
