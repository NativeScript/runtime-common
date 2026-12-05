#ifndef NATIVESCRIPT_COMMON_BASE64_H_
#define NATIVESCRIPT_COMMON_BASE64_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace nativescript::common::base64 {

// Standard base64 (RFC 4648 section 4) with `=` padding.
std::string Encode(const uint8_t* data, size_t length);

// WHATWG forgiving-base64 decode
// (https://infra.spec.whatwg.org/#forgiving-base64-decode). Empty when the
// input is not forgiving base64.
std::optional<std::vector<uint8_t>> ForgivingDecode(const uint8_t* data,
                                                    size_t length);

}  // namespace nativescript::common::base64

#endif  // NATIVESCRIPT_COMMON_BASE64_H_
