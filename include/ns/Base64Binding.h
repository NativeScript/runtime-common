#ifndef NATIVESCRIPT_COMMON_BASE64_BINDING_H_
#define NATIVESCRIPT_COMMON_BASE64_BINDING_H_

#include "v8.h"

namespace nativescript::common::base64 {

// The natives behind the atob / btoa globals. Each takes one string and
// answers a string, or null when the input has a code unit above U+00FF or,
// for atob, is not forgiving base64. They never throw, so the JS builtin owns
// the error shape.
void Btoa(const v8::FunctionCallbackInfo<v8::Value>& info);
void Atob(const v8::FunctionCallbackInfo<v8::Value>& info);

}  // namespace nativescript::common::base64

#endif  // NATIVESCRIPT_COMMON_BASE64_BINDING_H_
