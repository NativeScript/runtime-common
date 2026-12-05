#include "ns/Trace.h"

#include <cstdarg>
#include <cstdio>
#include <string>

namespace nativescript::common {

namespace {

std::string Format(const char* format, va_list args) {
  va_list measure;
  va_copy(measure, args);
  const int length = std::vsnprintf(nullptr, 0, format, measure);
  va_end(measure);
  if (length <= 0) {
    return std::string();
  }
  std::string out(static_cast<size_t>(length) + 1, '\0');
  std::vsnprintf(out.data(), out.size(), format, args);
  out.resize(static_cast<size_t>(length));
  return out;
}

}  // namespace

void Tracef(platform::TraceCategory category, const char* format, ...) {
  if (!platform::TraceEnabled(category)) {
    return;
  }
  va_list args;
  va_start(args, format);
  const std::string message = Format(format, args);
  va_end(args);
  platform::Trace(category, message);
}

void Logf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  const std::string message = Format(format, args);
  va_end(args);
  platform::Log(message);
}

}  // namespace nativescript::common
