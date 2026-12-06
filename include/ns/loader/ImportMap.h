#ifndef NATIVESCRIPT_COMMON_LOADER_IMPORT_MAP_H_
#define NATIVESCRIPT_COMMON_LOADER_IMPORT_MAP_H_

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ns/LoaderConfig.h"
#include "ns/http/ModuleFetch.h"

// The loader vocabulary: everything a dev client teaches one isolate's
// loader. Which specifiers an import map rewrites, how HTTP module URLs are
// keyed, and which URLs are never reused from the registry. Each isolate
// owns its copy; a worker starts from a copy of its parent's.
//
// V8-free: ParseImportMap (ns/loader/LoaderState.h) reads the JSON and builds
// a ParsedImportMap through AddImportMapEntry and FinishImportMap.
namespace nativescript::common::loader {

struct StringViewHash {
  using is_transparent = void;
  size_t operator()(std::string_view s) const {
    return std::hash<std::string_view>()(s);
  }
};

// One imports-shaped section: specifier key -> target.
struct ImportMapSection {
  std::unordered_map<std::string, std::string, StringViewHash, std::equal_to<>>
      entries;
  // The entries whose key ends in '/', longest key first: the first one that
  // prefixes a specifier is its longest match. Built by FinishImportMap.
  std::vector<std::pair<std::string, std::string>> prefixes;

  bool empty() const { return entries.empty(); }
};

struct ParsedImportMap {
  ImportMapSection imports;
  // By the referrer prefix each scope matches, most specific first.
  std::vector<std::pair<std::string, ImportMapSection>> scopes;

  bool empty() const { return imports.empty() && scopes.empty(); }
};

struct LoaderVocabulary {
  ParsedImportMap importMap;
  http::CanonicalizationConfig canonicalization;
  // Whether a client supplied `canonicalization`. Supplied and empty is
  // explicit policy, distinct from none (the mechanical canonicalization).
  bool canonicalizationConfigured = false;
  // URL substrings whose modules are requested again on every import instead
  // of being reused from the registry.
  std::vector<std::string> volatilePatterns;
};

// Validates one entry of a section and adds it; a later duplicate key
// replaces an earlier one. On a rejection, `error` names the section
// (`label`) and the key, and the section is unchanged.
bool AddImportMapEntry(ImportMapSection& section, std::string_view label,
                       std::string_view key, std::string_view target,
                       std::string* error);

// The referrer prefix a scope key matches. A file module is matched by its
// path, an http(s) module by its key:
// - an http(s) key is spelled by platform::NormalizeHttpModuleUrl, as the
//   keys of http(s) modules are, except that a key written with no path stays
//   path-less: the parser's "/" would narrow it;
// - a file: or app: key names the path FileUrlToPath gives under `config`,
//   with the trailing '/' it was written with; one FileUrlToPath refuses is
//   kept as written, and so matches no module;
// - a "~/" key names the path below appRoot that a "~/" specifier names, with
//   its trailing '/';
// - any other key is used as written.
std::string ImportMapScopePrefix(std::string_view scopeKey,
                                 const LoaderConfig& config);

// Keeps one scope per prefix, the last one added, orders the scopes most
// specific first and indexes each section's prefix entries. Call once every
// entry is in.
void FinishImportMap(ParsedImportMap& map);

// `specifier` as the import map rewrites it for a module whose scope-matching
// spelling is `referrer` (its file path, or its key when it has none);
// nullopt when no entry applies. A scope matches a referrer equal to its
// prefix, or one below a prefix that ends in '/'; a path-less http(s) prefix
// (Q9) matches every referrer it prefixes. The most specific matching scope
// answers
// first, then less specific ones, then "imports"; within a section, an exact
// key, then the longest '/'-terminated key that prefixes the specifier, with
// the rest appended to its target.
std::optional<std::string> LookupImportMap(const ParsedImportMap& map,
                                           std::string_view specifier,
                                           std::string_view referrer);

// Whether `url` contains one of the volatile patterns.
bool IsVolatileUrl(const LoaderVocabulary& vocabulary, std::string_view url);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_IMPORT_MAP_H_
