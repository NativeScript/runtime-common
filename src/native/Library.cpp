#include "ns/native/Library.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "native/LibraryInternal.h"
#include "native/NativeState.h"
#include "ns/V8Helpers.h"

namespace nativescript::common::native {

std::unique_ptr<Library> Library::Open(const std::string& path) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT || errno == ENOTDIR) {
      return nullptr;
    }
    throw MetadataError(std::strerror(errno));
  }
  struct stat info;
  void* bytes = MAP_FAILED;
  if (fstat(fd, &info) == 0 && info.st_size > 0) {
    bytes = mmap(nullptr, static_cast<size_t>(info.st_size), PROT_READ,
                 MAP_PRIVATE, fd, 0);
  }
  close(fd);
  if (bytes == MAP_FAILED) {
    throw MetadataError("the file is empty or can't be mapped");
  }
  return std::unique_ptr<Library>(new Library(
      static_cast<const uint8_t*>(bytes), static_cast<size_t>(info.st_size)));
}

Library::Library(const uint8_t* bytes, size_t size)
    : bytes_(bytes), size_(size) {
  try {
    file_.emplace(bytes, size, DataModel::Current());
  } catch (...) {
    munmap(const_cast<uint8_t*>(bytes), size);
    throw;
  }
}

Library::~Library() { munmap(const_cast<uint8_t*>(bytes_), size_); }

bool Library::Describes(std::string_view module) const {
  for (size_t i = 0; i < file_->ModuleCount(); i++) {
    if (file_->Module(i).name == module) {
      return true;
    }
  }
  return false;
}

const Signature* Library::SignatureOf(const Declaration& function) {
  const Signature*& signature = signatures_[function.jsName];
  if (signature == nullptr) {
    signature = file_->ReadSignature(function, &arena_);
  }
  return signature;
}

const Type* Library::TypeOfVariable(const Declaration& variable) {
  const Type*& type = variables_[variable.jsName];
  if (type == nullptr) {
    type = file_->ReadVariableType(variable, &arena_);
  }
  return type;
}

void* Library::Address(const Declaration& declaration, std::string* reason) {
  const std::string symbol(declaration.name);
  const ModuleInfo module = file_->Module(declaration.module);
  if (module.libraries.empty()) {
    // The app or a library it already loaded has it, or nothing does.
    if (void* address = dlsym(RTLD_DEFAULT, symbol.c_str())) {
      return address;
    }
    *reason = "is not exported by any loaded library";
    return nullptr;
  }
  std::string failures;
  std::string searched;
  for (std::string_view name : module.libraries) {
    const std::string library(name);
    std::string error;
    void* handle = platform::LoadNativeLibrary(library, &error);
    if (handle == nullptr) {
      failures += (failures.empty() ? "" : "; ") + library +
                  " can't be loaded: " + error;
      continue;
    }
    if (void* address = dlsym(handle, symbol.c_str())) {
      return address;
    }
    searched += (searched.empty() ? "" : ", ") + library;
  }
  *reason = searched.empty() ? "is not available: " + failures
                             : "is not exported by " + searched +
                                   (failures.empty() ? "" : "; " + failures);
  return nullptr;
}

namespace {

v8::Local<v8::Value> EnumObject(v8::Local<v8::Context> context,
                                const std::vector<EnumMember>& members) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::Local<v8::Object> result = v8::Object::New(isolate);
  for (const EnumMember& member : members) {
    v8::HandleScope scope(isolate);
    v8::Local<v8::String> name = ToV8String(isolate, member.name);
    v8::Local<v8::Value> value =
        IntegerValue(isolate, member.value, member.isUnsigned);
    // Both ways, as a TypeScript enum: of several names for a value, the last
    // one is what the value maps to.
    v8::Local<v8::String> key;
    if (!value->ToString(context).ToLocal(&key) ||
        result->CreateDataProperty(context, name, value).IsNothing() ||
        result->CreateDataProperty(context, key, name).IsNothing()) {
      throw Terminated();
    }
  }
  if (result->SetIntegrityLevel(context, v8::IntegrityLevel::kFrozen)
          .IsNothing()) {
    throw Terminated();
  }
  return result;
}

