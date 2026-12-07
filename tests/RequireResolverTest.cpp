#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "FakePlatform.h"
#include "ns/LoaderConfig.h"
#include "ns/loader/ImportMap.h"
#include "ns/loader/PackageJson.h"
#include "ns/loader/RequireResolver.h"
#include "ns/loader/Resolver.h"

namespace {
std::atomic<long> allocations{0};
}  // namespace

// Every unaligned form is replaced: libstdc++ pairs a nothrow new with a
// sized delete (stable_sort's temporary buffer), so a partial set mixes
// allocators. The std::align_val_t forms stay the library's, which pair
// only with each other; their allocations are not counted.
void* operator new(size_t size, const std::nothrow_t&) noexcept {
  allocations++;
  return std::malloc(size == 0 ? 1 : size);
}
void* operator new(size_t size) {
  void* p = operator new(size, std::nothrow);
  if (p == nullptr) {
    throw std::bad_alloc();
  }
  return p;
}
void* operator new[](size_t size) { return operator new(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept {
  return operator new(size, std::nothrow);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept {
  std::free(p);
}

using namespace nativescript::common;
using namespace nativescript::common::loader;
using Kind = RequireResolution::Kind;
using Format = RequireResolution::Format;

namespace {

int failures = 0;

void Expect(const std::string& actual, const std::string& expected,
            const std::string& what) {
  if (actual != expected) {
    failures++;
    std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n",
                 what.c_str(), expected.c_str(), actual.c_str());
  }
}

const char* KindName(Kind kind) {
  switch (kind) {
    case Kind::kUnresolved:
      return "unresolved";
    case Kind::kInvalidPackage:
      return "invalid";
    case Kind::kFile:
      return "file";
    case Kind::kNativeAddon:
      return "addon";
    case Kind::kUrl:
      return "url";
    case Kind::kInvalidEntryPath:
      return "invalid entry";
    case Kind::kInvalidEntryUrl:
      return "invalid entry URL";
  }
  return "?";
}

const char* FormatName(Format format) {
  switch (format) {
    case Format::kCommonJs:
      return "cjs";
    case Format::kJson:
      return "json";
    case Format::kEsModule:
      return "esm";
    case Format::kNativeAddon:
      return "addon";
  }
  return "?";
}

// "file <path>", "file:json <path>", "unresolved: <message>", ...
std::string Describe(const RequireResolution& r) {
  switch (r.kind) {
    case Kind::kFile:
      return r.format == Format::kCommonJs
                 ? "file " + r.path
                 : std::string("file:") + FormatName(r.format) + " " + r.path;
    case Kind::kNativeAddon:
    case Kind::kUrl:
      return std::string(KindName(r.kind)) + " " + r.path;
    case Kind::kUnresolved:
    case Kind::kInvalidPackage:
    case Kind::kInvalidEntryPath:
    case Kind::kInvalidEntryUrl:
      return std::string(KindName(r.kind)) + ": " + RequireErrorMessage(r) +
             " [" + std::string(RequireErrorCode(r)) + "]";
  }
  return "?";
}

constexpr const char* kRoot = "/data/app";

LoaderConfig Config() {
  LoaderConfig config;
  config.appRoot = kRoot;
  config.virtualFileRoots = {"/app"};
  config.appRootAliases = {{"/data/alias", "/data"}};
  config.globalModuleRoots = {"/data/app/tns_modules",
                              "/data/app/tns_modules/tns-core-modules"};
  return config;
}

void SetFiles() {
  fake_platform::ClearFiles();
  for (const char* path : {
           "/data/app/main.js",
           "/data/app/a.js",
           "/data/app/a/index.js",
           "/data/app/b.mjs",
           "/data/app/c.json",
           "/data/app/order.js",
           "/data/app/order.mjs",
           "/data/app/order.json",
           "/data/app/x.cjs",
           "/data/app/LICENSE",
           "/data/app/x.ts",
           "/data/app/data.JSON",
           "/data/app/lib/util.mjs",
           "/data/app/lib/plain.js",
           "/data/app/lib/data.json",
           "/data/app/idx/js/index.js",
           "/data/app/idx/mjs/index.mjs",
           "/data/app/idx/json/index.json",
           "/data/app/idx/order/index.js",
           "/data/app/idx/order/index.mjs",
           "/data/app/pkg/main/lib/entry.js",
           "/data/app/pkg/main/index.js",
           "/data/app/pkg/noext/lib/entry.js",
           "/data/app/pkg/todir/subdirectory/index.js",
           "/data/app/pkg/missingmain/index.js",
           "/data/app/pkg/dot/index.js",
           "/data/app/pkg/dotslash/index.js",
           "/data/app/pkg/empty/index.js",
           "/data/app/pkg/nested/sub/index.js",
           "/data/app/pkg/nested/sub/deep.js",
           "/data/app/pkg/absolute/index.js",
           "/data/app/elsewhere/abs.js",
           "/data/app/pkg/escape/index.js",
           "/data/app/esc.js",
           "/data/app/pkg/nonstring/index.js",
           "/data/app/pkg/mainjson/config.json",
           "/data/app/same",
           "/data/app/same/index.js",
           "/data/app/ModuleWith.js.js",
           "/data/app/dironly/index.js",
           "/data/app/dironly.js",
           "/data/app/sub/index.js",
           "/data/app/sub/worker.js",
           "/data/app/sub/deeper/x.js",
           "/data/app/apple/x.js",
           "/app/a.js",
           "/etc/device.js",
           "/data/app/etc/passwd.js",
           "/data/app/.foo.js",
           "/data/app/node_modules/.foo.js",
           "/data/app/x.js",
           // node_modules
           "/data/app/node_modules/verySpecifficFileName.js",
           "/data/app/node_modules/upperFile/index.js",
           "/data/app/node_modules/x.js",
           "/data/app/nm/a/node_modules/x.js",
           "/data/app/node_modules/upperDependency/package.json",
           "/data/app/node_modules/upperDependency/lib/up.js",
           "/data/app/node_modules/dummy-package/index.js",
           "/data/app/tns_modules/dummy-package/index.js",
           "/data/app/tns_modules/only-tns.js",
           "/data/app/tns_modules/both.js",
           "/data/app/tns_modules/tns-core-modules/both.js",
           "/data/app/tns_modules/tns-core-modules/shared/io/index.js",
           "/data/app/shared/io/index.js",
           "/data/app/node_modules/scoped/sub/file.js",
           "/data/app/node_modules/pkgdir/index.js",
           "/data/app/node_modules/pkgdir/node_modules/inner.js",
           "/data/app/node_modules/inner.js",
           "/data/app/node_modules/node_modules/never.js",
           "/data/node_modules/above.js",
           "/opt/lib/node_modules/outside.js",
           "/node_modules/top.js",
           "/data/app/node_modules/broken/index.js",
           "/data/app/nm/node_modules/broken/index.js",
           "/data/app/lib.so",
       }) {
    fake_platform::SetFile(path, "", "t");
  }
  fake_platform::SetFile("/data/app/package.json", R"({"main":"main.js"})",
                         "t");
  fake_platform::SetDirectory("/data/app/ModuleWith.js");
  fake_platform::SetFile("/data/app/ModuleWith.js/index.js", "", "t");
  fake_platform::SetFile("/data/app/pkg/main/package.json",
                         R"({"main":"./lib/entry.js"})", "t");
  fake_platform::SetFile("/data/app/pkg/noext/package.json",
                         R"({"main":"lib/entry"})", "t");
  fake_platform::SetFile("/data/app/pkg/todir/package.json",
                         R"({"main":"subdirectory"})", "t");
  fake_platform::SetFile("/data/app/pkg/missingmain/package.json",
                         R"({"main":"gone.js"})", "t");
  fake_platform::SetFile("/data/app/pkg/dot/package.json", R"({"main":"."})",
                         "t");
  fake_platform::SetFile("/data/app/pkg/dotslash/package.json",
                         R"({"main":"./"})", "t");
  fake_platform::SetFile("/data/app/pkg/empty/package.json", R"({"main":""})",
                         "t");
  fake_platform::SetFile("/data/app/pkg/nested/package.json",
                         R"({"main":"sub"})", "t");
  fake_platform::SetFile("/data/app/pkg/nested/sub/package.json",
                         R"({"main":"deep.js"})", "t");
  fake_platform::SetFile("/data/app/pkg/absolute/package.json",
                         R"({"main":"/data/alias/app/elsewhere/abs.js"})", "t");
  fake_platform::SetFile("/data/app/pkg/escape/package.json",
                         R"({"main":"../../esc"})", "t");
  fake_platform::SetFile("/data/app/pkg/nonstring/package.json",
                         R"({"main":["lib.js"]})", "t");
  fake_platform::SetFile("/data/app/pkg/mainjson/package.json",
                         R"({"main":"config"})", "t");
  fake_platform::SetFile("/data/app/pkg/bad/package.json", "{\"main\":", "t");
  fake_platform::SetFile("/data/app/pkg/bad/index.js", "", "t");
  fake_platform::SetFile("/data/app/pkg/surrogate/package.json",
                         R"({"main":"\ud800"})", "t");
  fake_platform::SetFile("/data/app/node_modules/upperDependency/package.json",
                         R"({"main":"lib/up.js"})", "t");
  fake_platform::SetFile("/data/app/nm/node_modules/broken/package.json", "[",
                         "t");
}

void ExpectRequire(const char* specifier, const char* fromDir,
                   const std::string& expected,
                   const LoaderConfig& config = Config()) {
  PackageJsonCache packages;
  Expect(Describe(ResolveRequire(specifier, fromDir, config, packages)),
         expected, std::string("require('") + specifier + "') from " + fromDir);
}

void TestRelativeAndProbing() {
  // Q5: X, X.js, X.mjs, X.json.
  ExpectRequire("./a", kRoot, "file /data/app/a.js");
  ExpectRequire("./a.js", kRoot, "file /data/app/a.js");
  ExpectRequire("./b", kRoot, "file:esm /data/app/b.mjs");
  ExpectRequire("./c", kRoot, "file:json /data/app/c.json");
  ExpectRequire("./order", kRoot, "file /data/app/order.js");
  ExpectRequire("./lib/../order.mjs", kRoot, "file:esm /data/app/order.mjs");
  // Q6: any other extension is CommonJS, as written.
  ExpectRequire("./x.cjs", kRoot, "file /data/app/x.cjs");
  ExpectRequire("./LICENSE", kRoot, "file /data/app/LICENSE");
  ExpectRequire("./x.ts", kRoot, "file /data/app/x.ts");
  ExpectRequire("./data.JSON", kRoot, "file /data/app/data.JSON");
  ExpectRequire("../app/c.json", kRoot, "file:json /data/app/c.json");
  ExpectRequire("./deeper/x", "/data/app/sub",
                "file /data/app/sub/deeper/x.js");
  ExpectRequire("../a", "/data/app/sub", "file /data/app/a.js");
  // An empty directory stands for appRoot.
  ExpectRequire("./a", "", "file /data/app/a.js");

  // LOAD_INDEX: index.js, index.mjs, index.json.
  ExpectRequire("./idx/js", kRoot, "file /data/app/idx/js/index.js");
  ExpectRequire("./idx/mjs", kRoot, "file:esm /data/app/idx/mjs/index.mjs");
  ExpectRequire("./idx/json", kRoot, "file:json /data/app/idx/json/index.json");
  ExpectRequire("./idx/order", kRoot, "file /data/app/idx/order/index.js");

  // A file wins over a directory of the same name.
  ExpectRequire("./same", kRoot, "file /data/app/same");
  ExpectRequire("./a", kRoot, "file /data/app/a.js");
  // A directory named X.js is not a file: X.js.js first, then the directory.
  ExpectRequire("./ModuleWith.js", kRoot, "file /data/app/ModuleWith.js.js");
  fake_platform::RemoveFile("/data/app/ModuleWith.js.js");
  ExpectRequire("./ModuleWith.js", kRoot,
                "file /data/app/ModuleWith.js/index.js");

  // Q11 and Node: a trailing '/', "." or ".." names a directory only.
  ExpectRequire("./dironly", kRoot, "file /data/app/dironly.js");
  ExpectRequire("./dironly/", kRoot, "file /data/app/dironly/index.js");
  ExpectRequire("./", "/data/app/sub", "file /data/app/sub/index.js");
  ExpectRequire(".", "/data/app/sub", "file /data/app/sub/index.js");
  ExpectRequire("..", "/data/app/sub/deeper", "file /data/app/sub/index.js");
  ExpectRequire("./deeper/..", "/data/app/sub", "file /data/app/sub/index.js");
  ExpectRequire("./", kRoot, "file /data/app/main.js");
  ExpectRequire("./", "/data/app/lib",
                "unresolved: Cannot find module './' (tried /data/app/lib) "
                "[MODULE_NOT_FOUND]");
  ExpectRequire("./main.js/", kRoot,
                "unresolved: Cannot find module './main.js/' (tried "
                "/data/app/main.js) [MODULE_NOT_FOUND]");

  // Q10.
  ExpectRequire("./nope", kRoot,
                "unresolved: Cannot find module './nope' (tried "
                "/data/app/nope) [MODULE_NOT_FOUND]");
  ExpectRequire("", kRoot,
                "unresolved: Cannot find module '' [MODULE_NOT_FOUND]");
}

void TestNul() {
  PackageJsonCache packages;
  const std::string spec("./a.js\0x", 8);
  const RequireResolution r = ResolveRequire(spec, kRoot, Config(), packages);
  Expect(KindName(r.kind), "unresolved", "a NUL resolves to nothing");
  Expect(r.attempted, "", "and nothing is tried");
}

void TestPackages() {
  ExpectRequire("./pkg/main", kRoot, "file /data/app/pkg/main/lib/entry.js");
  ExpectRequire("./pkg/noext", kRoot, "file /data/app/pkg/noext/lib/entry.js");
  // "main" naming a directory: LOAD_INDEX(main).
  ExpectRequire("./pkg/todir", kRoot,
                "file /data/app/pkg/todir/subdirectory/index.js");
  // A main that names nothing falls back to the package's index.
  ExpectRequire("./pkg/missingmain", kRoot,
                "file /data/app/pkg/missingmain/index.js");
  // B6: "." and "./" end at the index; "" is no main.
  ExpectRequire("./pkg/dot", kRoot, "file /data/app/pkg/dot/index.js");
  ExpectRequire("./pkg/dotslash", kRoot,
                "file /data/app/pkg/dotslash/index.js");
  ExpectRequire("./pkg/empty", kRoot, "file /data/app/pkg/empty/index.js");
  // Q8: a package.json under main is never read.
  ExpectRequire("./pkg/nested", kRoot,
                "file /data/app/pkg/nested/sub/index.js");
  ExpectRequire("./pkg/nested/sub", kRoot,
                "file /data/app/pkg/nested/sub/deep.js");
  ExpectRequire("./pkg/absolute", kRoot, "file /data/app/elsewhere/abs.js");
  ExpectRequire("./pkg/escape", kRoot, "file /data/app/esc.js");
  ExpectRequire("./pkg/nonstring", kRoot,
                "file /data/app/pkg/nonstring/index.js");
  ExpectRequire("./pkg/mainjson", kRoot,
                "file:json /data/app/pkg/mainjson/config.json");
  // Q9.
  ExpectRequire("./pkg/bad", kRoot,
                "invalid: Unable to locate main entry in "
                "/data/app/pkg/bad/package.json: Unexpected end of JSON input "
                "[ERR_INVALID_PACKAGE_CONFIG]");
  ExpectRequire("./pkg/bad/index", kRoot, "file /data/app/pkg/bad/index.js");
  ExpectRequire("./pkg/surrogate", kRoot,
                "invalid: Unable to locate main entry in "
                "/data/app/pkg/surrogate/package.json: \"main\" holds a lone "
                "surrogate [ERR_INVALID_PACKAGE_CONFIG]");
}

void TestAppRootAndAbsolute() {
  // Q21: "~/" below appRoot, ".." clamped there.
  ExpectRequire("~/lib/plain", "/data/app/sub", "file /data/app/lib/plain.js");
  ExpectRequire("~/../../etc/passwd", kRoot, "file /data/app/etc/passwd.js");
  ExpectRequire("~/", "/data/app/sub", "file /data/app/main.js");
  ExpectRequire("~", "/data/app/sub", "file /data/app/main.js");
  fake_platform::SetFile("/data/app.js", "", "t");
  ExpectRequire("~", kRoot, "file /data/app/main.js");
  fake_platform::RemoveFile("/data/app.js");
  ExpectRequire("~x", kRoot, "file /data/app/x.js");
  ExpectRequire("~/sub/", kRoot, "file /data/app/sub/index.js");
  // app: URLs name the same files, from any directory.
  ExpectRequire("app:///lib/plain", "/opt", "file /data/app/lib/plain.js");
  ExpectRequire("app:///lib/plain.js?v=1#x", "/opt",
                "file /data/app/lib/plain.js");
  ExpectRequire("app://localhost/lib/plain", "/opt",
                "file /data/app/lib/plain.js");
  fake_platform::SetFile("/data/app/lib/a b.js", "", "t");
  ExpectRequire("app:///lib/a%20b", "/opt", "file /data/app/lib/a b.js");
  fake_platform::RemoveFile("/data/app/lib/a b.js");
  ExpectRequire("app:///../../etc/passwd", kRoot,
                "file /data/app/etc/passwd.js");
  ExpectRequire("app:///", "/opt", "file /data/app/main.js");
  fake_platform::SetFile("/data/app/sub.js", "", "t");
  ExpectRequire("app:///sub", kRoot, "file /data/app/sub.js");
  ExpectRequire("app:///sub/", kRoot, "file /data/app/sub/index.js");
  ExpectRequire("app:///sub/?v=1", kRoot, "file /data/app/sub/index.js");
  fake_platform::RemoveFile("/data/app/sub.js");
  ExpectRequire("app://images/x.png", kRoot,
                "unresolved: Cannot find module 'app://images/x.png' "
                "[MODULE_NOT_FOUND]");
  ExpectRequire("app:lib/plain.js", kRoot,
                "unresolved: Cannot find module 'app:lib/plain.js' "
                "[MODULE_NOT_FOUND]");
  // file: URLs too, through the virtual roots and aliases.
  ExpectRequire("file:///app/lib/plain", "/opt", "file /data/app/lib/plain.js");
  ExpectRequire("file:///data/alias/app/lib/plain.js#x", "/opt",
                "file /data/app/lib/plain.js");
  ExpectRequire("FILE:///data/app/sub/", kRoot, "file /data/app/sub/index.js");
  ExpectRequire("file://host/data/app/a.js", kRoot,
                "unresolved: Cannot find module 'file://host/data/app/a.js' "
                "[MODULE_NOT_FOUND]");
  // A device path, aliases moved onto appRoot's spelling (B1).
  ExpectRequire("/data/app/a", "/opt", "file /data/app/a.js");
  ExpectRequire("/data/alias/app/a", "/opt", "file /data/app/a.js");
  ExpectRequire("/data/alias/app/./lib/../a.js", "/opt", "file /data/app/a.js");
  ExpectRequire("/etc/device", kRoot, "file /etc/device.js");
  // B3: never moved under appRoot.
  ExpectRequire("/apple/x", kRoot,
                "unresolved: Cannot find module '/apple/x' (tried /apple/x) "
                "[MODULE_NOT_FOUND]");
  ExpectRequire("/app/a", kRoot, "file /app/a.js");
  ExpectRequire("/a", kRoot,
                "unresolved: Cannot find module '/a' (tried /a) "
                "[MODULE_NOT_FOUND]");
  fake_platform::SetFile("/index.js", "", "t");
  ExpectRequire("/", kRoot, "file /index.js");
  ExpectRequire("/..", kRoot, "file /index.js");
  fake_platform::RemoveFile("/index.js");
}

void TestNodeModules() {
  // The five node_modules cases of shared Require/index.js.
  ExpectRequire("verySpecifficFileName", "/data/app/shared/Require/deep",
                "file /data/app/node_modules/verySpecifficFileName.js");
  ExpectRequire("upperFile", "/data/app/shared/Require",
                "file /data/app/node_modules/upperFile/index.js");
  ExpectRequire("x", "/data/app/nm/a/b",
                "file /data/app/nm/a/node_modules/x.js");
  ExpectRequire("upperDependency", "/data/app/sub",
                "file /data/app/node_modules/upperDependency/lib/up.js");
  ExpectRequire("dummy-package", "/data/app/sub",
                "file /data/app/node_modules/dummy-package/index.js");
  // Then the global roots, in order (§1.3).
  ExpectRequire("only-tns", "/data/app/sub",
                "file /data/app/tns_modules/only-tns.js");
  ExpectRequire("both", kRoot, "file /data/app/tns_modules/both.js");
  ExpectRequire(
      "shared/io", "/data/app/shared",
      "file /data/app/tns_modules/tns-core-modules/shared/io/index.js");
  ExpectRequire("scoped/sub/file", "/data/app/sub",
                "file /data/app/node_modules/scoped/sub/file.js");
  // A bare name is never joined to appRoot or to the requiring directory.
  ExpectRequire("a", kRoot,
                "unresolved: Cannot find module 'a' (tried "
                "/data/app/tns_modules/tns-core-modules/a) [MODULE_NOT_FOUND]");
  ExpectRequire(".foo", kRoot, "file /data/app/node_modules/.foo.js");
  // From inside a package: its own node_modules first, and no
  // node_modules/node_modules.
  ExpectRequire("inner", "/data/app/node_modules/pkgdir",
                "file /data/app/node_modules/pkgdir/node_modules/inner.js");
  ExpectRequire("inner", "/data/app/node_modules/other",
                "file /data/app/node_modules/inner.js");
  ExpectRequire("never", "/data/app/node_modules/other",
                "unresolved: Cannot find module 'never' (tried "
                "/data/app/tns_modules/tns-core-modules/never) "
                "[MODULE_NOT_FOUND]");
  // The walk stops at appRoot/node_modules for files under appRoot, and goes
  // to "/" for files outside it.
  ExpectRequire("above", "/data/app/sub",
                "unresolved: Cannot find module 'above' (tried "
                "/data/app/tns_modules/tns-core-modules/above) "
                "[MODULE_NOT_FOUND]");
  ExpectRequire("outside", "/opt/lib/x",
                "file /opt/lib/node_modules/outside.js");
  ExpectRequire("top", "/opt/lib/x", "file /node_modules/top.js");
  ExpectRequire("above", "/data/elsewhere", "file /data/node_modules/above.js");
  // An invalid package.json on the way ends the walk.
  ExpectRequire("broken", "/data/app/nm/x",
                "invalid: Unable to locate main entry in "
                "/data/app/nm/node_modules/broken/package.json: Unexpected "
                "end of JSON input [ERR_INVALID_PACKAGE_CONFIG]");
  ExpectRequire("broken", "/data/app/sub",
                "file /data/app/node_modules/broken/index.js");

  LoaderConfig noWalk = Config();
  noWalk.walkNodeModules = false;
  ExpectRequire("dummy-package", "/data/app/sub",
                "file /data/app/tns_modules/dummy-package/index.js", noWalk);
  ExpectRequire("verySpecifficFileName", kRoot,
                "unresolved: Cannot find module 'verySpecifficFileName' (tried "
                "/data/app/tns_modules/tns-core-modules/verySpecifficFileName)"
                " [MODULE_NOT_FOUND]",
                noWalk);
  LoaderConfig none = noWalk;
  none.globalModuleRoots.clear();
  ExpectRequire("dummy-package", kRoot,
                "unresolved: Cannot find module 'dummy-package' "
                "[MODULE_NOT_FOUND]",
                none);
}

std::string Join(const std::vector<std::string>& paths) {
  std::string out;
  for (const std::string& path : paths) {
    out += (out.empty() ? "" : " ") + path;
  }
  return out;
}

void TestLookupPaths() {
  const LoaderConfig config = Config();
  const std::string globals =
      " /data/app/tns_modules /data/app/tns_modules/tns-core-modules";
  Expect(Join(RequireLookupPaths("/data/app/a/node_modules/b", config)),
         "/data/app/a/node_modules/b/node_modules /data/app/a/node_modules "
         "/data/app/node_modules" +
             globals,
         "lookup paths inside a package");
  Expect(Join(RequireLookupPaths(kRoot, config)),
         "/data/app/node_modules" + globals, "lookup paths from appRoot");
  Expect(Join(RequireLookupPaths("", config)),
         "/data/app/node_modules" + globals, "lookup paths from ''");
  Expect(Join(RequireLookupPaths("/data/app/node_modules", config)),
         "/data/app/node_modules" + globals,
         "lookup paths from appRoot/node_modules");
  Expect(Join(RequireLookupPaths("/opt/x", config)),
         "/opt/x/node_modules /opt/node_modules /node_modules" + globals,
         "lookup paths outside appRoot");
  Expect(Join(RequireLookupPaths("/", config)), "/node_modules" + globals,
         "lookup paths from /");
  Expect(Join(RequireLookupPaths("/data/appx", config)),
         "/data/appx/node_modules /data/node_modules /node_modules" + globals,
         "a sibling of appRoot is outside it");
}

void TestAddons() {
  LoaderConfig config = Config();
  ExpectRequire("./lib.so", kRoot, "file /data/app/lib.so", config);
  ExpectRequire("system_lib://libz.so", kRoot,
                "unresolved: Cannot find module 'system_lib://libz.so' (tried "
                "/data/app/tns_modules/tns-core-modules/system_lib:/libz.so) "
                "[MODULE_NOT_FOUND]",
                config);
  config.nativeLibraryScheme = "system_lib://";
  config.nativeAddonExtensions = {".so"};
  ExpectRequire("./lib.so", kRoot, "addon /data/app/lib.so", config);
  ExpectRequire("./lib", kRoot,
                "unresolved: Cannot find module './lib' (tried /data/app/lib) "
                "[MODULE_NOT_FOUND]",
                config);
  ExpectRequire("system_lib://libz.so", kRoot, "addon libz.so", config);
}

void TestEntries() {
  LoaderConfig config = Config();
  PackageJsonCache packages;
  Expect(Describe(ResolveMainEntry(config, packages)), "file /data/app/main.js",
         "main entry: package.json main");
  config.appRoot = "/data/app/sub";
  Expect(Describe(ResolveMainEntry(config, packages)),
         "file /data/app/sub/index.js", "main entry: index");
  config.appRoot = "/data/app/pkg/bad";
  Expect(Describe(ResolveMainEntry(config, packages)),
         "invalid: Unable to locate main entry in "
         "/data/app/pkg/bad/package.json: Unexpected end of JSON input "
         "[ERR_INVALID_PACKAGE_CONFIG]",
         "main entry: invalid package.json");
  config.appRoot = "/data/app/lib";
  Expect(Describe(ResolveMainEntry(config, packages)),
         "unresolved: Cannot find module '/data/app/lib' [MODULE_NOT_FOUND]",
         "main entry: none");
  fake_platform::SetFile("/data/app/nomain/package.json",
                         R"({"main":"gone.js"})", "t");
  config.appRoot = "/data/app/nomain";
  Expect(Describe(ResolveMainEntry(config, packages)),
         "unresolved: Cannot find module '/data/app/nomain' (tried "
         "/data/app/nomain/gone.js) [MODULE_NOT_FOUND]",
         "main entry: a missing main");
  fake_platform::RemoveFile("/data/app/nomain/package.json");

  config = Config();
  auto entry = [&](const char* specifier, const char* fromDir) {
    return Describe(ResolveEntry(specifier, fromDir, config, packages));
  };
  const auto invalid = [](const char* specifier) {
    return std::string(
               "invalid entry: The worker script or module filename "
               "must be an absolute path or a relative path starting "
               "with './' or '../'. Received \"") +
           specifier + "\" [ERR_WORKER_PATH]";
  };
  // Node's Worker: no node_modules lookup and no caller-dir join.
  Expect(entry("worker.js", "/data/app/sub"), invalid("worker.js"),
         "entry: plain name");
  Expect(entry("worker", "/data/app/sub"), invalid("worker"),
         "entry: bare name");
  Expect(entry("main.js", ""), invalid("main.js"), "entry: from appRoot");
  Expect(entry(".foo", ""), invalid(".foo"), "entry: dot name");
  Expect(entry("", ""), invalid(""), "entry: empty");
  Expect(entry(".", "/data/app/sub"), invalid("."), "entry: dot");
  Expect(entry("~", "/data/app/sub"), invalid("~"), "entry: tilde");
  Expect(entry("~sub/worker", "/opt"), "file /data/app/sub/worker.js",
         "entry: ~x");
  const auto invalidUrl = [](const char* specifier) {
    return std::string(
               "invalid entry URL: The URL must be of scheme file, app, http "
               "or https. Received \"") +
           specifier + "\" [ERR_INVALID_URL_SCHEME]";
  };
  Expect(entry("data:text/javascript,1", ""),
         invalidUrl("data:text/javascript,1"), "entry: data URL");
  Expect(entry("blob:nativescript/1234", "/data/app/sub"),
         invalidUrl("blob:nativescript/1234"), "entry: blob URL");
  Expect(entry("./worker", "/data/app/sub"), "file /data/app/sub/worker.js",
         "entry: ./");
  Expect(entry("../a", "/data/app/sub"), "file /data/app/a.js", "entry: ../");
  Expect(entry("./sub/worker", "/data/app/lib"), "file /data/app/sub/worker.js",
         "entry: ./ retried from appRoot");
  Expect(entry("../worker", "/data/app/sub/deeper"),
         "file /data/app/sub/worker.js", "entry: ../ next to the caller");
  Expect(entry("./x", "/data/app/sub/deeper"), "file /data/app/sub/deeper/x.js",
         "entry: the caller's directory first");
  Expect(entry("./nope", "/data/app/sub"),
         "unresolved: Cannot find module './nope' (tried /data/app/sub/nope) "
         "[MODULE_NOT_FOUND]",
         "entry: neither, the caller's attempt");
  Expect(entry("~/sub/worker", "/opt"), "file /data/app/sub/worker.js",
         "entry: ~/");
  Expect(entry("/data/alias/app/sub/worker.js", "/opt"),
         "file /data/app/sub/worker.js", "entry: absolute");
  Expect(entry("http://192.168.1.2:5173/w.js", "/data/app/sub"),
         "url http://192.168.1.2:5173/w.js", "entry: URL");
  Expect(entry("HTTPS://example.com/w.js", ""), "url HTTPS://example.com/w.js",
         "entry: URL, verbatim");
  Expect(entry("file:///data/app/sub/worker.js", "/opt"),
         "file /data/app/sub/worker.js", "entry: file URL");
  Expect(entry("file:///data/app/sub/worker", "/opt"),
         "file /data/app/sub/worker.js", "entry: file URL, probed");
  Expect(entry("file:///data/alias/app/sub/worker.js?v=1#x", "/opt"),
         "file /data/app/sub/worker.js", "entry: file URL, canonical");
  Expect(entry("file:///app/sub/worker.js", "/opt"),
         "file /data/app/sub/worker.js", "entry: file URL, virtual root");
  Expect(entry("app:///sub/worker.js", "/opt"), "file /data/app/sub/worker.js",
         "entry: app URL");
  Expect(entry("file:///data/app/nope.js", "/data/app/sub"),
         "unresolved: Cannot find module 'file:///data/app/nope.js' (tried "
         "/data/app/nope.js) [MODULE_NOT_FOUND]",
         "entry: missing file URL");
  Expect(entry("file://host/data/app/a.js", ""),
         "unresolved: Cannot find module 'file://host/data/app/a.js' "
         "[MODULE_NOT_FOUND]",
         "entry: file URL with a host");
}

// B1: a file required and imported by the same spelling gets one path.
void TestAgreesWithImport() {
  const LoaderConfig config = Config();
  const LoaderVocabulary vocabulary;
  const ResolveReferrer referrer{"/data/app/sub/index.js",
                                 "/data/app/sub/index.js"};
  for (const char* specifier :
       {"../lib/util.mjs", "../lib/plain.js", "./../lib/data.json",
        "~/lib/util.mjs", "/data/alias/app/lib/util.mjs",
        "/data/app/./lib/../lib/plain.js", "../a.js", "./deeper/x.js",
        "./deeper/../../a.js", "app:///lib/util.mjs",
        "file:///data/app/lib/util.mjs"}) {
    PackageJsonCache packages;
    const RequireResolution required =
        ResolveRequire(specifier, "/data/app/sub", config, packages);
    const ModuleResolution imported =
        ResolveSpecifier(specifier, referrer, vocabulary, config);
    Expect(required.path, imported.path,
           std::string("require and import agree on ") + specifier);
    Expect(required.path.empty() ? "empty" : "found", "found",
           std::string("found ") + specifier);
  }
}

void TestStatCounts() {
  const LoaderConfig config = Config();
  PackageJsonCache packages;
  auto stats = [&](const char* specifier, const char* fromDir) {
    const int before = fake_platform::statCalls;
    ResolveRequire(specifier, fromDir, config, packages);
    return std::to_string(fake_platform::statCalls - before);
  };
  Expect(stats("./a.js", kRoot), "1", "stats: exact file");
  Expect(stats("./a", kRoot), "2", "stats: X.js");
  Expect(stats("./c", kRoot), "4", "stats: X.json");
  // X, X.js, X.mjs, X.json, package.json, index.js.
  Expect(stats("./idx/js", kRoot), "6", "stats: index.js");
  // package.json is read once while unchanged, and Statted on each use.
  Expect(stats("./pkg/main", kRoot), "6", "stats: package main, cold");
  Expect(stats("./pkg/main", kRoot), "6", "stats: package main, warm");
  // A missing node_modules directory costs one Stat.
  Expect(stats("dummy-package", "/data/app/sub"), "8",
         "stats: bare, second node_modules");
  // Two missing node_modules (1 each), then /data/app/node_modules and both
  // global roots (1 + 8 each).
  Expect(stats("nowhere-package", "/data/app/sub/deeper"), "29",
         "stats: bare, found nowhere");
}

void TestResolveCache() {
  const LoaderConfig config = Config();
  PackageJsonCache packages;
  RequireResolveCache cache;
  const RequireResolution found =
      ResolveRequire("./a", kRoot, config, packages);
  const RequireResolution missing =
      ResolveRequire("./nope", kRoot, config, packages);
  cache.Remember("./a", kRoot, found);
  cache.Remember("./nope", kRoot, missing);
  Expect(std::to_string(cache.size()), "1", "unresolved is not remembered");

  const int stats = fake_platform::statCalls;
  const long before = allocations;
  const RequireResolution* hit = cache.Find("./a", kRoot);
  const RequireResolution* other = cache.Find("./a", "/data/app/sub");
  const RequireResolution* split = cache.Find("/a", "/data/app/.");
  const long allocated = allocations - before;
  Expect(hit != nullptr ? hit->path : "(none)", "/data/app/a.js", "cache hit");
  Expect(other == nullptr ? "miss" : "hit", "miss", "keyed by directory");
  Expect(split == nullptr ? "miss" : "hit", "miss", "dir and spec kept apart");
  Expect(std::to_string(allocated), "0", "Find allocates nothing");
  Expect(std::to_string(fake_platform::statCalls - stats), "0",
         "Find never stats");

  RequireResolution replaced = found;
  replaced.path = "/data/app/other.js";
  cache.Remember("./a", kRoot, replaced);
  Expect(cache.Find("./a", kRoot)->path, "/data/app/other.js",
         "Remember replaces");
  cache.Clear();
  Expect(cache.Find("./a", kRoot) == nullptr ? "miss" : "hit", "miss", "Clear");
}

using Clock = std::chrono::steady_clock;

double NsPer(Clock::duration elapsed, int iterations) {
  return std::chrono::duration<double, std::nano>(elapsed).count() / iterations;
}

// Not a test: `RequireResolverTest bench`. The fake Stat is a locked map
// lookup, so cold numbers count resolver work plus a cheap Stat.
void Bench() {
  SetFiles();
  const LoaderConfig config = Config();
  struct Case {
    const char* name;
    const char* specifier;
    const char* fromDir;
  };
  const Case cases[] = {
      {"relative X.js", "./a", kRoot},
      {"relative exact", "./lib/plain.js", kRoot},
      {"package main", "./pkg/main", kRoot},
      {"bare, nearest node_modules", "x", "/data/app/nm/a/b"},
      {"bare, tns-core-modules", "shared/io", "/data/app/shared/Require/deep"},
  };
  constexpr int kIterations = 20000;
  std::printf("%-30s %12s %12s %12s %8s\n", "case", "cold ns", "warm-pkg ns",
              "cached ns", "stats");
  for (const Case& c : cases) {
    auto start = Clock::now();
    for (int i = 0; i < kIterations; i++) {
      PackageJsonCache packages;
      ResolveRequire(c.specifier, c.fromDir, config, packages);
    }
    const double cold = NsPer(Clock::now() - start, kIterations);
    PackageJsonCache packages;
    const int statsBefore = fake_platform::statCalls;
    ResolveRequire(c.specifier, c.fromDir, config, packages);
    const int stats = fake_platform::statCalls - statsBefore;
    start = Clock::now();
    for (int i = 0; i < kIterations; i++) {
      ResolveRequire(c.specifier, c.fromDir, config, packages);
    }
    const double warm = NsPer(Clock::now() - start, kIterations);
    RequireResolveCache cache;
    cache.Remember(c.specifier, c.fromDir,
                   ResolveRequire(c.specifier, c.fromDir, config, packages));
    const RequireResolution* sink = nullptr;
    start = Clock::now();
    for (int i = 0; i < kIterations * 50; i++) {
      sink = cache.Find(c.specifier, c.fromDir);
      asm volatile("" : : "r"(sink) : "memory");
    }
    const double cached = NsPer(Clock::now() - start, kIterations * 50);
    std::printf("%-30s %12.0f %12.0f %12.1f %8d\n", c.name, cold, warm, cached,
                stats);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc > 1 && std::strcmp(argv[1], "bench") == 0) {
    Bench();
    return 0;
  }
  SetFiles();
  TestRelativeAndProbing();
  SetFiles();
  TestNul();
  TestPackages();
  TestAppRootAndAbsolute();
  TestNodeModules();
  TestLookupPaths();
  TestAddons();
  TestEntries();
  TestAgreesWithImport();
  TestStatCounts();
  TestResolveCache();
  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("RequireResolverTest: ok\n");
  return 0;
}
