#include <cctype>
#include <string>

#include "ns/http/ModuleFetch.h"

namespace nativescript::common::http {

namespace {

std::string LowercaseHostOf(const std::string& url) {
  const size_t schemeEnd = url.find("://");
  if (schemeEnd == std::string::npos) {
    return "";
  }
  const size_t start = schemeEnd + 3;
  const size_t end = url.find_first_of("/?#", start);
  std::string authority = url.substr(
      start, end == std::string::npos ? std::string::npos : end - start);
  const size_t at = authority.rfind('@');
  if (at != std::string::npos) {
    authority.erase(0, at + 1);
  }
  std::string host;
  if (!authority.empty() && authority[0] == '[') {
    const size_t close = authority.find(']');
    host =
        close == std::string::npos ? authority : authority.substr(0, close + 1);
  } else {
    host = authority.substr(0, authority.find(':'));
  }
  for (char& c : host) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return host;
}

}  // namespace

ModuleFetchHostClass ModuleFetchHostClassOf(const std::string& url) {
  const std::string host = LowercaseHostOf(url);
  if (host == "127.0.0.1" || host == "[::1]" || host == "localhost" ||
      host == "10.0.2.2" || host == "10.0.3.2") {
    return ModuleFetchHostClass::kLoopback;
  }
  return ModuleFetchHostClass::kRemote;
}

const char* ModuleFetchHostClassName(ModuleFetchHostClass hostClass) {
  return hostClass == ModuleFetchHostClass::kLoopback ? "loopback" : "remote";
}

}  // namespace nativescript::common::http
