#include "ns/native/MetadataFile.h"

#include <cstring>
#include <limits>

namespace nativescript::common::native {

namespace {

constexpr uint16_t kVersion = 1;
constexpr size_t kHeaderSize = 12;
// Nesting a real header never reaches; a corrupt file could otherwise recurse
// until the stack ends.
constexpr int kMaxTypeDepth = 64;

// The type codes, by position in the generator's list.
enum Encoding : uint8_t {
  kVoid,
  kBool,
  kShort,
  kUShort,
  kInt,
  kUInt,
  kLong,
  kULong,
  kLongLong,
  kULongLong,
  kChar,
  kUChar,
  kUnichar,
  kCharS,
  kCString,
  kFloat,
  kDouble,
  kInterfaceReference,
  kStructReference,
  kUnionReference,
  kPointer,
  kVaList,
  kSelector,
  kClass,
  kProtocol,
  kInstanceType,
  kId,
  kConstantArray,
  kIncompleteArray,
  kFunctionPointer,
  kBlock,
  kAnonymousStruct,
  kAnonymousUnion,
  kVector,
  kInterfaceIndex,
};

enum RecordType : uint8_t {
  kRecordStruct = 1,
  kRecordUnion,
  kRecordFunction,
  kRecordJsCode,
  kRecordVar,
};

constexpr uint16_t kTypeMask = 0x7;
constexpr uint16_t kFunctionIsVariadic = 1 << 5;
constexpr uint16_t kHasName = 1 << 7;
constexpr uint16_t kHasDemangledName = 1 << 8;
constexpr uint16_t kIsEnumTable = 1 << 10;
constexpr uint16_t kIsInteger = 1 << 11;
constexpr uint16_t kIsUnsigned = 1 << 12;

const Type* NewPointer(TypeArena* arena, TypeKind kind, const Type* element) {
  Type* type = arena->NewType();
  type->kind = kind;
  type->size = sizeof(void*);
  type->element = element;
  return type;
}

}  // namespace

// The file is little-endian and unaligned, like every target.
class MetadataFile::Cursor {
 public:
  Cursor(const MetadataFile& file, size_t position)
      : bytes_(file.bytes_), size_(file.size_), position_(position) {
    if (position > size_) {
      Fail("an offset is outside the file");
    }
  }

  [[noreturn]] static void Fail(const char* what) {
    throw MetadataError(std::string("corrupt native metadata: ") + what);
  }

  size_t position() const { return position_; }

  template <typename T>
  T Read() {
    if (size_ - position_ < sizeof(T)) {
      Fail("the file ends inside a record");
    }
    T value;
    std::memcpy(&value, bytes_ + position_, sizeof(T));
    position_ += sizeof(T);
    return value;
  }

  void Skip(size_t count) {
    if (size_ - position_ < count) {
      Fail("the file ends inside a record");
    }
    position_ += count;
  }

  size_t Count(size_t elementSize) {
    const int32_t count = Read<int32_t>();
    if (count < 0 ||
        static_cast<size_t>(count) > (size_ - position_) / elementSize) {
      Fail("an array is longer than the file");
    }
    return static_cast<size_t>(count);
  }

  uint64_t Varint() {
    uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      const uint8_t byte = Read<uint8_t>();
      value |= static_cast<uint64_t>(byte & 0x7f) << shift;
      if ((byte & 0x80) == 0) {
        return value;
      }
    }
    Fail("a number has more than 64 bits");
  }

  int64_t SignedVarint() {
    const uint64_t value = Varint();
    return static_cast<int64_t>((value >> 1) ^ (~(value & 1) + 1));
  }

  std::string_view String() {
    const char* start = reinterpret_cast<const char*>(bytes_ + position_);
    const void* end = std::memchr(start, 0, size_ - position_);
    if (end == nullptr) {
      Fail("a string has no end");
    }
    const size_t length =
        static_cast<size_t>(static_cast<const char*>(end) - start);
    position_ += length + 1;
    return std::string_view(start, length);
  }

 private:
  const uint8_t* bytes_;
  size_t size_;
  size_t position_;
};

