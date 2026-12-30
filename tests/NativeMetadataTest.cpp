// The metadata reader against files the generator wrote.
//
// Usage: NativeMetadataTest [<file.bin> <description>]...
// Without arguments, reads the committed fixtures. A description is what
// `metadata-generator describe` prints for the file.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "ns/native/MetadataFile.h"

using namespace nativescript::common::native;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    failures++;
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
  }
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  Check(in.good(), "open " + path);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

const uint8_t* Bytes(const std::string& data) {
  return reinterpret_cast<const uint8_t*>(data.data());
}

std::string Print(const Type& type);

std::string Print(const Signature& signature) {
  std::string result = "(";
  for (const Type* parameter : signature.parameters) {
    result += (result.size() > 1 ? ", " : "") + Print(*parameter);
  }
  return result + ") -> " + Print(*signature.result);
}

std::string Print(const Type& type) {
  switch (type.kind) {
    case TypeKind::kVoid:
      return "void";
    case TypeKind::kBool:
      return "bool";
    case TypeKind::kInt8:
      return "i8";
    case TypeKind::kUint8:
      return "u8";
    case TypeKind::kInt16:
      return "i16";
    case TypeKind::kUint16:
      return "u16";
    case TypeKind::kInt32:
      return "i32";
    case TypeKind::kUint32:
      return "u32";
    case TypeKind::kInt64:
      return "i64";
    case TypeKind::kUint64:
      return "u64";
    case TypeKind::kFloat:
      return "float";
    case TypeKind::kDouble:
      return "double";
    case TypeKind::kUnichar:
      return "unichar";
    case TypeKind::kCString:
      return "cstring";
    case TypeKind::kPointer:
      return "*" + Print(*type.element);
    case TypeKind::kFunctionPointer:
      return "fn" + Print(*type.signature);
    case TypeKind::kArray:
      return "[" + std::to_string(type.length) + "]" + Print(*type.element);
    case TypeKind::kIncompleteArray:
      return "[]" + Print(*type.element);
    case TypeKind::kRecord:
      return type.record->name.empty()
                 ? "record"
                 : "record " + std::string(type.record->name);
    case TypeKind::kUnsupported:
      return "unsupported";
  }
  return "?";
}

// `text`, a type as the generator describes it, in Print's words.
std::string Translate(const std::string& text, bool wideLong) {
  const std::map<std::string, std::string> words = {
      {"char", "i8"},
      {"char_s", "i8"},
      {"uchar", "u8"},
      {"short", "i16"},
      {"ushort", "u16"},
      {"int", "i32"},
      {"uint", "u32"},
      {"long", wideLong ? "i64" : "i32"},
      {"ulong", wideLong ? "u64" : "u32"},
      {"longlong", "i64"},
      {"ulonglong", "u64"},
      {"va_list", "unsupported"},
  };
  std::string result;
  for (size_t i = 0; i < text.size();) {
    if (!std::isalpha(static_cast<unsigned char>(text[i]))) {
      result += text[i++];
      continue;
    }
    size_t end = i;
    while (end < text.size() &&
           (std::isalnum(static_cast<unsigned char>(text[end])) ||
            text[end] == '_')) {
      end++;
    }
    const std::string word = text.substr(i, end - i);
    i = end;
    if (word == "struct" || word == "union") {
      result += "record";
      if (text.compare(i, 2, " {") == 0) {
        int depth = 0;
        do {
          depth += text[i] == '{' ? 1 : text[i] == '}' ? -1 : 0;
          i++;
        } while (depth > 0 || text[i - 1] != '}');
      } else {
        size_t name = i + 1;
        while (name < text.size() &&
               (std::isalnum(static_cast<unsigned char>(text[name])) ||
                text[name] == '_')) {
          name++;
        }
        result += text.substr(i, name - i);
        i = name;
      }
      continue;
    }
    auto it = words.find(word);
    result += it != words.end() ? it->second : word;
  }
  return result;
}

std::string Integer(int64_t value, bool isUnsigned) {
  return isUnsigned ? std::to_string(static_cast<uint64_t>(value))
                    : std::to_string(value);
}

int NumberIn(const std::string& line, const std::string& key) {
  return std::stoi(line.substr(line.find(key) + key.size()));
}

