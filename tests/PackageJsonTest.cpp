#include <cstdio>
#include <string>

#include "FakePlatform.h"
#include "ns/loader/PackageJson.h"

using namespace nativescript::common::loader;
using State = PackageInfo::State;

namespace {

int failures = 0;

void Expect(bool ok, const std::string& what) {
  if (!ok) {
    failures++;
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
  }
}

const char* StateName(State state) {
  switch (state) {
    case State::kMissing:
      return "missing";
    case State::kValid:
      return "valid";
    case State::kInvalid:
      return "invalid";
  }
  return "?";
}

std::string Describe(const PackageInfo& info) {
  std::string out = StateName(info.state);
  if (info.main) {
    out += " main=" + *info.main;
  }
  if (!info.error.empty()) {
    out += " error=" + info.error;
  }
  return out;
}

void ExpectMain(std::string_view text, const char* main) {
  const PackageInfo info = ParsePackageJson(text);
  const bool ok = info.state == State::kValid &&
                  (main == nullptr ? !info.main.has_value()
                                   : info.main && *info.main == main);
  Expect(ok, "parse " + std::string(text) + " -> " + Describe(info) +
                 ", expected main " + (main == nullptr ? "(none)" : main));
}

void ExpectInvalid(std::string_view text, std::string_view error = {}) {
  const PackageInfo info = ParsePackageJson(text);
  Expect(info.state == State::kInvalid && !info.main &&
             (error.empty() || info.error == error),
         "parse " + std::string(text) + " -> " + Describe(info) +
             ", expected invalid " + std::string(error));
}

void TestParse() {
  ExpectMain(R"({"main":"lib/x.js"})", "lib/x.js");
  ExpectMain(" \t\r\n{ \"main\" : \"a.js\" , \"name\" : \"p\" } \n", "a.js");
  ExpectMain("\xEF\xBB\xBF{\"main\":\"bom.js\"}", "bom.js");
  ExpectMain("{}", nullptr);
  ExpectMain(R"({"name":"p","version":"1.0.0"})", nullptr);

  // A "main" that is not a non-empty string is no main, as in Node.
  for (const char* value : {"1", "-0.5e+3", "true", "false", "null", "{}", "[]",
                            "[\"a.js\"]", "{\"main\":\"x\"}", "\"\""}) {
    ExpectMain(std::string(R"({"main":)") + value + "}", nullptr);
  }
  // The last duplicate wins, as in JSON.parse.
  ExpectMain(R"({"main":"a.js","main":"b.js"})", "b.js");
  ExpectMain(R"({"main":"a.js","main":1})", nullptr);
  ExpectMain(R"({"main":1,"main":"b.js"})", "b.js");
  // Only the top-level object's.
  ExpectMain(R"({"nested":{"main":"no.js"},"list":[{"main":"no.js"}]})",
             nullptr);
  ExpectMain(R"({"nested":{"main":"no.js"},"main":"yes.js"})", "yes.js");

  // Escapes, in keys and in values.
  ExpectMain(R"({"m\u0061in":"l\u0069b\/x.js"})", "lib/x.js");
  ExpectMain(R"({"main":"a\\b\"c\b\f\n\r\t"})", "a\\b\"c\b\f\n\r\t");
  ExpectMain(R"({"main":"\u00e9\u20AC\ud83d\ude00.js"})",
             "\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80.js");
  ExpectMain("{\"main\":\"\xC3\xA9.js\"}", "\xC3\xA9.js");
  // A lone surrogate elsewhere is fine; in "main" no path can name it.
  ExpectMain(R"({"description":"\ud800","main":"a.js"})", "a.js");
  ExpectInvalid(R"({"main":"\ud800.js"})", "\"main\" holds a lone surrogate");
  ExpectInvalid(R"({"main":"\udc00"})", "\"main\" holds a lone surrogate");
  ExpectInvalid(R"({"main":"\ud800\u0041"})",
                "\"main\" holds a lone surrogate");
  // A lone surrogate in a later duplicate replaces the earlier main.
  ExpectInvalid(R"({"main":"a.js","main":"\ud800"})");
  ExpectMain(R"({"main":"\ud800","main":"a.js"})", "a.js");
  ExpectInvalid(R"({"main":"a\u0000.js"})", "\"main\" contains U+0000");
  ExpectInvalid("{\"main\":\"\xFF.js\"}", "\"main\" is not valid UTF-8");
  ExpectInvalid("{\"main\":\"\xC0\xAF\"}", "\"main\" is not valid UTF-8");
  ExpectInvalid("{\"main\":\"\xED\xA0\x80\"}", "\"main\" is not valid UTF-8");
  // Bytes that are not UTF-8 outside "main" are not looked at.
  ExpectMain("{\"description\":\"\xFF\",\"main\":\"a.js\"}", "a.js");

  // Not strict JSON.
  for (const char* text : {"",
                           " ",
                           "{",
                           "{\"main\"",
                           "{\"main\":",
                           "{\"main\":\"a.js\"",
                           "{\"main\":\"a.js\",}",
                           "{'main':'a.js'}",
                           "{main:\"a.js\"}",
                           "{\"main\":\"a.js\"} x",
                           "{\"main\":\"a.js\"}{}",
                           "// c\n{\"main\":\"a.js\"}",
                           "{\"a\":01}",
                           "{\"a\":1.}",
                           "{\"a\":.5}",
                           "{\"a\":-}",
                           "{\"a\":1e}",
                           "{\"a\":+1}",
                           "{\"a\":tru}",
                           "{\"a\":NaN}",
                           "{\"a\":[1,]}",
                           "{\"a\":[1 2]}",
                           "{\"a\" 1}",
                           "{\"a\":\"\\x41\"}",
                           "{\"a\":\"\\u12G4\"}",
                           "{\"a\":\"\\u12\"}",
                           "{\"a\":\"tab\there\"}",
                           "{\"a\":\"\x01\"}",
                           "{\"a\":1,,\"b\":2}",
                           "{,}",
                           "{\"a\":}",
                           "[}",
                           "{]"}) {
    ExpectInvalid(text);
  }
  ExpectInvalid("", "Unexpected end of JSON input");
  ExpectInvalid("{\"main\":\"a.js\"", "Unexpected end of JSON input");
  ExpectInvalid("{\"main\":\"a.js\",}", "Unexpected character at position 15");

  // JSON, but not an object.
  for (const char* text :
       {"[]", "[{\"main\":\"a.js\"}]", "\"a.js\"", "1", "null", "true"}) {
    ExpectInvalid(text, "package.json is not a JSON object");
  }
  ExpectInvalid("[1,", "Unexpected end of JSON input");

  // Nesting never recurses.
  std::string deep = "{\"deep\":";
  deep.append(200000, '[');
  deep.append(200000, ']');
  deep.append(",\"main\":\"deep.js\"}");
  ExpectMain(deep, "deep.js");
  std::string deepObjects = "{\"main\":\"o.js\",\"deep\":";
  for (int i = 0; i < 100000; i++) {
    deepObjects.append("{\"k\":");
  }
  deepObjects.append("0");
  deepObjects.append(100000, '}');
  deepObjects.append("}");
  ExpectMain(deepObjects, "o.js");
  deep.pop_back();
  ExpectInvalid(deep, "Unexpected end of JSON input");
}