uint32_t HashName(std::string_view name) {
  // Through int8_t: plain char is unsigned on ARM Android.
  const auto at = [&](size_t index) {
    return static_cast<uint32_t>(
        static_cast<int32_t>(static_cast<int8_t>(name[index])));
  };
  uint32_t hash = 0x9E3779B9;
  size_t index = 0;
  for (; index + 1 < name.size(); index += 2) {
    hash += at(index);
    hash = (hash << 16) ^ (at(index + 1) << 11) ^ hash;
    hash += hash >> 11;
  }
  if (index < name.size()) {
    hash += at(index);
    hash ^= hash << 11;
    hash += hash >> 17;
  }
  hash ^= hash << 3;
  hash += hash >> 5;
  hash ^= hash << 2;
  hash += hash >> 15;
  hash ^= hash << 10;
  hash &= 0xFFFFFF;
  return hash != 0 ? hash : 0x800000;
}

DataModel DataModel::Current() {
  // Not alignof: on 32-bit x86 clang prefers 8 for a 64-bit variable, while
  // the ABI gives a field 4.
  struct LongLongField {
    char first;
    long long value;
  };
  struct DoubleField {
    char first;
    double value;
  };
  return DataModel{sizeof(void*), sizeof(long), offsetof(LongLongField, value),
                   offsetof(DoubleField, value)};
}

MetadataFile::MetadataFile(const uint8_t* bytes, size_t size,
                           const DataModel& model)
    : bytes_(bytes), size_(size), model_(model) {
  if (size < kHeaderSize || std::memcmp(bytes, "NSMD", 4) != 0) {
    throw MetadataError("not a native metadata file");
  }
  Cursor cursor(*this, 4);
  const uint16_t version = cursor.Read<uint16_t>();
  if (version != kVersion) {
    throw MetadataError("native metadata has format version " +
                        std::to_string(version) + ", this runtime reads " +
                        std::to_string(kVersion));
  }
  DataModel written;
  written.pointerSize = cursor.Read<uint8_t>();
  written.longSize = cursor.Read<uint8_t>();
  written.longLongAlignment = cursor.Read<uint8_t>();
  written.doubleAlignment = cursor.Read<uint8_t>();
  if (written != model) {
    throw MetadataError("native metadata was generated for another ABI");
  }
  cursor.Skip(2);

  // JS names, native protocols, native names, modules, class names.
  Table tables[5];
  for (Table& table : tables) {
    table.count = cursor.Count(sizeof(int32_t));
    table.position = cursor.position();
    cursor.Skip(table.count * sizeof(int32_t));
  }
  names_ = tables[0];
  modules_ = tables[3];
  heap_ = cursor.position();
}

MetadataFile::Cursor MetadataFile::At(int32_t offset) const {
  if (offset <= 0) {
    Cursor::Fail("an offset is null or negative");
  }
  return Cursor(*this, heap_ + static_cast<size_t>(offset));
}

int32_t MetadataFile::Entry(const Table& table, size_t index) const {
  return Cursor(*this, table.position + index * sizeof(int32_t))
      .Read<int32_t>();
}

std::string_view MetadataFile::String(int32_t offset) const {
  return At(offset).String();
}

Declaration MetadataFile::ReadDeclaration(int32_t offset) const {
  Cursor cursor = At(offset);
  Declaration result;
  const uint16_t flags = cursor.Read<uint16_t>();
  cursor.Skip(1);  // the version that introduced it
  const int32_t names = cursor.Read<int32_t>();
  if ((flags & (kHasName | kHasDemangledName)) == 0) {
    result.jsName = result.name = String(names);
  } else {
    Cursor list = At(names);
    result.jsName = String(list.Read<int32_t>());
    result.name = (flags & kHasName) != 0 ? String(list.Read<int32_t>())
                                          : result.jsName;
  }
  result.module = cursor.Read<uint16_t>();

  switch (flags & kTypeMask) {
    case kRecordStruct:
    case kRecordUnion:
      result.kind = DeclarationKind::kRecord;
      break;
    case kRecordFunction:
      result.kind = (flags & kFunctionIsVariadic) != 0
                        ? DeclarationKind::kOther
                        : DeclarationKind::kFunction;
      break;
    case kRecordVar:
      result.kind = DeclarationKind::kVariable;
      break;
    case kRecordJsCode:
      if ((flags & kIsEnumTable) != 0) {
        result.kind = DeclarationKind::kEnum;
      } else if ((flags & kIsInteger) != 0) {
        result.kind = DeclarationKind::kInteger;
        result.integer = cursor.SignedVarint();
        result.isUnsigned = (flags & kIsUnsigned) != 0;
      } else {
        result.kind = DeclarationKind::kSource;
        result.source = String(cursor.Read<int32_t>());
      }
      break;
    default:
      break;
  }
  // Fits: every position is a valid offset, and offsets are 31 bits.
  result.body = static_cast<uint32_t>(cursor.position() - heap_);
  return result;
}

