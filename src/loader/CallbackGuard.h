#ifndef NATIVESCRIPT_COMMON_LOADER_CALLBACK_GUARD_H_
#define NATIVESCRIPT_COMMON_LOADER_CALLBACK_GUARD_H_

#include <v8.h>

#include <exception>
#include <string>

#include "ns/JsError.h"

namespace nativescript::common::loader {

// Runs `body` as the whole of a V8 callback: a C++ exception becomes a JS
// throw at this frame and never unwinds through V8's.
template <typename Body>
void Guarded(v8::Isolate* isolate, Body body) {
  try {
    body();
  } catch (const JsError& error) {
    error.ThrowToV8(isolate);
  } catch (const Terminated& terminated) {
    terminated.ThrowToV8(isolate);
  } catch (const std::exception& error) {
    JsError(std::string("C++ exception: ") + error.what()).ThrowToV8(isolate);
  } catch (...) {
    JsError("C++ exception").ThrowToV8(isolate);
  }
}

template <void (*Callback)(const v8::FunctionCallbackInfo<v8::Value>&)>
void GuardedCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  Guarded(info.GetIsolate(), [&] { Callback(info); });
}

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_CALLBACK_GUARD_H_
