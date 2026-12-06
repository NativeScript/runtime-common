// require()'s resolution against real V8: the package.json reader against
// JSON.parse, the error require() throws, and the per-isolate memos.
#include <v8.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "FakePlatform.h"
#include "V8Host.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/loader/CommonJs.h"
#include "ns/loader/ModuleRegistry.h"
#include "ns/loader/PackageJson.h"
#include "ns/loader/RequireResolver.h"

using namespace nativescript::common;
using namespace nativescript::common::loader;
using v8host::HostRuntime;

namespace {

// What JSON.parse makes of `text` as a package.json: "invalid", "valid", or
// "valid main=<main>", decided by the same rules as ParsePackageJson.
std::string ParsedByV8(v8::Isolate* isolate, v8::Local<v8::Context> context,
                       const std::string& text) {
  v8::HandleScope scope(isolate);
  v8::TryCatch tryCatch(isolate);
  std::string json = text;
  if (json.rfind("\xEF\xBB\xBF", 0) == 0) {
    json.erase(0, 3);
  }
  v8::Local<v8::String> source;
  if (!v8::String::NewFromUtf8(isolate, json.data(), v8::NewStringType::kNormal,
                               static_cast<int>(json.size()))
           .ToLocal(&source)) {
    return "invalid";
  }
  v8::Local<v8::Value> value;
  if (!v8::JSON::Parse(context, source).ToLocal(&value) || !value->IsObject() ||
      value->IsArray()) {
    return "invalid";
  }
  v8::Local<v8::Value> main;
  if (!value.As<v8::Object>()
           ->Get(context, ToV8String(isolate, "main"))
           .ToLocal(&main) ||
      !main->IsString() || main.As<v8::String>()->Length() == 0) {
    return "valid";
  }
  v8::Local<v8::String> mainString = main.As<v8::String>();
  {
    v8::String::ValueView view(isolate, mainString);
    if (!view.is_one_byte()) {
      const uint16_t* units = view.data16();
      const int length = view.length();
      for (int i = 0; i < length; i++) {
        const uint16_t unit = units[i];
        if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < length &&
            units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
          i++;
        } else if (unit >= 0xD800 && unit <= 0xDFFF) {
          return "invalid";
        }
      }
    }
  }
  const std::string utf8 = ToString(isolate, mainString);
  if (utf8.find('\0') != std::string::npos) {
    return "invalid";
  }
  return "valid main=" + utf8;
}

std::string ParsedByCore(const std::string& text) {
  const PackageInfo info = ParsePackageJson(text);
  if (info.state != PackageInfo::State::kValid) {
    return "invalid";
  }
  return info.main ? "valid main=" + *info.main : "valid";
}

