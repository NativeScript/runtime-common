#ifndef NATIVESCRIPT_COMMON_LOADER_MODULE_RUN_SCOPE_H_
#define NATIVESCRIPT_COMMON_LOADER_MODULE_RUN_SCOPE_H_

#include <string>
#include <type_traits>

#include "ns/LoaderConfig.h"

namespace nativescript::common::loader {

// Runs `body` inside LoaderConfig::moduleRunScope, or directly without one.
// `body` must not throw a C++ exception.
template <typename Body>
void InModuleRunScope(const LoaderConfig& config, const std::string& name,
                      Body&& body) {
  if (config.moduleRunScope == nullptr) {
    body();
    return;
  }
  config.moduleRunScope(
      name.c_str(),
      [](void* data) {
        (*static_cast<std::remove_reference_t<Body>*>(data))();
      },
      &body);
}

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_MODULE_RUN_SCOPE_H_
