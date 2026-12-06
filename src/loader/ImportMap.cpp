#include "ns/loader/ImportMap.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "loader/ModuleIdentityInternal.h"
#include "ns/Platform.h"
#include "ns/Trace.h"
#include "ns/loader/ModuleIdentity.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

std::optional<std::string> LookupInSection(const ImportMapSection& section,
                                           std::string_view specifier) {
  auto exact = section.entries.find(specifier);
  if (exact != section.entries.end()) {
    NS_TRACE(TraceCategory::kEsm, "[import-map] exact: %.*s -> %s",
             static_cast<int>(specifier.size()), specifier.data(),
             exact->second.c_str());
    return exact->second;
  }
  for (const auto& [key, target] : section.prefixes) {
    if (specifier.size() > key.size() &&
        specifier.compare(0, key.size(), key) == 0) {
      std::string resolved = target;
      resolved.append(specifier.substr(key.size()));
      NS_TRACE(TraceCategory::kEsm, "[import-map] prefix: %.*s -> %s (via %s)",
               static_cast<int>(specifier.size()), specifier.data(),
               resolved.c_str(), key.c_str());
      return resolved;
    }
  }
  return std::nullopt;
}

void IndexPrefixes(ImportMapSection& section) {
  section.prefixes.clear();
  for (const auto& [key, target] : section.entries) {
    if (key.back() == '/') {
      section.prefixes.emplace_back(key, target);
    }
  }
  std::sort(section.prefixes.begin(), section.prefixes.end(),
            [](const auto& a, const auto& b) {
              if (a.first.size() != b.first.size()) {
                return a.first.size() > b.first.size();
              }
              return a.first < b.first;
            });
}

// An http(s) scope prefix that ImportMapScopePrefix left with no path (Q9).
// Its http(s) prefixes are spelled as registry keys are.
bool IsPathlessHttpPrefix(std::string_view prefix) {
  return IsHttpRegistryKey(prefix) &&
         prefix.find('/', prefix.find("://") + 3) == std::string_view::npos;
}

// The import-map spec's scope match: the referrer itself, or below a
// '/'-terminated prefix. A path-less http(s) prefix (Q9) matches as a prefix
// too.
bool ScopeMatches(std::string_view prefix, std::string_view referrer) {
  if (referrer == prefix) {
    return true;
  }
  return !prefix.empty() && referrer.size() > prefix.size() &&
         referrer.compare(0, prefix.size(), prefix) == 0 &&
         (prefix.back() == '/' || IsPathlessHttpPrefix(prefix));
}

}  // namespace

bool AddImportMapEntry(ImportMapSection& section, std::string_view label,
                       std::string_view key, std::string_view target,
                       std::string* error) {
  const std::string specifier(key);
  if (specifier.empty()) {
    *error = std::string(label) + ": a specifier key must not be empty";
    return false;
  }
  if (target.empty()) {
    *error = std::string(label) + ": the target for '" + specifier +
             "' must not be empty";
    return false;
  }
  // Targets reach C-string path and URL APIs, which would end them there.
  if (target.find('\0') != std::string_view::npos) {
    *error = std::string(label) + ": the target for '" + specifier +
             "' must not contain U+0000";
    return false;
  }
  // A '/'-terminated key maps a subtree, and the rest of the specifier is
  // appended to its target, which must therefore name a directory too.
  if (specifier.back() == '/' && target.back() != '/') {
    *error = std::string(label) + ": the target for '" + specifier +
             "' must end with '/' because the specifier key does";
    return false;
  }
  section.entries.insert_or_assign(specifier, std::string(target));
  return true;
}

std::string ImportMapScopePrefix(std::string_view scopeKey,
                                 const LoaderConfig& config) {
  if (IsFileOrAppUrl(scopeKey)) {
    std::optional<std::string> path = FileUrlToPath(scopeKey, config);
    if (!path) {
      return std::string(scopeKey);
    }
    const std::string_view written =
        scopeKey.substr(0, scopeKey.find_first_of("?#"));
    if (!written.empty() && (written.back() == '/' || written.back() == '\\') &&
        path->back() != '/') {
      path->push_back('/');
    }
    return std::move(*path);
  }
  if (!scopeKey.empty() && scopeKey[0] == '~') {
    const std::string_view tail = scopeKey.size() >= 2 && scopeKey[1] == '/'
                                      ? scopeKey.substr(2)
                                      : scopeKey.substr(1);
    std::string path = AppRootRelativePath(tail, config);
    if (scopeKey.back() == '/' && path.back() != '/') {
      path.push_back('/');
    }
    return path;
  }
  std::string prefix = platform::NormalizeHttpModuleUrl(std::string(scopeKey));
  if (prefix.empty()) {
    return std::string(scopeKey);
  }
  const size_t colon = scopeKey.find(':');
  const size_t authority = colon == std::string_view::npos
                               ? std::string_view::npos
                               : scopeKey.find_first_not_of("/\\", colon + 1);
  const bool writtenWithoutPath =
      authority != std::string_view::npos &&
      scopeKey.find_first_of("/\\?#", authority) == std::string_view::npos;
  if (writtenWithoutPath && prefix.back() == '/') {
    prefix.pop_back();
  }
  return prefix;
}

void FinishImportMap(ParsedImportMap& map) {
  // Scope keys spelled differently can name one prefix: the last one
  // written replaces the others, as a later duplicate key does in JSON.
  std::vector<std::pair<std::string, ImportMapSection>> scopes;
  scopes.reserve(map.scopes.size());
  for (auto it = map.scopes.rbegin(); it != map.scopes.rend(); ++it) {
    const bool replaced =
        std::any_of(scopes.begin(), scopes.end(),
                    [&](const auto& kept) { return kept.first == it->first; });
    if (!replaced) {
      scopes.push_back(std::move(*it));
    }
  }
  map.scopes = std::move(scopes);

  IndexPrefixes(map.imports);
  for (auto& [prefix, section] : map.scopes) {
    IndexPrefixes(section);
  }
  // A longer prefix is the more specific scope; the key keeps equal lengths
  // in a fixed order.
  std::stable_sort(map.scopes.begin(), map.scopes.end(),
                   [](const auto& a, const auto& b) {
                     if (a.first.size() != b.first.size()) {
                       return a.first.size() > b.first.size();
                     }
                     return a.first > b.first;
                   });
}

std::optional<std::string> LookupImportMap(const ParsedImportMap& map,
                                           std::string_view specifier,
                                           std::string_view referrer) {
  for (const auto& [prefix, section] : map.scopes) {
    if (!ScopeMatches(prefix, referrer)) {
      continue;
    }
    std::optional<std::string> mapped = LookupInSection(section, specifier);
    if (mapped) {
      NS_TRACE(TraceCategory::kEsm,
               "[import-map] scope '%s' matched referrer %.*s", prefix.c_str(),
               static_cast<int>(referrer.size()), referrer.data());
      return mapped;
    }
  }
  return LookupInSection(map.imports, specifier);
}

bool IsVolatileUrl(const LoaderVocabulary& vocabulary, std::string_view url) {
  for (const std::string& pattern : vocabulary.volatilePatterns) {
    if (url.find(pattern) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace nativescript::common::loader
