#ifndef NATIVESCRIPT_COMMON_PLATFORM_H_
#define NATIVESCRIPT_COMMON_PLATFORM_H_

#include <optional>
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

// `input` parsed by the WHATWG URL parser, as an absolute URL when `base` is
// empty, otherwise against `base`. `href` is the serialization, except that
// an http(s) URL keeps its authority as written by whichever of the two
// supplied it, when that spelling names the same URL: tooling matches module
// URLs against the origin it was configured with. Any thread.
struct ModuleUrl {
  bool parsed = false;
  bool http = false;  // the scheme is http or https
  std::string href;
};
ModuleUrl ParseModuleUrl(std::string_view input, std::string_view base);

// The key the blob URL store is looked up by for `input`: the URL serialized
// without its fragment. Empty when `input` is not an absolute blob: URL. Any
// thread.
std::string BlobStoreUrl(std::string_view input);

// A URL record's components, as the WHATWG URL parser serializes them.
struct UrlParts {
  std::string href;
  std::string protocol;  // the scheme and ':', lowercased: "file:"
  std::string host;      // host[:port]; empty when the URL has none
  std::string pathname;  // percent-encoded
  // The query without its '?'; empty for "?", nullopt when there is none.
  std::optional<std::string> query;
};

// `input` parsed by the WHATWG URL parser (the one behind JS `new URL()`), as
// an absolute URL when `base` is empty, otherwise against `base`. nullopt when
// either fails to parse. Any thread.
std::optional<UrlParts> ParseUrl(std::string_view input, std::string_view base);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_PLATFORM_H_
