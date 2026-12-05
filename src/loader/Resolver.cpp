#include "ns/loader/Resolver.h"

#include <initializer_list>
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

std::string Concat(std::initializer_list<std::string_view> parts) {
  size_t size = 0;
  for (const std::string_view part : parts) {
    size += part.size();
  }
  std::string out;
  out.reserve(size);
  for (const std::string_view part : parts) {
    out.append(part);
  }
  return out;
}

// Whether `spec` starts with the scheme `scheme` (lowercase, ':' included)
// as the URL parser reads one: after leading C0 controls and spaces, in any
// ASCII case, with tabs and newlines anywhere ignored.
bool StartsWithScheme(std::string_view spec, std::string_view scheme) {
  size_t i = 0;
  while (i < spec.size() && static_cast<unsigned char>(spec[i]) <= 0x20) {
    i++;
  }
  for (const char want : scheme) {
    while (i < spec.size() &&
           (spec[i] == '\t' || spec[i] == '\n' || spec[i] == '\r')) {
      i++;
    }
    if (i == spec.size()) {
      return false;
    }
    const char c = spec[i++];
    if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c) !=
        want) {
      return false;
    }
  }
  return true;
}

// Whether the URL parser could read `spec` as an http(s) URL.
bool MayBeHttpUrl(std::string_view spec) {
  return StartsWithScheme(spec, "http:") || StartsWithScheme(spec, "https:");
}

// The file `candidate` (canonical) names, probed as written, with .mjs and
// .js, then as a directory with index.mjs and index.js. Every probe shares
// one buffer.
std::optional<std::string> Probe(std::string& candidate) {
  if (IsFile(candidate)) {
    return std::move(candidate);
  }
  // A canonical path ends in '/' only when it is "/".
  const std::string_view dir =
      candidate == "/" ? std::string_view() : std::string_view(candidate);
  std::string probe;
  probe.reserve(candidate.size() + std::string_view("/index.mjs").size());
  for (const std::string_view suffix :
       {".mjs", ".js", "/index.mjs", "/index.js"}) {
    const bool index = suffix[0] == '/';
    if (!index && EndsWith(candidate, suffix)) {
      continue;
    }
    probe.assign(index ? dir : std::string_view(candidate)).append(suffix);
    if (IsFile(probe)) {
      return probe;
    }
  }
  return std::nullopt;
}

// `tail` read as a path below a root: dot segments resolved, and a ".." at
// the root dropped, as a URL's path resolution does. `tail` itself when it is
// already normal (with or without its leading '/'), otherwise built in
// `storage`, '/'-led. Empty names the root.
std::string_view BelowRoot(std::string_view tail, std::string& storage) {
  if (tail.empty() || IsNormalPath(tail)) {
    return tail;
  }
  storage.reserve(tail.size() + 1);
  storage.assign("/").append(tail);
  storage = NormalizePath(storage);
  if (storage == "/") {
    storage.clear();
  }
  return storage;
}

// `root` and `sub` joined with a BelowRoot tail.
std::string UnderRoot(std::string_view root, std::string_view sub,
                      std::string_view tail) {
  return Concat({root, sub,
                 tail.empty() || tail[0] == '/' ? std::string_view() : "/",
                 tail});
}

// Under the root path `root` (no trailing slash): `path` itself or below it.
bool IsUnder(std::string_view path, std::string_view root) {
  return !root.empty() && StartsWith(path, root) &&
         (path.size() == root.size() || path[root.size()] == '/');
}

std::string BlockedFromHttp(std::string_view rawSpec,
                            std::string_view referrerKey, const char* reason) {
  std::string message = "Cannot resolve module specifier \"";
  message.append(rawSpec).append("\" imported from ");
  message.append(referrerKey).append(": ").append(reason);
  return message;
}

bool LooksBare(std::string_view spec) {
  return spec[0] != '/' && spec[0] != '.' &&
         spec.find("://") == std::string_view::npos &&
         spec.find('\\') == std::string_view::npos;
}

enum class SpecifierForm { kHttpUrl, kOtherUrl, kInvalid, kBare };

// HTML "resolve a module specifier", import map aside, against an importer
// whose URL is `base`. Only '/', './' and '../' prefixes are relative ('//x'
// is a '/' form); '.x', '.' and '..' are bare.
SpecifierForm ResolveAgainstUrl(std::string_view spec, std::string_view base,
                                std::string* href) {
  const bool relative = StartsWith(spec, "/") || StartsWith(spec, "./") ||
                        StartsWith(spec, "../");
  platform::ModuleUrl url =
      platform::ParseModuleUrl(spec, relative ? base : std::string_view());
  if (!url.parsed) {
    return relative ? SpecifierForm::kInvalid : SpecifierForm::kBare;
  }
  *href = std::move(url.href);
  return url.http ? SpecifierForm::kHttpUrl : SpecifierForm::kOtherUrl;
}

}  // namespace