void CheckFile(const std::string& binPath, const std::string& textPath) {
  const std::string data = ReadFile(binPath);
  std::istringstream text(ReadFile(textPath));
  std::string line;
  std::getline(text, line);
  DataModel model;
  model.pointerSize = static_cast<uint8_t>(NumberIn(line, "pointer="));
  model.longSize = static_cast<uint8_t>(NumberIn(line, "long="));
  model.longLongAlignment =
      static_cast<uint8_t>(NumberIn(line, "longlong-align="));
  model.doubleAlignment = static_cast<uint8_t>(NumberIn(line, "double-align="));
  const MetadataFile file(Bytes(data), data.size(), model);

  std::getline(text, line);
  Check(file.ModuleCount() == 1, binPath + ": one module");
  const ModuleInfo module = file.Module(0);
  std::string moduleLine = "module " + std::string(module.name);
  for (std::string_view library : module.libraries) {
    moduleLine += " library=" + std::string(library);
  }
  Check(moduleLine == line, line);

  TypeArena arena;
  size_t declarations = 0;
  std::string enumName;
  std::vector<EnumMember> members;
  size_t member = 0;
  while (std::getline(text, line)) {
    if (line.rfind("  ", 0) == 0) {
      if (enumName.empty()) {
        continue;  // a record's field or layout
      }
      if (member >= members.size()) {
        Check(false, enumName + " has more members:" + line);
        continue;
      }
      const EnumMember& read = members[member++];
      std::string expected = line.substr(2);
      if (expected[0] == '.') {
        expected.erase(0, 1);
      }
      Check(expected == std::string(read.name) + " = " +
                            Integer(read.value, read.isUnsigned),
            enumName + line);
      continue;
    }
    Check(member == members.size(), enumName + " has fewer members");
    enumName.clear();
    members.clear();
    member = 0;

    declarations++;
    std::istringstream words(line);
    std::string kind, name, in, moduleName;
    words >> kind >> name >> in >> moduleName;
    std::string rest;
    std::getline(words, rest);
    std::string symbol = name;
    for (const char* attribute : {" name=", " introduced="}) {
      const std::string key = attribute;
      if (rest.rfind(key, 0) == 0) {
        const size_t end = rest.find(' ', 1);
        if (key == " name=") {
          symbol = rest.substr(key.size(), end - key.size());
        }
        rest = end == std::string::npos ? "" : rest.substr(end);
      }
    }
    if (!rest.empty()) {
      rest.erase(0, 1);
    }

    Declaration found;
    if (!file.Find(name, &found)) {
      Check(false, "find " + name);
      continue;
    }
    Check(found.jsName == name && found.name == symbol, "names of " + name);
    Check(file.Module(found.module).name == moduleName, "module of " + name);
    if (kind == "function") {
      Check(found.kind == DeclarationKind::kFunction, line);
      const std::string read = Print(*file.ReadSignature(found, &arena));
      Check(read == Translate(rest, model.longSize == 8),
            line + "\n     read " + read);
    } else if (kind == "variable") {
      Check(found.kind == DeclarationKind::kVariable, line);
      const std::string read = Print(*file.ReadVariableType(found, &arena));
      Check(read == Translate(rest, model.longSize == 8),
            line + "\n     read " + read);
    } else if (kind == "enum") {
      Check(found.kind == DeclarationKind::kEnum, line);
      members = file.ReadEnum(found);
      enumName = name;
    } else if (kind == "constant") {
      const std::string value = rest.substr(2);
      if (found.kind == DeclarationKind::kInteger) {
        Check(Integer(found.integer, found.isUnsigned) == value, line);
      } else {
        Check(found.kind == DeclarationKind::kSource && found.source == value,
              line);
      }
    } else {
      Check(found.kind == DeclarationKind::kRecord, line);
    }
  }
  Check(member == members.size(), enumName + " has fewer members");
  Check(file.Names().size() == declarations, binPath + ": Names()");
  Declaration none;
  Check(!file.Find("no_such_name", &none) && !file.Find("", &none),
        binPath + ": absent names");
}

