#ifndef NATIVESCRIPT_COMMON_UTF8_H_
#define NATIVESCRIPT_COMMON_UTF8_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace nativescript::common {

// Standard UTF-8 for well-formed UTF-16, nullopt when it holds a lone
// surrogate. Neither JNI's modified UTF-8 (U+0000 as C0 80, supplementary
// characters as surrogate pairs) nor V8's replacing writer is exact, and a
// key that must round-trip unchanged (import maps, allowlists) needs exact.
std::optional<std::string> Utf16ToExactUtf8(const uint16_t* units,
                                            size_t length);

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_UTF8_H_
