#include "ns/IsolateStateBag.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace nativescript::common {

namespace {

// Constant-initialized, so it is ready whichever translation unit's static
// initializers claim a slot first.
constinit std::atomic<size_t> nextSlotIndex{0};

}  // namespace

size_t IsolateStateBag::ClaimSlotIndex() {
  const size_t index = nextSlotIndex.fetch_add(1, std::memory_order_relaxed);
  if (index >= kCapacity) {
    std::fprintf(
        stderr, "IsolateStateBag: more than %zu state types; raise kCapacity\n",
        kCapacity);
    std::abort();
  }
  return index;
}

void IsolateStateBag::Close() {
  closed_ = true;
  for (size_t i = kCapacity; i-- > 0;) {
    Slot& slot = slots_[i];
    if (slot.value != nullptr) {
      // A destructor may look up another state; it must find it still
      // present or already gone, never half-destroyed.
      void* value = slot.value;
      slot.value = nullptr;
      slot.destroy(value);
    }
  }
}

}  // namespace nativescript::common
