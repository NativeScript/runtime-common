#ifndef NATIVESCRIPT_COMMON_SRC_NATIVE_NATIVE_STATE_H_
#define NATIVESCRIPT_COMMON_SRC_NATIVE_NATIVE_STATE_H_

#include <ffi.h>
#include <v8.h>

#include <atomic>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "native/CallInterface.h"
#include "ns/JsError.h"
#include "ns/RuntimeLiveness.h"
#include "ns/native/Library.h"
#include "ns/native/Types.h"

// The call core's per-isolate state and the pieces its files share. Everything
// here is for the isolate's thread unless noted.
namespace nativescript::common::native {

struct NativeState;

// A JS value that does not fit the native type it is meant for. Its message
// completes "<where>: ".
class BadValue : public std::exception {
 public:
  explicit BadValue(std::string message,
                    JsErrorType type = JsErrorType::kTypeError)
      : message_(std::move(message)), type_(type) {}
  const char* what() const noexcept override { return message_.c_str(); }
  JsErrorType type() const { return type_; }

 private:
  std::string message_;
  JsErrorType type_;
};

// Runs `body` as the whole of a V8 callback: a C++ exception becomes a JS
// throw at this frame and never unwinds through V8's.
template <typename Body>
void Guarded(v8::Isolate* isolate, Body body) {
  try {
    body();
  } catch (const BadValue& error) {
    JsError(error.what(), error.type()).ThrowToV8(isolate);
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  } catch (const Terminated& terminated) {
    terminated.ThrowToV8(isolate);
  } catch (const std::exception& error) {
    JsError(error.what()).ThrowToV8(isolate);
  }
}

// Objects are recognized by the template that made them, never by their number
// of internal fields: the including runtime has objects of its own with any
// number but these.
enum PointerField {
  kPointerData,
  // What owns the memory the pointer points into: the adopted pointer it was
  // derived from, a reference, or an ArrayBuffer. Undefined for memory of
  // native code.
  kPointerOwner,
  kPointerFields,
};

struct PointerData {
  NativeState* state;
  void* address;
  // Frees `address` when the object is collected.
  bool isAdopted = false;
  size_t accountedBytes = 0;
  v8::Global<v8::Object> object;
};

// Reference and struct objects are both a view of a value in memory.
enum MemoryField {
  kMemoryData,
  // What keeps the memory when the object does not own it; undefined when that
  // is memory of native code. The value of a reference without a type.
  kMemoryOwner,
  kReferenceFields,
  // An object with a struct's views of the structs and arrays in it, by field;
  // undefined until there is one.
  kRecordViews = kReferenceFields,
  // Not used. Android's Java wrappers are the objects with three fields.
  kRecordReserved,
  kRecordFields,
};

struct MemoryData {
  NativeState* state;
  // Null until a reference is typed.
  const Type* type = nullptr;
  void* address = nullptr;
  bool ownsMemory = false;
  // How many values there are, for a view of an array in a struct. 0 when that
  // is not known.
  uint32_t length = 0;
  v8::Global<v8::Object> object;
};

// What JS sees of a struct or union.
struct RecordClass {
  v8::Global<v8::FunctionTemplate> constructorTemplate;
  v8::Global<v8::Function> constructor;
};

struct NativeFunction {
  NativeFunction(NativeState* state, void* address, const Signature& signature,
                 std::string name)
      : state(state),
        address(address),
        signature(signature),
        name(std::move(name)),
        interface(signature) {}

  NativeState* const state;
  void* const address;
  const Signature& signature;
  const std::string name;
  CallInterface interface;
  // The JS function, while there is one.
  v8::Global<v8::Function> function;
};

struct CallbackFunction;

// A JS function as a C function pointer of one signature. Native code may call
// it on any thread, and keep calling it after JS let go of it or the runtime
// is gone, so nothing here belongs to V8 and `function` is only read after
// `isClosed`.
struct Callback : std::enable_shared_from_this<Callback> {
  Callback(NativeState* state, CallbackFunction* function,
           const Signature& signature);
  ~Callback();

