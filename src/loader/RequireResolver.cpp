#include "ns/loader/RequireResolver.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

#include "loader/ModuleIdentityInternal.h"
#include "ns/AppFiles.h"
#include "ns/Platform.h"
#include "ns/Trace.h"
#include "ns/loader/ModuleIdentity.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

bool StartsWith(std::string_view s, std::string_view prefix) {
  return s.substr(0, prefix.size()) == prefix;
}

bool EndsWith(std::string_view s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.substr(s.size() - suffix.size()) == suffix;
}

bool IsFile(std::string_view path) {
  const std::optional<FileInfo> info = platform::Stat(path);
  return info && info->isFile;
}

bool IsDirectory(std::string_view path) {
  const std::optional<FileInfo> info = platform::Stat(path);
  return info && !info->isFile;
}

bool IsUnder(std::string_view path, std::string_view root) {
  return !root.empty() && StartsWith(path, root) &&
         (path.size() == root.size() || path[root.size()] == '/');
}

std::string_view LastSegment(std::string_view path) {
  const size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// `dir` joined with `rest`, then canonical. `rest` may hold dot segments.
std::string JoinCanonical(std::string_view dir, std::string_view rest,
                          const LoaderConfig& config) {
  std::string joined;
  joined.reserve(dir.size() + 1 + rest.size());
  joined.append(dir == "/" ? std::string_view() : dir).append("/").append(rest);
  CanonicalizeFilePath(joined, config);
  return joined;
}

bool IsRelative(std::string_view spec) {
  return spec == "." || spec == ".." || StartsWith(spec, "./") ||
         StartsWith(spec, "../");
}

// Node: a specifier naming a directory is never tried as a file.
bool NamesDirectoryOnly(std::string_view spec) {
  const std::string_view last = LastSegment(spec);
  return spec.back() == '/' || last == "." || last == "..";
}

RequireResolution::Format FormatOfPath(std::string_view path,
                                       const LoaderConfig& config) {
  for (const std::string& extension : config.nativeAddonExtensions) {
    if (!extension.empty() && EndsWith(path, extension)) {
      return RequireResolution::Format::kNativeAddon;
    }
  }
  if (EndsWith(path, ".json")) {
    return RequireResolution::Format::kJson;
  }
  if (EndsWith(path, ".mjs")) {
    return RequireResolution::Format::kEsModule;
  }
  return RequireResolution::Format::kCommonJs;
}

// Calls `visit` with each RequireLookupPaths directory, nearest first, until
// it returns true.
template <typename Visit>
bool ForEachLookupDir(std::string_view fromDir, const LoaderConfig& config,
                      Visit&& visit) {
  if (config.walkNodeModules) {
    const bool underAppRoot = IsUnder(fromDir, config.appRoot);
    std::string dir;
    std::string_view current = fromDir;
    while (true) {
      if (LastSegment(current) != "node_modules") {
        dir.assign(current == "/" ? std::string_view() : current)
            .append("/node_modules");
        if (visit(std::string_view(dir))) {
          return true;
        }
      }
      if ((underAppRoot && current == config.appRoot) || current == "/" ||
          current.empty()) {
        break;
      }
      const size_t slash = current.rfind('/');
      current = slash == 0 || slash == std::string_view::npos
                    ? std::string_view("/")
                    : current.substr(0, slash);
    }
  }
  for (const std::string& root : config.globalModuleRoots) {
    if (visit(std::string_view(root))) {
      return true;
    }
  }
  return false;
}

class Lookup {
 public:
  Lookup(const LoaderConfig& config, PackageJsonCache& packages,
         RequireResolution& result)
      : config_(config), packages_(packages), result_(result) {}

  // Whether the lookup ended: found, or stopped by an invalid package.json.
  bool Try(std::string candidate, bool directoryOnly) {
    NS_TRACE(TraceCategory::kEsm, "[require] probing %s", candidate.c_str());
    if (candidate == "/") {
      directoryOnly = true;
    }
    const bool ended =
        (!directoryOnly && AsFile(candidate)) || AsDirectory(candidate);
    if (!ended) {
      result_.attempted = std::move(candidate);
    }
    return ended;
  }

 private:
  bool Found(std::string path) {
    result_.format = FormatOfPath(path, config_);
    result_.kind = result_.format == RequireResolution::Format::kNativeAddon
                       ? RequireResolution::Kind::kNativeAddon
                       : RequireResolution::Kind::kFile;
    result_.path = std::move(path);
    return true;
  }

  bool AsFile(std::string_view x) {
    if (IsFile(x)) {
      return Found(std::string(x));
    }
    probe_.assign(x);
    for (const std::string_view extension : {".js", ".mjs", ".json"}) {
      probe_.resize(x.size());
      probe_.append(extension);
      if (IsFile(probe_)) {
        return Found(probe_);
      }
    }
    return false;
  }

  bool AsIndex(std::string_view x) {
    probe_.assign(x == "/" ? std::string_view() : x);
    const size_t base = probe_.size();
    for (const std::string_view index :
         {"/index.js", "/index.mjs", "/index.json"}) {
      probe_.resize(base);
      probe_.append(index);
      if (IsFile(probe_)) {
        return Found(probe_);
      }
    }
    return false;
  }

  bool AsDirectory(const std::string& x) {
    const PackageInfo& package = packages_.For(x);
    if (package.state == PackageInfo::State::kInvalid) {
      result_.kind = RequireResolution::Kind::kInvalidPackage;
      result_.packageJson.assign(x == "/" ? std::string_view() : x)
          .append("/package.json");
      result_.packageError = package.error;
      return true;
    }
    if (package.main) {
      const std::string main = (*package.main)[0] == '/'
                                   ? CanonicalFilePath(*package.main, config_)
                                   : JoinCanonical(x, *package.main, config_);
      if (AsFile(main) || AsIndex(main)) {
        return true;
      }
    }
    return AsIndex(x);
  }

  const LoaderConfig& config_;
  PackageJsonCache& packages_;
  RequireResolution& result_;
  std::string probe_;
};

size_t HashDirSpec(std::string_view dir, std::string_view specifier) {
  const std::hash<std::string_view> hash;
  const size_t h = hash(dir);
  return h ^ (hash(specifier) + static_cast<size_t>(0x9e3779b97f4a7c15ull) +
              (h << 6) + (h >> 2));
}

}  // namespace

