#ifndef NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_H_
#define NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_H_

#include <v8.h>

#include <memory>

#include "ns/LoaderConfig.h"

// The module loader's per-isolate lifecycle: the configuration an isolate
// loads with, and the point from which it accepts no new loading work. Every
// function runs on the isolate's thread.
namespace nativescript::common::loader {

// Gives `isolate` the loader configuration it keeps for its whole life:
// platform::LoaderSnapshot() for a main runtime, CaptureLoaderConfig(parent)
// for a worker. Call it before the isolate loads anything.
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
// its state.
void Quiesce(v8::Isolate* isolate);

// Whether Quiesce ran: work that would outlive the call must not start.
bool IsClosing(v8::Isolate* isolate);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_LOADER_STATE_H_