  std::atomic<bool> isClosed{false};
  v8::Isolate* const isolate;
  const std::shared_ptr<RuntimeLiveness> liveness;
  NativeState* const state;
  CallbackFunction* const function;
  const Signature& signature;
  const bool returnsVoid;
  CallInterface interface;
  ffi_closure* closure = nullptr;
  void* code = nullptr;
};

// A JS function native code can call, with one callback per signature it was
// passed as.
struct CallbackFunction {
  NativeState* state;
  // Weak for a FunctionReference, strong for a function passed for the length
  // of one call.
  v8::Global<v8::Function> function;
  std::vector<std::shared_ptr<Callback>> callbacks;
  // Not 0 for a function passed for the length of one call: no two of those
  // that exist at the same time have the same.
  uintptr_t temporaryNumber = 0;

  Callback& For(const Signature& signature);
  // Null when `code` is none of its callbacks'.
  const Callback* WithCode(const void* code) const;
};

// One call from JS into native code. An exception a callback throws during it
// waits here until native code returns.
class CallFrame {
 public:
  explicit CallFrame(NativeState* state);
  ~CallFrame();
  CallFrame(const CallFrame&) = delete;
  CallFrame& operator=(const CallFrame&) = delete;

  bool HasThrown() const { return isTerminated_ || !exception_.IsEmpty(); }
  void Record(v8::Isolate* isolate, const v8::TryCatch& tc);
  // Throws what was recorded into the isolate. False when there was nothing.
  bool Rethrow(v8::Isolate* isolate);

 private:
  NativeState* const state_;
  CallFrame* const previous_;
  v8::Global<v8::Value> exception_;
  bool isTerminated_ = false;
};

struct NativeState {
  NativeState();
  ~NativeState();
  NativeState(const NativeState&) = delete;
  NativeState& operator=(const NativeState&) = delete;

  v8::Isolate* isolate = nullptr;

  // First, so that they go last: everything below points at their types.
  std::unordered_map<std::string, std::unique_ptr<Library>> libraries;

  v8::Global<v8::FunctionTemplate> pointerTemplate;
  v8::Global<v8::FunctionTemplate> referenceTemplate;
  // What every struct's constructor inherits from.
  v8::Global<v8::FunctionTemplate> recordTemplate;
  v8::Global<v8::FunctionTemplate> typeTemplate;
  v8::Global<v8::Function> functionReferenceConstructor;
  // On a JS function: its NativeFunction, and its CallbackFunction.
  v8::Global<v8::Private> nativeFunctionKey;
  v8::Global<v8::Private> callbackFunctionKey;
  // On a struct's constructor: its Type.
  v8::Global<v8::Private> recordTypeKey;
  // On the object that memory belongs to: see SetKept.
  v8::Global<v8::Private> keptKey;
  // On an ArrayBuffer: see PinBuffer.
  v8::Global<v8::Private> pinnedKey;

  // The root (see SetKept) of every library's variables.
  v8::Global<v8::Object> variablesRoot;

  // Pointers are interned: the live object of an address.
  std::unordered_map<void*, PointerData*> pointers;
  std::unordered_set<MemoryData*> memories;
  std::unordered_map<const Record*, RecordClass> recordClasses;

  std::unordered_set<CallbackFunction*> callbackFunctions;
  // Those of NewTemporaryCallback among them.
  uintptr_t temporaryCallbacks = 0;
  // Callbacks whose function is gone, oldest first. C has no way to say that
  // it is done with one, so they outlive it for a while and answer a late call
  // with a log line.
  std::deque<std::shared_ptr<Callback>> retiredCallbacks;
  CallFrame* frame = nullptr;

