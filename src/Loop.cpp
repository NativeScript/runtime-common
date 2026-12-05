#include "ns/Loop.h"

namespace nativescript::common {

const char* PumpResultName(PumpResult result) {
  switch (result) {
    case PumpResult::kSettled:
      return "settled";
    case PumpResult::kDeadline:
      return "deadline";
    case PumpResult::kTerminated:
      return "terminated";
  }
  return "unknown";
}

}  // namespace nativescript::common
