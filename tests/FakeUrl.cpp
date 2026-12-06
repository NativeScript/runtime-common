// platform::ParseUrl, ParseModuleUrl and BlobStoreUrl for host tests built
// without ada (see NS_ADA_DIR in
// CMakeLists.txt): enough of the WHATWG URL parser for the URLs the tests use.
// No IDNA or IPv6.

#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ns/Platform.h"

namespace {

using nativescript::common::platform::UrlParts;

bool IsSpecial(const std::string& scheme) {
  return scheme == "file" || scheme == "http" || scheme == "https" ||
         scheme == "ws" || scheme == "wss" || scheme == "ftp";
}

void Encode(std::string& out, char ch, bool inPath, bool specialQuery = false) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  const auto c = static_cast<unsigned char>(ch);
  bool encode = c < 0x20 || c >= 0x7F || c == ' ' || c == '"' || c == '<' ||
                c == '>' || c == '#';
  if (inPath) {
    encode = encode || c == '?' || c == '^' || c == '`' || c == '{' || c == '}';
  } else if (specialQuery) {
    encode = encode || c == '\'';
  }
  if (encode) {
    out += '%';
    out += kHex[c >> 4];
    out += kHex[c & 0xF];
  } else {
    out += ch;
  }
}

bool EqualsIgnoringCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); i++) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

// The URL standard's single- and double-dot path segments, which include
// their percent-encoded spellings.
bool IsSingleDot(std::string_view segment) {
  return segment == "." || EqualsIgnoringCase(segment, "%2e");
}

bool IsDoubleDot(std::string_view segment) {
  return segment == ".." || EqualsIgnoringCase(segment, ".%2e") ||
         EqualsIgnoringCase(segment, "%2e.") ||
         EqualsIgnoringCase(segment, "%2e%2e");
}

// `path` (starting with '/') with its dot segments removed and its bytes
// percent-encoded.
std::string SerializePath(std::string_view path) {
  std::vector<std::string> segments;
  size_t start = 1;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string_view::npos) {
      end = path.size();
    }
    const std::string_view segment = path.substr(start, end - start);
    const bool last = end == path.size();
    if (IsDoubleDot(segment)) {
      if (!segments.empty()) {
        segments.pop_back();
      }
      if (last) {
        segments.emplace_back();
      }
    } else if (IsSingleDot(segment)) {
      if (last) {
        segments.emplace_back();
      }
    } else {
      segments.emplace_back(segment);
    }
    start = end + 1;
  }
  std::string out;
  for (const std::string& segment : segments) {
    out += '/';
    for (const char c : segment) {
      Encode(out, c, true);
    }
  }
  return out.empty() ? "/" : out;
}

struct Pieces {
  std::string scheme;
  bool hasAuthority = false;
  // A non-special URL with neither an authority nor a '/' after its scheme
  // (`app:x.mjs`): its path is kept as written.
  bool opaque = false;
  std::string host;
  std::string path;
  // An authority with nothing after it (`app://h`): a non-special URL's
  // path is then empty, not "/".
  bool pathOmitted = false;
  std::optional<std::string> query;
};

std::optional<Pieces> ParseAbsolute(std::string_view input) {
  const size_t colon = input.find(':');
  if (colon == std::string_view::npos || colon == 0 ||
      !std::isalpha(static_cast<unsigned char>(input[0]))) {
    return std::nullopt;
  }
  Pieces pieces;
  for (size_t i = 0; i < colon; i++) {
    const char c = input[i];
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' &&
        c != '.') {
      return std::nullopt;
    }
    pieces.scheme +=
        static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  std::string rest(input.substr(colon + 1));
  const bool special = IsSpecial(pieces.scheme);
  if (special) {
    for (char& c : rest) {
      if (c == '\\') {
        c = '/';
      }
    }
  }
  rest = rest.substr(0, rest.find('#'));
  const size_t q = rest.find('?');
  if (q != std::string::npos) {
    pieces.query = rest.substr(q + 1);
    rest = rest.substr(0, q);
  }
  if (rest.rfind("//", 0) == 0) {
    pieces.hasAuthority = true;
    const size_t slash = rest.find('/', 2);
    pieces.host =
        rest.substr(2, slash == std::string::npos ? slash : slash - 2);
    rest = slash == std::string::npos ? std::string() : rest.substr(slash);
    for (char& c : pieces.host) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (pieces.scheme == "file" &&
        (pieces.host.find(':') != std::string::npos)) {
      return std::nullopt;
    }
    if (pieces.scheme == "file" && pieces.host == "localhost") {
      pieces.host.clear();
    }
  } else if (special && pieces.scheme != "file") {
    return std::nullopt;
  }
  if (!special && !pieces.hasAuthority && (rest.empty() || rest[0] != '/')) {
    pieces.opaque = true;
    pieces.path = rest;
    return pieces;
  }
  pieces.pathOmitted = rest.empty();
  if (rest.empty() || rest[0] != '/') {
    rest = "/" + rest;
  }
  pieces.path = rest;
  return pieces;
}

