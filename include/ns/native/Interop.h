#ifndef NATIVESCRIPT_COMMON_NATIVE_INTEROP_H_
#define NATIVESCRIPT_COMMON_NATIVE_INTEROP_H_

#include <v8.h>

namespace nativescript::common::native {

// Defines the native-memory members of `ns:interop` on `target`: Pointer,
// Reference, FunctionReference, sizeof, alloc, free, handleof,
// stringFromCString and types. types/ns-interop.d.ts is their contract. False
// with an exception pending when it fails. Isolate thread, with `context`
// entered.
bool InstallInterop(v8::Local<v8::Context> context,
                    v8::Local<v8::Object> target);

}  // namespace nativescript::common::native

#endif  // NATIVESCRIPT_COMMON_NATIVE_INTEROP_H_