// JSON.parse reads ill-formed UTF-8 as U+FFFD; ParsePackageJson refuses it
// in "main".
bool IsWellFormedUtf8(const std::string& s) {
  size_t i = 0;
  while (i < s.size()) {
    const auto c = static_cast<unsigned char>(s[i]);
    const size_t length = c < 0x80         ? 1
                          : (c >> 5) == 6  ? 2
                          : (c >> 4) == 14 ? 3
                          : (c >> 3) == 30 ? 4
                                           : 0;
    if (length == 0 || i + length > s.size()) {
      return false;
    }
    uint32_t cp = length == 1 ? c : c & (0x7F >> length);
    for (size_t k = 1; k < length; k++) {
      const auto next = static_cast<unsigned char>(s[i + k]);
      if ((next & 0xC0) != 0x80) {
        return false;
      }
      cp = (cp << 6) | (next & 0x3F);
    }
    const uint32_t min[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < min[length] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += length;
  }
  return true;
}

uint32_t g_seed = 12345;
uint32_t Next() {
  g_seed = g_seed * 1664525u + 1013904223u;
  return g_seed >> 8;
}

void TestParseAgainstJsonParse(HostRuntime* rt) {
  v8::Isolate* isolate = rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = rt->context.Get(isolate);
  v8::Context::Scope contextScope(context);

  const std::vector<std::string> seeds = {
      R"({"name":"p","main":"lib/index.js","version":"1.0.0"})",
      R"({"main":"aé😀\/x.js","deps":{"a":[1,2.5e3,-0,true,null]}})",
      R"( { "main" : "x" , "main" : 1 } )",
      R"({"main":"\ud800"})",
      R"({"main":"a\u0000b"})",
      R"([{"main":"x"}])",
      R"({"main":"esc.js","nested":{"main":"no"}})",
      "\xEF\xBB\xBF{\"main\":\"bom.js\"}",
      R"({"main":"\"\\\/\b\f\n\r\t"})",
      R"({"a":[[[[{}]]]],"main":"deep.js"})",
  };
  const std::string alphabet = "{}[]\":,\\u0123456789abcdefetrulsnmai.-+ \t\n";
  int cases = 0;
  int skipped = 0;
  int mismatches = 0;
  auto check = [&](const std::string& text) {
    if (!IsWellFormedUtf8(text)) {
      skipped++;
      return;
    }
    cases++;
    const std::string core = ParsedByCore(text);
    const std::string v8 = ParsedByV8(isolate, context, text);
    if (core != v8) {
      mismatches++;
      if (mismatches <= 10) {
        std::fprintf(stderr, "MISMATCH %s\n  core: %s\n  v8:   %s\n",
                     text.c_str(), core.c_str(), v8.c_str());
      }
    }
  };
  for (const std::string& seed : seeds) {
    check(seed);
    for (int i = 0; i < 4000; i++) {
      std::string text = seed;
      const int edits = 1 + static_cast<int>(Next() % 3);
      for (int e = 0; e < edits && !text.empty(); e++) {
        const size_t at = Next() % text.size();
        const char c = alphabet[Next() % alphabet.size()];
        switch (Next() % 3) {
          case 0:
            text[at] = c;
            break;
          case 1:
            text.insert(text.begin() + static_cast<long>(at), c);
            break;
          default:
            text.erase(at, 1);
            break;
        }
      }
      check(text);
    }
  }
  std::printf(
      "package.json differential: %d texts, %d mismatches (%d ill-formed "
      "UTF-8 skipped)\n",
      cases, mismatches, skipped);
  V8HOST_CHECK(mismatches == 0, "ParsePackageJson agrees with JSON.parse");
}

void TestRequireError(HostRuntime* rt) {
  v8::Isolate* isolate = rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = rt->context.Get(isolate);
  v8::Context::Scope contextScope(context);

  auto shape = [&](const RequireResolution& resolution) {
    v8::HandleScope scope(isolate);
    v8::Local<v8::Value> value =
        RequireError(isolate, resolution).ToV8(isolate);
    v8::Local<v8::Object> global = context->Global();
    static_cast<void>(
        global->Set(context, ToV8String(isolate, "__err"), value));
    v8::Local<v8::Script> script =
        v8::Script::Compile(
            context,
            ToV8String(isolate,
                       "[__err.name, __err.message, __err.code, "
                       "JSON.stringify(__err.requireStack)].join('|')"))
            .ToLocalChecked();
    return ToString(isolate, script->Run(context).ToLocalChecked());
  };

  RequireResolution missing;
  missing.specifier = "./nope";
  missing.attempted = "/app/nope";
  V8HOST_CHECK(shape(missing) ==
                   "Error|Cannot find module './nope' (tried "
                   "/app/nope)|MODULE_NOT_FOUND|[]",
               "not found: Node's code and an empty requireStack");

  RequireResolution invalid;
  invalid.kind = RequireResolution::Kind::kInvalidPackage;
  invalid.specifier = "./pkg";
  invalid.packageJson = "/app/pkg/package.json";
  invalid.packageError = "Unexpected end of JSON input";
  V8HOST_CHECK(shape(invalid) ==
                   "Error|Unable to locate main entry in "
                   "/app/pkg/package.json: Unexpected end of JSON "
                   "input|ERR_INVALID_PACKAGE_CONFIG|",
               "invalid package: Node's code, no requireStack");

  RequireResolution entry;
  entry.kind = RequireResolution::Kind::kInvalidEntryPath;
  entry.specifier = "worker";
  V8HOST_CHECK(shape(entry) ==
                   "TypeError|The worker script or module filename must be an "
                   "absolute path or a relative path starting with './' or "
                   "'../'. Received \"worker\"|ERR_WORKER_PATH|",
               "worker entry: Node's TypeError and code");

  entry.kind = RequireResolution::Kind::kInvalidEntryUrl;
  entry.specifier = "data:text/javascript,1";
  V8HOST_CHECK(shape(entry) ==
                   "TypeError|The URL must be of scheme file, app, http or "
                   "https. Received \"data:text/javascript,1\"|"
                   "ERR_INVALID_URL_SCHEME|",
               "worker entry URL: Node's TypeError and code");
}

