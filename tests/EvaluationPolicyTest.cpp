#include <cstdio>
#include <string>

#include "ns/loader/EvaluationPolicy.h"

namespace {

namespace loader = nativescript::common::loader;
using Options = loader::ModuleEvaluationOptions;
using Policy = loader::ModuleEvaluationPolicy;

int failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    failures++;
    std::fprintf(stderr, "FAIL %s\n", what);
  }
}

void RequireOptions() {
  const Options strict = Options::Require(Policy::kSyncStrict);
  Check(strict.policy == Policy::kSyncStrict, "strict: policy");
  Check(strict.deadlineSeconds == 0, "strict: no deadline");
  Check(strict.timeoutBehavior == Options::TimeoutBehavior::kReturnPending,
        "strict: no timeout behaviour");
  Check(!strict.pumpPlatformWork, "strict: no platform work");

  const Options pumping = Options::Require(Policy::kSyncPumping);
  Check(pumping.policy == Policy::kSyncPumping, "pumping: policy");
  Check(pumping.deadlineSeconds == loader::kModuleSettleSeconds,
        "pumping: the settle limit");
  Check(pumping.timeoutBehavior == Options::TimeoutBehavior::kThrow,
        "pumping: throws at the deadline");
  Check(!pumping.pumpPlatformWork, "pumping: no platform work");

  const Options async = Options::Require(Policy::kAsync);
  Check(async.policy == Policy::kAsync && async.deadlineSeconds == 0,
        "async: defaults");

  // The require factory's JS passes these numbers back.
  Check(static_cast<int>(Policy::kSyncStrict) == 0 &&
            static_cast<int>(Policy::kSyncPumping) == 1 &&
            static_cast<int>(Policy::kAsync) == 2,
        "policy values");
}

void EsModuleEntries() {
  Check(loader::IsEsModuleEntry("/app/main.mjs"), "a .mjs path");
  Check(!loader::IsEsModuleEntry("/app/main.js"), "a .js path");
  Check(!loader::IsEsModuleEntry("/app/main.cjs"), "a .cjs path");
  Check(!loader::IsEsModuleEntry("/app/main.mjs.map"), "a source map");
  Check(!loader::IsEsModuleEntry("/app/mjs"), "no dot");
  Check(!loader::IsEsModuleEntry(""), "empty");
  Check(loader::IsEsModuleEntry("http://h.test/main.js"), "an http URL");
  Check(loader::IsEsModuleEntry("https://h.test/main"), "an https URL");
  Check(!loader::IsEsModuleEntry("file:///app/main.js"), "a file URL");
}

}  // namespace

int main() {
  RequireOptions();
  EsModuleEntries();
  if (failures > 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("passed\n");
  return 0;
}
