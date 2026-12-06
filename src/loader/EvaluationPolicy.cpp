#include "ns/loader/EvaluationPolicy.h"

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

}  // namespace nativescript::common::loader
