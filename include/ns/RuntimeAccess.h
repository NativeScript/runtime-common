#ifndef NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
#define NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_

#include <v8.h>

#include <string>

// What the core needs to know about the runtime that owns an isolate.
namespace nativescript::common::platform {

// The isolate's main context. Isolate thread, under the Locker, while the
// runtime is alive (work that outlived a call checks its RuntimeLiveness).
v8::Local<v8::Context> MainContext(v8::Isolate* isolate);

// The builtin module `specifier` (an ns: or node: name, as
// loader::IsBuiltinModuleSpecifier accepts it) names in `context`'s realm, for
// a static import or an import() to link against. Already evaluated: import()
// hands out its namespace as it is. Empty, with an exception
// pending, when it fails: an Error "No such built-in module: <specifier>" for
// a name the runtime does not have. Isolate thread, with `context` entered.
v8::MaybeLocal<v8::Module> BuiltinModule(v8::Local<v8::Context> context,
                                         const std::string& specifier);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
