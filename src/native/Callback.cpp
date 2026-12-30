#include <algorithm>
#include <cstring>

#include "native/NativeState.h"
#include "ns/Loop.h"
#include "ns/Platform.h"
#include "ns/RuntimeAccess.h"
#include "ns/V8Helpers.h"
#include "ns/loader/GraphLoad.h"

namespace nativescript::common::native {

namespace {

constexpr size_t kRetiredCallbacks = 256;

// libffi wants an integer narrower than a register as a whole one.
void StoreResult(const Type& type, const ValueSlot& value, void* result) {
  ffi_arg widened = 0;
  switch (type.kind) {
    case TypeKind::kInt8:
    case TypeKind::kInt16:
    case TypeKind::kInt32: {
      ffi_sarg extended = 0;
      std::memcpy(&extended, &value, type.size);
      const auto shift = static_cast<int>((sizeof(extended) - type.size) * 8);
      // Unsigned, because shifting into the sign bit is.
      extended = static_cast<ffi_sarg>(static_cast<ffi_arg>(extended) << shift);
      extended >>= shift;
      std::memcpy(result, &extended, sizeof(extended));
      return;
    }
    case TypeKind::kBool:
    case TypeKind::kUint8:
    case TypeKind::kUint16:
    case TypeKind::kUnichar:
    case TypeKind::kUint32:
      std::memcpy(&widened, &value, type.size);
      std::memcpy(result, &widened, sizeof(widened));
      return;
    case TypeKind::kInt64:
    case TypeKind::kUint64:
    case TypeKind::kDouble:
      std::memcpy(result, &value, 8);
      return;
    case TypeKind::kFloat:
      std::memcpy(result, &value, 4);
      return;
    default:
      std::memcpy(result, &value, sizeof(void*));
      return;
  }
}

void Throw(const v8::FunctionCallbackInfo<v8::Value>& info) {
  info.GetIsolate()->ThrowException(info.Data());
}

// Throws `error` out of a JS call, which is what makes V8 tell the runtime
// about it: with no JS on the stack, an exception thrown through the API is
// only pending.
void ThrowFromJs(v8::Local<v8::Context> context, v8::Isolate* isolate,
                 v8::Local<v8::Value> error) {
  v8::Local<v8::Function> thrower;
  if (!error.IsEmpty() &&
      v8::Function::New(context, Throw, error).ToLocal(&thrower)) {
    (void)thrower->Call(isolate, context, v8::Undefined(isolate), 0, nullptr);
  }
}

// Makes the callback's own JS run outside the call that led to it: what throws
// there has its own frames.
class OutOfFrame {
 public:
  explicit OutOfFrame(NativeState& state) : state_(state), frame_(state.frame) {
    state.frame = nullptr;
  }
  ~OutOfFrame() { state_.frame = frame_; }

