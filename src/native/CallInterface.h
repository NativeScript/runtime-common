#ifndef NATIVESCRIPT_COMMON_SRC_NATIVE_CALL_INTERFACE_H_
#define NATIVESCRIPT_COMMON_SRC_NATIVE_CALL_INTERFACE_H_

#include <ffi.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "ns/native/Types.h"

namespace nativescript::common::native {

// A result that is no struct. One narrower than a register comes back widened
// to ffi_arg, whose low bytes, on these little-endian targets, are the value.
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

  // One block of ArgumentWords() words holds a call's arguments, each from the
  // word ArgumentWord(index).
  size_t ArgumentWords() const { return words_; }
  size_t ArgumentWord(size_t index) const { return firstWords_[index]; }

 private:
  // A struct to libffi: its size and alignment, and elements that make it take
  // the registers the ABI gives the struct. They are not the struct's fields,
  // because libffi has no unions, bitfields or packed structs.
  struct Aggregate {
    ffi_type type;
    ffi_type* elements[5];
  };

  ffi_type* FfiType(const Type& type);
  ffi_type* AggregateType(const Type& type);

  std::deque<Aggregate> aggregates_;
  std::vector<ffi_type*> parameters_;
  std::vector<uint32_t> firstWords_;
  size_t words_ = 0;
  ffi_cif cif_;
};

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_SRC_NATIVE_CALL_INTERFACE_H_
