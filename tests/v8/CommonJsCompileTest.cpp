// loader::CompileFileCommonJs against real V8: the CommonJS function's
// parameters and line-1 positions, its failures and its code cache across
// isolates.
//
// Usage: CommonJsCompileTest [compile|cache|all] [-v]
#include <sys/stat.h>
#include <unistd.h>
#include <v8.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>

#include "FakePlatform.h"
#include "V8Host.h"
#include "loader/CodeCacheFormat.h"
#include "ns/JsError.h"
#include "ns/V8Helpers.h"
#include "ns/loader/CodeCache.h"
#include "ns/loader/CodeCacheQueue.h"
#include "ns/loader/FileCompile.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"

using namespace nativescript::common;
using v8host::Clock;
using v8host::HostRuntime;

namespace {

bool g_verbose = false;
std::string g_cacheDir;

void Configure(bool codeCache) {
  LoaderConfig& config = fake_platform::MutableLoaderConfig();
  config = LoaderConfig();
  config.appRoot = "/app";
  config.virtualFileRoots = {"/app"};
  config.codeCacheEnabled = codeCache;
  config.codeCacheDir = codeCache ? g_cacheDir : std::string();
}

void ExpectEq(const char* name, const std::string& actual,
              const std::string& expected) {
  if (g_verbose) {
    std::printf("%-56s %s\n", name, actual.c_str());
  }
  if (actual != expected) {
    std::fprintf(stderr, "%s\n  expected: %s\n  actual:   %s\n", name,
                 expected.c_str(), actual.c_str());
    V8HOST_CHECK(false, name);
  }
}

// A runtime with the isolate locked and its main context entered.
void WithRuntime(
    const std::function<void(HostRuntime&, v8::Local<v8::Context>)>& body) {
  std::unique_ptr<HostRuntime> rt = v8host::NewRuntime();
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    v8::HandleScope handleScope(rt->isolate);
    v8::Local<v8::Context> context = rt->context.Get(rt->isolate);
    v8::Context::Scope contextScope(context);
    body(*rt, context);
  }
  v8host::DestroyRuntime(std::move(rt));
}

std::string RequireOrigin(v8::Isolate* isolate, const std::string& path) {
  return loader::ReportedModuleUrl(path, loader::LoaderConfigFor(isolate));
}

// What the caught exception reads as, its stack when it has one.
std::string Describe(v8::Isolate* isolate, const v8::TryCatch& tc) {
  if (!tc.HasCaught()) {
    return "NOTHING CAUGHT";
  }
  return ToString(isolate, tc.Exception());
}

// Calls `function` as require() does: this = exports, the arguments in
// kCommonJsParameters order, require(x) returning x. JSON of module.exports,
// or "EXCEPTION <exception>".
std::string CallAsRequire(v8::Isolate* isolate, v8::Local<v8::Context> context,
                          v8::Local<v8::Function> function,
                          const std::string& path) {
  v8::TryCatch tc(isolate);
  v8::Local<v8::Object> module = v8::Object::New(isolate);
  v8::Local<v8::Object> exports = v8::Object::New(isolate);
  v8::Local<v8::String> exportsKey = ToV8String(isolate, "exports");
  module->Set(context, exportsKey, exports).Check();
  v8::Local<v8::Function> require =
      v8::Function::New(context,
                        [](const v8::FunctionCallbackInfo<v8::Value>& info) {
                          info.GetReturnValue().Set(info[0]);
                        })
          .ToLocalChecked();
  v8::Local<v8::Value> args[] = {
      exports, require, module, ToV8String(isolate, path),
      ToV8String(isolate, path.substr(0, path.rfind('/')))};
  static_assert(std::size(args) == loader::kCommonJsParameters.size());
  v8::Local<v8::Value> exported;
  v8::Local<v8::String> json;
  if (function->Call(context, exports, std::size(args), args).IsEmpty() ||
      !module->Get(context, exportsKey).ToLocal(&exported) ||
      !v8::JSON::Stringify(context, exported).ToLocal(&json)) {
    return "EXCEPTION " + Describe(isolate, tc);
  }
  return ToString(isolate, json);
}