  // Never shrinks: one per function pointer and signature JS has seen.
  std::map<std::pair<void*, const Signature*>, std::unique_ptr<NativeFunction>>
      functions;
};

// Null once the runtime has closed its state. Creates the templates.
NativeState* StateFor(v8::Isolate* isolate);
// Throws instead of returning null.
NativeState& RequireState(v8::Isolate* isolate);

// ---- Pointer.cpp

v8::Local<v8::FunctionTemplate> MakePointerTemplate(v8::Isolate* isolate);
// The Pointer of `address`. `owner`, when given, stays reachable as long as
// it.
v8::Local<v8::Object> NewPointer(
    v8::Local<v8::Context> context, NativeState& state, void* address,
    v8::Local<v8::Value> owner = v8::Local<v8::Value>());
// Makes `address`, which malloc returned, belong to its Pointer.
v8::Local<v8::Object> NewAdoptedPointer(v8::Local<v8::Context> context,
                                        NativeState& state, void* address,
                                        size_t bytes);
// Null when `value` is no Pointer.
PointerData* PointerOf(v8::Isolate* isolate, NativeState& state,
                       v8::Local<v8::Value> value);
void ReleasePointers(NativeState& state);

// ---- Memory.cpp

// Zeroed memory to give to free(). Throws BadValue.
void* AllocateZeroed(size_t size, size_t alignment);

// Makes `object`, a Reference or a struct, a view of `address`, which it frees
// when `ownsMemory`.
MemoryData* AttachMemory(NativeState& state, v8::Local<v8::Object> object,
                         const Type* type, void* address, bool ownsMemory);
// Of a Reference or a struct.
MemoryData* MemoryDataOf(v8::Local<v8::Object> object);
void ReleaseMemories(NativeState& state);

// The object that owns the memory `holder`, a Pointer, a Reference, a struct or
// a buffer, stands for; `holder` itself when that is memory of native code.
// Views hold on to this object, and it holds on to what the memory points at.
v8::Local<v8::Object> RootOf(NativeState& state, v8::Local<v8::Object> holder);

// A pointer that JS stores in memory needs what it points at to stay alive as
// long as the memory or until something else is stored there. `root` has a map
// for that, from the address of the pointer to the JS value. An empty `value`
// removes the entry.
void SetKept(v8::Local<v8::Context> context, NativeState& state,
             v8::Local<v8::Object> root, const void* slot,
             v8::Local<v8::Value> value);
// Undefined when there is no entry.
v8::Local<v8::Value> KeptAt(v8::Local<v8::Context> context, NativeState& state,
                            v8::Local<v8::Object> root, const void* slot);
// Hands what `from` keeps to `to`, which keeps nothing yet.
void MoveKept(v8::Local<v8::Context> context, NativeState& state,
              v8::Local<v8::Object> from, v8::Local<v8::Object> to);
// Keeps what the pointers in the value at `address`, in memory of `root`, point
// at for as long as the caller's handle scope.
void HoldKept(v8::Local<v8::Context> context, NativeState& state,
              const Type& type, v8::Local<v8::Object> root,
              const void* address);
// Makes the memory of `value`, if that is an ArrayBuffer, live as long as the
// object, even when JS transfers the buffer. To call before anything but a call
// in progress has its address.
void PinBuffer(v8::Local<v8::Context> context, NativeState& state,
               v8::Local<v8::Value> value);
// The root of the memory `address`, just read from a slot, is in, or the
// function whose code it is, given what KeptAt has for the slot. Empty when
// native code has stored another address there since.
v8::Local<v8::Value> OwnerOf(v8::Local<v8::Context> context, NativeState& state,
                             v8::Local<v8::Value> kept, const void* address);

// Stores `value` in memory of `root` that may be in use. Nothing changes when
// it throws.
void AssignMemory(v8::Local<v8::Context> context, NativeState& state,
                  v8::Local<v8::Object> root, const Type& type, void* address,
                  v8::Local<v8::Value> value);

// ---- Reference.cpp

v8::Local<v8::FunctionTemplate> MakeReferenceTemplate(v8::Isolate* isolate);
// A reference that reads the memory at `address` as `type`. `owner`, a root,
// keeps the memory. `length` is how many values there are, when that is known.
v8::Local<v8::Object> NewReferenceView(
    v8::Local<v8::Context> context, NativeState& state, const Type& type,
    void* address, v8::Local<v8::Value> owner = v8::Local<v8::Value>(),
    uint32_t length = 0);
// A reference with zeroed memory of its own.
v8::Local<v8::Object> NewOwningReference(v8::Local<v8::Context> context,
                                         NativeState& state, const Type& type);
// Null when `value` is no Reference.
MemoryData* ReferenceOf(v8::Isolate* isolate, NativeState& state,
                        v8::Local<v8::Value> value);
// The address of the reference's memory for a parameter that points to
// `element`; a reference without a type takes that one, unless it holds
// something with memory already. `holder`, when given, becomes the object whose
// memory it is, as JS can make the reference hold another.
void* ReferenceAddress(v8::Local<v8::Context> context, MemoryData& reference,
                       v8::Local<v8::Object> object, const Type& element,
                       v8::Local<v8::Value>* holder = nullptr);
// The address `handleof` answers with, as a Pointer; empty when the reference
// has none yet.
v8::Local<v8::Value> ReferenceHandle(v8::Local<v8::Context> context,
                                     MemoryData& reference,
                                     v8::Local<v8::Object> object);

// ---- Record.cpp

v8::Local<v8::FunctionTemplate> MakeRecordTemplate(v8::Isolate* isolate);
// The constructor of a struct or union.
v8::Local<v8::Function> RecordConstructor(v8::Local<v8::Context> context,
                                          NativeState& state, const Type& type);
// The type `value` is the constructor of; null when it is none.
const Type* ConstructedType(v8::Local<v8::Context> context, NativeState& state,
                            v8::Local<v8::Value> value);
v8::Local<v8::Object> NewRecordView(v8::Local<v8::Context> context,
                                    NativeState& state, const Type& type,
                                    void* address, v8::Local<v8::Value> owner);
// A struct with zeroed memory of its own, of at least 16 bytes.
v8::Local<v8::Object> NewRecord(v8::Local<v8::Context> context,
                                NativeState& state, const Type& type);
// Null when `value` is no struct. Looks through a Proxy of one, and `value`
// becomes its target.
MemoryData* RecordOf(NativeState& state, v8::Local<v8::Value>* value);
// The address of `record` for a parameter that points to `element`. Throws
// BadValue when that is another type.
void* RecordAddress(const MemoryData& record, const Type& element);

// ---- Marshal.cpp

// Where a converted value keeps what its native form points at.
class Keeper {
 public:
  // `bytes` of memory for the string whose address will be stored at `slot`.
  virtual char* String(void* slot, size_t bytes) = 0;
  // A struct made from `value`, a JS object with its fields, whose address will
  // be stored at `slot`.
  virtual void* Snapshot(void* slot, const Type& type,
                         v8::Local<v8::Value> value) = 0;
  // Code that calls `function`, which JS did not wrap in a FunctionReference.
  // Throws BadValue where nothing would keep it.
  virtual void* Function(v8::Local<v8::Function> function,
                         const Signature& signature) = 0;
  // The address stored at `slot` is in memory of `value`, or its code.
  virtual void Keep(void*, v8::Local<v8::Value>) {}
  // The value at `slot` is a copy of the one at `from`, in memory of `holder`.
  virtual void Copied(void*, const Type&, v8::Local<v8::Object>, const void*) {}