// The fixture has what the compiler made of a record as constants:
// <record>_SIZE, <record>_ALIGN and <record>_AT_<field>.
void CheckLayouts(const std::string& path, const DataModel& model) {
  const std::string data = ReadFile(path);
  const MetadataFile file(Bytes(data), data.size(), model);
  TypeArena arena;
  const auto constant = [&](const std::string& name) {
    Declaration declaration;
    return file.Find(name, &declaration) ? declaration.integer : -1;
  };
  for (const std::string name : {"mixed", "either", "aligned", "bits"}) {
    const std::string where = path + ": " + name;
    Declaration declaration;
    Check(file.Find(name, &declaration), where);
    const Type* type = file.ReadRecordType(declaration, &arena);
    Check(static_cast<int64_t>(type->size) == constant(name + "_SIZE"),
          where + " size");
    Check(static_cast<int64_t>(type->alignment) == constant(name + "_ALIGN"),
          where + " alignment");
    for (const Field& field : type->record->fields) {
      const std::string of = std::string(field.name);
      Check(field.bitWidth != 0 || static_cast<int64_t>(field.offset) ==
                                       constant(name + "_AT_" + of),
            where + "." + of);
    }
  }

  Declaration declaration;
  file.Find("mixed", &declaration);
  const Type* mixed = file.ReadRecordType(declaration, &arena);
  const std::vector<Field>& fields = mixed->record->fields;
  std::string names;
  for (const Field& field : fields) {
    names += std::string(field.name) + " ";
  }
  Check(names == "a b c d e f g h i next j k l m n ", path + ": " + names);
  Check(fields[9].type->element == mixed, path + ": a struct leads to itself");

  file.Find("pair", &declaration);
  const Type* second = file.ReadVariableType(declaration, &arena);
  const Type* first = second->record->fields[0].type;
  Check(second->size == first->size && first->size == 2u * model.pointerSize &&
            first->record->fields[0].type->element == second,
        path + ": two structs that lead to each other");

  file.Find("bits", &declaration);
  const std::vector<Field>& bits =
      file.ReadRecordType(declaration, &arena)->record->fields;
  Check(bits[1].offset == 0 && bits[1].bitOffset == 3 && bits[1].bitWidth == 13,
        path + ": a bitfield");

  // Another file's description of the same header.
  TypeArena other;
  file.Find("mixed", &declaration);
  Check(IsSameRecord(*mixed, *file.ReadRecordType(declaration, &other)),
        path + ": the same record");
  file.Find("point", &declaration);
  Check(!IsSameRecord(*mixed, *file.ReadRecordType(declaration, &other)),
        path + ": another record");
}

template <typename Body>
bool Rejects(Body&& body) {
  try {
    body();
  } catch (const MetadataError&) {
    return true;
  }
  return false;
}

// Print() with the layout of the records, also of those behind `depth`
// pointers.
std::string PrintLayout(const Type& type, int depth) {
  std::string result = Print(type) + ":" + std::to_string(type.size);
  if (type.kind == TypeKind::kPointer && depth > 0) {
    result += " " + PrintLayout(*type.element, depth - 1);
  } else if (type.kind == TypeKind::kRecord) {
    for (const Field& field : type.record->fields) {
      const Type* value = field.type;
      while (value->kind == TypeKind::kArray ||
             value->kind == TypeKind::kIncompleteArray) {
        value = value->element;
      }
      Check(value->kind != TypeKind::kVoid, "a field without a value");
      result += " " + std::to_string(field.offset) + "=" +
                PrintLayout(*field.type, depth);
    }
  }
  return result;
}

std::string ReadLayouts(const MetadataFile& file,
                        const Declaration& declaration, TypeArena* arena) {
  try {
    std::vector<const Type*> types;
    if (declaration.kind == DeclarationKind::kFunction) {
      const Signature* signature = file.ReadSignature(declaration, arena);
      types = signature->parameters;
      types.push_back(signature->result);
    } else if (declaration.kind == DeclarationKind::kVariable) {
      types.push_back(file.ReadVariableType(declaration, arena));
    } else if (declaration.kind == DeclarationKind::kRecord) {
      types.push_back(file.ReadRecordType(declaration, arena));
    } else if (declaration.kind == DeclarationKind::kEnum) {
      file.ReadEnum(declaration);
    }
    std::string result;
    for (const Type* type : types) {
      result += PrintLayout(*type, 2) + "; ";
    }
    return result;
  } catch (const MetadataError&) {
    return "refused";
  }
}