// CompileFileCommonJs under require()'s origin, called as require() calls
// it; "THROW <JsError>" for a JsError, "EXCEPTION <exception>" when V8
// threw.
std::string Require(v8::Isolate* isolate, v8::Local<v8::Context> context,
                    const std::string& path) {
  v8::Local<v8::Function> function;
  {
    v8::TryCatch tc(isolate);
    try {
      if (!loader::CompileFileCommonJs(isolate, context, path,
                                       RequireOrigin(isolate, path))
               .ToLocal(&function)) {
        return "EXCEPTION " + Describe(isolate, tc);
      }
    } catch (const JsError& error) {
      return std::string("THROW ") + error.what();
    }
  }
  return CallAsRequire(isolate, context, function, path);
}

// ---------------------------------------------------------------------------
// compile

void CompileCases() {
  Configure(false);
  WithRuntime([](HostRuntime& rt, v8::Local<v8::Context> context) {
    v8::Isolate* isolate = rt.isolate;
    isolate->SetCaptureStackTraceForUncaughtExceptions(true, 10);
    fake_platform::SetFile(
        "/app/c/args.js",
        "module.exports = [this === exports, arguments.length,"
        " arguments[0] === exports, arguments[2] === module,"
        " typeof require, require('x'), __filename, __dirname];",
        "1");
    ExpectEq("the parameters, in Node's order",
             Require(isolate, context, "/app/c/args.js"),
             "[true,5,true,true,\"function\",\"x\",\"/app/c/args.js\","
             "\"/app/c\"]");

    const std::string origin = RequireOrigin(isolate, "/app/c/throw.js");
    const std::string throwing =
        "exports.check = function check() { throw new Error('line1'); };";
    fake_platform::SetFile("/app/c/throw.js", throwing, "1");
    {
      v8::Local<v8::Function> function;
      V8HOST_CHECK(loader::CompileFileCommonJs(isolate, context,
                                               "/app/c/throw.js", origin)
                       .ToLocal(&function),
                   "a line-1 function compiles");
      ExpectEq("a line-1 function runs",
               CallAsRequire(isolate, context, function, "/app/c/throw.js"),
               "{}");
    }
    {
      // module.exports.check, called with nothing on the stack above it.
      v8::Local<v8::Function> function =
          loader::CompileFileCommonJs(isolate, context, "/app/c/throw.js",
                                      origin)
              .ToLocalChecked();
      v8::Local<v8::Object> module = v8::Object::New(isolate);
      v8::Local<v8::Object> exports = v8::Object::New(isolate);
      module->Set(context, ToV8String(isolate, "exports"), exports).Check();
      v8::Local<v8::Value> args[] = {exports, v8::Undefined(isolate), module,
                                     v8::Undefined(isolate),
                                     v8::Undefined(isolate)};
      V8HOST_CHECK(
          !function->Call(context, exports, std::size(args), args).IsEmpty(),
          "the line-1 module runs");
      v8::Local<v8::Function> check =
          exports->Get(context, ToV8String(isolate, "check"))
              .ToLocalChecked()
              .As<v8::Function>();
      v8::TryCatch tc(isolate);
      V8HOST_CHECK(check->Call(context, exports, 0, nullptr).IsEmpty(),
                   "check() throws");
      const int newColumn = static_cast<int>(throwing.find("new Error")) + 1;
      v8::Local<v8::Value> stack;
      V8HOST_CHECK(tc.Exception()
                       .As<v8::Object>()
                       ->Get(context, ToV8String(isolate, "stack"))
                       .ToLocal(&stack),
                   "the error has a stack");
      const std::string stackText = ToString(isolate, stack);
      const std::string frame =
          "(" + origin + ":1:" + std::to_string(newColumn) + ")";
      if (stackText.find(frame) == std::string::npos) {
        std::fprintf(stderr, "stack: %s\nwanted: %s\n", stackText.c_str(),
                     frame.c_str());
        V8HOST_CHECK(false, "Error.stack has the file's line-1 column");
      }
      v8::Local<v8::StackTrace> trace =
          v8::Exception::GetStackTrace(tc.Exception());
      V8HOST_CHECK(!trace.IsEmpty() && trace->GetFrameCount() > 0 &&
                       trace->GetFrame(isolate, 0)->GetColumn() == newColumn &&
                       trace->GetFrame(isolate, 0)->GetLineNumber() == 1,
                   "the StackTrace frame has the file's line-1 column");
      V8HOST_CHECK(!tc.Message().IsEmpty() &&
                       tc.Message()->GetStartColumn() ==
                           static_cast<int>(throwing.find("throw")),
                   "the Message starts at the file's line-1 column");
    }

    const std::string top = "var a = 1; throw new RangeError('top');";
    fake_platform::SetFile("/app/c/top.js", top, "1");
    ExpectEq("a top-level throw", Require(isolate, context, "/app/c/top.js"),
             "EXCEPTION RangeError: top");
    {
      v8::Local<v8::Function> function =
          loader::CompileFileCommonJs(isolate, context, "/app/c/top.js",
                                      RequireOrigin(isolate, "/app/c/top.js"))
              .ToLocalChecked();
      v8::TryCatch tc(isolate);
      v8::Local<v8::Value> args[] = {
          v8::Object::New(isolate), v8::Undefined(isolate),
          v8::Object::New(isolate), v8::Undefined(isolate),
          v8::Undefined(isolate)};
      V8HOST_CHECK(
          function->Call(context, args[0], std::size(args), args).IsEmpty(),
          "the top-level throw throws");
      const std::string stackText =
          ToString(isolate, tc.Exception()
                                .As<v8::Object>()
                                ->Get(context, ToV8String(isolate, "stack"))
                                .ToLocalChecked());
      const std::string at = RequireOrigin(isolate, "/app/c/top.js") +
                             ":1:" + std::to_string(top.find("new") + 1);
      if (stackText.find(at) == std::string::npos) {
        std::fprintf(stderr, "stack: %s\nwanted: %s\n", stackText.c_str(),
                     at.c_str());
        V8HOST_CHECK(false, "a top-level throw has the file's line-1 column");
      }
    }

    const std::string syntax = "let a = 1; let a = 2;";
    fake_platform::SetFile("/app/c/syntax.js", syntax, "1");
    {
      v8::TryCatch tc(isolate);
      V8HOST_CHECK(loader::CompileFileCommonJs(
                       isolate, context, "/app/c/syntax.js",
                       RequireOrigin(isolate, "/app/c/syntax.js"))
                       .IsEmpty(),
                   "a SyntaxError compiles to nothing");
      ExpectEq("a SyntaxError is pending", Describe(isolate, tc),
               "SyntaxError: Identifier 'a' has already been declared");
      V8HOST_CHECK(!tc.Message().IsEmpty() &&
                       tc.Message()->GetStartColumn() ==
                           static_cast<int>(syntax.rfind("a = 2")) &&
                       tc.Message()->GetLineNumber(context).FromMaybe(0) == 1,
                   "a SyntaxError has the file's line-1 column");
    }

    ExpectEq("a missing file", Require(isolate, context, "/app/c/missing.js"),
             "THROW Cannot find module /app/c/missing.js");
    fake_platform::SetFile("/app/c/unreadable.js", "module.exports = 1;", "1",
                           /*readable=*/false);
    ExpectEq("an unreadable file",
             Require(isolate, context, "/app/c/unreadable.js"),
             "THROW Cannot read module /app/c/unreadable.js");
  });
}

