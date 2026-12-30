#include "ns/native/Types.h"

#include <algorithm>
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
    // The generator lays out every type it has no size for as a pointer.
    case TypeKind::kUnsupported:
      return sizeof(void*);
    default:
      return 0;
  }
}

constexpr size_t SimpleAlignment(TypeKind kind) {
  // Not alignof, which is what clang prefers for a variable.
  struct Int64Field {
    char first;
    int64_t value;
  };
  struct DoubleField {
    char first;
    double value;
  };
  switch (kind) {
    case TypeKind::kInt64:
    case TypeKind::kUint64:
      return offsetof(Int64Field, value);
    case TypeKind::kDouble:
      return offsetof(DoubleField, value);
    default:
      return std::max<size_t>(SimpleSize(kind), 1);
  }
}

constexpr std::array<Type, kSimpleTypes> MakeSimpleTypes() {
  std::array<Type, kSimpleTypes> types;
  for (size_t i = 0; i < kSimpleTypes; i++) {
    types[i].kind = static_cast<TypeKind>(i);
    types[i].size = SimpleSize(types[i].kind);
    types[i].alignment = SimpleAlignment(types[i].kind);
  }
  return types;
}

constexpr std::array<Type, kSimpleTypes> kTypes = MakeSimpleTypes();

// The structs being compared, innermost first. One can lead back to itself,
// through a function pointer that takes it.
struct Comparison {
  const Record* left;
  const Record* right;
  const Comparison* outer;
};

bool IsSameSignature(const Signature& left, const Signature& right,
                     const Comparison* outer);
bool IsSameRecord(const Type& left, const Type& right, const Comparison* outer);

// A struct that something points at, directly or not, is compared by name.
bool IsSameType(const Type* left, const Type* right, bool isPointedAt,
                const Comparison* outer) {
  if (left == right) {
    return true;
  }
  if (left == nullptr || right == nullptr || left->kind != right->kind) {
    return false;
  }
  if (left->kind == TypeKind::kRecord) {
    return isPointedAt ? left->record->name == right->record->name
                       : IsSameRecord(*left, *right, outer);
  }
  if (left->size != right->size || left->length != right->length ||
      !IsSameType(left->element, right->element,
                  isPointedAt || left->kind == TypeKind::kPointer, outer)) {
    return false;
  }
  return left->signature == nullptr ||
         IsSameSignature(*left->signature, *right->signature, outer);
}

bool IsSameRecord(const Type& left, const Type& right,
                  const Comparison* outer) {
  if (&left == &right || left.record == right.record) {
    return true;
  }
  const Record& a = *left.record;
  const Record& b = *right.record;
  for (const Comparison* at = outer; at != nullptr; at = at->outer) {
    if (at->left == &a && at->right == &b) {
      return true;
    }
  }
  const Comparison comparison = {&a, &b, outer};
  return left.size == right.size && left.alignment == right.alignment &&
         a.name == b.name && a.isUnion == b.isUnion &&
         std::equal(a.fields.begin(), a.fields.end(), b.fields.begin(),
                    b.fields.end(), [&](const Field& a, const Field& b) {
                      return a.name == b.name && a.offset == b.offset &&
                             a.bitWidth == b.bitWidth &&
                             a.bitOffset == b.bitOffset &&
                             IsSameType(a.type, b.type, false, &comparison);
                    });
}

bool IsSameSignature(const Signature& left, const Signature& right,
                     const Comparison* outer) {
  if (&left == &right) {
    return true;
  }
  return IsSameType(left.result, right.result, false, outer) &&
         std::equal(left.parameters.begin(), left.parameters.end(),
                    right.parameters.begin(), right.parameters.end(),
                    [&](const Type* a, const Type* b) {
                      return IsSameType(a, b, false, outer);
                    });
}

// Whether a value of `type` at `offset` has anything in the first 8 bytes.
bool StartsBeforeEight(const Type& type, size_t offset) {
  if (type.kind == TypeKind::kArray) {
    return type.length > 0 && StartsBeforeEight(*type.element, offset);
  }
  if (type.kind != TypeKind::kRecord) {
    return offset < 8;
  }
  return std::any_of(type.record->fields.begin(), type.record->fields.end(),
                     [&](const Field& field) {
                       return StartsBeforeEight(*field.type,
                                                offset + field.offset);
                     });
}

// Why a record with the field can't be passed by value.
const char* ValueProblem(const Type& field) {
  switch (field.kind) {
    case TypeKind::kUnsupported:
      return "has a type the runtime can't convert";
    case TypeKind::kIncompleteArray:
      return "passes a struct with a flexible array by value, which the "
             "runtime can't";
    case TypeKind::kArray:
      return ValueProblem(*field.element);
    case TypeKind::kRecord:
      for (const Field& member : field.record->fields) {
        if (const char* problem = ValueProblem(*member.type)) {
          return problem;
        }
      }
      return nullptr;
    default:
      return nullptr;
  }
}

}  // namespace

const Type* SimpleType(TypeKind kind) {
  return &kTypes[static_cast<size_t>(kind)];
}

const char* CallProblem(const Type& type) {
  if (type.kind != TypeKind::kRecord) {
    return type.kind == TypeKind::kUnsupported ? ValueProblem(type) : nullptr;
  }
  // Without a named field in the first 8 bytes, which some ABIs pass on their
  // own, the metadata does not say what is there.
  const std::vector<Field>& fields = type.record->fields;
  if (type.size == 0 || !StartsBeforeEight(type, 0)) {
    return "passes an empty or padded struct by value, which the runtime can't";
  }
  // Some ABIs look at the alignment the fields give a struct and some at the
  // one it has. The metadata does not say whether an attribute on the struct or
  // one on a field made them differ.
  size_t alignment = 1;
  for (const Field& field : fields) {
    alignment = std::max(alignment, field.type->alignment);
  }
  if (type.alignment > alignment || type.alignment > 8) {
    return "passes a struct with an alignment of its own by value, which the "
           "runtime can't";
  }
  return ValueProblem(type);
}

const char* CallProblem(const Signature& signature) {
  if (const char* problem = CallProblem(*signature.result)) {
    return problem;
  }
  for (const Type* parameter : signature.parameters) {
    if (parameter->kind == TypeKind::kVoid) {
      return "has a type the runtime can't convert";
    }
    if (const char* problem = CallProblem(*parameter)) {
      return problem;
    }
  }
  return nullptr;
}

bool IsSameRecord(const Type& left, const Type& right) {
  return IsSameRecord(left, right, nullptr);
}

bool IsSameSignature(const Signature& left, const Signature& right) {
  return IsSameSignature(left, right, nullptr);
}

}  // namespace nativescript::common::native
