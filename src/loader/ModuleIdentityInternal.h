#ifndef NATIVESCRIPT_COMMON_LOADER_MODULE_IDENTITY_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_MODULE_IDENTITY_INTERNAL_H_

#include <string>
#include <string_view>

#include "ns/LoaderConfig.h"

namespace nativescript::common::loader {

// Whether NormalizePath(path) is `path` itself: no empty, "." or ".."
// segment and no trailing slash. `path` must not be empty.
bool IsNormalPath(std::string_view path);

// Whether `s` starts with the scheme "file:" or "app:", in any ASCII case:
// the strings the resolver and CanonicalizeModuleKey read through
// FileUrlToPath.
bool IsFileOrAppUrl(std::string_view s);

// appRoot followed by `tail` read as a path below it: dot segments resolved
// and a ".." at the root dropped, as in a URL's path. The form `~/`
// specifiers and app-root scope keys name.
std::string AppRootRelativePath(std::string_view tail,
                                const LoaderConfig& config);

// CanonicalFilePath in place: a path that is already canonical is neither
// copied nor reallocated.
void CanonicalizeFilePath(std::string& path, const LoaderConfig& config);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_MODULE_IDENTITY_INTERNAL_H_
