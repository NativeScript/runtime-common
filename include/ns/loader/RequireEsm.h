#ifndef NATIVESCRIPT_COMMON_LOADER_REQUIRE_ESM_H_
#define NATIVESCRIPT_COMMON_LOADER_REQUIRE_ESM_H_

#include <v8.h>

#include <string>

// What require() of an ES module needs from the loader.
// Isolate thread, under the Locker.
namespace nativescript::common::loader {

// The require(esm) exports facade of `target`: a module that re-exports all of
// `target`, its default included, and adds `__esModule = true`, as Node's
// required_module_facade_source_string does, so transpiled CommonJS reading
// `mod.__esModule ? mod.default : mod` finds the default. Re-exports keep
// `target`'s live bindings, which a copied object would not.
//
// Returned instantiated and evaluated; the caller takes its namespace.
// `target` must have evaluated. One facade per target, cached until a key
// that holds `target` leaves the registry. `label` names the target in the
// facade's resource name (ns:require-facade:<label>) and in errors.
//
// Throws JsError when the facade cannot be built, "The module loader is
// shutting down" after loader::Quiesce, and Terminated when the isolate is
// terminating.
v8::Local<v8::Module> GetOrCreateRequireFacade(v8::Local<v8::Context> context,
                                               v8::Local<v8::Module> target,
                                               const std::string& label);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_REQUIRE_ESM_H_
