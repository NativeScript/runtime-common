#include <cstdio>
#include <optional>
#include <string>

#include "ns/Base64.h"

namespace {

int failures = 0;

void Check(bool ok, const char* what, const std::string& input) {
  if (!ok) {
    failures++;
    std::fprintf(stderr, "FAIL %s: \"%s\"\n", what, input.c_str());
  }
}

std::string Encode(const std::string& in) {
  return nativescript::common::base64::Encode(
      reinterpret_cast<const uint8_t*>(in.data()), in.size());
}

std::optional<std::string> Decode(const std::string& in) {
  auto out = nativescript::common::base64::ForgivingDecode(
      reinterpret_cast<const uint8_t*>(in.data()), in.size());
  if (!out) {
    return std::nullopt;
  }
  return std::string(out->begin(), out->end());
}

void ExpectEncode(const std::string& in, const std::string& expected) {
  Check(Encode(in) == expected, "encode", in);
}

void ExpectDecode(const std::string& in, const std::string& expected) {
  auto out = Decode(in);
  Check(out.has_value() && *out == expected, "decode", in);
}

void ExpectInvalid(const std::string& in) {
  Check(!Decode(in).has_value(), "decode rejects", in);
}

}  // namespace

int main() {
  // RFC 4648 section 10.
  ExpectEncode("", "");
  ExpectEncode("f", "Zg==");
  ExpectEncode("fo", "Zm8=");
  ExpectEncode("foo", "Zm9v");
  ExpectEncode("foob", "Zm9vYg==");
  ExpectEncode("fooba", "Zm9vYmE=");
  ExpectEncode("foobar", "Zm9vYmFy");
  ExpectEncode(std::string("\xff\xfe\x00", 3), "//4A");

  ExpectDecode("", "");
  ExpectDecode("Zg==", "f");
  ExpectDecode("Zm8=", "fo");
  ExpectDecode("Zm9vYmFy", "foobar");
  ExpectDecode("//4A", std::string("\xff\xfe\x00", 3));

  // Forgiving: padding is optional, ASCII whitespace anywhere is dropped.
  ExpectDecode("Zg", "f");
  ExpectDecode("Zm8", "fo");
  ExpectDecode(" Zm9v\tYm\nFy\f\r", "foobar");
  ExpectDecode("Zg= =", "f");
  // Leftover bits that do not complete a byte are discarded.
  ExpectDecode("Zh==", "f");

  ExpectInvalid("Z");
  ExpectInvalid("Zg=");
  ExpectInvalid("Zg===");
  ExpectInvalid("=Zg=");
  ExpectInvalid("Zm9v-_");
  ExpectInvalid("Zm\v9v");
  ExpectInvalid("Zm9vYg=a");

  for (int length = 0; length < 64; length++) {
    std::string bytes;
    for (int i = 0; i < length; i++) {
      bytes.push_back(static_cast<char>((i * 37 + length) & 0xFF));
    }
    auto roundTrip = Decode(Encode(bytes));
    Check(roundTrip.has_value() && *roundTrip == bytes, "round trip",
          std::to_string(length));
  }

  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("all base64 checks passed\n");
  return 0;
}
