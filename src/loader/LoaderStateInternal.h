#ifndef NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_

#include <v8.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

#include "loader/GraphLoadInternal.h"
#include "loader/ImportInternal.h"
#include "loader/RegistryTable.h"
#include "ns/IsolateState.h"
#include "ns/LoaderConfig.h"
#include "ns/loader/CodeCache.h"
#include "ns/loader/ImportMap.h"
#include "ns/loader/PackageJson.h"
#include "ns/loader/RequireResolver.h"

namespace nativescript::common::loader {

// How import took a .js file, for as long as it still has this Stat.
struct DetectedModuleFormat {
  uint64_t size = 0;
  std::string freshnessToken;
  ModuleFormat format = ModuleFormat::kNone;
};

struct V8ModuleTraits {
  using Env = v8::Isolate*;
  using Ref = v8::Local<v8::Module>;
  using Stored = v8::Global<v8::Module>;

  static bool IsEmpty(const Ref& module) { return module.IsEmpty(); }
  static int Hash(const Ref& module) { return module->GetIdentityHash(); }
  static Ref Get(Env isolate, const Stored& stored) {
    return stored.Get(isolate);
  }
  static void Store(Env isolate, Stored& stored, const Ref& module) {
    stored.Reset(isolate, module);
  }
  static bool IsStoredEmpty(const Stored& stored) { return stored.IsEmpty(); }
  // Global == Local and Global == Global compare the objects the handles
  // name without making a handle.
  static bool Holds(const Stored& stored, const Ref& module) {
    return stored == module;
  }
  static bool SameStored(const Stored& a, const Stored& b) { return a == b; }
  // The registry's writes run in the caller's HandleScope and return no
  // handle, so the Local read here must not outlive the call.
  static int StoredHash(Env isolate, const Stored& stored) {
    v8::HandleScope handleScope(isolate);
    return stored.Get(isolate)->GetIdentityHash();
  }
};

// One isolate's loader state. It holds v8::Globals, so the runtime closes its
// state bag while the isolate is still alive.
struct ModuleLoaderState {
#ifndef NDEBUG
  // Aborts when an installed loader's state closes before loader::Quiesce.
  ~ModuleLoaderState();
#endif

  std::shared_ptr<const LoaderConfig> config;
  bool closing = false;
  // A RunMainEntry or HoldBoot is running.
  bool booting = false;
  LoaderVocabulary vocabulary;
  RegistryTable<V8ModuleTraits> registry;
  GraphLoaderState graph;
  ImportState imports;
  // By path; only files with a freshness token.
  std::unordered_map<std::string, DetectedModuleFormat> detectedFormats;
  // The target of the require(esm) facade being instantiated, for its
  // resolver; empty otherwise.
  v8::Global<v8::Module> pendingFacadeTarget;
  // require()'s memos (ns/loader/CommonJs.h); InvalidateModules clears both.
  PackageJsonCache packages;
  RequireResolveCache requireResolutions;
};

// Null for a null isolate: callers pass v8::Isolate::TryGetCurrent().
inline ModuleLoaderState* LoaderStateFor(v8::Isolate* isolate) {
  return isolate != nullptr ? IsolateState::For<ModuleLoaderState>(isolate)
                            : nullptr;
}

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_