UrlParts Serialize(const Pieces& pieces) {
  UrlParts parts;
  parts.protocol = pieces.scheme + ":";
  parts.host = pieces.host;
  const bool emptyPath =
      !IsSpecial(pieces.scheme) && pieces.pathOmitted && pieces.hasAuthority;
  if (pieces.opaque) {
    // The C0 control percent-encode set.
    for (const char c : pieces.path) {
      const auto byte = static_cast<unsigned char>(c);
      if (byte < 0x20 || byte >= 0x7F) {
        Encode(parts.pathname, c, false);
      } else {
        parts.pathname += c;
      }
    }
  } else {
    parts.pathname = emptyPath ? std::string() : SerializePath(pieces.path);
  }
  if (pieces.query) {
    std::string query;
    for (const char c : *pieces.query) {
      Encode(query, c, false, IsSpecial(pieces.scheme));
    }
    parts.query = query;
  }
  parts.href = parts.protocol;
  if (pieces.hasAuthority || pieces.scheme == "file") {
    parts.href += "//" + parts.host;
  }
  parts.href += parts.pathname;
  if (parts.query) {
    parts.href += "?" + *parts.query;
  }
  return parts;
}

}  // namespace

namespace nativescript::common::platform {

std::optional<UrlParts> ParseUrl(std::string_view rawInput,
                                 std::string_view base) {
  std::string input;
  for (const char c : rawInput) {
    if (c != '\t' && c != '\n' && c != '\r') {
      input += c;
    }
  }
  std::optional<Pieces> absolute = ParseAbsolute(input);
  if (absolute || base.empty()) {
    if (!absolute) {
      return std::nullopt;
    }
    return Serialize(*absolute);
  }
  std::optional<Pieces> resolved = ParseAbsolute(base);
  if (!resolved || resolved->opaque) {
    return std::nullopt;
  }
  std::string relative(input.substr(0, input.find('#')));
  if (IsSpecial(resolved->scheme)) {
    for (char& c : relative) {
      if (c == '\\') {
        c = '/';
      }
    }
  }
  if (relative.rfind("//", 0) == 0) {
    const std::optional<Pieces> pieces =
        ParseAbsolute(resolved->scheme + ":" + relative);
    if (!pieces) {
      return std::nullopt;
    }
    return Serialize(*pieces);
  }
  std::optional<std::string> query;
  const size_t q = relative.find('?');
  if (q != std::string::npos) {
    query = relative.substr(q + 1);
    relative = relative.substr(0, q);
  }
  if (relative.empty()) {
    if (!query) {
      query = resolved->query;
    }
  } else if (relative[0] == '/') {
    resolved->path = relative;
    resolved->pathOmitted = false;
  } else {
    resolved->path =
        resolved->path.substr(0, resolved->path.find_last_of('/') + 1) +
        relative;
    resolved->pathOmitted = false;
  }
  resolved->query = query;
  return Serialize(*resolved);
}

}  // namespace nativescript::common::platform

namespace nativescript::common::platform {

ModuleUrl ParseModuleUrl(std::string_view input, std::string_view base) {
  ModuleUrl result;
  const std::optional<UrlParts> parts = ParseUrl(input, base);
  if (!parts) {
    return result;
  }
  result.parsed = true;
  result.http = parts->protocol == "http:" || parts->protocol == "https:";
  result.href = parts->href;
  return result;
}

std::string BlobStoreUrl(std::string_view input) {
  if (input.size() < 5) {
    return std::string();
  }
  std::string scheme(input.substr(0, 5));
  for (char& c : scheme) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (scheme != "blob:") {
    return std::string();
  }
  return scheme + std::string(input.substr(5, input.find('#') - 5));
}

}  // namespace nativescript::common::platform
