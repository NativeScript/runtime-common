#ifndef NATIVESCRIPT_COMMON_NATIVE_TYPES_H_
#define NATIVESCRIPT_COMMON_NATIVE_TYPES_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

// C types as the call core sees them.
namespace nativescript::common::native {

struct Record;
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
  // A struct or union, which `record` describes.
  kRecord,
  // Anything the core cannot marshal: va_list, vectors, Objective-C types.
  kUnsupported,
};

// Integers are described by width, so nothing after the decoder depends on how
// wide `long` is.
struct Type {
  TypeKind kind = TypeKind::kUnsupported;
  // Of a value in memory. 0 for void and an incomplete array.
  size_t size = 0;
  // Of a field: 32-bit x86 aligns a 64-bit one to 4 bytes.
  size_t alignment = 1;
  const Type* element = nullptr;
  const Signature* signature = nullptr;
  const Record* record = nullptr;
  uint32_t length = 0;
};

struct Field {
  std::string_view name;
  const Type* type = nullptr;
  // From the start of the record, in bytes.
  size_t offset = 0;
  // Of a bitfield, whose first bit is `bitOffset` after `offset`. 0 for any
  // other field.
  uint8_t bitWidth = 0;
  uint8_t bitOffset = 0;
};

struct Record {
  // Empty for an unnamed one.
  std::string_view name;
  bool isUnion = false;
  // Whether an array of length 0 is anywhere in it but in a struct without a
  // size. `fields` does not tell the two apart.
  bool hasEmptyArray = false;
  // The members of an unnamed member are among them, as in C.
  std::vector<Field> fields;
};

struct Signature {
  const Type* result = nullptr;
  std::vector<const Type*> parameters;
};

// Owns the types decoded from one file. Addresses are stable, so types point at
// each other.
class TypeArena {
 public:
  TypeArena() = default;
  TypeArena(const TypeArena&) = delete;
  TypeArena& operator=(const TypeArena&) = delete;

  Type* NewType() { return &types_.emplace_back(); }
  Signature* NewSignature() { return &signatures_.emplace_back(); }
  Record* NewRecord() { return &records_.emplace_back(); }

  // The type of a named record. Only the reader sees one that is not complete.
  struct NamedRecord {
    Type* type = nullptr;
    enum { kDeclared, kReading, kComplete } state = kDeclared;
  };
  NamedRecord& Named(std::string_view name) { return named_[name]; }

 private:
  std::deque<Type> types_;
  std::deque<Signature> signatures_;
  std::deque<Record> records_;
  std::unordered_map<std::string_view, NamedRecord> named_;
};

// The shared description of a kind that needs no other field: the scalars,
// void, char* and unsupported.
const Type* SimpleType(TypeKind kind);

// Why the core can't pass a value of the type to a function or get one from it,
// as the end of a sentence about the function; null when it can.
const char* CallProblem(const Type& type);
// The same for every parameter and the result.
const char* CallProblem(const Signature& signature);
inline bool IsCallable(const Signature& signature) {
  return CallProblem(signature) == nullptr;
}

// Whether two records have the same name and layout. Two libraries that include
// the same header each describe its structs.
bool IsSameRecord(const Type& left, const Type& right);

// Whether two functions are called the same way, so that one callback can serve
// both: each occurrence of a type in a header is decoded on its own.
bool IsSameSignature(const Signature& left, const Signature& right);

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_NATIVE_TYPES_H_