 protected:
  ~Keeper() = default;
};

// For values that stay in memory: a JS object, the root, keeps what they point
// at.
class MemoryKeeper final : public Keeper {
 public:
  // Without a root, makes one when it is needed.
  MemoryKeeper(v8::Local<v8::Context> context, NativeState& state,
               v8::Local<v8::Object> root = v8::Local<v8::Object>())
      : context_(context), state_(state), root_(root) {}

  char* String(void* slot, size_t bytes) override;
  void* Snapshot(void* slot, const Type& type,
                 v8::Local<v8::Value> value) override;
  void* Function(v8::Local<v8::Function> function,
                 const Signature& signature) override;
  void Keep(void* slot, v8::Local<v8::Value> value) override;
  void Copied(void* slot, const Type& type, v8::Local<v8::Object> holder,
              const void* from) override;

  bool HasKept() const { return hasKept_; }
  // Empty when there was none and nothing needed one.
  v8::Local<v8::Object> root() const { return root_; }

 private:
  v8::Local<v8::Context> context_;
  NativeState& state_;
  v8::Local<v8::Object> root_;
  bool hasKept_ = false;
};

// Converts `value` and writes type.size bytes (a pointer, for an array as a
// parameter) at `slot`, which need not be aligned. Null and undefined write
// zero. Throws BadValue.
void WriteValue(v8::Local<v8::Context> context, NativeState& state,
                const Type& type, void* slot, v8::Local<v8::Value> value,
                Keeper& keeper);
// The same for a value in memory rather than one being passed: an array is its
// elements. The memory is new: `value` can't be a view of it.
void WriteMemory(v8::Local<v8::Context> context, NativeState& state,
                 const Type& type, void* slot, v8::Local<v8::Value> value,
                 Keeper& keeper);
// The address of a value to copy a struct or an array from byte by byte, with
// `value` becoming the object that holds it. Null when `value` has to be
// converted.
const void* CopySource(NativeState& state, const Type& type,
                       v8::Local<v8::Value>* value);
// The value of a parameter or result at `slot`. A struct is a copy. `kept`,
// when given, is what a pointer in it was stored from.
v8::Local<v8::Value> ReadValue(
    v8::Local<v8::Context> context, NativeState& state, const Type& type,
    const void* slot, v8::Local<v8::Value> kept = v8::Local<v8::Value>());
// The value in memory at `address`: a struct is a view of it, an array a
// reference to its first element. `root` keeps the memory; empty for memory of
// native code.
v8::Local<v8::Value> ReadMemory(v8::Local<v8::Context> context,
                                NativeState& state, const Type& type,
                                void* address, v8::Local<v8::Object> root);
// The same for one field of the struct or union at `record`.
void WriteField(v8::Local<v8::Context> context, NativeState& state,
                const Field& field, void* record, v8::Local<v8::Value> value,
                Keeper& keeper);
v8::Local<v8::Value> ReadField(v8::Local<v8::Context> context,
                               NativeState& state, const Field& field,
                               void* record, v8::Local<v8::Object> root);
// The memory of an ArrayBuffer, a SharedArrayBuffer or a view of one. False
// when `value` is none of them. Throws BadValue for a buffer JS can shrink.
bool BufferAddress(v8::Local<v8::Value> value, void** address);
// "a number", "a function", … for an error message.
std::string Describe(v8::Isolate* isolate, v8::Local<v8::Value> value);
// Whether the core can read and write a T through a T*.
bool HasMemoryForm(const Type& type);
// Whether a T has a pointer in it.
bool HoldsAddress(const Type& type);
// A Number when it can hold the value exactly, otherwise a BigInt.
v8::Local<v8::Value> IntegerValue(v8::Isolate* isolate, int64_t value,
                                  bool isUnsigned);

// ---- Call.cpp

// A JS function that calls `address`.
v8::Local<v8::Function> NewNativeFunction(v8::Local<v8::Context> context,
                                          NativeState& state, void* address,
                                          const Signature& signature,
                                          std::string_view name);
// Null when `value` is not one of those functions.
NativeFunction* NativeFunctionOf(v8::Local<v8::Context> context,
                                 NativeState& state,
                                 v8::Local<v8::Value> value);
// What the code of `value`, one of those functions, belongs to: a JS function,
// when it is that of a callback. Empty for code of native libraries.
v8::Local<v8::Value> CodeOwnerOf(v8::Local<v8::Context> context,
                                 NativeState& state,
                                 v8::Local<v8::Value> value);

// ---- Callback.cpp

v8::Local<v8::Function> MakeFunctionReferenceConstructor(
    v8::Local<v8::Context> context);
// Null when `value` is no FunctionReference.
CallbackFunction* CallbackFunctionOf(v8::Local<v8::Context> context,
                                     NativeState& state,
                                     v8::Local<v8::Value> value);
// A function native code may call until it is given to RetireCallbacks.
CallbackFunction* NewTemporaryCallback(NativeState& state,
                                       v8::Local<v8::Function> function);
void RetireCallbacks(CallbackFunction* function);
void ReleaseCallbacks(NativeState& state);

// ---- Interop.cpp

v8::Local<v8::FunctionTemplate> MakeTypeTemplate(v8::Isolate* isolate);
// The type a member of `types` or a struct's constructor stands for; null when
// `value` is neither.
const Type* TypeOf(v8::Local<v8::Context> context, NativeState& state,
                   v8::Local<v8::Value> value);

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_SRC_NATIVE_NATIVE_STATE_H_
