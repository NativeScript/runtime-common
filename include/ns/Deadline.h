#ifndef NATIVESCRIPT_COMMON_DEADLINE_H_
#define NATIVESCRIPT_COMMON_DEADLINE_H_

#include <chrono>
#include <cmath>
#include <optional>

namespace nativescript::common {

// Monotonic, so a wall-clock change can neither stretch nor cut short a wait.
// nullopt means unbounded.
using Deadline = std::optional<std::chrono::steady_clock::time_point>;

// `seconds` from now. Zero, negative or NaN gives a deadline that has already
// passed; +infinity gives an unbounded one.
inline Deadline DeadlineAfterSeconds(double seconds) {
  const auto now = std::chrono::steady_clock::now();
  if (std::isnan(seconds) || seconds <= 0) {
    return now;
  }
  if (std::isinf(seconds)) {
    return std::nullopt;
  }
  // Past ~292 years the duration overflows the clock's representation.
  constexpr double kMaxSeconds = 1e9;
  if (seconds > kMaxSeconds) {
    return std::nullopt;
  }
  return now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                   std::chrono::duration<double>(seconds));
}

inline bool DeadlinePassed(const Deadline& deadline) {
  return deadline && std::chrono::steady_clock::now() >= *deadline;
}

// The time left, rounded up to whole milliseconds so a wait sized from it never
// wakes just before the deadline; zero once it has passed, `cap` when unbounded
// or further away than `cap`.
inline std::chrono::milliseconds RemainingMs(const Deadline& deadline,
                                             std::chrono::milliseconds cap) {
  if (!deadline) {
    return cap;
  }
  const auto left = *deadline - std::chrono::steady_clock::now();
  if (left <= std::chrono::steady_clock::duration::zero()) {
    return std::chrono::milliseconds::zero();
  }
  const auto ms = std::chrono::ceil<std::chrono::milliseconds>(left);
  return ms < cap ? ms : cap;
}

}  // namespace nativescript::common

#endif  // NATIVESCRIPT_COMMON_DEADLINE_H_
