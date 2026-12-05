#ifndef NATIVESCRIPT_COMMON_LOADER_CONFIG_H_
#define NATIVESCRIPT_COMMON_LOADER_CONFIG_H_

#include <string>

namespace nativescript::common {

// The module loader's per-process settings. HTTP settings live apart, in
// http::HttpLoaderConfig.
struct LoaderConfig {
  // Absolute, no trailing slash: what "/" and "~/" in a specifier name.
  std::string appRoot;
  // Stripped from the front of reported script origins (iOS: the bundle's
  // base directory; Android: empty).
  std::string reportedPathPrefix;
  // Diagnostics only. It must never change what JS observes: errors throw the
  // same way in both builds.
  bool isDebug = false;
  bool codeCacheEnabled = false;
  // Absolute, no trailing slash; writable.
  std::string codeCacheDir;
  // The string passed to v8::V8::SetFlagsFromString (see ns/V8Flags.h).
  std::string v8Flags;
};

namespace platform {

// Filled before the first isolate starts and left unchanged while any isolate
// is live; a runtime may rewrite it between runs. Any thread.
const LoaderConfig& Loader();

}  // namespace platform

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_LOADER_CONFIG_H_
