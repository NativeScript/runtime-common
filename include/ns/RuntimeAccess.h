#ifndef NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
#define NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_

#include <v8.h>

#include <optional>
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
// a name the runtime does not have. Its `default` export is the exports
// object require() of the same specifier returns. Isolate thread, with
// `context` entered.
v8::MaybeLocal<v8::Module> BuiltinModule(v8::Local<v8::Context> context,
                                         const std::string& specifier);

// A native addon for require(): `request` is a bare name (a Node-API module
// the runtime registered), with `module` empty, or a resolved
// RequireResolution::kNativeAddon path, with `module` the module object
// require() registered for it (exports, require, id, filename), which the
// addon may populate. Returns nullopt for a request the runtime does not
// load: require() then goes on with a bare name and fails with a path.
// Otherwise the addon's exports, or empty with an exception pending. Isolate
// thread, with `context` entered.
std::optional<v8::MaybeLocal<v8::Value>> RequireNativeAddon(
    v8::Local<v8::Context> context, const std::string& request,
    v8::Local<v8::Object> module);

}  // namespace nativescript::common::platform

#endif  // NATIVESCRIPT_COMMON_RUNTIME_ACCESS_H_
