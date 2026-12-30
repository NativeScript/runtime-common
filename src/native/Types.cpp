#include "ns/native/Types.h"

#include <array>

namespace nativescript::common::native {

namespace {

constexpr size_t kSimpleTypes = static_cast<size_t>(TypeKind::kUnsupported) + 1;

constexpr size_t SimpleSize(TypeKind kind) {
  switch (kind) {
    case TypeKind::kBool:
    case TypeKind::kInt8:
    case TypeKind::kUint8:
      return 1;
    case TypeKind::kInt16:
    case TypeKind::kUint16:
    case TypeKind::kUnichar:
      return 2;
    case TypeKind::kInt32:
    case TypeKind::kUint32:
    case TypeKind::kFloat:
      return 4;
    case TypeKind::kInt64:
    case TypeKind::kUint64:
    case TypeKind::kDouble:
      return 8;
    case TypeKind::kCString:
      return sizeof(void*);
    default:
      return 0;
  }
}

constexpr std::array<Type, kSimpleTypes> MakeSimpleTypes() {
  std::array<Type, kSimpleTypes> types;
  for (size_t i = 0; i < kSimpleTypes; i++) {
    types[i].kind = static_cast<TypeKind>(i);
    types[i].size = SimpleSize(types[i].kind);
  }
  return types;
}

constexpr std::array<Type, kSimpleTypes> kTypes = MakeSimpleTypes();

}  // namespace

const Type* SimpleType(TypeKind kind) {
  return &kTypes[static_cast<size_t>(kind)];
}

bool IsCallable(const Type& type) {
  return type.kind != TypeKind::kRecord && type.kind != TypeKind::kUnsupported;
}

bool IsCallable(const Signature& signature) {
  if (!IsCallable(*signature.result)) {
    return false;
  }
  for (const Type* parameter : signature.parameters) {
    if (!IsCallable(*parameter) || parameter->kind == TypeKind::kVoid) {
      return false;
    }
  }
  return true;
}

}  // namespace nativescript::common::native
