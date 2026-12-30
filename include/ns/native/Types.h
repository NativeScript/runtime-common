#ifndef NATIVESCRIPT_COMMON_NATIVE_TYPES_H_
#define NATIVESCRIPT_COMMON_NATIVE_TYPES_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string_view>
#include <vector>

// C types as the call core sees them.
namespace nativescript::common::native {

struct Signature;

enum class TypeKind : uint8_t {
  kVoid,
  kBool,
  kInt8,
  kUint8,
  kInt16,
  kUint16,
  kInt32,
  kUint32,
  kInt64,
  kUint64,
  kFloat,
  kDouble,
  // One UTF-16 code unit.
  kUnichar,
  // char*, whatever the sign of char: `element` is null.
  kCString,
  // T*, with T in `element`.
  kPointer,
  // `signature` describes the function.
  kFunctionPointer,
  // A fixed-size array, `length` times `element`. C passes one as a pointer.
  kArray,
  // T[] without a length.
  kIncompleteArray,
  // A struct or union. `name` tells two of them apart; it is empty for an
  // unnamed one.
  kRecord,
  // Anything the core cannot marshal: va_list, vectors, Objective-C types.
  kUnsupported,
};

// Integers are described by width, so nothing after the decoder depends on how
// wide `long` is.
struct Type {
  TypeKind kind = TypeKind::kUnsupported;
  // Of a value in memory. 0 for void, an incomplete array, a record and an
  // unsupported type.
  size_t size = 0;
  const Type* element = nullptr;
  const Signature* signature = nullptr;
  uint32_t length = 0;
  std::string_view name;
};

struct Signature {
  const Type* result = nullptr;
  std::vector<const Type*> parameters;
};

// Owns decoded types. Addresses are stable, so types point at each other.
class TypeArena {
 public:
  TypeArena() = default;
  TypeArena(const TypeArena&) = delete;
  TypeArena& operator=(const TypeArena&) = delete;

  Type* NewType() { return &types_.emplace_back(); }
  Signature* NewSignature() { return &signatures_.emplace_back(); }

 private:
  std::deque<Type> types_;
  std::deque<Signature> signatures_;
};

// The shared description of a kind that needs no other field: the scalars,
// void, char* and unsupported.
const Type* SimpleType(TypeKind kind);

// Whether the core can convert a value of the type in a call: as a parameter
// or a result, not as memory.
bool IsCallable(const Type& type);
// Whether every parameter and the result are.
bool IsCallable(const Signature& signature);

// Whether two functions are called the same way, so that one callback can serve
// both: each occurrence of a type in a header is decoded on its own.
bool IsSameSignature(const Signature& left, const Signature& right);

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_NATIVE_TYPES_H_