// Every declaration a damaged file lists reads in bounds or is refused, and
// one that is refused does not change what the next ones read as. The
// sanitizers of the host test job see a read outside the copy.
void ReadEverything(const std::vector<uint8_t>& bytes, const DataModel& model) {
  try {
    const MetadataFile file(bytes.data(), bytes.size(), model);
    std::vector<std::string_view> names = file.Names();
    for (int pass = 0; pass < 2; pass++) {
      TypeArena shared;
      for (std::string_view name : names) {
        try {
          TypeArena arena;
          Declaration declaration;
          if (!file.Find(name, &declaration)) {
            continue;
          }
          file.Module(declaration.module);
          const std::string alone = ReadLayouts(file, declaration, &arena);
          const std::string after = ReadLayouts(file, declaration, &shared);
          Check(alone == after, std::string(name) + " reads as " + alone +
                                    " and after others as " + after);
        } catch (const MetadataError&) {
        }
      }
      std::reverse(names.begin(), names.end());
    }
  } catch (const MetadataError&) {
  }
}

void TestDamagedFiles(const std::string& path, const DataModel& model) {
  const std::string data = ReadFile(path);
  for (size_t size = 0; size < data.size(); size++) {
    ReadEverything({Bytes(data), Bytes(data) + size}, model);
  }
  std::vector<uint8_t> bytes(Bytes(data), Bytes(data) + data.size());
  for (size_t i = 12; i < bytes.size(); i++) {
    const uint8_t original = bytes[i];
    for (const uint8_t value : {0x00, 0x7f, 0x80, 0xff}) {
      bytes[i] = value;
      ReadEverything(bytes, model);
    }
    bytes[i] = original;
  }

  Check(Rejects([&] { MetadataFile(Bytes(data), 0, model); }), "empty file");
  Check(Rejects([&] { MetadataFile(Bytes(data), 11, model); }), "short header");
  std::string changed = data;
  changed[0] = 'X';
  Check(Rejects([&] { MetadataFile(Bytes(changed), changed.size(), model); }),
        "magic");
  changed = data;
  changed[4]++;
  Check(Rejects([&] { MetadataFile(Bytes(changed), changed.size(), model); }),
        "version");
  DataModel other = model;
  other.longSize = other.longSize == 8 ? 4 : 8;
  Check(Rejects([&] { MetadataFile(Bytes(data), data.size(), other); }),
        "another ABI");
}

// The generator's tests check the same numbers.
void TestHash() {
  Check(HashName("") == 0xEC889E, "hash of nothing");
  Check(HashName("a") == 0x95343B, "hash of a");
  Check(HashName("ab") == 0x7603E0, "hash of ab");
  Check(HashName("sqlite3_open") == 0x639F2F, "hash of sqlite3_open");
  Check(HashName("NSString") == 0xDC02DF, "hash of NSString");
  Check(HashName("na\xc3\xafve") == 0x084861, "hash of naive");
  Check(HashName("\xc3\xa9") == 0x6CE27C, "hash of e acute");
  Check(HashName("\xf0\x9f\x98\x80x") == 0x79F255, "hash of an emoji");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc > 1) {
    for (int i = 1; i + 1 < argc; i += 2) {
      CheckFile(argv[i], argv[i + 1]);
    }
  } else {
    TestHash();
    const std::string fixtures = NS_TEST_FIXTURES "/native/fixture-";
    const std::pair<const char*, DataModel> abis[] = {
        {"arm64-v8a", {8, 8, 8, 8}},
        {"armeabi-v7a", {4, 4, 8, 8}},
        {"x86", {4, 4, 4, 4}},
        {"x86_64", {8, 8, 8, 8}},
    };
    for (const auto& [abi, model] : abis) {
      CheckFile(fixtures + abi + ".bin", fixtures + abi + ".txt");
      CheckLayouts(fixtures + abi + ".bin", model);
    }
    TestDamagedFiles(fixtures + "arm64-v8a.bin", DataModel{8, 8, 8, 8});
  }
  if (failures > 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  return 0;
}
