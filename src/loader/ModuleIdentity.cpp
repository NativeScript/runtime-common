#include "ns/loader/ModuleIdentity.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loader/ModuleIdentityInternal.h"
#include "ns/Platform.h"
#include "ns/Trace.h"

namespace nativescript::common::loader {

namespace {

constexpr std::string_view kFileScheme = "file://";
constexpr std::string_view kAppScheme = "app:";

bool StartsWith(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

// The rest of `path` after `root`, starting with '/' or empty, when `path` is
// `root` or below it.
std::optional<std::string_view> Below(std::string_view path,
                                      std::string_view root) {
  if (root.empty() || !StartsWith(path, root)) {
    return std::nullopt;
  }
  std::string_view rest = path.substr(root.size());
  if (!rest.empty() && rest[0] != '/') {
    return std::nullopt;
  }
  return rest;
}

// `path` moved from an appRootAliases spelling onto the one appRoot uses.
void UseAppRootSpelling(std::string& path, const LoaderConfig& config) {
  for (const auto& [alias, spelling] : config.appRootAliases) {
    if (Below(path, alias)) {
      path.replace(0, alias.size(), spelling);
      return;
    }
  }
}

std::string UnderAppRoot(std::string_view rest, const LoaderConfig& config) {
  std::string path;
  path.reserve(config.appRoot.size() + rest.size());
  path.append(config.appRoot).append(rest);
  CanonicalizeFilePath(path, config);
  return path;
}

// Node's pathToFileURL set: the WHATWG path percent-encode set, plus '%' and
// '\', which the parser would otherwise read as an escape and a separator.
bool NeedsEncoding(unsigned char c) {
  if (c <= 0x20 || c >= 0x7F) {
    return true;
  }
  switch (c) {
    case '"':
    case '#':
    case '%':
    case '<':
    case '>':
    case '?':
    case '\\':
    case '^':
    case '`':
    case '{':
    case '}':
      return true;
    default:
      return false;
  }
}

std::string EncodePath(std::string_view path) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(path.size());
  for (const char ch : path) {
    const auto c = static_cast<unsigned char>(ch);
    if (NeedsEncoding(c)) {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0xF];
    } else {
      out += ch;
    }
  }
  return out;
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

enum class Escapes {
  // A URL from outside the runtime: an encoded '/' or '\\' would be a
  // separator the URL did not spell, so it names no path (Node's ESM resolver
  // rejects both too).
  kNoSeparators,
  // An origin the runtime wrote, which encodes a '\\' in a file name.
  kAnyButNul,
};

// A '%' not followed by two hex digits stays as it is, as in the URL
// standard's percent-decode. nullopt when the result would hold a NUL, which
// no path API can open, or a separator `escapes` refuses.
std::optional<std::string> DecodePath(std::string_view pathname,
                                      Escapes escapes) {
  std::string out;
  out.reserve(pathname.size());
  for (size_t i = 0; i < pathname.size(); i++) {
    if (pathname[i] == '%' && i + 2 < pathname.size()) {
      const int hi = HexValue(pathname[i + 1]);
      const int lo = HexValue(pathname[i + 2]);
      if (hi >= 0 && lo >= 0) {
        const char c = static_cast<char>(hi * 16 + lo);
        if (c == '\0' || c == '/' ||
            (c == '\\' && escapes == Escapes::kNoSeparators)) {
          return std::nullopt;
        }
        out += c;
        i += 2;
        continue;
      }
    }
    out += pathname[i];
  }
  return out;
}

// "localhost", in any ASCII case. The parser empties it for file:, but keeps
// an app: URL's host as written.
bool IsLocalhost(std::string_view host) {
  constexpr std::string_view kLocalhost = "localhost";
  if (host.size() != kLocalhost.size()) {
    return false;
  }
  for (size_t i = 0; i < host.size(); i++) {
    const char c = host[i];
    if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c) !=
        kLocalhost[i]) {
      return false;
    }
  }
  return true;
}

// The decoded path of a file: or app: URL with no host but localhost. An
// app: URL whose path does not start with '/' (`app:x.mjs`) has an opaque
// path, which the parser neither normalizes nor roots, so it names no path.
std::optional<std::string> ParsedPath(const platform::UrlParts& url,
                                      Escapes escapes) {
  if ((!url.host.empty() && !IsLocalhost(url.host)) ||
      (!url.pathname.empty() && url.pathname[0] != '/')) {
    return std::nullopt;
  }
  return DecodePath(url.pathname, escapes);
}

