#ifndef NATIVESCRIPT_COMMON_LOADER_REQUIRE_RESOLVER_H_
#define NATIVESCRIPT_COMMON_LOADER_REQUIRE_RESOLVER_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ns/LoaderConfig.h"
#include "ns/loader/PackageJson.h"

// require()'s resolution: one specifier, from one directory, to a file. Node's
// CommonJS algorithm (LOAD_AS_FILE, LOAD_AS_DIRECTORY, LOAD_NODE_MODULES)
// plus NativeScript's app-root forms and global module roots. Import maps,
// package "exports"/"imports"/"type" and symlinks are not consulted: paths
// are lexical, as ESM's are, so require() and import name a file by the same
// CanonicalFilePath.
//
// V8-free: the runtime calls it before an isolate exists (ResolveMainEntry)
// and from threads that hold no Locker (worker entry checks). It probes files
// through platform::Stat and reads package.json through PackageJsonCache;
// directories are never statted, except each package-name lookup directory.
namespace nativescript::common::loader {

struct RequireResolution {
  enum class Kind {
    kUnresolved,        // nothing found; `attempted` names the last candidate
    kInvalidPackage,    // a package.json on the way could not be read as JSON
    kFile,              // `path`: a regular file, canonical
    kNativeAddon,       // `path`: the addon to load, as the platform names it
    kUrl,               // ResolveEntry only: `path` is the http(s) URL
    kInvalidEntryPath,  // ResolveEntry only: a name it never looks up
    kInvalidEntryUrl,   // ResolveEntry only: a URL of another scheme
  };
  // By extension: ".json", ".mjs", one of config.nativeAddonExtensions;
  // anything else is CommonJS, ".cjs" and unknown extensions included.
  enum class Format { kCommonJs, kJson, kEsModule, kNativeAddon };