void TestCache() {
  fake_platform::ClearFiles();
  PackageJsonCache cache;
  const int stats = fake_platform::statCalls;
  const int reads = fake_platform::readCalls;

  Expect(cache.For("/app/pkg").state == State::kMissing, "missing");
  Expect(cache.size() == 0, "a missing package.json is not remembered");
  Expect(fake_platform::statCalls == stats + 1 &&
             fake_platform::readCalls == reads,
         "missing: one Stat, no read");

  fake_platform::SetFile("/app/pkg/package.json", R"({"main":"m.js"})", "t");
  const PackageInfo& found = cache.For("/app/pkg");
  Expect(found.state == State::kValid && found.main && *found.main == "m.js",
         "a package.json added later is found: " + Describe(found));
  Expect(fake_platform::readCalls == reads + 1, "read once");
  for (int i = 0; i < 3; i++) {
    cache.For("/app/pkg");
  }
  Expect(fake_platform::statCalls == stats + 5 &&
             fake_platform::readCalls == reads + 1,
         "remembered: one Stat per call, no further read");

  fake_platform::SetFile("/app/pkg/package.json", R"({"main":"n.js"})", "t");
  Expect(*cache.For("/app/pkg").main == "m.js",
         "same size and token: kept until Clear");
  cache.Clear();
  Expect(*cache.For("/app/pkg").main == "n.js", "read again after Clear");
  fake_platform::SetFile("/app/pkg/package.json", R"({"main":"o.js"})", "u");
  Expect(*cache.For("/app/pkg").main == "o.js", "a new token: read again");
  fake_platform::SetFile("/app/pkg/package.json", R"({"main":"longer.js"})",
                         "u");
  Expect(*cache.For("/app/pkg").main == "longer.js", "a new size: read again");
  fake_platform::RemoveFile("/app/pkg/package.json");
  Expect(cache.For("/app/pkg").state == State::kMissing && cache.size() == 0,
         "deleted: missing and dropped");
  fake_platform::SetFile("/app/pkg/package.json", R"({"main":"m.js"})", "t");
  Expect(*cache.For("/app/pkg").main == "m.js", "added again: read again");

  fake_platform::SetFile("/app/bad/package.json", "{", "t");
  const PackageInfo& bad = cache.For("/app/bad");
  Expect(bad.state == State::kInvalid &&
             bad.error == "Unexpected end of JSON input",
         "invalid is remembered: " + Describe(bad));
  Expect(cache.size() == 2, "two remembered");

  fake_platform::SetFile("/app/locked/package.json", "{}", "t", false);
  Expect(cache.For("/app/locked").state == State::kMissing,
         "an unreadable package.json is missing");
  fake_platform::SetDirectory("/app/dir/package.json");
  Expect(cache.For("/app/dir").state == State::kMissing,
         "a directory named package.json is missing");

  fake_platform::SetFile("/package.json", R"({"main":"root.js"})", "t");
  const PackageInfo& root = cache.For("/");
  Expect(root.main && *root.main == "root.js", "the root's: " + Describe(root));
  fake_platform::ClearFiles();
}

}  // namespace

int main() {
  TestParse();
  TestCache();
  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("PackageJsonTest: ok\n");
  return 0;
}
