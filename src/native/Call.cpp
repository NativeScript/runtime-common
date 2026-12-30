#include <array>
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
    if (bytes <= inline_.size() - used_) {
      char* result = inline_.data() + used_;
      used_ += bytes;
      return result;
    }
    return strings_.emplace_back(new char[bytes]).get();
  }

  void* Function(v8::Local<v8::Function> function,
                 const Signature& signature) override {
    CallbackFunction* temporary = NewTemporaryCallback(state_, function);
    functions_.push_back(temporary);
    return temporary->For(signature).code;
  }

 private:
  NativeState& state_;
  std::array<char, 256> inline_;
  size_t used_ = 0;
  std::vector<std::unique_ptr<char[]>> strings_;
  std::vector<CallbackFunction*> functions_;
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

    ValueSlot inlineSlots[kInlineArguments];
    void* inlinePointers[kInlineArguments];
    std::vector<ValueSlot> moreSlots;
    std::vector<void*> morePointers;
    ValueSlot* slots = inlineSlots;
    void** pointers = inlinePointers;
    if (count > kInlineArguments) {
      moreSlots.resize(count);
      morePointers.resize(count);
      slots = moreSlots.data();
      pointers = morePointers.data();
    }

    CallKeeper keeper(state);
    for (size_t i = 0; i < count; i++) {
      pointers[i] = &slots[i];
      try {
        // A missing argument reads as undefined.
        WriteValue(context, state, *types[i], &slots[i],
                   info[static_cast<int>(i)], keeper);
      } catch (const BadValue& error) {
        throw BadValue(
            (function.name.empty() ? "a C function" : function.name) +
                ": argument " + std::to_string(i + 1) + ": " + error.what(),
            error.type());
      }
    }

    ValueSlot result{};
    {
      CallFrame frame(&state);
      ffi_call(function.interface.cif(), FFI_FN(function.address), &result,
               pointers);
      if (frame.Rethrow(isolate)) {
        return;
      }
    }
    if (function.signature.result->kind != TypeKind::kVoid) {
      info.GetReturnValue().Set(
          ReadValue(context, state, *function.signature.result, &result));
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

}  // namespace nativescript::common::native
