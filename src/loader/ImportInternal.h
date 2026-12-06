#ifndef NATIVESCRIPT_COMMON_LOADER_IMPORT_INTERNAL_H_
#define NATIVESCRIPT_COMMON_LOADER_IMPORT_INTERNAL_H_

#include <v8.h>

#include <string>
#include <unordered_map>

// Import state that holds V8 handles: JSON modules waiting to be evaluated.
// Isolate thread only.
namespace nativescript::common::loader {

struct ModuleLoaderState;

struct PendingJsonModule {
  v8::Global<v8::Module> module;
  v8::Global<v8::Value> value;
};

struct ImportState {
  // The parsed value of each JSON module not yet evaluated, by the module's
  // identity hash. Its evaluation steps take the entry.
  std::unordered_multimap<int, PendingJsonModule> pendingJson;
};

// The JSON module `text` parses to, registered under `key` and named `url`,
// not yet linked: a synthetic module whose default export is the parsed
// value. A UTF-8 BOM is dropped first, as the UTF-8 decode of a fetched body
// drops it. A registered module that has not errored is returned as it is.
// Text that is not JSON throws a SyntaxError naming `url`. `filePath` is the
// file it was read from, empty for a served one. Isolate thread, with
// `context` entered.
v8::MaybeLocal<v8::Module> CreateJsonModule(
    v8::Isolate* isolate, v8::Local<v8::Context> context, std::string text,
    const std::string& key, const std::string& url, std::string filePath);

// Drops the parsed value of the JSON module registered under `key`, which
// the registry is about to erase.
void ForgetPendingJson(v8::Isolate* isolate, ModuleLoaderState& state,
                       const std::string& key);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_IMPORT_INTERNAL_H_
