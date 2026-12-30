#ifndef NATIVESCRIPT_COMMON_NATIVE_LIBRARY_H_
#define NATIVESCRIPT_COMMON_NATIVE_LIBRARY_H_

#include <v8.h>

#include <string>
#include <string_view>

namespace nativescript::common::native {

// One C library an isolate reads: its metadata, mapped, and its symbols. It
// belongs to the isolate's state and lives as long as it.
class Library;

// The library described by the metadata file at `path`; the same object for
// the same path. Null when there is no such file, or when it describes another
// module than `module` ("android/sqlite3"). Throws JsError when the file cannot
// be used. Isolate thread.
Library* OpenLibrary(v8::Isolate* isolate, const std::string& path,
                     std::string_view module);

enum class MemberStatus {
  kFound,
  // The metadata does not declare the name.
  kAbsent,
  // The metadata declares it, but no loaded library exports the symbol: the
  // device is older than the header, or the library is missing.
  kNoSymbol,
  // It needs something the core does not marshal yet.
  kUnsupported,
};

struct Member {
  MemberStatus status = MemberStatus::kAbsent;
  v8::Local<v8::Value> value;
  // False for a variable, which has to be read again every time.
  bool isConstant = true;
  // For kNoSymbol and kUnsupported: why, as the end of a sentence about the
  // name.
  std::string reason;
};

// The value of `name` in the library. The caller keeps a constant one: a
// function or an enum is a new object on every call. Throws JsError or
// Terminated. Isolate thread, with `context` entered.
Member GetMember(v8::Local<v8::Context> context, Library* library,
                 std::string_view name);

}  // namespace nativescript::common::native

namespace nativescript::common::platform {

// A handle for dlsym on the library that the metadata calls `name`, as the
// platform's loader spells it ("libsqlite3.so"). Null, with `error` set, when
// it cannot be loaded. The core never closes it. Any thread.
void* LoadNativeLibrary(const std::string& name, std::string* error);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_NATIVE_LIBRARY_H_
