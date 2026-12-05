#ifndef NATIVESCRIPT_COMMON_SRC_TRACE_H_
#define NATIVESCRIPT_COMMON_SRC_TRACE_H_

#include "ns/Platform.h"

namespace nativescript::common {

// printf-style front ends to platform::Trace and platform::Log. Tracef formats
// nothing unless the category is on.
void Tracef(platform::TraceCategory category, const char* format, ...)
    __attribute__((format(printf, 2, 3)));
void Logf(const char* format, ...) __attribute__((format(printf, 1, 2)));

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_SRC_TRACE_H_
