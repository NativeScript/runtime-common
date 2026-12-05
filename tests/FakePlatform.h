#ifndef NATIVESCRIPT_COMMON_TESTS_FAKE_PLATFORM_H_
#define NATIVESCRIPT_COMMON_TESTS_FAKE_PLATFORM_H_

#include <string>
#include <vector>

// The host tests' stand-in for a runtime's platform functions (ns/Platform.h).
namespace fake_platform {

// Every Log() and enabled Trace() message, in order. Not thread-safe to read
// while fetches are in flight.
std::vector<std::string> LoggedMessages();
std::vector<std::string> TracedMessages();
void ClearMessages();
void SetTraceEnabled(bool enabled);

}  // namespace fake_platform

#endif  // NATIVESCRIPT_COMMON_TESTS_FAKE_PLATFORM_H_
