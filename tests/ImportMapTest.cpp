#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "ns/loader/ImportMap.h"

using namespace nativescript::common;
using namespace nativescript::common::loader;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    failures++;
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
  }
}

void Expect(const std::string& actual, const std::string& expected,
            const std::string& what) {
  if (actual != expected) {
    failures++;
    std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n",
                 what.c_str(), expected.c_str(), actual.c_str());
  }
}

void Expect(const std::optional<std::string>& actual,
            const std::optional<std::string>& expected,
            const std::string& what) {
  Expect(actual.value_or("<nullopt>"), expected.value_or("<nullopt>"), what);
}

void Add(ImportMapSection& section, const std::string& key,
         const std::string& target) {
  std::string error;
  Check(AddImportMapEntry(section, "imports", key, target, &error),
        "add " + key + ": " + error);
}

void TestEntryValidation() {
  struct Case {
    std::string key;
    std::string target;
    std::string error;
  };
  const std::vector<Case> rejected = {
      {"", "./x.mjs", "imports: a specifier key must not be empty"},
      {"a", "", "imports: the target for 'a' must not be empty"},
      {"a", std::string("./x\0.mjs", 8),
       "imports: the target for 'a' must not contain U+0000"},
      {"lib/", "./lib",
       "imports: the target for 'lib/' must end with '/' because the "
       "specifier key does"},
  };
  for (const Case& c : rejected) {
    ImportMapSection section;
    Add(section, "kept", "./kept.mjs");
    std::string error;
    Check(!AddImportMapEntry(section, "imports", c.key, c.target, &error),
          "rejects '" + c.key + "'");
    Expect(error, c.error, "error for '" + c.key + "'");
    Check(section.entries.size() == 1, "a rejection leaves the section as is");
  }

  ImportMapSection section;
  Add(section, "a", "./first.mjs");
  Add(section, "a", "./second.mjs");
  Expect(section.entries.at("a"), "./second.mjs", "a later duplicate wins");

  std::string error;
  Check(!AddImportMapEntry(section, "scope 'https://h/'", "", "./x", &error),
        "scope label");
  Expect(error, "scope 'https://h/': a specifier key must not be empty",
         "the label names the section");
}

LoaderConfig Config() {
  LoaderConfig config;
  config.appRoot = "/data/app";
  config.virtualFileRoots = {"/app"};
  config.appRootAliases = {{"/data/alias", "/data"}};
  return config;
}

std::string Prefix(const std::string& key) {
  return ImportMapScopePrefix(key, Config());
}

void TestScopePrefix() {
  struct Case {
    std::string key;
    std::string prefix;
  };
  const std::vector<Case> cases = {
      {"https://H.example", "https://h.example"},
      {"https://h.example/", "https://h.example/"},
      {"https://h.example/pkg/", "https://h.example/pkg/"},
      {"https://h.example/pkg", "https://h.example/pkg"},
      {"/data/app/vendor/", "/data/app/vendor/"},
      {"./vendor/", "./vendor/"},
      {"vendor/", "vendor/"},
      // file: and app: keys name the paths of file importers.
      {"file:///app/lib/", "/data/app/lib/"},
      {"FILE:///app/lib/", "/data/app/lib/"},
      {"file:///data/app/lib/", "/data/app/lib/"},
      {"file:///data/alias/app/lib/", "/data/app/lib/"},
      {"file:///app/", "/data/app/"},
      {"file:///app", "/data/app"},
      {"file:///app/lib/x.mjs", "/data/app/lib/x.mjs"},
      {"file:///app/lib/?v=1#top", "/data/app/lib/"},
      {"file:///app/a%20b/", "/data/app/a b/"},
      {"file:///elsewhere/lib/", "/elsewhere/lib/"},
      {"file:///", "/"},
      {"app:///lib/", "/data/app/lib/"},
      {"app:///", "/data/app/"},
      {"app://localhost/lib/", "/data/app/lib/"},
      {"app:///../../lib/", "/data/app/lib/"},
      // Refused by FileUrlToPath: kept as written, so it matches no module.
      {"file://h.example/lib/", "file://h.example/lib/"},
      {"app:lib/", "app:lib/"},
      {"file:///app/a%2Fb/", "file:///app/a%2Fb/"},
      // "~/" keys, with ".." stopping at the app root.
      {"~/lib/", "/data/app/lib/"},
      {"~/", "/data/app/"},
      {"~", "/data/app"},
      {"~/lib", "/data/app/lib"},
      {"~/lib/../vendor/", "/data/app/vendor/"},
      {"~/../../etc/", "/data/app/etc/"},
  };
  for (const Case& c : cases) {
    Expect(Prefix(c.key), c.prefix, "scope prefix of " + c.key);
  }
}

// Spellings of one directory are one scope; the last one written wins.
void TestAppRootScopeSpellings() {
  ParsedImportMap map;
  for (const std::string key :
       {"~/lib/", "/data/app/lib/", "app:///lib/", "file:///app/lib/"}) {
    ImportMapSection section;
    Add(section, "dep", "./from-" + key);
    map.scopes.emplace_back(Prefix(key), std::move(section));
  }
  FinishImportMap(map);
  Check(map.scopes.size() == 1, "one scope for four spellings");
  Expect(LookupImportMap(map, "dep", "/data/app/lib/x.mjs"),
         std::string("./from-file:///app/lib/"), "the last spelling wins");
  Expect(LookupImportMap(map, "dep", "/data/app/libx/x.mjs"), std::nullopt,
         "a sibling directory is outside the scope");
}

