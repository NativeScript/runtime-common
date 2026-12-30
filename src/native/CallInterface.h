#ifndef NATIVESCRIPT_COMMON_SRC_NATIVE_CALL_INTERFACE_H_
#define NATIVESCRIPT_COMMON_SRC_NATIVE_CALL_INTERFACE_H_

#include <ffi.h>

#include <cstdint>
#include <vector>

#include "ns/native/Types.h"

namespace nativescript::common::native {

// Holds one argument or result: no type the core passes by value is larger.
// Results narrower than a register come back widened to ffi_arg, whose low
// bytes, on these little-endian targets, are the value.
union ValueSlot {
  uint64_t integer;
  double number;
  void* pointer;
  ffi_arg result;
};

// A signature prepared for libffi. It points into itself, so it stays where it
// was made.
class CallInterface {
 public:
  // `signature` must be callable (IsCallable). Throws std::runtime_error when
  // libffi refuses it.
  explicit CallInterface(const Signature& signature);
  CallInterface(const CallInterface&) = delete;
  CallInterface& operator=(const CallInterface&) = delete;

  ffi_cif* cif() { return &cif_; }
  size_t ParameterCount() const { return parameters_.size(); }

 private:
  std::vector<ffi_type*> parameters_;
  ffi_cif cif_;
};

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_SRC_NATIVE_CALL_INTERFACE_H_