void TestIsolateMemos(HostRuntime* rt) {
  v8::Isolate* isolate = rt->isolate;
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> context = rt->context.Get(isolate);
  v8::Context::Scope contextScope(context);

  V8HOST_CHECK(CachedRequireResolution(isolate, "./pkg", "/app") == nullptr,
               "nothing remembered yet");
  RequireResolution first = ResolveRequireFor(isolate, "./pkg", "/app");
  V8HOST_CHECK(first.path == "/app/pkg/a.js", "package main a.js");
  RequireResolution missing = ResolveRequireFor(isolate, "./gone", "/app");
  V8HOST_CHECK(missing.kind == RequireResolution::Kind::kUnresolved,
               "unresolved");
  V8HOST_CHECK(CachedRequireResolution(isolate, "./gone", "/app") == nullptr,
               "unresolved is not remembered");
  fake_platform::SetFile("/app/gone.js", "", "t");
  V8HOST_CHECK(
      ResolveRequireFor(isolate, "./gone", "/app").path == "/app/gone.js",
      "a file added later is found");

  const int stats = fake_platform::statCalls;
  const RequireResolution* hit =
      CachedRequireResolution(isolate, "./pkg", "/app");
  V8HOST_CHECK(hit != nullptr && hit->path == "/app/pkg/a.js", "remembered");
  V8HOST_CHECK(fake_platform::statCalls == stats, "a memo hit never stats");
  V8HOST_CHECK(CachedRequireResolution(isolate, "./pkg", "") == hit,
               "an empty directory is appRoot's");

  // The package.json memo outlives the file's change...
  fake_platform::SetFile("/app/pkg/package.json", R"({"main":"b.js"})", "t");
  V8HOST_CHECK(
      ResolveRequireFor(isolate, "./pkg", "/app").path == "/app/pkg/a.js",
      "package.json read once");
  // ...until InvalidateModules, which clears both memos.
  InvalidateModules(isolate, context, {"/app/pkg/a.js"});
  V8HOST_CHECK(CachedRequireResolution(isolate, "./pkg", "/app") == nullptr,
               "InvalidateModules clears the resolutions");
  V8HOST_CHECK(
      ResolveRequireFor(isolate, "./pkg", "/app").path == "/app/pkg/b.js",
      "InvalidateModules clears the package.json memo");
}

}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  v8host::InitializeV8("");
  LoaderConfig& config = fake_platform::MutableLoaderConfig();
  config = LoaderConfig();
  config.appRoot = "/app";
  fake_platform::ClearFiles();
  fake_platform::SetFile("/app/pkg/package.json", R"({"main":"a.js"})", "t");
  fake_platform::SetFile("/app/pkg/a.js", "", "t");
  fake_platform::SetFile("/app/pkg/b.js", "", "t");
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    TestParseAgainstJsonParse(rt.get());
    TestRequireError(rt.get());
    TestIsolateMemos(rt.get());
  }
  v8host::DestroyRuntime(std::move(rt));
  return v8host::Finish();
}
