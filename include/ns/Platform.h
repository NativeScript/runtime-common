#ifndef NATIVESCRIPT_COMMON_PLATFORM_H_
#define NATIVESCRIPT_COMMON_PLATFORM_H_

#include <string>
#include <string_view>

// Implemented once by each runtime, in the binary the core links into. None of
// these may call back into the core.
namespace nativescript::common::platform {

enum class TraceCategory {
  kEsm,       // module resolution, compilation, linking, evaluation
  kFetch,     // the HTTP module transport
  kRegistry,  // module registry mutation and invalidation
};

// One unconditional diagnostic line (iOS os_log, Android logcat).
void Log(std::string_view message);

// Whether `category` is being traced. Called on every traced path, from any
// thread, so it should cost no more than a load.
bool TraceEnabled(TraceCategory category);
void Trace(TraceCategory category, std::string_view message);

// The loader's spelling of `input` as an absolute http(s) module URL: the
// WHATWG href with the authority as written; `input` itself when the parser
// rejects it but it starts with a lowercase http(s) scheme; empty when it is
// not an http(s) URL.
std::string NormalizeHttpModuleUrl(const std::string& input);

// The WHATWG origin of an absolute http(s) URL; empty for anything else.
std::string HttpUrlOrigin(const std::string& url);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_PLATFORM_H_
