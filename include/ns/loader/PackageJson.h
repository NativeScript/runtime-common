#ifndef NATIVESCRIPT_COMMON_LOADER_PACKAGE_JSON_H_
#define NATIVESCRIPT_COMMON_LOADER_PACKAGE_JSON_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "ns/loader/ImportMap.h"

// Reading a package's package.json for require(): only "main" is read.
// "exports", "imports" and "type" are not. V8-free, so the entry resolution
// that runs before an isolate exists (ResolveMainEntry) can use it.
namespace nativescript::common::loader {

struct PackageInfo {
  enum class State {
    kMissing,  // no package.json, or one that cannot be read
    kValid,
    kInvalid,  // not strict JSON, not an object, or an unusable "main"
  };
  State state = State::kMissing;
  // The top-level "main" when it is a non-empty string; a later duplicate key
  // replaces an earlier one, as in JSON.parse. Any other value is ignored,
  // as Node ignores it.
  std::optional<std::string> main;
  // kInvalid: why, for the error message.
  std::string error;
};

// Parses package.json text as strict JSON (RFC 8259) after an optional UTF-8
// byte order mark. Nesting depth is bounded only by the text's length: the
// parser does not recurse. kInvalid when the text is not JSON or not an
// object, or when "main" is a string that is not valid UTF-8 once unescaped
// (a lone surrogate included) or that contains U+0000: no path can name it.
PackageInfo ParsePackageJson(std::string_view text);

// package.json files by package directory. Each For Stats the file; it is
// read through platform::ReadFile again only when its size or freshness
// token changed (an empty token never changes), and a deleted one is
// dropped. A directory without one is not remembered, so a package.json
// added later is found. One thread at a time; each isolate keeps its own
// (CommonJS resolution memos, ns/loader/CommonJs.h), and require() reaches
// it only on a resolution memo miss.
class PackageJsonCache {
 public:
  // The package.json of `packageDir` (absolute, canonical). The reference is
  // valid until the next For or Clear.
  const PackageInfo& For(std::string_view packageDir);
  void Clear() { packages_.clear(); }
  size_t size() const { return packages_.size(); }

 private:
  struct Read {
    PackageInfo info;
    uint64_t size = 0;
    std::string freshnessToken;
  };
  std::unordered_map<std::string, Read, StringViewHash, std::equal_to<>>
      packages_;
  PackageInfo missing_;
};

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_PACKAGE_JSON_H_
