#include "ns/loader/PackageJson.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "ns/AppFiles.h"

namespace nativescript::common::loader {

namespace {

bool IsWellFormedUtf8(std::string_view s) {
  size_t i = 0;
  while (i < s.size()) {
    const auto c = static_cast<unsigned char>(s[i]);
    size_t length = 0;
    uint32_t min = 0;
    uint32_t cp = 0;
    if (c < 0x80) {
      i++;
      continue;
    } else if (c >= 0xC2 && c <= 0xDF) {
      length = 2;
      min = 0x80;
      cp = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
      length = 3;
      min = 0x800;
      cp = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
      length = 4;
      min = 0x10000;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + length > s.size()) {
      return false;
    }
    for (size_t k = 1; k < length; k++) {
      const auto next = static_cast<unsigned char>(s[i + k]);
      if ((next & 0xC0) != 0x80) {
        return false;
      }
      cp = (cp << 6) | (next & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += length;
  }
  return true;
}

void AppendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

// RFC 8259 with an explicit container stack instead of recursion, so a
// deeply nested file cannot exhaust the native stack. Only the top-level
// object's "main" is decoded; everything else is validated and skipped.
class Parser {
 public:
  explicit Parser(std::string_view text) : s_(text) {}

  PackageInfo Run() {
    PackageInfo info;
    if (s_.substr(0, 3) == "\xEF\xBB\xBF") {
      pos_ = 3;
    }
    SkipSpace();
    if (pos_ < s_.size() && s_[pos_] != '{') {
      if (!ParseDocument()) {
        return Invalid(std::move(error_));
      }
      return Invalid("package.json is not a JSON object");
    }
    if (!ParseDocument()) {
      return Invalid(std::move(error_));
    }
    if (mainLoneSurrogate_) {
      return Invalid("\"main\" holds a lone surrogate");
    }
    if (main_ && main_->find('\0') != std::string::npos) {
      return Invalid("\"main\" contains U+0000");
    }
    if (main_ && !IsWellFormedUtf8(*main_)) {
      return Invalid("\"main\" is not valid UTF-8");
    }
    info.state = PackageInfo::State::kValid;
    if (main_ && !main_->empty()) {
      info.main = std::move(main_);
    }
    return info;
  }

 private:
  static PackageInfo Invalid(std::string error) {
    PackageInfo info;
    info.state = PackageInfo::State::kInvalid;
    info.error = std::move(error);
    return info;
  }

  bool Fail() {
    if (pos_ >= s_.size()) {
      error_ = "Unexpected end of JSON input";
    } else {
      error_ = "Unexpected character at position " + std::to_string(pos_);
    }
    return false;
  }

  void SkipSpace() {
    while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' ||
                                s_[pos_] == '\n' || s_[pos_] == '\r')) {
      pos_++;
    }
  }

  bool Consume(char c) {
    if (pos_ < s_.size() && s_[pos_] == c) {
      pos_++;
      return true;
    }
    return false;
  }

  // Four hex digits after "\u".
  bool ReadHex4(uint32_t& unit) {
    if (pos_ + 4 > s_.size()) {
      pos_ = s_.size();
      return false;
    }
    unit = 0;
    for (int k = 0; k < 4; k++) {
      const int digit = HexDigit(s_[pos_]);
      if (digit < 0) {
        return false;
      }
      unit = (unit << 4) | static_cast<uint32_t>(digit);
      pos_++;
    }
    return true;
  }

  // The string at pos_ (its opening quote). Decoded into `out` unless it is
  // null; `loneSurrogate` reports an unpaired \u escape while decoding.
  bool ParseString(std::string* out, bool* loneSurrogate) {
    if (!Consume('"')) {
      return Fail();
    }
    while (true) {
      if (pos_ >= s_.size()) {
        return Fail();
      }
      const auto c = static_cast<unsigned char>(s_[pos_]);
      if (c == '"') {
        pos_++;
        return true;
      }
      if (c < 0x20) {
        return Fail();
      }
      if (c != '\\') {
        if (out != nullptr) {
          *out += static_cast<char>(c);
        }
        pos_++;
        continue;
      }
      pos_++;
      if (pos_ >= s_.size()) {
        return Fail();
      }
      const char escape = s_[pos_++];
      char simple = 0;
      switch (escape) {
        case '"':
        case '\\':
        case '/':
          simple = escape;
          break;
        case 'b':
          simple = '\b';
          break;
        case 'f':
          simple = '\f';
          break;
        case 'n':
          simple = '\n';
          break;
        case 'r':
          simple = '\r';
          break;
        case 't':
          simple = '\t';
          break;
        case 'u':
          break;
        default:
          pos_--;
          return Fail();
      }
      if (escape != 'u') {
        if (out != nullptr) {
          *out += simple;
        }
        continue;
      }
      uint32_t unit = 0;
      if (!ReadHex4(unit)) {
        return Fail();
      }
      if (out == nullptr) {
        continue;
      }
      if (unit >= 0xD800 && unit <= 0xDBFF && pos_ + 1 < s_.size() &&
          s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
        const size_t mark = pos_;
        pos_ += 2;
        uint32_t low = 0;
        if (!ReadHex4(low)) {
          return Fail();
        }
        if (low >= 0xDC00 && low <= 0xDFFF) {
          AppendUtf8(*out, 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
          continue;
        }
        pos_ = mark;
      }
      if (unit >= 0xD800 && unit <= 0xDFFF) {
        *loneSurrogate = true;
        continue;
      }
      AppendUtf8(*out, unit);
    }
  }

  bool Digits() {
    const size_t start = pos_;
    while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
      pos_++;
    }
    return pos_ > start;
  }

  bool ParseNumber() {
    Consume('-');
    if (Consume('0')) {
      // A leading zero is the whole integer part.
    } else if (!Digits()) {
      return Fail();
    }
    if (Consume('.') && !Digits()) {
      return Fail();
    }
    if (Consume('e') || Consume('E')) {
      if (!Consume('+')) {
        Consume('-');
      }
      if (!Digits()) {
        return Fail();
      }
    }
    return true;
  }

  bool ParseLiteral(std::string_view word) {
    if (s_.substr(pos_, word.size()) != word) {
      return Fail();
    }
    pos_ += word.size();
    return true;
  }

  bool ParseDocument() {
    // '{' or '[' per open container.
    std::vector<char> stack;
    bool valueIsMain = false;
    while (true) {
      // A value.
      SkipSpace();
      if (pos_ >= s_.size()) {
        return Fail();
      }
      const bool isMain = valueIsMain;
      valueIsMain = false;
      const char c = s_[pos_];
      if (isMain && c != '"') {
        main_.reset();
        mainLoneSurrogate_ = false;
      }
      if (c == '{' || c == '[') {
        pos_++;
        stack.push_back(c);
        SkipSpace();
        if (Consume(c == '{' ? '}' : ']')) {
          stack.pop_back();
        } else if (c == '[') {
          continue;
        } else if (!ParseKey(stack.size() == 1, valueIsMain)) {
          return false;
        } else {
          continue;
        }
      } else if (c == '"') {
        if (isMain) {
          std::string decoded;
          bool lone = false;
          if (!ParseString(&decoded, &lone)) {
            return false;
          }
          main_ = std::move(decoded);
          mainLoneSurrogate_ = lone;
        } else if (!ParseString(nullptr, nullptr)) {
          return false;
        }
      } else if (c == '-' || (c >= '0' && c <= '9')) {
        if (!ParseNumber()) {
          return false;
        }
      } else if (c == 't' || c == 'f' || c == 'n') {
        if (!ParseLiteral(c == 't' ? "true" : c == 'f' ? "false" : "null")) {
          return false;
        }
      } else {
        return Fail();
      }
      // After a value: close containers until one continues with ','.
      while (true) {
        SkipSpace();
        if (stack.empty()) {
          return pos_ == s_.size() || Fail();
        }
        const char open = stack.back();
        if (Consume(',')) {
          if (open == '{' && !ParseKey(stack.size() == 1, valueIsMain)) {
            return false;
          }
          break;
        }
        if (!Consume(open == '{' ? '}' : ']')) {
          return Fail();
        }
        stack.pop_back();
      }
    }
  }

  // A key and its ':', inside an object. `topLevel`: the object is the
  // document itself, whose "main" is the one read.
  bool ParseKey(bool topLevel, bool& valueIsMain) {
    SkipSpace();
    std::string key;
    bool lone = false;
    if (!ParseString(topLevel ? &key : nullptr, &lone)) {
      return false;
    }
    valueIsMain = topLevel && !lone && key == "main";
    SkipSpace();
    return Consume(':') || Fail();
  }

  std::string_view s_;
  size_t pos_ = 0;
  std::string error_;
  std::optional<std::string> main_;
  bool mainLoneSurrogate_ = false;
};

}  // namespace

PackageInfo ParsePackageJson(std::string_view text) {
  return Parser(text).Run();
}

const PackageInfo& PackageJsonCache::For(std::string_view packageDir) {
  std::string file;
  file.reserve(packageDir.size() + 13);
  file.append(packageDir == "/" ? std::string_view() : packageDir)
      .append("/package.json");
  const std::optional<FileInfo> info = platform::Stat(file);
  auto found = packages_.find(packageDir);
  if (!info || !info->isFile) {
    if (found != packages_.end()) {
      packages_.erase(found);
    }
    return missing_;
  }
  if (found != packages_.end() && found->second.size == info->size &&
      found->second.freshnessToken == info->freshnessToken) {
    return found->second.info;
  }
  std::string text;
  if (!platform::ReadFile(file, text)) {
    if (found != packages_.end()) {
      packages_.erase(found);
    }
    return missing_;
  }
  if (found == packages_.end()) {
    found = packages_.try_emplace(std::string(packageDir)).first;
  }
  found->second.info = ParsePackageJson(text);
  found->second.size = info->size;
  found->second.freshnessToken = info->freshnessToken;
  return found->second.info;
}

}  // namespace nativescript::common::loader
