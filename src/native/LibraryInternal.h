#ifndef NATIVESCRIPT_COMMON_SRC_NATIVE_LIBRARY_INTERNAL_H_
#define NATIVESCRIPT_COMMON_SRC_NATIVE_LIBRARY_INTERNAL_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "ns/native/Library.h"
#include "ns/native/MetadataFile.h"
#include "ns/native/Types.h"

namespace nativescript::common::native {

class Library {
 public:
  // Null when there is no file at `path`. Throws MetadataError.
  static std::unique_ptr<Library> Open(const std::string& path);
  ~Library();
  Library(const Library&) = delete;
  Library& operator=(const Library&) = delete;

  const MetadataFile& file() const { return *file_; }
  bool Describes(std::string_view module) const;

  // Decoded once: views and functions keep these types.
  const Signature* SignatureOf(const Declaration& function);
  const Type* TypeOfVariable(const Declaration& variable);
  const Type* TypeOfRecord(const Declaration& record);
  // Null, with `reason` set, when no library of the declaration's module
  // exports it.
  void* Address(const Declaration& declaration, std::string* reason);

 private:
  Library(const uint8_t* bytes, size_t size);

  const uint8_t* bytes_;
  size_t size_;
  std::optional<MetadataFile> file_;
  TypeArena arena_;
  // By JS name, which points into the file.
  std::unordered_map<std::string_view, const Signature*> signatures_;
  std::unordered_map<std::string_view, const Type*> variables_;
};

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_SRC_NATIVE_LIBRARY_INTERNAL_H_