bool MetadataFile::Find(std::string_view jsName, Declaration* out) const {
  if (names_.count == 0) {
    return false;
  }
  const int32_t bucket = Entry(names_, HashName(jsName) % names_.count);
  if (bucket == 0) {
    return false;
  }
  Cursor entries = At(bucket);
  for (size_t left = entries.Count(sizeof(int32_t)); left > 0; left--) {
    Declaration declaration = ReadDeclaration(entries.Read<int32_t>());
    if (declaration.jsName == jsName) {
      *out = declaration;
      return true;
    }
  }
  return false;
}

std::vector<std::string_view> MetadataFile::Names() const {
  std::vector<std::string_view> result;
  for (size_t i = 0; i < names_.count; i++) {
    const int32_t bucket = Entry(names_, i);
    if (bucket == 0) {
      continue;
    }
    Cursor entries = At(bucket);
    for (size_t left = entries.Count(sizeof(int32_t)); left > 0; left--) {
      result.push_back(ReadDeclaration(entries.Read<int32_t>()).jsName);
    }
  }
  return result;
}

ModuleInfo MetadataFile::Module(size_t index) const {
  if (index >= modules_.count) {
    Cursor::Fail("no such module");
  }
  Cursor cursor = At(Entry(modules_, index));
  cursor.Skip(1);  // flags
  ModuleInfo result;
  result.name = String(cursor.Read<int32_t>());
  Cursor libraries = At(cursor.Read<int32_t>());
  for (size_t left = libraries.Count(sizeof(int32_t)); left > 0; left--) {
    Cursor library = At(libraries.Read<int32_t>());
    library.Skip(1);  // whether it is a framework
    result.libraries.push_back(String(library.Read<int32_t>()));
  }
  return result;
}

const Signature* MetadataFile::ReadSignature(const Declaration& function,
                                             TypeArena* arena) const {
  if (function.kind != DeclarationKind::kFunction) {
    Cursor::Fail("not a function");
  }
  Cursor types =
      At(At(static_cast<int32_t>(function.body)).Read<int32_t>());
  const size_t count = types.Count(1);
  return ReadTypes(types, count, arena, 0);
}

const Type* MetadataFile::ReadVariableType(const Declaration& variable,
                                           TypeArena* arena) const {
  if (variable.kind != DeclarationKind::kVariable) {
    Cursor::Fail("not a variable");
  }
  Cursor type = At(At(static_cast<int32_t>(variable.body)).Read<int32_t>());
  return ReadType(type, arena, 0);
}

std::vector<EnumMember> MetadataFile::ReadEnum(
    const Declaration& declaration) const {
  if (declaration.kind != DeclarationKind::kEnum) {
    Cursor::Fail("not an enum");
  }
  std::vector<EnumMember> result;
  Cursor cursor = At(static_cast<int32_t>(declaration.body));
  while (const uint64_t run = cursor.Varint()) {
    for (uint64_t left = run >> 1; left > 0; left--) {
      EnumMember member;
      if ((run & 1) != 0) {
        const Declaration constant =
            ReadDeclaration(static_cast<int32_t>(cursor.position() - heap_));
        member = {constant.jsName, constant.integer, constant.isUnsigned};
        cursor = At(static_cast<int32_t>(constant.body));
      } else {
        member.name = String(cursor.Read<int32_t>());
        member.value = cursor.SignedVarint();
      }
      result.push_back(member);
    }
  }
  return result;
}

const Signature* MetadataFile::ReadTypes(Cursor& cursor, size_t count,
                                         TypeArena* arena, int depth) const {
  if (count == 0) {
    Cursor::Fail("a signature has no result");
  }
  Signature* signature = arena->NewSignature();
  signature->result = ReadType(cursor, arena, depth);
  signature->parameters.reserve(count - 1);
  for (size_t i = 1; i < count; i++) {
    signature->parameters.push_back(ReadType(cursor, arena, depth));
  }
  return signature;
}

void MetadataFile::SkipLayout(Cursor& cursor, size_t fields) const {
  cursor.Varint();  // size
  cursor.Varint();  // alignment
  for (size_t i = 0; i < fields; i++) {
    if ((cursor.Varint() & 1) != 0) {
      cursor.Varint();  // the bitfield's width
    }
  }
}

