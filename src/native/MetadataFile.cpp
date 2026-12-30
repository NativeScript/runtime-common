#include "ns/native/MetadataFile.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace nativescript::common::native {

namespace {

constexpr uint16_t kVersion = 1;
constexpr size_t kHeaderSize = 12;
// Nesting a real header never reaches; a corrupt file could otherwise recurse
// until the stack ends.
constexpr int kMaxTypeDepth = 64;
constexpr int32_t kMaxLanes = 1 << 16;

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
constexpr uint16_t kRecordHasLayout = 1 << 3;
constexpr uint16_t kFunctionIsVariadic = 1 << 5;
constexpr uint16_t kHasName = 1 << 7;
constexpr uint16_t kHasDemangledName = 1 << 8;
constexpr uint16_t kIsEnumTable = 1 << 10;
constexpr uint16_t kIsInteger = 1 << 11;
constexpr uint16_t kIsUnsigned = 1 << 12;

constexpr uint64_t AlignTo(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

bool HasEmptyArray(const Type& type) {
  if (type.kind == TypeKind::kArray) {
    return type.length == 0 || HasEmptyArray(*type.element);
  }
  return type.kind == TypeKind::kRecord && type.size > 0 &&
         type.record->hasEmptyArray;
}

bool IsVoidOrArrayOfIt(const Type& type) {
  return type.kind == TypeKind::kVoid ||
         ((type.kind == TypeKind::kArray ||
           type.kind == TypeKind::kIncompleteArray) &&
          IsVoidOrArrayOfIt(*type.element));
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
    result.name =
        (flags & kHasName) != 0 ? String(list.Read<int32_t>()) : result.jsName;
  }
  result.module = cursor.Read<uint16_t>();

  switch (flags & kTypeMask) {
    case kRecordStruct:
    case kRecordUnion:
      result.kind = DeclarationKind::kRecord;
      result.isUnion = (flags & kTypeMask) == kRecordUnion;
      result.hasLayout = (flags & kRecordHasLayout) != 0;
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

// Reads the types of one declaration, and of every struct they lead to.
class MetadataFile::TypeReader {
 public:
  TypeReader(const MetadataFile& file, TypeArena* arena)
      : file_(file), arena_(arena) {}
  // Without a Finish(), forgets the records it read: some may be complete and
  // lead to others that are not.
  ~TypeReader();
  TypeReader(const TypeReader&) = delete;
  TypeReader& operator=(const TypeReader&) = delete;

  // Until Finish(), a struct behind a pointer may lack its fields and its size:
  // it may be one that is being read.
  const Type* ReadType(Cursor& cursor, int depth);
  const Signature* ReadSignature(Cursor& cursor, size_t count, int depth);
  const Type* Named(std::string_view name);
  void Finish();

 private:
  const Type* Simple(TypeKind kind);
  Type* NewPointer(TypeKind kind, const Type* element);
  Type* NewRecordType(std::string_view name, bool isUnion);
  // Makes sure that the size of a type that is part of another is known.
  void RequireSize(const Type& type, int depth);
  void Read(TypeArena::NamedRecord& named, int depth);
  // `layout` is where the record's own layout is, null for the default one.
  void Complete(Type* type, const std::vector<std::string_view>& names,
                const std::vector<const Type*>& types, Cursor* layout,
                int depth);

  const MetadataFile& file_;
  TypeArena* const arena_;
  // Every record that was not complete when this first saw it.
  std::vector<TypeArena::NamedRecord*> records_;
};

MetadataFile::TypeReader::~TypeReader() {
  for (TypeArena::NamedRecord* named : records_) {
    *named = {};
  }
}

const Signature* MetadataFile::TypeReader::ReadSignature(Cursor& cursor,
                                                         size_t count,
                                                         int depth) {
  if (count == 0) {
    Cursor::Fail("a signature has no result");
  }
  Signature* signature = arena_->NewSignature();
  signature->result = ReadType(cursor, depth);
  signature->parameters.reserve(count - 1);
  for (size_t i = 1; i < count; i++) {
    signature->parameters.push_back(ReadType(cursor, depth));
  }
  return signature;
}

const Type* MetadataFile::TypeReader::Named(std::string_view name) {
  TypeArena::NamedRecord& named = arena_->Named(name);
  if (named.type == nullptr) {
    Declaration declaration;
    if (!file_.Find(name, &declaration) ||
        declaration.kind != DeclarationKind::kRecord) {
      Cursor::Fail("a type uses a struct that is not in the file");
    }
    named.type = NewRecordType(declaration.jsName, declaration.isUnion);
  }
  if (named.state != TypeArena::NamedRecord::kComplete) {
    records_.push_back(&named);
  }
  return named.type;
}

void MetadataFile::TypeReader::Finish() {
  // Reading one may add others.
  for (size_t i = 0; i < records_.size(); i++) {
    if (records_[i]->state != TypeArena::NamedRecord::kComplete) {
      Read(*records_[i], 0);
    }
  }
  records_.clear();
}

const Type* MetadataFile::TypeReader::Simple(TypeKind kind) {
  const Type* type = SimpleType(kind);
  static const DataModel current = DataModel::Current();
  if (file_.model_ == current) {
    return type;
  }
  // A test reads the files of every ABI.
  Type* other = arena_->NewType();
  *other = *type;
  if (kind == TypeKind::kCString || kind == TypeKind::kUnsupported) {
    other->size = other->alignment = file_.model_.pointerSize;
  } else if (kind == TypeKind::kInt64 || kind == TypeKind::kUint64) {
    other->alignment = file_.model_.longLongAlignment;
  } else if (kind == TypeKind::kDouble) {
    other->alignment = file_.model_.doubleAlignment;
  }
  return other;
}

Type* MetadataFile::TypeReader::NewPointer(TypeKind kind, const Type* element) {
  Type* type = arena_->NewType();
  type->kind = kind;
  type->size = type->alignment = file_.model_.pointerSize;
  type->element = element;
  return type;
}

Type* MetadataFile::TypeReader::NewRecordType(std::string_view name,
                                              bool isUnion) {
  Record* record = arena_->NewRecord();
  record->name = name;
  record->isUnion = isUnion;
  Type* type = arena_->NewType();
  type->kind = TypeKind::kRecord;
  type->record = record;
  return type;
}

void MetadataFile::TypeReader::RequireSize(const Type& type, int depth) {
  if (type.kind == TypeKind::kRecord && !type.record->name.empty()) {
    TypeArena::NamedRecord& named = arena_->Named(type.record->name);
    if (named.state != TypeArena::NamedRecord::kComplete) {
      Read(named, depth + 1);
    }
  }
}

void MetadataFile::TypeReader::Read(TypeArena::NamedRecord& named, int depth) {
  if (depth > kMaxTypeDepth ||
      named.state == TypeArena::NamedRecord::kReading) {
    Cursor::Fail("a struct contains itself");
  }
  Declaration declaration;
  file_.Find(named.type->record->name, &declaration);
  named.state = TypeArena::NamedRecord::kReading;
  Cursor cursor = file_.At(static_cast<int32_t>(declaration.body));
  Cursor names = file_.At(cursor.Read<int32_t>());
  Cursor encodings = file_.At(cursor.Read<int32_t>());
  const size_t count = names.Count(sizeof(int32_t));
  if (encodings.Count(1) != count) {
    Cursor::Fail("a struct has not as many types as fields");
  }
  std::vector<std::string_view> fieldNames;
  std::vector<const Type*> types;
  for (size_t i = 0; i < count; i++) {
    fieldNames.push_back(file_.String(names.Read<int32_t>()));
    types.push_back(ReadType(encodings, depth + 1));
  }
  Complete(named.type, fieldNames, types,
           declaration.hasLayout ? &cursor : nullptr, depth);
  named.state = TypeArena::NamedRecord::kComplete;
}

void MetadataFile::TypeReader::Complete(
    Type* type, const std::vector<std::string_view>& names,
    const std::vector<const Type*>& types, Cursor* layout, int depth) {
  constexpr uint64_t kMaxSize = std::numeric_limits<int32_t>::max();
  auto& record = const_cast<Record&>(*type->record);
  uint64_t size = 0;
  uint64_t alignment = 1;
  if (layout != nullptr) {
    size = layout->Varint();
    alignment = layout->Varint();
    if (size > kMaxSize || alignment > kMaxSize || alignment == 0 ||
        (alignment & (alignment - 1)) != 0) {
      Cursor::Fail("a struct has no valid layout");
    }
  }
  std::vector<Field> fields;
  for (size_t i = 0; i < types.size(); i++) {
    if (IsVoidOrArrayOfIt(*types[i])) {
      Cursor::Fail("a field has no value");
    }
    RequireSize(*types[i], depth);
    Field field{names[i], types[i]};
    const uint64_t fieldSize = types[i]->size;
    if (layout != nullptr) {
      const uint64_t position = layout->Varint();
      const uint64_t bits = position >> 1;
      field.offset = static_cast<size_t>(bits / 8);
      field.bitOffset = static_cast<uint8_t>(bits % 8);
      uint64_t width = fieldSize * 8;
      if ((position & 1) != 0) {
        width = layout->Varint();
        if (width == 0 || width > fieldSize * 8 || fieldSize > 8) {
          Cursor::Fail("a bitfield has no valid width");
        }
        field.bitWidth = static_cast<uint8_t>(width);
      } else if (field.bitOffset != 0) {
        Cursor::Fail("a field starts inside a byte");
      }
      if (bits > size * 8 || width > size * 8 - bits) {
        Cursor::Fail("a field is outside its struct");
      }
    } else {
      const uint64_t offset =
          record.isUnion ? 0 : AlignTo(size, types[i]->alignment);
      field.offset = static_cast<size_t>(offset);
      size = std::max(size, offset + fieldSize);
      alignment = std::max<uint64_t>(alignment, types[i]->alignment);
      if (size > kMaxSize) {
        Cursor::Fail("a struct is too large");
      }
    }
    fields.push_back(field);
  }
  if (layout == nullptr) {
    size = AlignTo(size, alignment);
  }
  for (const Field& field : fields) {
    if (field.name.empty() && field.type->kind == TypeKind::kRecord) {
      for (Field member : field.type->record->fields) {
        member.offset += field.offset;
        record.fields.push_back(member);
      }
    } else {
      record.fields.push_back(field);
    }
  }
  record.hasEmptyArray =
      std::any_of(types.begin(), types.end(),
                  [](const Type* field) { return HasEmptyArray(*field); });
  type->size = static_cast<size_t>(size);
  type->alignment = static_cast<size_t>(alignment);
}

const Type* MetadataFile::TypeReader::ReadType(Cursor& cursor, int depth) {
  if (depth > kMaxTypeDepth) {
    Cursor::Fail("a type is nested too deeply");
  }
  const bool wideLong = file_.model_.longSize == 8;
  switch (const uint8_t encoding = cursor.Read<uint8_t>()) {
    case kVoid:
      return Simple(TypeKind::kVoid);
    case kBool:
      return Simple(TypeKind::kBool);
    case kShort:
      return Simple(TypeKind::kInt16);
    case kUShort:
      return Simple(TypeKind::kUint16);
    case kInt:
      return Simple(TypeKind::kInt32);
    case kUInt:
      return Simple(TypeKind::kUint32);
    case kLong:
      return Simple(wideLong ? TypeKind::kInt64 : TypeKind::kInt32);
    case kULong:
      return Simple(wideLong ? TypeKind::kUint64 : TypeKind::kUint32);
    case kLongLong:
      return Simple(TypeKind::kInt64);
    case kULongLong:
      return Simple(TypeKind::kUint64);
    case kChar:
    case kCharS:
      return Simple(TypeKind::kInt8);
    case kUChar:
      return Simple(TypeKind::kUint8);
    case kUnichar:
      return Simple(TypeKind::kUnichar);
    case kCString:
      return Simple(TypeKind::kCString);
    case kFloat:
      return Simple(TypeKind::kFloat);
    case kDouble:
      return Simple(TypeKind::kDouble);
    case kStructReference:
    case kUnionReference: {
      const Type* type = Named(file_.String(cursor.Read<int32_t>()));
      if (type->record->isUnion != (encoding == kUnionReference)) {
        Cursor::Fail("a struct is described as a union");
      }
      return type;
    }
    case kPointer:
      return NewPointer(TypeKind::kPointer, ReadType(cursor, depth + 1));
    case kConstantArray: {
      const int32_t length = cursor.Read<int32_t>();
      const Type* element = ReadType(cursor, depth + 1);
      RequireSize(*element, depth);
      if (length < 0 ||
          static_cast<uint64_t>(length) * element->size >
              static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
        Cursor::Fail("an array has no valid length");
      }
      Type* type = arena_->NewType();
      type->kind = TypeKind::kArray;
      type->element = element;
      type->length = static_cast<uint32_t>(length);
      type->size = type->length * element->size;
      type->alignment = element->alignment;
      return type;
    }
    case kIncompleteArray: {
      Type* type = arena_->NewType();
      type->kind = TypeKind::kIncompleteArray;
      type->element = ReadType(cursor, depth + 1);
      RequireSize(*type->element, depth);
      type->alignment = type->element->alignment;
      return type;
    }
    case kFunctionPointer: {
      Type* type = NewPointer(TypeKind::kFunctionPointer, nullptr);
      const size_t count = cursor.Read<uint8_t>();
      type->signature = ReadSignature(cursor, count, depth + 1);
      return type;
    }
    case kAnonymousStruct:
    case kAnonymousUnion: {
      const size_t count = cursor.Read<uint8_t>();
      std::vector<std::string_view> names;
      for (size_t i = 0; i < count; i++) {
        names.push_back(file_.String(cursor.Read<int32_t>()));
      }
      std::vector<const Type*> types;
      for (size_t i = 0; i < count; i++) {
        types.push_back(ReadType(cursor, depth + 1));
      }
      Type* type = NewRecordType({}, encoding == kAnonymousUnion);
      const bool hasLayout = cursor.Read<uint8_t>() != 0;
      Complete(type, names, types, hasLayout ? &cursor : nullptr, depth);
      return type;
    }

    // Read only so that the types after them are found.
    case kVaList:
    case kSelector:
    case kClass:
    case kProtocol:
    case kInstanceType:
      return Simple(TypeKind::kUnsupported);
    case kId:
      cursor.Skip(sizeof(int32_t));  // protocols
      return Simple(TypeKind::kUnsupported);
    case kInterfaceReference:
      cursor.Skip(2 * sizeof(int32_t));  // name, protocols
      return Simple(TypeKind::kUnsupported);
    case kInterfaceIndex:
      cursor.Skip(sizeof(uint16_t));
      return Simple(TypeKind::kUnsupported);
    case kVector: {
      const int32_t lanes = cursor.Read<int32_t>();
      const Type* element = ReadType(cursor, depth + 1);
      if (lanes < 0 || lanes > kMaxLanes) {
        Cursor::Fail("a vector has no valid length");
      }
      const uint64_t bytes = uint64_t{static_cast<uint32_t>(lanes)} *
                             static_cast<uint64_t>(element->size);
      if (bytes > std::numeric_limits<int32_t>::max() / 2) {
        Cursor::Fail("a vector is too large");
      }
      Type* type = arena_->NewType();
      type->size = 1;
      while (type->size < bytes) {
        type->size *= 2;
      }
      type->alignment = std::min<size_t>(type->size, 16);
      return type;
    }
    case kBlock: {
      const size_t count = cursor.Read<uint8_t>();
      ReadSignature(cursor, count, depth + 1);
      return Simple(TypeKind::kUnsupported);
    }
    default:
      throw MetadataError("corrupt native metadata: unknown type " +
                          std::to_string(encoding));
  }
}

const Signature* MetadataFile::ReadSignature(const Declaration& function,
                                             TypeArena* arena) const {
  if (function.kind != DeclarationKind::kFunction) {
    Cursor::Fail("not a function");
  }
  Cursor types = At(At(static_cast<int32_t>(function.body)).Read<int32_t>());
  const size_t count = types.Count(1);
  TypeReader reader(*this, arena);
  const Signature* signature = reader.ReadSignature(types, count, 0);
  reader.Finish();
  return signature;
}

const Type* MetadataFile::ReadVariableType(const Declaration& variable,
                                           TypeArena* arena) const {
  if (variable.kind != DeclarationKind::kVariable) {
    Cursor::Fail("not a variable");
  }
  Cursor cursor = At(At(static_cast<int32_t>(variable.body)).Read<int32_t>());
  TypeReader reader(*this, arena);
  const Type* type = reader.ReadType(cursor, 0);
  reader.Finish();
  return type;
}

const Type* MetadataFile::ReadRecordType(const Declaration& record,
                                         TypeArena* arena) const {
  if (record.kind != DeclarationKind::kRecord) {
    Cursor::Fail("not a struct or union");
  }
  TypeReader reader(*this, arena);
  const Type* type = reader.Named(record.jsName);
  reader.Finish();
  return type;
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

}  // namespace nativescript::common::native
