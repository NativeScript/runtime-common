#include "native/CallInterface.h"

#include <algorithm>
#include <stdexcept>

namespace nativescript::common::native {

namespace {

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__)
// Calls visit(type, offset) for the scalars of a value at `offset`. Bitfields
// are integers from the first to the last byte they touch.
template <typename Visit>
void ForEachScalar(const Type& type, size_t offset, const Visit& visit) {
  if (type.kind == TypeKind::kRecord) {
    for (const Field& field : type.record->fields) {
      if (field.bitWidth == 0) {
        ForEachScalar(*field.type, offset + field.offset, visit);
        continue;
      }
      const size_t last = (field.bitOffset + field.bitWidth - 1) / 8;
      for (size_t i = 0; i <= last; i++) {
        visit(*SimpleType(TypeKind::kUint8), offset + field.offset + i);
      }
    }
  } else if (type.kind == TypeKind::kArray) {
    for (uint32_t i = 0; i < type.length; i++) {
      ForEachScalar(*type.element, offset + i * type.element->size, visit);
    }
  } else {
    visit(type, offset);
  }
}
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
bool HasEmptyArray(const Type& type) {
  switch (type.kind) {
    case TypeKind::kArray:
      return type.length == 0 || HasEmptyArray(*type.element);
    case TypeKind::kRecord:
      return std::any_of(
          type.record->fields.begin(), type.record->fields.end(),
          [](const Field& field) { return HasEmptyArray(*field.type); });
    default:
      return false;
  }
}

// A struct of one to four floats, or of as many doubles, and nothing else, not
// even an array of length 0, goes in floating-point registers. Any other goes
// by its size alone.
size_t AddElements(const Type& type, ffi_type** elements) {
  constexpr size_t kMaxFloats = 4;
  const Type* first = nullptr;
  bool isUniform =
      type.size <= kMaxFloats * sizeof(double) && !HasEmptyArray(type);
  unsigned int seen = 0;
  if (isUniform) {
    ForEachScalar(type, 0, [&](const Type& scalar, size_t offset) {
      first = first == nullptr ? &scalar : first;
      isUniform =
          isUniform && scalar.kind == first->kind &&
          (scalar.kind == TypeKind::kFloat || scalar.kind == TypeKind::kDouble);
      if (isUniform) {
        seen |= 1u << (offset / scalar.size);
      }
    });
  }
  if (isUniform && first != nullptr) {
    const size_t count = type.size / first->size;
    if (count <= kMaxFloats && type.size % first->size == 0 &&
        seen == (1u << count) - 1) {
      std::fill_n(
          elements, count,
          first->kind == TypeKind::kFloat ? &ffi_type_float : &ffi_type_double);
      return count;
    }
  }
  elements[0] = &ffi_type_uint8;
  return 1;
}
#elif defined(__x86_64__) && !defined(_WIN32)
// Up to 16 bytes go in registers, each half in a floating-point one when only
// floats and doubles are in it. The rest goes in memory, as does a struct with
// a misaligned field.
size_t AddElements(const Type& type, ffi_type** elements) {
  // libffi passes a struct in memory when an element is more than 32 bytes.
  static ffi_type* nothing[] = {nullptr};
  static ffi_type inMemory = {64, 1, FFI_TYPE_STRUCT, nothing};
  enum { kNone, kFloating, kInteger } halves[2] = {kNone, kNone};
  bool isInMemory = type.size > 16;
  if (!isInMemory) {
    ForEachScalar(type, 0, [&](const Type& scalar, size_t offset) {
      if (offset % scalar.alignment != 0) {
        isInMemory = true;
        return;
      }
      auto& half = halves[offset / 8];
      const bool isFloating =
          scalar.kind == TypeKind::kFloat || scalar.kind == TypeKind::kDouble;
      half = std::max(half, isFloating ? kFloating : kInteger);
    });
  }
  if (isInMemory) {
    elements[0] = &inMemory;
    return 1;
  }
  // Only the second half can be without a field: see CallProblem.
  size_t count = 0;
  for (const auto half : halves) {
    if (half != kNone) {
      elements[count++] =
          half == kFloating ? &ffi_type_double : &ffi_type_uint64;
    }
  }
  return count;
}
#else
// By its size alone.
size_t AddElements(const Type&, ffi_type** elements) {
  elements[0] = &ffi_type_uint8;
  return 1;
}
#endif

}  // namespace

ffi_type* CallInterface::AggregateType(const Type& type) {
  Aggregate& aggregate = aggregates_.emplace_back();
  aggregate.elements[AddElements(type, aggregate.elements)] = nullptr;
  aggregate.type.size = type.size;
  aggregate.type.alignment = static_cast<unsigned short>(type.alignment);
  aggregate.type.type = FFI_TYPE_STRUCT;
  aggregate.type.elements = aggregate.elements;
  return &aggregate.type;
}

ffi_type* CallInterface::FfiType(const Type& type) {
  switch (type.kind) {
    case TypeKind::kVoid:
      return &ffi_type_void;
    case TypeKind::kInt8:
      return &ffi_type_sint8;
    case TypeKind::kBool:
    case TypeKind::kUint8:
      return &ffi_type_uint8;
    case TypeKind::kInt16:
      return &ffi_type_sint16;
    case TypeKind::kUint16:
    case TypeKind::kUnichar:
      return &ffi_type_uint16;
    case TypeKind::kInt32:
      return &ffi_type_sint32;
    case TypeKind::kUint32:
      return &ffi_type_uint32;
    case TypeKind::kInt64:
      return &ffi_type_sint64;
    case TypeKind::kUint64:
      return &ffi_type_uint64;
    case TypeKind::kFloat:
      return &ffi_type_float;
    case TypeKind::kDouble:
      return &ffi_type_double;
    case TypeKind::kCString:
    case TypeKind::kPointer:
    case TypeKind::kFunctionPointer:
    case TypeKind::kArray:
    case TypeKind::kIncompleteArray:
      return &ffi_type_pointer;
    case TypeKind::kRecord:
      return AggregateType(type);
    case TypeKind::kUnsupported:
      break;
  }
  throw std::runtime_error("a type that cannot be passed by value");
}

CallInterface::CallInterface(const Signature& signature) {
  parameters_.reserve(signature.parameters.size());
  firstWords_.reserve(signature.parameters.size());
  for (const Type* parameter : signature.parameters) {
    ffi_type* type = parameters_.emplace_back(FfiType(*parameter));
    firstWords_.push_back(static_cast<uint32_t>(words_));
    words_ += (type->size + sizeof(uint64_t) - 1) / sizeof(uint64_t);
  }
  if (ffi_prep_cif(&cif_, FFI_DEFAULT_ABI,
                   static_cast<unsigned int>(parameters_.size()),
                   FfiType(*signature.result), parameters_.data()) != FFI_OK) {
    throw std::runtime_error("libffi cannot prepare the signature");
  }
}

}  // namespace nativescript::common::native
