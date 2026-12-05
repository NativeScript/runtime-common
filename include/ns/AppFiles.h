#ifndef NATIVESCRIPT_COMMON_APP_FILES_H_
#define NATIVESCRIPT_COMMON_APP_FILES_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace nativescript::common {

struct FileInfo {
  // False for a directory or anything else that is not a regular file.
  bool isFile = false;
  uint64_t size = 0;
  // Changes whenever the bytes may have changed, and identifies the layer
  // that serves the file: the modification time for a file on disk, the app
  // version for one served from the app package. Empty when the platform has
  // nothing to offer; such a file never gets a code cache.
  std::string freshnessToken;
};

namespace platform {

// Reads of app sources by logical path: absolute, as V8 and users see it.
// Any thread, no Locker, bounded time: pool threads call them inside the
// compile gate that teardown drains on the isolate thread.

// nullopt when nothing exists at `logicalPath`. An empty freshnessToken means
// the file never gets a code cache.
std::optional<FileInfo> Stat(std::string_view logicalPath);

// The whole file into `out`, or false with `out` unspecified. A short read is
// a failure.
bool ReadFile(std::string_view logicalPath, std::string& out);

}  // namespace platform

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_APP_FILES_H_
