#include "ns/loader/LoaderState.h"

#include <cstdlib>
#include <utility>

#include "loader/LoaderStateInternal.h"
#include "ns/Trace.h"

namespace nativescript::common::loader {

void InstallLoader(v8::Isolate* isolate,
                   std::shared_ptr<const LoaderConfig> config) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state != nullptr) {
    state->config = std::move(config);
  }
}

std::shared_ptr<const LoaderConfig> CaptureLoaderConfig(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr ? state->config : nullptr;
}

const LoaderConfig& LoaderConfigFor(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    static const LoaderConfig kClosed;
    return kClosed;
  }
  if (state->config == nullptr) [[unlikely]] {
    Logf("NativeScript: the module loader was used before InstallLoader");
    std::abort();
  }
  return *state->config;
}

void Quiesce(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state != nullptr) {
    state->closing = true;
  }
}

bool IsClosing(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state == nullptr || state->closing;
}

}  // namespace nativescript::common::loader
