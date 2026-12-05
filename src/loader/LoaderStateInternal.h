#ifndef NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_

#include <v8.h>

#include <memory>

#include "loader/RegistryTable.h"
#include "ns/IsolateState.h"
#include "ns/LoaderConfig.h"
#include "ns/loader/ImportMap.h"

namespace nativescript::common::loader {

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
};

// One isolate's loader state. It holds v8::Globals, so the runtime closes its
// state bag while the isolate is still alive.
struct ModuleLoaderState {
  std::shared_ptr<const LoaderConfig> config;
  bool closing = false;
  LoaderVocabulary vocabulary;
  RegistryTable<V8ModuleTraits> registry;
};

// Null for a null isolate: callers pass v8::Isolate::TryGetCurrent().
inline ModuleLoaderState* LoaderStateFor(v8::Isolate* isolate) {
  return isolate != nullptr ? IsolateState::For<ModuleLoaderState>(isolate)
                            : nullptr;
}

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_