// A path with no '/' is in the legacy app root, whose origin directory is
// "/app"; otherwise it is relative, as path.dirname reads it.
std::string DirName(std::string_view path, bool legacyOrigins) {
  const size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) {
    return legacyOrigins ? "/app" : ".";
  }
  if (slash == 0) {
    return "/";
  }
  return std::string(path.substr(0, slash));
}

// The path a legacy origin spells for the file at `path`: the origin without
// its file:// and its query.
std::string LegacyOriginPath(std::string_view path,
                             const LoaderConfig& config) {
  const std::optional<std::string_view> rest = Below(path, config.appRoot);
  if (rest && StartsWith(config.appRootOrigin, kFileScheme)) {
    return std::string(config.appRootOrigin.substr(kFileScheme.size())) +
           std::string(*rest);
  }
  return std::string(path);
}

// A verbatim path holding a NUL would end at it in every C-string path API.
bool HasNul(std::string_view path) {
  return path.find('\0') != std::string_view::npos;
}

// The path an origin that begins with appRootOrigin names, or nullopt when
// it does not begin with it.
std::optional<std::string> PathBelowAppRootOrigin(std::string_view origin,
                                                  const LoaderConfig& config) {
  const std::string_view rootOrigin = config.appRootOrigin;
  if (rootOrigin.empty() || !StartsWith(origin, rootOrigin)) {
    return std::nullopt;
  }
  const std::string_view rest = origin.substr(rootOrigin.size());
  if (config.legacyOrigins) {
    const std::string_view path = rest.substr(0, rest.find('?'));
    if ((!rest.empty() && rest[0] != '/' && rest[0] != '?') || HasNul(path)) {
      return std::nullopt;
    }
    return UnderAppRoot(path, config);
  }
  const std::optional<platform::UrlParts> url =
      platform::ParseUrl(origin, std::string_view());
  const std::optional<platform::UrlParts> root =
      platform::ParseUrl(rootOrigin, std::string_view());
  if (!url || !root || url->protocol != root->protocol ||
      url->host != root->host) {
    return std::nullopt;
  }
  std::string_view below = url->pathname;
  if (!root->pathname.empty()) {
    const std::optional<std::string_view> rest =
        Below(url->pathname, root->pathname);
    if (!rest) {
      return std::nullopt;
    }
    below = *rest;
  }
  const std::optional<std::string> decoded =
      DecodePath(below, Escapes::kAnyButNul);
  if (!decoded) {
    return std::nullopt;
  }
  return UnderAppRoot(*decoded, config);
}

// A byte that neither query percent-encode set (special or not) contains,
// and that the parser does not strip.
bool IsPlainQueryByte(char c) {
  const auto byte = static_cast<unsigned char>(c);
  return byte > 0x20 && byte < 0x7F && c != '"' && c != '<' && c != '>' &&
         c != '\'';
}

}  // namespace

bool IsNormalPath(std::string_view path) {
  if (path == "/") {
    return true;
  }
  if (path.back() == '/') {
    return false;
  }
  size_t start = path[0] == '/' ? 1 : 0;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string_view::npos) {
      end = path.size();
    }
    const std::string_view segment = path.substr(start, end - start);
    if (segment.empty() || segment == "." || segment == "..") {
      return false;
    }
    start = end + 1;
  }
  return true;
}

std::string NormalizePath(std::string_view path) {
  if (path.empty()) {
    return std::string();
  }
  if (IsNormalPath(path)) {
    return std::string(path);
  }
  const bool absolute = path[0] == '/';
  std::vector<std::string_view> segments;
  size_t start = 0;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string_view::npos) {
      end = path.size();
    }
    const std::string_view segment = path.substr(start, end - start);
    if (segment.empty() || segment == ".") {
    } else if (segment == "..") {
      if (!segments.empty() && segments.back() != "..") {
        segments.pop_back();
      } else if (!absolute) {
        segments.push_back(segment);
      }
    } else {
      segments.push_back(segment);
    }
    start = end + 1;
  }
  std::string out = absolute ? "/" : "";
  for (size_t i = 0; i < segments.size(); i++) {
    if (i > 0) {
      out += '/';
    }
    out += segments[i];
  }
  return out;
}

std::string CanonicalFilePath(std::string_view path,
                              const LoaderConfig& config) {
  std::string canonical = NormalizePath(path);
  UseAppRootSpelling(canonical, config);
  return canonical;
}

void CanonicalizeFilePath(std::string& path, const LoaderConfig& config) {
  if (!path.empty() && !IsNormalPath(path)) {
    path = NormalizePath(path);
  }
  UseAppRootSpelling(path, config);
}

std::string AppRootRelativePath(std::string_view tail,
                                const LoaderConfig& config) {
  std::string below;
  below.reserve(tail.size() + 1);
  below.append("/").append(tail);
  below = NormalizePath(below);
  if (below == "/") {
    return config.appRoot;
  }
  return config.appRoot + below;
}

