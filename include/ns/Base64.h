#ifndef NS_BASE64_H_
#define NS_BASE64_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ns::base64 {

// Standard base64 (RFC 4648 section 4) with `=` padding.
std::string Encode(const uint8_t* data, size_t length);

// WHATWG forgiving-base64 decode
// (https://infra.spec.whatwg.org/#forgiving-base64-decode). Empty when the
// input is not forgiving base64.
std::optional<std::vector<uint8_t>> ForgivingDecode(const uint8_t* data,
                                                    size_t length);

}  // namespace ns::base64

#endif  // NS_BASE64_H_