 private:
  NativeState& state_;
  CallFrame* const frame_;
};

// Where the JS function keeps what a callback's last result points at (see
// SetKept). Two callbacks of one function have a result each. The numbers of
// temporary ones are used again, so a function doesn't gather results.
const void* ResultSlot(const Callback& callback) {
  const uintptr_t number = callback.function->temporaryNumber;
  return number != 0 ? reinterpret_cast<const void*>(number) : &callback;
}

// Calls the JS function. The isolate is locked and entered by this thread.
void Run(Callback& callback, void** arguments, void* result) {
  // Read again: it may have been closed since the call was posted.
  if (callback.isClosed) {
    platform::Log(
        "ns:interop: dropped a native call to a JS function that is gone. A "
        "plain function lasts for one call; for later calls pass a "
        "FunctionReference, and keep a reference to it");
    return;
  }
  v8::Isolate* isolate = callback.isolate;
  NativeState& state = *callback.state;
  CallFrame* frame = state.frame;
  if (frame != nullptr && frame->HasThrown()) {
    return;
  }
  // The function may be collected, and the callback retired, before this
  // returns.
  const std::shared_ptr<Callback> keep = callback.shared_from_this();
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> context = platform::MainContext(isolate);
  v8::Local<v8::Function> function = callback.function->function.Get(isolate);
  const void* resultSlot = ResultSlot(callback);
  if (context.IsEmpty() || function.IsEmpty()) {
    return;
  }
  v8::Context::Scope contextScope(context);
  v8::TryCatch tc(isolate);
  tc.SetVerbose(frame == nullptr);
  {
    const OutOfFrame outOfFrame(state);
    try {
      const Signature& signature = callback.signature;
      v8::LocalVector<v8::Value> values(isolate);
      values.reserve(signature.parameters.size());
      for (size_t i = 0; i < signature.parameters.size(); i++) {
        values.push_back(
            ReadValue(context, state, *signature.parameters[i], arguments[i]));
      }
      v8::Local<v8::Value> returned;
      if (function
              ->Call(isolate, context, v8::Undefined(isolate),
                     static_cast<int>(values.size()), values.data())
              .ToLocal(&returned) &&
          !callback.returnsVoid) {
        // Native code may use what the result points at until the next call.
        MemoryKeeper keeper(context, state);
        const Type& type = *signature.result;
        if (type.kind == TypeKind::kRecord) {
          std::vector<uint64_t> record(type.size / sizeof(uint64_t) + 1);
          WriteValue(context, state, type, record.data(), returned, keeper);
          std::memcpy(result, record.data(), type.size);
        } else {
          ValueSlot slot{};
          WriteValue(context, state, type, &slot, returned, keeper);
          StoreResult(type, slot, result);
        }
        if (!keeper.root().IsEmpty()) {
          SetKept(context, state, function, resultSlot, keeper.root());
        }
      }
    } catch (const BadValue& error) {
      ThrowFromJs(context, isolate,
                  JsError(std::string("the result of a function called by "
                                      "native code: ") +
                              error.what(),
                          error.type())
                      .ToV8(isolate));
    } catch (const JsError& error) {
      ThrowFromJs(context, isolate, error.ToV8(isolate));
    } catch (const Terminated&) {
      // V8 knows.
    }
  }
  if (frame != nullptr &&
      (tc.HasCaught() || isolate->IsExecutionTerminating())) {
    frame->Record(isolate, tc);
  }
}

// Every closure's entry point, on whichever thread native code calls it.
void Invoke(ffi_cif* cif, void* result, void** arguments, void* data) {
  Callback& callback = *static_cast<Callback*>(data);
  if (!callback.returnsVoid) {
    // libffi widens a scalar. For a struct this can be the caller's own memory,
    // of just its size.
    std::memset(result, 0,
                cif->rtype->type == FFI_TYPE_STRUCT
                    ? cif->rtype->size
                    : std::max(cif->rtype->size, sizeof(ffi_arg)));
  }
  try {
    v8::Isolate* isolate = callback.isolate;
    // The isolate this thread is in is certainly alive.
    if (callback.isClosed || (v8::Isolate::TryGetCurrent() == isolate &&
                              v8::Locker::IsLocked(isolate))) {
      Run(callback, arguments, result);
      return;
    }
    if (std::shared_ptr<Loop> loop = platform::LoopFor(isolate);
        loop != nullptr && loop->IsOnHomeThread()) {
      if (!callback.liveness->IsAlive()) {
        return;
      }
      v8::Locker locker(isolate);
      v8::Isolate::Scope isolateScope(isolate);
      Run(callback, arguments, result);
      return;
    }
    if (!callback.returnsVoid) {
      platform::Log(
          "ns:interop: native code called a JS function that returns a value "
          "on a thread that does not run the runtime; it got 0. Only a "
          "function without a result can be called from another thread.");
      return;
    }
    // Pointers among the arguments are copied as they are: what they point at
    // may be gone by the time the function runs.
    std::vector<uint64_t> words(callback.interface.ArgumentWords());
    for (unsigned int i = 0; i < cif->nargs; i++) {
      std::memcpy(&words[callback.interface.ArgumentWord(i)], arguments[i],
                  cif->arg_types[i]->size);
    }
    callback.liveness->Post([callback = callback.shared_from_this(),
                             words = std::move(words)]() mutable {
      std::vector<void*> pointers;
      for (size_t i = 0; i < callback->signature.parameters.size(); i++) {
        pointers.push_back(&words[callback->interface.ArgumentWord(i)]);
      }
      Run(*callback, pointers.data(), nullptr);
    });
  } catch (const std::exception& error) {
    platform::Log(std::string("ns:interop: a native call to a JS function "
                              "failed: ") +
                  error.what());
  }
}

void OnFunctionCollected(const v8::WeakCallbackInfo<CallbackFunction>& info) {
  RetireCallbacks(info.GetParameter());
}

void Construct(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  Guarded(isolate, [&] {
    if (!info.IsConstructCall()) {
      throw BadValue("FunctionReference is a constructor: call it with 'new'");
    }
    if (!info[0]->IsFunction()) {
      throw BadValue("FunctionReference: expected a function, got " +
                     Describe(isolate, info[0]));
    }
    NativeState& state = RequireState(isolate);
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    auto function = info[0].As<v8::Function>();
    if (CallbackFunctionOf(context, state, function) == nullptr &&
        NativeFunctionOf(context, state, function) == nullptr) {
      auto data = std::make_unique<CallbackFunction>();
      data->state = &state;
      if (function
              ->SetPrivate(
                  context, state.callbackFunctionKey.Get(isolate),
                  v8::External::New(isolate, data.get(),
                                    v8::kExternalPointerTypeTagDefault))
              .IsNothing()) {
        throw Terminated();
      }
      data->function.Reset(isolate, function);
      data->function.SetWeak(data.get(), OnFunctionCollected,
                             v8::WeakCallbackType::kParameter);
      state.callbackFunctions.insert(data.release());
    }
    info.GetReturnValue().Set(function);
  });
}

}  // namespace

Callback::Callback(NativeState* state, CallbackFunction* function,
                   const Signature& signature)
    : isolate(state->isolate),
      liveness(loader::LivenessFor(state->isolate)),
      state(state),
      function(function),
      signature(signature),
      returnsVoid(signature.result->kind == TypeKind::kVoid),
      interface(signature) {
  closure =
      static_cast<ffi_closure*>(ffi_closure_alloc(sizeof(ffi_closure), &code));
  if (closure == nullptr) {
    throw std::runtime_error("no memory for a function pointer");
  }
  if (ffi_prep_closure_loc(closure, interface.cif(), Invoke, this, code) !=
      FFI_OK) {
    ffi_closure_free(closure);
    throw std::runtime_error("libffi cannot make a function pointer");
  }
}

Callback::~Callback() { ffi_closure_free(closure); }

Callback& CallbackFunction::For(const Signature& signature) {
  for (const std::shared_ptr<Callback>& callback : callbacks) {
    if (IsSameSignature(callback->signature, signature)) {
      return *callback;
    }
  }
  return *callbacks.emplace_back(
      std::make_shared<Callback>(state, this, signature));
}

const Callback* CallbackFunction::WithCode(const void* code) const {
  for (const std::shared_ptr<Callback>& callback : callbacks) {
    if (callback->code == code) {
      return callback.get();
    }
  }
  return nullptr;
}

v8::Local<v8::Function> MakeFunctionReferenceConstructor(
    v8::Local<v8::Context> context) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::FunctionTemplate> result =
      v8::FunctionTemplate::New(isolate, Construct);
  result->SetClassName(ToV8String(isolate, "FunctionReference"));
  v8::Local<v8::Function> function;
  if (!result->GetFunction(context).ToLocal(&function)) {
    throw Terminated();
  }
  return function;
}