bool IsFileOrAppUrl(std::string_view s) {
  auto hasScheme = [s](std::string_view scheme) {
    if (s.size() < scheme.size()) {
      return false;
    }
    for (size_t i = 0; i < scheme.size(); i++) {
      const char c = s[i];
      if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c) !=
          scheme[i]) {
        return false;
      }
    }
    return true;
  };
  return hasScheme("file:") || hasScheme("app:");
}

bool IsHttpRegistryKey(std::string_view key) {
  if (!StartsWith(key, "http")) {
    return false;
  }
  const size_t schemeEnd = key.size() > 4 && key[4] == 's' ? 5 : 4;
  return key.substr(schemeEnd, 3) == "://";
}

bool HasUrlScheme(std::string_view s) {
  const size_t colon = s.find(':');
  if (colon == 0 || colon == std::string_view::npos) {
    return false;
  }
  const size_t slash = s.find('/');
  if (slash != std::string_view::npos && slash < colon) {
    return false;
  }
  for (size_t i = 0; i < colon; i++) {
    const char c = s[i];
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
    if (!ok) {
      return false;
    }
  }
  return true;
}

std::string ModuleQuery(std::string_view specifier) {
  const size_t query = specifier.find('?');
  if (query == std::string_view::npos) {
    return std::string();
  }
  // The parser copies these bytes into a query unchanged, and a specifier it
  // rejects keeps its query as written, so the text is the answer either way.
  const size_t end = specifier.find('#', query);
  const std::string_view written = specifier.substr(
      query, end == std::string_view::npos ? end : end - query);
  if (specifier.find('#') >= query &&
      std::all_of(written.begin() + 1, written.end(), IsPlainQueryByte)) {
    return std::string(written);
  }
  const std::optional<platform::UrlParts> url =
      platform::ParseUrl(specifier, "file:///");
  if (url) {
    return url->query ? "?" + *url->query : std::string();
  }
  const size_t fragment = specifier.find('#');
  if (fragment != std::string_view::npos && fragment < query) {
    return std::string();
  }
  return std::string(specifier.substr(
      query, fragment == std::string_view::npos ? fragment : fragment - query));
}

std::string_view KeyPath(std::string_view fileKey) {
  return fileKey.substr(0, fileKey.find('?'));
}

std::string CanonicalizeModuleKey(
    std::string_view key, const LoaderConfig& config,
    const http::CanonicalizationConfig* vocabulary) {
  if (key.empty()) {
    return std::string();
  }

  std::string registryKey;
  const char* classification = "path";
  bool traceEvenWithoutChange = false;

  // Before any other scheme test: an http(s) URL in a spelling other than the
  // key's (`HTTP://`, `http:/host`) must not fall through as a custom scheme
  // and give the module a second identity.
  const std::string httpUrl =
      platform::NormalizeHttpModuleUrl(std::string(key));
  if (!httpUrl.empty()) {
    registryKey = http::CanonicalizeNormalizedHttpUrlKey(httpUrl, vocabulary);
    classification = "http";
  } else if (IsFileOrAppUrl(key)) {
    const std::optional<std::string> path = FileUrlToPath(key, config);
    registryKey = path ? *path + ModuleQuery(key) : std::string(key);
    classification = "file-url";
  } else if (StartsWith(key, "blob:")) {
    registryKey = std::string(key);
    classification = "blob";
    traceEvenWithoutChange = true;
  } else if (const size_t colon = key.find(':');
             colon != std::string_view::npos && colon < key.find('/')) {
    // node:, ns: and other in-memory namespaces keep their exact identity.
    registryKey = std::string(key);
    classification = "custom-scheme";
    traceEvenWithoutChange = true;
  } else {
    // The query's slashes and dot segments are not path syntax.
    const std::string_view path = KeyPath(key);
    registryKey =
        CanonicalFilePath(path, config) + ModuleQuery(key.substr(path.size()));
  }

  if (traceEvenWithoutChange || registryKey != key) {
    NS_TRACE(platform::TraceCategory::kEsm,
             "[resolver][registry-key][%s] raw=%.*s key=%s", classification,
             static_cast<int>(key.size()), key.data(), registryKey.c_str());
  }
  return registryKey;
}

std::string ModuleOrigin(std::string_view path, std::string_view query,
                         const LoaderConfig& config) {
  std::string origin;
  const std::optional<std::string_view> rest = Below(path, config.appRoot);
  if (rest) {
    origin = config.appRootOrigin;
    origin += config.legacyOrigins ? std::string(*rest) : EncodePath(*rest);
  } else {
    origin = kFileScheme;
    origin += config.legacyOrigins ? std::string(path) : EncodePath(path);
  }
  origin += query;
  return origin;
}

