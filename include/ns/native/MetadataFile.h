#ifndef NATIVESCRIPT_COMMON_NATIVE_METADATA_FILE_H_
#define NATIVESCRIPT_COMMON_NATIVE_METADATA_FILE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ns/native/Types.h"

// Reads the C metadata that NativeScript/metadata-generator writes. The format
// is described in that repository's docs/DESIGN.md.
namespace nativescript::common::native {

// The file is truncated, corrupt or written for another format version or ABI.
class MetadataError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// The sizes and alignments that make a file belong to an ABI.
struct DataModel {
  uint8_t pointerSize = 0;
  uint8_t longSize = 0;
  // As a field: 32-bit x86 aligns 64-bit fields to 4 bytes.
  uint8_t longLongAlignment = 0;
  uint8_t doubleAlignment = 0;

  // Of the running process.
  static DataModel Current();
  bool operator==(const DataModel&) const = default;
};

enum class DeclarationKind : uint8_t {
  kRecord,
  kFunction,
  kVariable,
  kInteger,
  kEnum,
  // A constant kept as JS source, such as a string.
  kSource,
  // Objective-C.
  kOther,
};

struct Declaration {
  DeclarationKind kind = DeclarationKind::kOther;
  std::string_view jsName;
  // The symbol's name.
  std::string_view name;
  uint16_t module = 0;
  // kInteger. Two's complement when `isUnsigned`.
  int64_t integer = 0;
  bool isUnsigned = false;
  // kSource.
  std::string_view source;
  // Where the rest of the record starts; for the reader only.
  uint32_t body = 0;
};

struct EnumMember {
  std::string_view name;
  int64_t value = 0;
  bool isUnsigned = false;
};

struct ModuleInfo {
  std::string_view name;
  // The libraries to load its symbols from, as the platform's loader names
  // them.
  std::vector<std::string_view> libraries;
};

// A view of one metadata file. Every string_view points into the file's bytes,
// which must outlive it. Reading allocates only for what it returns, and
// throws MetadataError instead of reading outside the bytes.
class MetadataFile {
 public:
  // Checks the header against `model`.
  MetadataFile(const uint8_t* bytes, size_t size, const DataModel& model);

  // The declaration JS knows as `jsName`. False when there is none.
  bool Find(std::string_view jsName, Declaration* out) const;

  // Every name Find accepts, in the file's order.
  std::vector<std::string_view> Names() const;

  size_t ModuleCount() const { return modules_.count; }
  ModuleInfo Module(size_t index) const;

  // The declaration's type, for kFunction and kVariable. The types and their
  // names stay valid as long as both the arena and the file's bytes.
  const Signature* ReadSignature(const Declaration& function,
                                 TypeArena* arena) const;
  const Type* ReadVariableType(const Declaration& variable,
                               TypeArena* arena) const;

  std::vector<EnumMember> ReadEnum(const Declaration& declaration) const;

 private:
  class Cursor;

  // An array of heap offsets.
  struct Table {
    size_t position = 0;
    size_t count = 0;
  };

  Cursor At(int32_t offset) const;
  int32_t Entry(const Table& table, size_t index) const;
  std::string_view String(int32_t offset) const;
  Declaration ReadDeclaration(int32_t offset) const;
  const Type* ReadType(Cursor& cursor, TypeArena* arena, int depth) const;
  const Signature* ReadTypes(Cursor& cursor, size_t count, TypeArena* arena,
                             int depth) const;
  void SkipLayout(Cursor& cursor, size_t fields) const;

  const uint8_t* bytes_;
  size_t size_;
  DataModel model_;
  Table names_;
  Table modules_;
  size_t heap_ = 0;
};

// The hash of the name tables, which the generator defines.
uint32_t HashName(std::string_view name);

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_NATIVE_METADATA_FILE_H_