std::string UnresolvedModuleMessage(const ModuleResolution& resolution) {
  if (!resolution.blocked.empty()) {
    return resolution.blocked;
  }
  return "Cannot find module '" + resolution.specifier + "' (tried " +
         resolution.attempted + ")";
}

bool IsBuiltinModuleSpecifier(std::string_view specifier) {
  return StartsWith(specifier, "ns:") || StartsWith(specifier, "node:");
}

ModuleResolution ResolveSpecifier(std::string_view rawSpec,
                                  const ResolveReferrer& referrer,
                                  const LoaderVocabulary& vocabulary,
                                  const LoaderConfig& config,
                                  ImportMapLookup lookup) {
  ModuleResolution result;
  if (rawSpec.empty()) {
    return result;
  }
  if (IsBuiltinModuleSpecifier(rawSpec)) {
    result.kind = ModuleResolution::Kind::kBuiltin;
    result.specifier = std::string(rawSpec);
    return result;
  }

  NS_TRACE(TraceCategory::kEsm, "[resolver][spec] %.*s",
           static_cast<int>(rawSpec.size()), rawSpec.data());

  std::string_view spec = rawSpec;
  std::optional<std::string> target;
  if (lookup == ImportMapLookup::kApply) {
    if (!vocabulary.importMap.empty()) {
      const std::string_view scopeReferrer =
          referrer.path.empty() ? referrer.key : referrer.path;
      target = LookupImportMap(vocabulary.importMap, spec, scopeReferrer);
      if (target) {
        NS_TRACE(TraceCategory::kEsm,
                 "[resolver][import-map] rewrite: %.*s -> %s",
                 static_cast<int>(spec.size()), spec.data(), target->c_str());
        spec = *target;
      } else if (LooksBare(spec)) {
        NS_TRACE(TraceCategory::kEsm,
                 "[resolver][import-map][miss] bare='%.*s' importMap.size=%zu",
                 static_cast<int>(spec.size()), spec.data(),
                 vocabulary.importMap.imports.entries.size());
      }
    } else if (LooksBare(spec)) {
      NS_TRACE(TraceCategory::kEsm,
               "[resolver][import-map][empty] bare='%.*s': no import map is "
               "configured",
               static_cast<int>(spec.size()), spec.data());
    }
  }
  const bool mapped = target.has_value();
  result.specifier = std::string(spec);
  // Every path and URL API downstream stops at a NUL, so the module would be
  // read from one name and keyed by another (Q3).
  if (spec.find('\0') != std::string_view::npos) {
    return result;
  }

  if (mapped && IsBuiltinModuleSpecifier(spec)) {
    result.kind = ModuleResolution::Kind::kBuiltin;
    return result;
  }

  std::string blobUrl = platform::BlobStoreUrl(spec);
  if (!blobUrl.empty()) {
    result.kind = ModuleResolution::Kind::kBlob;
    result.attempted = blobUrl;
    result.url = std::move(blobUrl);
    return result;
  }

  // An http(s) importer reaches files only explicitly: through an import-map
  // entry (handled below, whatever its target) or a file: or app: URL.
  const bool referrerIsHttp = IsHttpRegistryKey(referrer.key);
  if (referrerIsHttp && !mapped) {
    std::string href;
    switch (ResolveAgainstUrl(spec, referrer.key, &href)) {
      case SpecifierForm::kHttpUrl:
        NS_TRACE(TraceCategory::kEsm,
                 "[resolver][http-importer] base=%.*s spec=%.*s -> %s",
                 static_cast<int>(referrer.key.size()), referrer.key.data(),
                 static_cast<int>(spec.size()), spec.data(), href.c_str());
        result.kind = ModuleResolution::Kind::kHttp;
        result.url = std::move(href);
        return result;
      case SpecifierForm::kInvalid:
        result.blocked = BlockedFromHttp(
            rawSpec, referrer.key,
            "it does not form an http(s) URL against the importer's URL.");
        return result;
      case SpecifierForm::kBare:
        result.blocked = BlockedFromHttp(
            rawSpec, referrer.key,
            spec[0] == '~'
                ? "app-relative \"~/\" paths are not available to modules "
                  "loaded over HTTP (use a file:// URL, an import-map entry, "
                  "or createRequire)."
                : "it is not in the import map (bare specifiers from an HTTP "
                  "module must be mapped).");
        return result;
      case SpecifierForm::kOtherUrl:
        if (IsFileOrAppUrl(spec)) {
          break;
        }
        result.attempted = std::string(spec);
        return result;
    }
  }

  if (MayBeHttpUrl(spec)) {
    std::string httpUrl = platform::NormalizeHttpModuleUrl(std::string(spec));
    if (!httpUrl.empty()) {
      result.kind = ModuleResolution::Kind::kHttp;
      result.url = std::move(httpUrl);
      return result;
    }
  }

  const bool relative = spec[0] == '.';
  const bool rootAbsolute = spec[0] == '/';

  // An http(s) importer's relative or root-absolute import-map target
  // resolves against the importer's URL.
  if (referrerIsHttp && (relative || rootAbsolute)) {
    platform::ModuleUrl url = platform::ParseModuleUrl(spec, referrer.key);
    if (url.http) {
      NS_TRACE(TraceCategory::kEsm,
               "[resolver][http-rel] base=%.*s spec=%.*s -> %s",
               static_cast<int>(referrer.key.size()), referrer.key.data(),
               static_cast<int>(spec.size()), spec.data(), url.href.c_str());
      result.kind = ModuleResolution::Kind::kHttp;
      result.url = std::move(url.href);
      return result;
    }
  }

  // A query or fragment is URL syntax, never part of a file name: the query
  // stays in the key, the fragment does not.
  std::string query = ModuleQuery(spec);
  std::optional<std::string> fileUrlPath;
  if (IsFileOrAppUrl(spec)) {
    fileUrlPath = FileUrlToPath(spec, config);
    if (!fileUrlPath) {
      result.attempted = std::string(spec);
      return result;
    }
  }
  const std::string_view path = spec.substr(0, spec.find_first_of("?#"));
  if (path.empty()) {
    return result;
  }

  // Each candidate is canonicalized and probed as soon as it is built, so a
  // second one is built only when the first misses. The last one tried is
  // what `attempted` reports.
  std::optional<std::string> found;
  std::string tried;
  auto probe = [&](std::string candidate) {
    CanonicalizeFilePath(candidate, config);
    if (!tried.empty() && candidate == tried) {
      return false;
    }
    NS_TRACE(TraceCategory::kEsm, "[resolver] probing %s", candidate.c_str());
    found = Probe(candidate);
    if (!found) {
      tried = std::move(candidate);
    }
    return found.has_value();
  };

  if (fileUrlPath) {
    probe(std::move(*fileUrlPath));
  } else if (relative) {
    const std::string_view rest =
        StartsWith(path, "./") ? path.substr(2) : path;
    if (referrer.key.empty()) {
      probe(Concat({config.appRoot, "/", rest}));
    } else {
      const std::string_view base =
          referrer.path.empty() ? KeyPath(referrer.key) : referrer.path;
      // A blob:, builtin or other non-file importer has no directory.
      if (base.empty() || base[0] != '/') {
        return result;
      }
      probe(Concat({base.substr(0, base.find_last_of("/\\") + 1), rest}));
    }
  } else if (path[0] == '~') {
    std::string storage;
    const std::string_view tail = BelowRoot(
        path.size() >= 2 && path[1] == '/' ? path.substr(2) : path.substr(1),
        storage);
    probe(UnderRoot(config.appRoot, {}, tail)) ||
        probe(UnderRoot(config.appRoot, "/app", tail));
  } else if (rootAbsolute) {
    std::string asIs(path);
    CanonicalizeFilePath(asIs, config);
    if (IsUnder(asIs, config.appRoot)) {
      probe(std::move(asIs));
    } else {
      // From the path as written: the alias asIs took is not appRoot's.
      std::string storage;
      const std::string_view tail = BelowRoot(path, storage);
      probe(UnderRoot(config.appRoot, {}, tail)) ||
          (StartsWith(tail, "/app/") &&
           probe(UnderRoot(config.appRoot, {}, tail.substr(4))));
    }
  } else {
    std::string storage;
    probe(UnderRoot(config.appRoot, {}, BelowRoot(path, storage)));
  }

  if (found) {
    NS_TRACE(TraceCategory::kEsm, "[resolver] -> %s", found->c_str());
    result.kind = ModuleResolution::Kind::kFile;
    result.path = std::move(*found);
    result.key.reserve(result.path.size() + query.size());
    result.key.append(result.path).append(query);
    result.query = std::move(query);
    return result;
  }
  NS_TRACE(TraceCategory::kEsm, "[resolver] -> missing");
  result.attempted = std::move(tried);
  return result;
}

}  // namespace nativescript::common::loader
