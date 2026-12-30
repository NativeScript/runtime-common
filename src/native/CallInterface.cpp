#include "native/CallInterface.h"

#include <stdexcept>

namespace nativescript::common::native {

namespace {

ffi_type* FfiType(const Type& type) {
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
    case TypeKind::kUnsupported:
      break;
  }
  throw std::runtime_error("a type that cannot be passed by value");
}

}  // namespace

CallInterface::CallInterface(const Signature& signature) {
  parameters_.reserve(signature.parameters.size());
  for (const Type* parameter : signature.parameters) {
    parameters_.push_back(FfiType(*parameter));
  }
  if (ffi_prep_cif(&cif_, FFI_DEFAULT_ABI,
                   static_cast<unsigned int>(parameters_.size()),
                   FfiType(*signature.result), parameters_.data()) != FFI_OK) {
    throw std::runtime_error("libffi cannot prepare the signature");
  }
}

}  // namespace nativescript::common::native