// ---------------------------------------------------------------------------
// cache

loader::CodeCacheEntry FunctionEntry(const std::string& path,
                                     const std::string& text,
                                     const std::string& token) {
  return *loader::CodeCacheEntryFor(
      path, loader::CodeCacheKind::kCommonJsFunction,
      FileInfo{true, text.size(), token}, fake_platform::MutableLoaderConfig());
}

// Creates every queued cache now, as when the app goes to the background.
void Flush(HostRuntime& rt) {
  loader::NotifyAppBackgrounded(rt.isolate);
  rt.loop->Turn();
}

bool WaitFor(const std::function<bool()>& done) {
  const auto until = Clock::now() + std::chrono::seconds(10);
  while (!done()) {
    if (Clock::now() > until) {
      return false;
    }
    usleep(2000);
  }
  return true;
}

bool WaitFresh(const loader::CodeCacheEntry& entry) {
  return WaitFor([&] { return loader::HasFreshCodeCache(entry); });
}

ino_t Inode(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0 ? st.st_ino : 0;
}

std::string ReadAll(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

void WriteAll(const std::string& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void PutU32At(std::string& bytes, size_t offset, uint32_t value) {
  for (size_t i = 0; i < 4; i++) {
    bytes[offset + i] = static_cast<char>((value >> (8 * i)) & 0xff);
  }
}

// After a flush, a sentinel's cache is written after every cache queued
// before it: creation is FIFO and the writer is serial.
void FlushPast(HostRuntime& rt, v8::Local<v8::Context> context,
               const std::string& sentinel) {
  const std::string text = "module.exports = '" + sentinel + "';";
  fake_platform::SetFile(sentinel, text, "1");
  ExpectEq("the sentinel runs", Require(rt.isolate, context, sentinel),
           "\"" + sentinel + "\"");
  Flush(rt);
  V8HOST_CHECK(WaitFresh(FunctionEntry(sentinel, text, "1")),
               "the sentinel's cache is written");
}

void CacheCases() {
  Configure(true);
  const std::string a = "/app/cc/a.js";
  const std::string aOld = "module.exports = 1 + 1;";
  const std::string aSame = "module.exports = 1 + 2;";
  fake_platform::SetFile(a, aOld, "1");
  WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
    ExpectEq("cache: a cold compile", Require(rt.isolate, context, a), "2");
    Flush(rt);
    V8HOST_CHECK(WaitFresh(FunctionEntry(a, aOld, "1")),
                 "cache: the function's cache is written");
  });
  const loader::CodeCacheEntry aEntry = FunctionEntry(a, aOld, "1");
  V8HOST_CHECK(
      aEntry.file.size() > 7 &&
          aEntry.file.compare(aEntry.file.size() - 7, 7, ".fcache") == 0,
      "cache: a .fcache file");

  // Same size and token: only a consumed cache runs the old code.
  fake_platform::SetFile(a, aSame, "1");
  const ino_t written = Inode(aEntry.file);
  WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
    ExpectEq("cache: a new isolate consumes it",
             Require(rt.isolate, context, a), "2");
    FlushPast(rt, context, "/app/cc/sentinel1.js");
    V8HOST_CHECK(Inode(aEntry.file) == written,
                 "cache: a consumed cache is not republished");
  });

  const std::string aEdited = "module.exports = 10 + 20;";
  fake_platform::SetFile(a, aEdited, "2");
  WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
    ExpectEq("cache: an edit of another length compiles",
             Require(rt.isolate, context, a), "30");
    Flush(rt);
    V8HOST_CHECK(WaitFresh(FunctionEntry(a, aEdited, "2")),
                 "cache: the edited source's cache is republished");
  });

  // Fresh by our header, rejected by V8: another source's payload.
  const std::string b = "/app/cc/b.js";
  const std::string bText = "module.exports = 'b';";
  const std::string c = "/app/cc/c.js";
  const std::string cText = "module.exports = 'see' + 'saw';";
  fake_platform::SetFile(b, bText, "1");
  fake_platform::SetFile(c, cText, "1");
  WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
    ExpectEq("cache: another source", Require(rt.isolate, context, c),
             "\"seesaw\"");
    Flush(rt);
    V8HOST_CHECK(WaitFresh(FunctionEntry(c, cText, "1")),
                 "cache: the other source's cache is written");
  });
  std::optional<loader::CodeCacheBytes> foreign =
      loader::LoadCodeCache(FunctionEntry(c, cText, "1"));
  V8HOST_CHECK(foreign.has_value(), "cache: the other source's payload");
  if (foreign) {
    const std::string foreignBytes(
        reinterpret_cast<const char*>(foreign->data.get()),
        static_cast<size_t>(foreign->length));
    const loader::CodeCacheEntry bEntry = FunctionEntry(b, bText, "1");
    V8HOST_CHECK(loader::WriteCodeCache(bEntry, foreign->data.get(),
                                        static_cast<size_t>(foreign->length)),
                 "cache: plant the other source's payload");
    WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
      ExpectEq("cache: a cache V8 rejects still compiles",
               Require(rt.isolate, context, b), "\"b\"");
      Flush(rt);
      V8HOST_CHECK(
          WaitFor([&] {
            std::optional<loader::CodeCacheBytes> bytes =
                loader::LoadCodeCache(bEntry);
            return bytes &&
                   std::string(reinterpret_cast<const char*>(bytes->data.get()),
                               static_cast<size_t>(bytes->length)) !=
                       foreignBytes;
          }),
          "cache: a rejected cache is republished");
    });
  }

  // Same size and token again: a file that is not a current function cache
  // under the .fcache name must never be consumed.
  const std::string d = "/app/cc/d.js";
  const std::string dOld = "module.exports = 'old';";
  const std::string dNew = "module.exports = 'new';";
  fake_platform::SetFile(d, dOld, "1");
  WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
    ExpectEq("cache: d", Require(rt.isolate, context, d), "\"old\"");
    Flush(rt);
    V8HOST_CHECK(WaitFresh(FunctionEntry(d, dOld, "1")),
                 "cache: d's cache is written");
  });
  const loader::CodeCacheEntry dEntry = FunctionEntry(d, dOld, "1");
  const std::string valid = ReadAll(dEntry.file);
  fake_platform::SetFile(d, dNew, "1");
  struct Planted {
    const char* name;
    size_t offset;
    uint32_t value;
  };
  for (const Planted& planted :
       {Planted{"cache: a version 2 file is ignored", 4, 2},
        Planted{"cache: a classic script file is ignored", 8,
                static_cast<uint32_t>(loader::CodeCacheKind::kClassicScript)},
        Planted{"cache: an ES module file is ignored", 8,
                static_cast<uint32_t>(loader::CodeCacheKind::kEsModule)}}) {
    std::string bytes = valid;
    PutU32At(bytes, planted.offset, planted.value);
    WriteAll(dEntry.file, bytes);
    WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
      ExpectEq(planted.name, Require(rt.isolate, context, d), "\"new\"");
    });
  }
  WriteAll(dEntry.file, valid);
  WithRuntime([&](HostRuntime& rt, v8::Local<v8::Context> context) {
    ExpectEq("cache: the valid file is consumed",
             Require(rt.isolate, context, d), "\"old\"");
  });
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  const std::string which = argc > 1 ? argv[1] : "all";
  g_verbose = argc > 2 && std::string(argv[2]) == "-v";
  v8host::InitializeV8("");
  g_cacheDir =
      (std::filesystem::temp_directory_path() / "ns-cjs-XXXXXX").string();
  V8HOST_CHECK(mkdtemp(g_cacheDir.data()) != nullptr, "a temporary directory");
  if (which == "all" || which == "compile") {
    CompileCases();
  }
  if (which == "all" || which == "cache") {
    CacheCases();
  }
  std::filesystem::remove_all(g_cacheDir);
  return v8host::Finish();
}