  Kind kind = Kind::kUnresolved;
  Format format = Format::kCommonJs;
  std::string path;
  std::string specifier;
  std::string attempted;
  // kInvalidPackage: the package.json and why it was refused.
  std::string packageJson;
  std::string packageError;
};

// Resolves `specifier` as require() does from a module in `fromDir` (absolute
// and canonical; empty stands for appRoot). The caller handles builtins
// (IsBuiltinModuleSpecifier), Node-API names and http(s) URLs first.
// - Empty, or holding a NUL: unresolved.
// - config.nativeLibraryScheme followed by a name: kNativeAddon, the name.
// - "./", "../", "." and "..": against fromDir.
// - "~/", "~x" or "~": below appRoot, a ".." never climbing above it.
// - "/": a device path.
// - "app:": the path FileUrlToPath gives, a directory only when the URL's
//   path ends in '/'; unresolved, with nothing tried, when it gives none.
// - Anything else is a package name, looked up in each
//   RequireLookupPaths(fromDir) directory that platform::Stat reports as a
//   directory, in turn (one Stat each).
// A specifier ending in '/', ".", or "..", and "~", names a directory only.
// Each candidate X is tried as a file (X, X.js, X.mjs, X.json) and then as a
// directory: X/package.json's "main" M as a file and then as M/index.*, then
// X/index.js, X/index.mjs, X/index.json. A package.json below M is never read.
// The first package.json on that path that is not valid JSON ends the lookup
// with kInvalidPackage.
RequireResolution ResolveRequire(std::string_view specifier,
                                 std::string_view fromDir,
                                 const LoaderConfig& config,
                                 PackageJsonCache& packages);

// The directories a package name is looked up in from `fromDir`: <d>/
// node_modules for `fromDir` and each of its ancestors d, nearest first,
// skipping any d whose last segment is node_modules, up to appRoot when
// fromDir is under appRoot and up to "/" otherwise; then
// config.globalModuleRoots. No node_modules walk when
// config.walkNodeModules is false.
std::vector<std::string> RequireLookupPaths(std::string_view fromDir,
                                            const LoaderConfig& config);

// A resolved file's format, by its extension (RequireResolution::Format).
RequireResolution::Format RequireFormatOf(std::string_view path,
                                          const LoaderConfig& config);

// The error message of an unresolved or kInvalidPackage resolution:
// - "Cannot find module '<specifier>' (tried <attempted>)", without the
//   parenthesis when nothing was tried;
// - "Unable to locate main entry in <package.json>: <why>";
// - kInvalidEntryPath: Node's ERR_WORKER_PATH message;
// - kInvalidEntryUrl: Node's ERR_INVALID_URL_SCHEME message, naming the
//   schemes ResolveEntry takes.
std::string RequireErrorMessage(const RequireResolution& resolution);

// The `code` property of that error: "MODULE_NOT_FOUND",
// "ERR_INVALID_PACKAGE_CONFIG", "ERR_WORKER_PATH" or "ERR_INVALID_URL_SCHEME"
// (the last two TypeErrors); empty for a resolution that found something.
std::string_view RequireErrorCode(const RequireResolution& resolution);

// The app's entry point: appRoot resolved as a package directory. Unresolved,
// `attempted` is the file package.json's "main" names, or empty without
// one.
RequireResolution ResolveMainEntry(const LoaderConfig& config,
                                   PackageJsonCache& packages);

// A worker's entry script, named from a module in `fromDir` (empty for
// appRoot), as Node's Worker names one. A name starting with "/", or "~"
// followed by anything (the app-root forms require() takes), resolves as
// ResolveRequire resolves it. "./" and "../" resolve against fromDir, as a
// browser resolves against the calling script, and when nothing is found
// there, against appRoot, which stands in for Node's cwd; when neither finds
// it, the result is fromDir's. A kInvalidPackage from fromDir is not retried.
// Any other name is read as an absolute URL:
// - http: and https: are kUrl, verbatim;
// - file: and app: resolve the path FileUrlToPath gives as an absolute name,
//   and are unresolved when it gives none; the specifier stays the URL, as
//   Node does for a file: URL object (this also takes the URL as a string,
//   since the runtimes stringify the URL objects they are given);
// - any other scheme, data: and blob: included, is kInvalidEntryUrl.
// A name that is no URL, a bare name and "~" alone included, is
// kInvalidEntryPath. Nothing is probed for either invalid kind.
RequireResolution ResolveEntry(std::string_view specifier,
                               std::string_view fromDir,
                               const LoaderConfig& config,
                               PackageJsonCache& packages);

// Resolutions that found something, by the directory and specifier that
// produced them; unresolved ones are not kept, so a file added later is
// found. One thread at a time; each isolate keeps its own
// (ns/loader/CommonJs.h).
class RequireResolveCache {
 public:
  // Never touches the file system and never allocates. Only `kind`,
  // `format` and `path` are kept.
  const RequireResolution* Find(std::string_view specifier,
                                std::string_view fromDir) const;
  // Keeps `resolution` when it found something, replacing what was kept.
  void Remember(std::string_view specifier, std::string_view fromDir,
                const RequireResolution& resolution);
  void Clear() { entries_.clear(); }
  size_t size() const { return entries_.size(); }

 private:
  struct DirSpec {
    std::string_view dir;
    std::string_view specifier;
  };
  // fromDir '\0' specifier: a directory never holds a NUL.
  struct KeyHash {
    using is_transparent = void;
    size_t operator()(std::string_view key) const;
    size_t operator()(const DirSpec& key) const;
  };
  struct KeyEqual {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const {
      return a == b;
    }
    bool operator()(const DirSpec& a, std::string_view b) const;
    bool operator()(std::string_view a, const DirSpec& b) const {
      return (*this)(b, a);
    }
  };
  std::unordered_map<std::string, RequireResolution, KeyHash, KeyEqual>
      entries_;
};

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_REQUIRE_RESOLVER_H_
