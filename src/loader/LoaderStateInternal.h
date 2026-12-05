#ifndef NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_

#include <v8.h>

#include <memory>

#include "ns/IsolateState.h"
#include "ns/LoaderConfig.h"

namespace nativescript::common::loader {

// One isolate's loader state.
struct ModuleLoaderState {
  std::shared_ptr<const LoaderConfig> config;
  bool closing = false;
};

inline ModuleLoaderState* LoaderStateFor(v8::Isolate* isolate) {
  return IsolateState::For<ModuleLoaderState>(isolate);
}

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_INTERNAL_H_
