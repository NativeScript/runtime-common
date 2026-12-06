#ifndef NATIVESCRIPT_COMMON_LOADER_COMMON_JS_H_
#define NATIVESCRIPT_COMMON_LOADER_COMMON_JS_H_

#include <v8.h>

#include <string_view>

#include "ns/JsError.h"
#include "ns/loader/RequireResolver.h"

// require()'s resolution for one isolate: ResolveRequire with the isolate's
// LoaderConfig, its package.json memo, and a memo of what each (directory,
// specifier) resolved to. InvalidateModules clears both memos.
// Isolate thread, under the Locker, once loader::InstallLoader has run.
namespace nativescript::common::loader {

// What `specifier` from `fromDir` (empty for appRoot) last resolved to,
// without touching the file system; null when it has not resolved to
// anything since the memos were last cleared. Valid until the next call into
// this header or InvalidateModules. The file may have gone since: a caller that
// no longer holds the module at its `path` resolves again with
// ResolveRequireFor.
const RequireResolution* CachedRequireResolution(v8::Isolate* isolate,
                                                 std::string_view specifier,
                                                 std::string_view fromDir);

// ResolveRequire, always probing; a resolution that found something is
// remembered for CachedRequireResolution.
RequireResolution ResolveRequireFor(v8::Isolate* isolate,
                                    std::string_view specifier,
                                    std::string_view fromDir);

// What require() throws for an unresolved or kInvalidPackage resolution: an
// Error whose message is RequireErrorMessage and whose `code` is
// RequireErrorCode, plus an empty `requireStack` for MODULE_NOT_FOUND, as in
// Node.
JsError RequireError(v8::Isolate* isolate, const RequireResolution& resolution);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_COMMON_JS_H_
