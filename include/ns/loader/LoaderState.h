#ifndef NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_H_
#define NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_H_

#include <v8.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "ns/LoaderConfig.h"
#include "ns/http/ModuleFetch.h"
#include "ns/loader/ImportMap.h"
#include "ns/loader/Resolver.h"

// The module loader's per-isolate state: the configuration an isolate loads
// with, the point from which it accepts no new loading work, and the
// vocabulary a dev client taught it. Every function runs on the isolate's
// thread.
namespace nativescript::common::loader {

// Gives `isolate` the loader configuration it keeps for its whole life:
// platform::LoaderSnapshot() for a main runtime, CaptureLoaderConfig(parent)
// for a worker. Call it once, before the isolate loads anything. Aborts on a
// null configuration and on a second call for the same isolate.
void InstallLoader(v8::Isolate* isolate,
                   std::shared_ptr<const LoaderConfig> config);

// The configuration `isolate` was installed with, to install in a worker it
// spawns. Null when it has none.
std::shared_ptr<const LoaderConfig> CaptureLoaderConfig(v8::Isolate* isolate);

// The configuration `isolate` was installed with. Valid until the runtime
// closes its state. Aborts when InstallLoader never ran: a guess would load
// modules under another run's app root. Once the runtime has closed its state,
// a default LoaderConfig.
const LoaderConfig& LoaderConfigFor(v8::Isolate* isolate);

// Teardown, isolate alive and locked, before the loop shuts down. From here
// on IsClosing is true; loader state stays readable until the runtime closes
// its state. Stops every graph walk and file job, closes the liveness token
// (LivenessFor), and waits for every compile-pool section of this isolate to
// end, running only nestable V8 tasks meanwhile, with microtasks suppressed
// and JavaScript disallowed. Idempotent.
//
// Called after the loop stopped, it collects garbage on this thread instead
// of running V8 tasks, logs once, and aborts when the sections still have not
// ended after 10 s.
void Quiesce(v8::Isolate* isolate);

// Whether Quiesce ran: work that would outlive the call must not start.
bool IsClosing(v8::Isolate* isolate);

// `isolate`'s vocabulary; null once the runtime has closed its state.
const LoaderVocabulary* VocabularyFor(v8::Isolate* isolate);

// A copy of `isolate`'s vocabulary, to install in a worker it spawns.
LoaderVocabulary CaptureLoaderVocabulary(v8::Isolate* isolate);

// Replaces `isolate`'s vocabulary. Call it before the isolate loads anything.
void InstallLoaderVocabulary(v8::Isolate* isolate, LoaderVocabulary vocabulary);

// Parses and validates a whole import map ({"imports": {...}, "scopes":
// {...}}) with v8::JSON::Parse in `isolate`'s current context. Installs
// nothing. On a rejection, `error` says which section or key is wrong and
// `out` is unchanged.
bool ParseImportMap(v8::Isolate* isolate, std::string_view json,
                    ParsedImportMap* out, std::string* error);

// Replaces the import map. False, with `error` set, once the runtime has
// closed its state.
bool InstallImportMap(v8::Isolate* isolate, ParsedImportMap map,
                      std::string* error);

// Replaces the volatile patterns.
void SetVolatilePatterns(v8::Isolate* isolate,
                         std::vector<std::string> patterns);

// Supplies the HTTP canonicalization vocabulary, replacing the mechanical
// default even when it is empty.
void SetCanonicalizationConfig(v8::Isolate* isolate,
                               http::CanonicalizationConfig config);

// The canonicalization vocabulary; null when none was supplied (the
// mechanical canonicalization applies) or the state is closed.
const http::CanonicalizationConfig* CanonicalizationConfigFor(
    v8::Isolate* isolate);

// Whether `url` matches one of `isolate`'s volatile patterns.
bool IsVolatileModuleUrl(v8::Isolate* isolate, std::string_view url);

// ResolveSpecifier from the importer registered under `referrerKey` (empty
// when unknown), with `isolate`'s vocabulary, config and registry. Unresolved
// once the runtime has closed its state.
ModuleResolution ResolveModuleSpecifier(
    v8::Isolate* isolate, std::string_view specifier,
    std::string_view referrerKey,
    ImportMapLookup lookup = ImportMapLookup::kApply);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_H_
