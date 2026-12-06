#include "ns/loader/EvaluationPolicy.h"

#include <string>

#include "ns/Platform.h"

namespace nativescript::common::loader {

ModuleEvaluationOptions ModuleEvaluationOptions::Require(
    ModuleEvaluationPolicy policy) {
  ModuleEvaluationOptions options;
  options.policy = policy;
  if (policy == ModuleEvaluationPolicy::kSyncPumping) {
    options.deadlineSeconds = kModuleSettleSeconds;
    options.timeoutBehavior = TimeoutBehavior::kThrow;
  }
  return options;
}

bool IsEsModuleEntry(std::string_view pathOrUrl) {
  constexpr std::string_view kMjs = ".mjs";
  if (pathOrUrl.size() >= kMjs.size() &&
      pathOrUrl.substr(pathOrUrl.size() - kMjs.size()) == kMjs) {
    return true;
  }
  return !platform::NormalizeHttpModuleUrl(std::string(pathOrUrl)).empty();
}

}  // namespace nativescript::common::loader