std::string ReportedModuleUrl(std::string_view key,
                              const LoaderConfig& config) {
  if (key.empty()) {
    return config.legacyOrigins ? std::string("file:///app/")
                                : config.appRootOrigin + "/";
  }
  // Before the scheme test: the loader reads strings as http(s) URLs that the
  // scheme test rejects (leading whitespace), and those must never be
  // prefixed with file://.
  const std::string http = platform::NormalizeHttpModuleUrl(std::string(key));
  if (!http.empty()) {
    return http;
  }
  if (HasUrlScheme(key)) {
    return std::string(key);
  }
  const std::string_view path = KeyPath(key);
  return ModuleOrigin(path, key.substr(path.size()), config);
}

ImportMetaStrings ImportMetaFor(std::string_view key, std::string_view filePath,
                                const LoaderConfig& config) {
  ImportMetaStrings meta;
  if (key.empty()) {
    if (config.legacyOrigins) {
      meta.url = "file:///app/";
      meta.dirname = "/app";
    } else {
      meta.url = std::string(kFileScheme) + EncodePath(config.appRoot) + "/";
      meta.dirname = config.appRoot;
    }
    return meta;
  }
  if (!platform::NormalizeHttpModuleUrl(std::string(key)).empty() ||
      HasUrlScheme(key)) {
    meta.url = ReportedModuleUrl(key, config);
    return meta;
  }

  const std::string_view path = filePath.empty() ? KeyPath(key) : filePath;
  const std::string_view query =
      StartsWith(key, path) ? key.substr(path.size()) : std::string_view();
  if (config.legacyOrigins) {
    meta.url = ModuleOrigin(path, query, config);
    meta.dirname = DirName(LegacyOriginPath(path, config), true);
  } else {
    meta.url = std::string(kFileScheme) + EncodePath(path) + std::string(query);
    meta.filename = std::string(path);
    meta.dirname = DirName(path, false);
  }
  return meta;
}

std::optional<std::string> OriginToPath(std::string_view origin,
                                        const LoaderConfig& config) {
  std::optional<std::string> path = PathBelowAppRootOrigin(origin, config);
  if (path) {
    return path;
  }
  if (StartsWith(origin, kAppScheme) || !config.legacyOrigins) {
    const std::optional<platform::UrlParts> url =
        platform::ParseUrl(origin, std::string_view());
    if (!url) {
      return std::nullopt;
    }
    const bool app = url->protocol == kAppScheme;
    if (!app && url->protocol != "file:") {
      return std::nullopt;
    }
    path = ParsedPath(*url, Escapes::kAnyButNul);
    if (!path) {
      return std::nullopt;
    }
    return app ? UnderAppRoot(*path, config) : CanonicalFilePath(*path, config);
  }
  if (!StartsWith(origin, kFileScheme)) {
    return std::nullopt;
  }
  const std::string_view rest = origin.substr(kFileScheme.size());
  const std::string_view verbatim = rest.substr(0, rest.find('?'));
  if (rest.empty() || rest[0] != '/' || HasNul(verbatim)) {
    return std::nullopt;
  }
  return CanonicalFilePath(verbatim, config);
}

std::optional<std::string> FileUrlToPath(std::string_view url,
                                         const LoaderConfig& config) {
  const std::optional<platform::UrlParts> parsed =
      platform::ParseUrl(url, std::string_view());
  if (!parsed) {
    return std::nullopt;
  }
  const bool app = parsed->protocol == kAppScheme;
  if (!app && parsed->protocol != "file:") {
    return std::nullopt;
  }
  const std::optional<std::string> path =
      ParsedPath(*parsed, Escapes::kNoSeparators);
  if (!path) {
    return std::nullopt;
  }
  if (app) {
    return UnderAppRoot(*path, config);
  }
  return FileUrlPathToPath(*path, config);
}

std::string FileUrlPathToPath(std::string_view path,
                              const LoaderConfig& config) {
  if (StartsWith(config.appRootOrigin, kFileScheme)) {
    const std::optional<std::string_view> rest = Below(
        path,
        std::string_view(config.appRootOrigin).substr(kFileScheme.size()));
    if (rest) {
      return UnderAppRoot(*rest, config);
    }
  }
  for (const std::string& root : config.virtualFileRoots) {
    const std::optional<std::string_view> rest = Below(path, root);
    if (rest) {
      return UnderAppRoot(*rest, config);
    }
  }
  return CanonicalFilePath(path, config);
}

}  // namespace nativescript::common::loader