ParsedImportMap SampleMap() {
  ParsedImportMap map;
  Add(map.imports, "a", "./a.mjs");
  Add(map.imports, "lib/", "./lib/");
  Add(map.imports, "lib/deep/", "./deep/");
  Add(map.imports, "lib/exact", "./exact.mjs");
  Add(map.imports, "only-top", "./top.mjs");

  ImportMapSection vendor;
  Add(vendor, "a", "./vendor-a.mjs");
  Add(vendor, "lib/", "./vendor-lib/");
  ImportMapSection vendorDeep;
  Add(vendorDeep, "a", "./vendor-deep-a.mjs");
  map.scopes.emplace_back(Prefix("/r/vendor/"), std::move(vendor));
  map.scopes.emplace_back(Prefix("/r/vendor/deep/"), std::move(vendorDeep));
  ImportMapSection pkg;
  Add(pkg, "a", "./pkg-a.mjs");
  map.scopes.emplace_back(Prefix("/r/pkg"), std::move(pkg));
  ImportMapSection host;
  Add(host, "a", "./host-a.mjs");
  map.scopes.emplace_back(Prefix("https://H.example"), std::move(host));
  FinishImportMap(map);
  return map;
}

void TestLookup() {
  const ParsedImportMap map = SampleMap();
  struct Case {
    std::string specifier;
    std::string referrer;
    std::optional<std::string> target;
  };
  const std::vector<Case> cases = {
      {"a", "/r/main.mjs", "./a.mjs"},
      {"lib/x.mjs", "/r/main.mjs", "./lib/x.mjs"},
      {"lib/deep/x.mjs", "/r/main.mjs", "./deep/x.mjs"},
      {"lib/exact", "/r/main.mjs", "./exact.mjs"},
      {"lib/", "/r/main.mjs", "./lib/"},
      {"lib", "/r/main.mjs", std::nullopt},
      {"b", "/r/main.mjs", std::nullopt},
      {"a", "/r/vendor/x.mjs", "./vendor-a.mjs"},
      {"lib/deep/x.mjs", "/r/vendor/x.mjs", "./vendor-lib/deep/x.mjs"},
      {"a", "/r/vendor/deep/x.mjs", "./vendor-deep-a.mjs"},
      {"lib/x.mjs", "/r/vendor/deep/x.mjs", "./vendor-lib/x.mjs"},
      {"only-top", "/r/vendor/deep/x.mjs", "./top.mjs"},
      {"a", "/r/vendorish/x.mjs", "./a.mjs"},
      // A scope key without a trailing '/' names one module, not a prefix.
      {"a", "/r/pkg", "./pkg-a.mjs"},
      {"a", "/r/pkgs/x.mjs", "./a.mjs"},
      {"a", "/r/pkg/x.mjs", "./a.mjs"},
      // Q9: an http(s) key written with no path scopes the whole origin.
      {"a", "https://h.example/x.mjs", "./host-a.mjs"},
      {"a", "https://h.example", "./host-a.mjs"},
      {"a", "", "./a.mjs"},
  };
  for (const Case& c : cases) {
    Expect(LookupImportMap(map, c.specifier, c.referrer), c.target,
           c.specifier + " from " + c.referrer);
  }

  auto scopeIndex = [&map](const std::string& prefix) {
    for (size_t i = 0; i < map.scopes.size(); i++) {
      if (map.scopes[i].first == prefix) {
        return i;
      }
    }
    return map.scopes.size();
  };
  Check(scopeIndex("/r/vendor/deep/") < scopeIndex("/r/vendor/"),
        "the more specific scope is first");
  Check(map.imports.prefixes.front().first == "lib/deep/",
        "the longest prefix is first");
  Check(ParsedImportMap().empty() && !map.empty(), "empty()");
}

// Scope keys that name one prefix are one scope, and the last one written
// replaces the others, as later JSON keys do.
void TestDuplicateScopes() {
  ParsedImportMap map;
  for (const std::string key : {"HTTPS://h.example/a/", "https://h.example/a/",
                                "https://H.example/a/"}) {
    ImportMapSection section;
    Add(section, "dep", "./from-" + key);
    if (key == "HTTPS://h.example/a/") {
      Add(section, "only-first", "./only-first.mjs");
    }
    map.scopes.emplace_back(Prefix(key), std::move(section));
  }
  ImportMapSection other;
  Add(other, "dep", "./other.mjs");
  map.scopes.emplace_back(Prefix("https://h.example/b/"), std::move(other));
  FinishImportMap(map);
  Check(map.scopes.size() == 2, "one scope per prefix");
  Expect(LookupImportMap(map, "dep", "https://h.example/a/x.mjs"),
         std::string("./from-https://H.example/a/"), "the last one wins");
  Expect(LookupImportMap(map, "only-first", "https://h.example/a/x.mjs"),
         std::nullopt, "the last one replaces the whole scope");
}

void TestVolatile() {
  LoaderVocabulary vocabulary;
  Check(!IsVolatileUrl(vocabulary, "https://h/x.mjs"), "no patterns");
  vocabulary.volatilePatterns = {"/@vite/", "hot-update"};
  Check(IsVolatileUrl(vocabulary, "https://h/@vite/client"), "first pattern");
  Check(IsVolatileUrl(vocabulary, "https://h/x.hot-update.mjs"),
        "second pattern");
  Check(!IsVolatileUrl(vocabulary, "https://h/x.mjs"), "no match");
}

}  // namespace

int main() {
  TestEntryValidation();
  TestScopePrefix();
  TestAppRootScopeSpellings();
  TestLookup();
  TestDuplicateScopes();
  TestVolatile();
  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("ImportMapTest: ok\n");
  return 0;
}
