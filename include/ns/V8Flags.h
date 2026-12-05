#ifndef NATIVESCRIPT_COMMON_V8_FLAGS_H_
#define NATIVESCRIPT_COMMON_V8_FLAGS_H_

#include <cstddef>
#include <string>
#include <vector>

// Reads the flag string a runtime passed to v8::V8::SetFlagsFromString. V8 has
// no public flag getter, so these parse it the way V8 does.
namespace nativescript::common {

// Split on whitespace, with nothing after a bare "--".
std::vector<std::string> V8FlagArgs(const std::string& flags);

// Whether the flags turn lazy compilation off: an optional second dash, a
// "no"/"no-" negation, '_' and '-' alike, the last occurrence winning.
bool V8FlagsDisableLazyCompile(const std::string& flags);

// --stack-size in KB, the value after '=' or as the next argument, the last
// occurrence winning; 0 when unset or unparsable.
size_t V8FlagsStackSizeKb(const std::string& flags);

// The pthread stack for a thread that runs V8 background compiles: room for
// --stack-size plus the frames above it and a guard page, and never below the
// 2 MB that V8's default --stack-size needs.
size_t BackgroundCompileStackBytes(const std::string& flags);

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_V8_FLAGS_H_