CallbackFunction* CallbackFunctionOf(v8::Local<v8::Context> context,
                                     NativeState& state,
                                     v8::Local<v8::Value> value) {
  if (!value->IsFunction()) {
    return nullptr;
  }
  v8::Local<v8::Value> data;
  if (!value.As<v8::Object>()
           ->GetPrivate(context, state.callbackFunctionKey.Get(state.isolate))
           .ToLocal(&data) ||
      !data->IsExternal()) {
    return nullptr;
  }
  return static_cast<CallbackFunction*>(
      data.As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault));
}

CallbackFunction* NewTemporaryCallback(NativeState& state,
                                       v8::Local<v8::Function> function) {
  auto* data = new CallbackFunction;
  data->state = &state;
  data->function.Reset(state.isolate, function);
  // Native calls nest, so the last one made is the first one retired.
  data->temporaryNumber = ++state.temporaryCallbacks;
  state.callbackFunctions.insert(data);
  return data;
}

void RetireCallbacks(CallbackFunction* function) {
  NativeState& state = *function->state;
  if (function->temporaryNumber != 0) {
    state.temporaryCallbacks--;
  }
  function->function.Reset();
  for (std::shared_ptr<Callback>& callback : function->callbacks) {
    callback->isClosed = true;
    state.retiredCallbacks.push_back(std::move(callback));
  }
  while (state.retiredCallbacks.size() > kRetiredCallbacks) {
    state.retiredCallbacks.pop_front();
  }
  state.callbackFunctions.erase(function);
  delete function;
}

void ReleaseCallbacks(NativeState& state) {
  for (CallbackFunction* function : state.callbackFunctions) {
    function->function.Reset();
    for (std::shared_ptr<Callback>& callback : function->callbacks) {
      callback->isClosed = true;
      // Leaked: JS never let go of this one, so native code may still call it
      // at any time, on any thread.
      new std::shared_ptr<Callback>(std::move(callback));
    }
    delete function;
  }
  state.callbackFunctions.clear();
  state.retiredCallbacks.clear();
}

}  // namespace nativescript::common::native
