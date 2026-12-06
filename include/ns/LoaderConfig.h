#ifndef NATIVESCRIPT_COMMON_LOADER_CONFIG_H_
#define NATIVESCRIPT_COMMON_LOADER_CONFIG_H_

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nativescript::common {

// The module loader's per-process settings. HTTP settings live apart, in
// http::HttpLoaderConfig.
struct LoaderConfig {
  // Absolute, lexically normalized, no trailing slash: what "/" and "~/" in a
  // specifier name.
  std::string appRoot;
  // Other absolute spellings of appRoot's directory or of one of its
  // ancestors, each paired with the spelling appRoot uses: a path under
  // `first` is keyed as the same path under `second`. Android:
  // /data/data/<pkg> for /data/user/0/<pkg>; iOS: /private/var for /var.
  std::vector<std::pair<std::string, std::string>> appRootAliases;
  // Paths that a file: URL may name the app root by ("/app",
  // "/android_asset/app"): file:///app/x names <appRoot>/x. No trailing
  // slash.
  std::vector<std::string> virtualFileRoots;
  // What the script origin of a file under appRoot starts with, followed by
  // the file's path relative to appRoot: app:///foo.mjs. Files elsewhere get
  // file://<absolute path>.
  std::string appRootOrigin = "app://";
  // True: origins write paths verbatim, not percent-encoded, import.meta.url
  // is the origin, import.meta.dirname the directory the origin spells, and
  // there is no import.meta.filename. False: origins are percent-encoded and
  // import.meta.url, .filename and .dirname name the file's real path.
  bool legacyOrigins = false;
  // Stripped from the front of reported script origins (iOS: the bundle's
  // base directory; Android: empty).
  std::string reportedPathPrefix;
  // Diagnostics only. It must never change what JS observes: errors throw the
  // same way in both builds.
  bool isDebug = false;
  // Import attributes checked as Node and browsers check them: a JSON module
  // needs `with { type: "json" }`, and `type: "json"` on any other module or
  // an unsupported `type` rejects the import with a TypeError. Off, the
  // import goes on, and a debug build logs each mismatch once per module.
  bool enforceImportAttributes = false;
  // require() of a package name looks in the node_modules directories from
  // the requiring module's up to appRoot's (ns/loader/RequireResolver.h).
  // False skips them and leaves only globalModuleRoots.
  bool walkNodeModules = true;
  // Where require() looks for a package name after the node_modules
  // directories, in order. Absolute, canonical, no trailing slash.
  std::vector<std::string> globalModuleRoots;
  // A require() specifier starting with this names a native library by what
  // follows it, never a file ("system_lib://" on Android). Empty for none.
  std::string nativeLibraryScheme;
  // Extensions, dot included, of files require() loads as native addons
  // (".so" on Android).
  std::vector<std::string> nativeAddonExtensions;
  // `this` at a CommonJS module's top level: false, a new empty object;
  // true, a new object whose __extends is global.__extends, as TypeScript's
  // emitted `this && this.__extends` helper reads it (Android).
  bool commonJsThisHasExtends = false;
  bool codeCacheEnabled = false;
  // Absolute, no trailing slash; writable.
  std::string codeCacheDir;
  // The string passed to v8::V8::SetFlagsFromString (see ns/V8Flags.h).
  std::string v8Flags;
  // Optional, null for none: runs `body(data)` once, inside whatever scope
  // the runtime keeps per module (profiler frames, crash breadcrumbs). The
  // loader brackets each CommonJS module's function call, named by its path,
  // and each ES module evaluation it starts, named by the root's registry
  // key (V8 evaluates the root's whole graph inside it; a CommonJS module
  // imported there gets its own nested scope). On the isolate's thread,
  // under its Locker; `name` lives until the call returns; `body` throws no
  // C++ exception and may leave a V8 exception pending.
  void (*moduleRunScope)(const char* name, void (*body)(void* data),
                         void* data) = nullptr;
};

namespace platform {

// The configuration a new main runtime loads with (loader::InstallLoader).
// Each snapshot is immutable: a runtime that changes its configuration between
// runs publishes a new one, and isolates of an earlier run keep theirs. Any
// thread.
std::shared_ptr<const LoaderConfig> LoaderSnapshot();

}  // namespace platform

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_LOADER_CONFIG_H_