RequireResolution ResolveRequire(std::string_view specifier,
                                 std::string_view fromDir,
                                 const LoaderConfig& config,
                                 PackageJsonCache& packages) {
  RequireResolution result;
  result.specifier = std::string(specifier);
  if (specifier.empty() || specifier.find('\0') != std::string_view::npos) {
    return result;
  }
  if (!config.nativeLibraryScheme.empty() &&
      StartsWith(specifier, config.nativeLibraryScheme)) {
    result.kind = RequireResolution::Kind::kNativeAddon;
    result.format = RequireResolution::Format::kNativeAddon;
    result.path =
        std::string(specifier.substr(config.nativeLibraryScheme.size()));
    return result;
  }
  const std::string_view dir = fromDir.empty() ? config.appRoot : fromDir;
  const bool directoryOnly = NamesDirectoryOnly(specifier);
  Lookup lookup(config, packages, result);
  if (IsRelative(specifier)) {
    lookup.Try(JoinCanonical(dir, specifier, config), directoryOnly);
  } else if (specifier[0] == '~') {
    const std::string_view tail = specifier.size() >= 2 && specifier[1] == '/'
                                      ? specifier.substr(2)
                                      : specifier.substr(1);
    lookup.Try(AppRootRelativePath(tail, config),
               directoryOnly || specifier == "~");
  } else if (specifier[0] == '/') {
    lookup.Try(CanonicalFilePath(specifier, config), directoryOnly);
  } else if (StartsWith(specifier, "app:")) {
    const std::optional<platform::UrlParts> url =
        platform::ParseUrl(specifier, std::string_view());
    const std::optional<std::string> path = FileUrlToPath(specifier, config);
    if (url && path) {
      lookup.Try(*path, EndsWith(url->pathname, "/"));
    }
  } else {
    // One Stat skips a lookup directory that does not exist, which most
    // node_modules directories on the walk do not.
    ForEachLookupDir(dir, config, [&](std::string_view lookupDir) {
      return IsDirectory(lookupDir) &&
             lookup.Try(JoinCanonical(lookupDir, specifier, config),
                        directoryOnly);
    });
  }
  NS_TRACE(TraceCategory::kEsm, "[require] %s -> %s", result.specifier.c_str(),
           result.path.empty() ? "(none)" : result.path.c_str());
  return result;
}

std::vector<std::string> RequireLookupPaths(std::string_view fromDir,
                                            const LoaderConfig& config) {
  std::vector<std::string> paths;
  ForEachLookupDir(fromDir.empty() ? std::string_view(config.appRoot) : fromDir,
                   config, [&](std::string_view dir) {
                     paths.emplace_back(dir);
                     return false;
                   });
  return paths;
}

std::string RequireErrorMessage(const RequireResolution& resolution) {
  if (resolution.kind == RequireResolution::Kind::kInvalidEntryPath) {
    return "The worker script or module filename must be an absolute path or "
           "a relative path starting with './' or '../'. Received \"" +
           resolution.specifier + "\"";
  }
  if (resolution.kind == RequireResolution::Kind::kInvalidEntryUrl) {
    return "The URL must be of scheme file, app, http or https. Received \"" +
           resolution.specifier + "\"";
  }
  if (resolution.kind == RequireResolution::Kind::kInvalidPackage) {
    return "Unable to locate main entry in " + resolution.packageJson + ": " +
           resolution.packageError;
  }
  std::string message = "Cannot find module '" + resolution.specifier + "'";
  if (!resolution.attempted.empty()) {
    message.append(" (tried ").append(resolution.attempted).append(")");
  }
  return message;
}

