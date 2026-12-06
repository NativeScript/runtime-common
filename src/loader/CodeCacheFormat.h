#ifndef NATIVESCRIPT_COMMON_LOADER_CODE_CACHE_FORMAT_H_
#define NATIVESCRIPT_COMMON_LOADER_CODE_CACHE_FORMAT_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "ns/loader/CodeCache.h"

// The cache file layout, little-endian:
//   0  magic "NSCC"
//   4  u32 format version
//   8  u32 kind
//  12  u32 key length
//  16  u64 source size
//  24  u32 freshness token length
//  28  u32 payload length
//  32  u32 module format
//  36  key, token, payload
namespace nativescript::common::loader {

inline constexpr uint32_t kCodeCacheFormatVersion = 2;
inline constexpr size_t kCodeCacheFixedHeaderBytes = 36;

struct CodeCacheHeader {
  uint32_t version = 0;
  uint32_t kind = 0;
  uint32_t keyLength = 0;
  uint64_t sourceSize = 0;
  uint32_t tokenLength = 0;
  uint32_t payloadLength = 0;
  uint32_t format = 0;
};

// The fixed part followed by the key and the token. Empty when a length does
// not fit its field.
std::string EncodeCodeCacheHeader(const CodeCacheEntry& entry,
                                  size_t payloadLength);

// False when the magic number is wrong. Checks nothing else.
bool DecodeCodeCacheFixedHeader(const uint8_t* bytes, CodeCacheHeader& out);

}  // namespace nativescript::common::loader

#endif  // NATIVESCRIPT_COMMON_LOADER_CODE_CACHE_FORMAT_H_
