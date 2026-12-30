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

bool IsSameType(const Type* left, const Type* right) {
  if (left == right) {
    return true;
  }
  if (left == nullptr || right == nullptr || left->kind != right->kind ||
      left->size != right->size || left->length != right->length ||
      left->name != right->name || !IsSameType(left->element, right->element)) {
    return false;
  }
  return left->signature == nullptr ||
         IsSameSignature(*left->signature, *right->signature);
}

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

bool IsSameSignature(const Signature& left, const Signature& right) {
  if (&left == &right) {
    return true;
  }
  if (left.parameters.size() != right.parameters.size() ||
      !IsSameType(left.result, right.result)) {
    return false;
  }
  for (size_t i = 0; i < left.parameters.size(); i++) {
    if (!IsSameType(left.parameters[i], right.parameters[i])) {
      return false;
    }
  }
  return true;
}

}  // namespace nativescript::common::native