std::string_view RequireErrorCode(const RequireResolution& resolution) {
  switch (resolution.kind) {
    case RequireResolution::Kind::kUnresolved:
      return "MODULE_NOT_FOUND";
    case RequireResolution::Kind::kInvalidPackage:
      return "ERR_INVALID_PACKAGE_CONFIG";
    case RequireResolution::Kind::kInvalidEntryPath:
      return "ERR_WORKER_PATH";
    case RequireResolution::Kind::kInvalidEntryUrl:
      return "ERR_INVALID_URL_SCHEME";
    default:
      return {};
  }
}

RequireResolution ResolveMainEntry(const LoaderConfig& config,
                                   PackageJsonCache& packages) {
  RequireResolution result;
  result.specifier = config.appRoot;
  Lookup(config, packages, result).Try(config.appRoot, true);
  result.attempted.clear();
  if (result.kind == RequireResolution::Kind::kUnresolved) {
    const PackageInfo& package = packages.For(config.appRoot);
    if (package.main) {
      result.attempted =
          (*package.main)[0] == '/'
              ? CanonicalFilePath(*package.main, config)
              : JoinCanonical(config.appRoot, *package.main, config);
    }
  }
  return result;
}

RequireResolution ResolveEntry(std::string_view specifier,
                               std::string_view fromDir,
                               const LoaderConfig& config,
                               PackageJsonCache& packages) {
  if (StartsWith(specifier, "./") || StartsWith(specifier, "../")) {
    RequireResolution result =
        ResolveRequire(specifier, fromDir, config, packages);
    if (result.kind != RequireResolution::Kind::kUnresolved ||
        fromDir.empty() || fromDir == config.appRoot) {
      return result;
    }
    RequireResolution fromRoot =
        ResolveRequire(specifier, config.appRoot, config, packages);
    return fromRoot.kind == RequireResolution::Kind::kUnresolved ? result
                                                                 : fromRoot;
  }
  if ((specifier.size() >= 2 && specifier[0] == '~') ||
      StartsWith(specifier, "/")) {
    return ResolveRequire(specifier, fromDir, config, packages);
  }
  RequireResolution result;
  result.specifier = std::string(specifier);
  const std::optional<platform::UrlParts> url =
      platform::ParseUrl(specifier, std::string_view());
  if (!url) {
    result.kind = RequireResolution::Kind::kInvalidEntryPath;
    return result;
  }
  if (url->protocol == "http:" || url->protocol == "https:") {
    result.kind = RequireResolution::Kind::kUrl;
    result.path = result.specifier;
    return result;
  }
  if (url->protocol != "file:" && url->protocol != "app:") {
    result.kind = RequireResolution::Kind::kInvalidEntryUrl;
    return result;
  }
  const std::optional<std::string> path = FileUrlToPath(specifier, config);
  if (!path) {
    return result;
  }
  RequireResolution found = ResolveRequire(*path, fromDir, config, packages);
  found.specifier = std::move(result.specifier);
  return found;
}

RequireResolution::Format RequireFormatOf(std::string_view path,
                                          const LoaderConfig& config) {
  return FormatOfPath(path, config);
}

size_t RequireResolveCache::KeyHash::operator()(std::string_view key) const {
  const size_t nul = key.find('\0');
  return HashDirSpec(key.substr(0, nul), key.substr(nul + 1));
}

size_t RequireResolveCache::KeyHash::operator()(const DirSpec& key) const {
  return HashDirSpec(key.dir, key.specifier);
}

bool RequireResolveCache::KeyEqual::operator()(const DirSpec& a,
                                               std::string_view b) const {
  return b.size() == a.dir.size() + 1 + a.specifier.size() &&
         b.substr(0, a.dir.size()) == a.dir && b[a.dir.size()] == '\0' &&
         b.substr(a.dir.size() + 1) == a.specifier;
}

const RequireResolution* RequireResolveCache::Find(
    std::string_view specifier, std::string_view fromDir) const {
  const auto found = entries_.find(DirSpec{fromDir, specifier});
  return found != entries_.end() ? &found->second : nullptr;
}

void RequireResolveCache::Remember(std::string_view specifier,
                                   std::string_view fromDir,
                                   const RequireResolution& resolution) {
  if (resolution.kind != RequireResolution::Kind::kFile &&
      resolution.kind != RequireResolution::Kind::kNativeAddon) {
    return;
  }
  std::string key;
  key.reserve(fromDir.size() + 1 + specifier.size());
  key.append(fromDir).append(1, '\0').append(specifier);
  RequireResolution found;
  found.kind = resolution.kind;
  found.format = resolution.format;
  found.path = resolution.path;
  entries_.insert_or_assign(std::move(key), std::move(found));
}

}  // namespace nativescript::common::loader
