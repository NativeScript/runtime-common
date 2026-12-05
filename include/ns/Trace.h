#ifndef NATIVESCRIPT_COMMON_TRACE_H_
#define NATIVESCRIPT_COMMON_TRACE_H_

#include "ns/Platform.h"

namespace nativescript::common {

// printf-style front ends to platform::Trace and platform::Log. Tracef formats
// nothing unless the category is on.
void Tracef(platform::TraceCategory category, const char* format, ...)
    __attribute__((format(printf, 2, 3)));
void Logf(const char* format, ...) __attribute__((format(printf, 1, 2)));

}  // namespace nativescript::common

// Tracef that also skips evaluating its arguments while the category is off.
#define NS_TRACE(category, ...)                                     \
  do {                                                              \
    if (::nativescript::common::platform::TraceEnabled(category)) { \
      ::nativescript::common::Tracef((category), __VA_ARGS__);      \
    }                                                               \
  } while (0)

#endif  // NATIVESCRIPT_COMMON_TRACE_H_
