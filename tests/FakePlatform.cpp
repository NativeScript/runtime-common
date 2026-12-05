#include "FakePlatform.h"

#include <cctype>
#include <mutex>
#include <string>
#include <vector>

#include "ns/Platform.h"

namespace {

std::mutex& Mutex() {
  static std::mutex* mutex = new std::mutex();
  return *mutex;
}

std::vector<std::string>& Logged() {
  static auto* messages = new std::vector<std::string>();
  return *messages;
}

std::vector<std::string>& Traced() {
  static auto* messages = new std::vector<std::string>();
  return *messages;
}

bool traceEnabled = true;

bool StartsWith(const std::string& s, const char* prefix) {
  return s.rfind(prefix, 0) == 0;
}

}  // namespace

namespace fake_platform {

std::vector<std::string> LoggedMessages() {
  std::lock_guard<std::mutex> lock(Mutex());
  return Logged();
}

std::vector<std::string> TracedMessages() {
  std::lock_guard<std::mutex> lock(Mutex());
  return Traced();
}

void ClearMessages() {
  std::lock_guard<std::mutex> lock(Mutex());
  Logged().clear();
  Traced().clear();
}

void SetTraceEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(Mutex());
  traceEnabled = enabled;
}

}  // namespace fake_platform

namespace nativescript::common::platform {

void Log(std::string_view message) {
  std::lock_guard<std::mutex> lock(Mutex());
  Logged().emplace_back(message);
}

bool TraceEnabled(TraceCategory) {
  std::lock_guard<std::mutex> lock(Mutex());
  return traceEnabled;
}

void Trace(TraceCategory, std::string_view message) {
  std::lock_guard<std::mutex> lock(Mutex());
  Traced().emplace_back(message);
}

// Enough of WHATWG URL parsing for the tests: http(s) URLs pass through with
// the scheme and host lowercased, anything else is not a URL.
std::string NormalizeHttpModuleUrl(const std::string& input) {
  std::string url = input;
  const size_t schemeEnd = url.find("://");
  if (schemeEnd == std::string::npos) {
    return "";
  }
  const size_t hostEnd = url.find_first_of("/?#", schemeEnd + 3);
  const size_t lowerEnd = hostEnd == std::string::npos ? url.size() : hostEnd;
  for (size_t i = 0; i < lowerEnd; i++) {
    url[i] =
        static_cast<char>(std::tolower(static_cast<unsigned char>(url[i])));
  }
  if (!StartsWith(url, "http://") && !StartsWith(url, "https://")) {
    return "";
  }
  if (hostEnd == std::string::npos) {
    url += "/";
  }
  return url;
}

std::string HttpUrlOrigin(const std::string& url) {
  const std::string normalized = NormalizeHttpModuleUrl(url);
  if (normalized.empty()) {
    return "";
  }
  const size_t schemeEnd = normalized.find("://");
  const size_t hostEnd = normalized.find_first_of("/?#", schemeEnd + 3);
  return normalized.substr(0, hostEnd);
}

}  // namespace nativescript::common::platform