const Type* MetadataFile::ReadType(Cursor& cursor, TypeArena* arena,
                                   int depth) const {
  if (depth > kMaxTypeDepth) {
    Cursor::Fail("a type is nested too deeply");
  }
  const bool wideLong = model_.longSize == 8;
  switch (const uint8_t encoding = cursor.Read<uint8_t>()) {
    case kVoid:
      return SimpleType(TypeKind::kVoid);
    case kBool:
      return SimpleType(TypeKind::kBool);
    case kShort:
      return SimpleType(TypeKind::kInt16);
    case kUShort:
      return SimpleType(TypeKind::kUint16);
    case kInt:
      return SimpleType(TypeKind::kInt32);
    case kUInt:
      return SimpleType(TypeKind::kUint32);
    case kLong:
      return SimpleType(wideLong ? TypeKind::kInt64 : TypeKind::kInt32);
    case kULong:
      return SimpleType(wideLong ? TypeKind::kUint64 : TypeKind::kUint32);
    case kLongLong:
      return SimpleType(TypeKind::kInt64);
    case kULongLong:
      return SimpleType(TypeKind::kUint64);
    case kChar:
    case kCharS:
      return SimpleType(TypeKind::kInt8);
    case kUChar:
      return SimpleType(TypeKind::kUint8);
    case kUnichar:
      return SimpleType(TypeKind::kUnichar);
    case kCString:
      return SimpleType(TypeKind::kCString);
    case kFloat:
      return SimpleType(TypeKind::kFloat);
    case kDouble:
      return SimpleType(TypeKind::kDouble);
    case kStructReference:
    case kUnionReference: {
      Type* type = arena->NewType();
      type->kind = TypeKind::kRecord;
      type->name = String(cursor.Read<int32_t>());
      return type;
    }
    case kPointer:
      return NewPointer(arena, TypeKind::kPointer,
                        ReadType(cursor, arena, depth + 1));
    case kConstantArray: {
      const int32_t length = cursor.Read<int32_t>();
      const Type* element = ReadType(cursor, arena, depth + 1);
      if (length < 0 ||
          static_cast<uint64_t>(length) * element->size >
              static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
        Cursor::Fail("an array has no valid length");
      }
      Type* type = arena->NewType();
      type->kind = TypeKind::kArray;
      type->element = element;
      type->length = static_cast<uint32_t>(length);
      type->size = type->length * element->size;
      return type;
    }
    case kIncompleteArray: {
      Type* type = arena->NewType();
      type->kind = TypeKind::kIncompleteArray;
      type->element = ReadType(cursor, arena, depth + 1);
      return type;
    }
    case kFunctionPointer: {
      Type* type = arena->NewType();
      type->kind = TypeKind::kFunctionPointer;
      type->size = sizeof(void*);
      const size_t count = cursor.Read<uint8_t>();
      type->signature = ReadTypes(cursor, count, arena, depth + 1);
      return type;
    }
    case kAnonymousStruct:
    case kAnonymousUnion: {
      const size_t count = cursor.Read<uint8_t>();
      cursor.Skip(count * sizeof(int32_t));  // the fields' names
      for (size_t i = 0; i < count; i++) {
        ReadType(cursor, arena, depth + 1);
      }
      if (cursor.Read<uint8_t>() != 0) {
        SkipLayout(cursor, count);
      }
      Type* type = arena->NewType();
      type->kind = TypeKind::kRecord;
      return type;
    }

    // Read only so that the types after them are found.
    case kVaList:
    case kSelector:
    case kClass:
    case kProtocol:
    case kInstanceType:
      return SimpleType(TypeKind::kUnsupported);
    case kId:
      cursor.Skip(sizeof(int32_t));  // protocols
      return SimpleType(TypeKind::kUnsupported);
    case kInterfaceReference:
      cursor.Skip(2 * sizeof(int32_t));  // name, protocols
      return SimpleType(TypeKind::kUnsupported);
    case kInterfaceIndex:
      cursor.Skip(sizeof(uint16_t));
      return SimpleType(TypeKind::kUnsupported);
    case kVector:
      cursor.Skip(sizeof(int32_t));  // lanes
      ReadType(cursor, arena, depth + 1);
      return SimpleType(TypeKind::kUnsupported);
    case kBlock: {
      const size_t count = cursor.Read<uint8_t>();
      ReadTypes(cursor, count, arena, depth + 1);
      return SimpleType(TypeKind::kUnsupported);
    }
    default:
      throw MetadataError("corrupt native metadata: unknown type " +
                          std::to_string(encoding));
  }
}

}  // namespace nativescript::common::native