v8::Local<v8::Value> Evaluate(v8::Local<v8::Context> context,
                              std::string_view source) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::TryCatch tc(isolate);
  v8::Local<v8::Script> script;
  v8::Local<v8::Value> value;
  if (!v8::Script::Compile(context, ToV8String(isolate, source))
           .ToLocal(&script) ||
      !script->Run(context).ToLocal(&value)) {
    JsError::ThrowCaught(isolate, tc, "evaluating a constant: ");
  }
  return value;
}

std::string Unsupported(const Signature& signature) {
  const auto reason = [](const Type& type) {
    return type.kind == TypeKind::kRecord
               ? "takes or returns a struct by value, which the runtime does "
                 "not support yet"
               : "has a type the runtime can't convert";
  };
  for (const Type* parameter : signature.parameters) {
    if (!IsCallable(*parameter)) {
      return reason(*parameter);
    }
  }
  return reason(*signature.result);
}

Member Found(v8::Local<v8::Value> value, bool isConstant = true) {
  return {MemberStatus::kFound, value, isConstant, {}};
}

Member Missing(MemberStatus status, std::string reason) {
  return {status, {}, true, std::move(reason)};
}

Member ReadMember(v8::Local<v8::Context> context, NativeState& state,
                  Library& library, std::string_view name) {
  Declaration declaration;
  if (!library.file().Find(name, &declaration)) {
    return {};
  }
  std::string reason;
  switch (declaration.kind) {
    case DeclarationKind::kFunction: {
      const Signature* signature = library.SignatureOf(declaration);
      if (!IsCallable(*signature)) {
        return Missing(MemberStatus::kUnsupported, Unsupported(*signature));
      }
      void* address = library.Address(declaration, &reason);
      if (address == nullptr) {
        return Missing(MemberStatus::kNoSymbol, std::move(reason));
      }
      return Found(NewNativeFunction(context, state, address, *signature,
                                     declaration.jsName));
    }
    case DeclarationKind::kVariable: {
      const Type* type = library.TypeOfVariable(declaration);
      if (type->kind != TypeKind::kArray &&
          type->kind != TypeKind::kIncompleteArray && !HasMemoryForm(*type)) {
        return Missing(MemberStatus::kUnsupported,
                       type->kind == TypeKind::kRecord
                           ? "is a struct, which the runtime does not support "
                             "yet"
                           : "has a type the runtime can't convert");
      }
      void* address = library.Address(declaration, &reason);
      if (address == nullptr) {
        return Missing(MemberStatus::kNoSymbol, std::move(reason));
      }
      return Found(ReadMemory(context, state, *type, address, {}), false);
    }
    case DeclarationKind::kInteger:
      return Found(IntegerValue(state.isolate, declaration.integer,
                                declaration.isUnsigned));
    case DeclarationKind::kEnum:
      return Found(EnumObject(context, library.file().ReadEnum(declaration)));
    case DeclarationKind::kSource:
      return Found(Evaluate(context, declaration.source));
    case DeclarationKind::kRecord:
      return Missing(MemberStatus::kUnsupported,
                     "is a struct, which the runtime does not support yet");
    case DeclarationKind::kOther:
      break;
  }
  return Missing(MemberStatus::kUnsupported, "is not a C declaration");
}

}  // namespace

Library* OpenLibrary(v8::Isolate* isolate, const std::string& path,
                     std::string_view module) {
  NativeState& state = RequireState(isolate);
  try {
    auto it = state.libraries.find(path);
    if (it == state.libraries.end()) {
      std::unique_ptr<Library> library = Library::Open(path);
      if (library == nullptr) {
        return nullptr;
      }
      it = state.libraries.emplace(path, std::move(library)).first;
    }
    return it->second->Describes(module) ? it->second.get() : nullptr;
  } catch (const MetadataError& error) {
    throw JsError("cannot use the metadata in " + path + ": " + error.what());
  }
}

Member GetMember(v8::Local<v8::Context> context, Library* library,
                 std::string_view name) {
  NativeState& state = RequireState(v8::Isolate::GetCurrent());
  try {
    return ReadMember(context, state, *library, name);
  } catch (const MetadataError& error) {
    throw JsError("cannot read the metadata of " + std::string(name) + ": " +
                  error.what());
  } catch (const BadValue& error) {
    throw JsError(std::string(name) + ": " + error.what(), error.type());
  }
}

}  // namespace nativescript::common::native
