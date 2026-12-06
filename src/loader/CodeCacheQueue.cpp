#include "ns/loader/CodeCacheQueue.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <utility>

#include "ns/IsolateState.h"
#include "ns/Loop.h"

namespace nativescript::common::loader {

namespace {

using Clock = std::chrono::steady_clock;

// After the last queued cache, so a burst of loads (boot, a lazy route)
// finishes before any creation competes with it.
constexpr std::chrono::duration<double, std::milli> kQuietPeriod{500};
// Between two creations, so each is a short task of its own and the loop runs
// whatever else is due in between.
constexpr double kCreationGapMs = 16;

struct PendingCodeCache {
  // Exactly one of the three is set.
  v8::Global<v8::UnboundModuleScript> module;
  v8::Global<v8::UnboundScript> script;
  v8::Global<v8::Function> function;
  CodeCacheEntry entry;
};

// Isolate thread only.
struct CodeCacheQueueState {
  std::deque<PendingCodeCache> pending;
  Clock::time_point lastQueuedAt;
  // At most one creation task is posted at a time.
  bool taskPosted = false;
};

void CreateAndPostWrite(v8::Isolate* isolate, PendingCodeCache& item) {
  v8::HandleScope handleScope(isolate);
  v8::ScriptCompiler::CachedData* cache = nullptr;
  if (!item.module.IsEmpty()) {
    cache = v8::ScriptCompiler::CreateCodeCache(item.module.Get(isolate));
  } else if (!item.script.IsEmpty()) {
    cache = v8::ScriptCompiler::CreateCodeCache(item.script.Get(isolate));
  } else if (!item.function.IsEmpty()) {
    cache = v8::ScriptCompiler::CreateCodeCacheForFunction(
        item.function.Get(isolate));
  }
  item.module.Reset();
  item.script.Reset();
  item.function.Reset();
  // Null for a script V8 declines to serialize.
  if (cache == nullptr) {
    return;
  }
  const size_t length =
      cache->length > 0 ? static_cast<size_t>(cache->length) : 0;
  std::unique_ptr<uint8_t[]> payload;
  if (length > 0 &&
      cache->buffer_policy == v8::ScriptCompiler::CachedData::BufferOwned) {
    // An owned buffer was allocated with new[]; the writer takes it over.
    payload.reset(const_cast<uint8_t*>(cache->data));
    cache->buffer_policy = v8::ScriptCompiler::CachedData::BufferNotOwned;
  } else if (length > 0) {
    payload.reset(new uint8_t[length]);
    std::memcpy(payload.get(), cache->data, length);
  }
  delete cache;
  if (payload != nullptr) {
    PostCodeCacheWrite(std::move(item.entry), std::move(payload), length);
  }
}

void PostCreationTask(v8::Isolate* isolate, double delayMs);

// Creates one cache once loading has been quiet for kQuietPeriod, then posts
// the next.
void RunCreationTask(v8::Isolate* isolate) {
  auto* queue = IsolateState::ForExisting<CodeCacheQueueState>(isolate);
  if (queue == nullptr) {
    return;
  }
  queue->taskPosted = false;
  if (queue->pending.empty()) {
    return;
  }
  const std::chrono::duration<double, std::milli> quietLeft =
      kQuietPeriod - (Clock::now() - queue->lastQueuedAt);
  if (quietLeft.count() > 0) {
    PostCreationTask(isolate, quietLeft.count());
    return;
  }
  PendingCodeCache item = std::move(queue->pending.front());
  queue->pending.pop_front();
  CreateAndPostWrite(isolate, item);
  if (!queue->pending.empty()) {
    PostCreationTask(isolate, kCreationGapMs);
  }
}

void PostCreationTask(v8::Isolate* isolate, double delayMs) {
  auto* queue = IsolateState::ForExisting<CodeCacheQueueState>(isolate);
  if (queue == nullptr || queue->taskPosted) {
    return;
  }
  std::shared_ptr<Loop> loop = platform::LoopFor(isolate);
  if (loop == nullptr) {
    return;
  }
  queue->taskPosted = loop->PostInternalDelayed(
      [isolate]() { RunCreationTask(isolate); }, delayMs);
}

void Enqueue(v8::Isolate* isolate, PendingCodeCache item) {
  auto* queue = IsolateState::For<CodeCacheQueueState>(isolate);
  if (queue == nullptr) {
    return;
  }
  queue->pending.push_back(std::move(item));
  queue->lastQueuedAt = Clock::now();
  PostCreationTask(isolate, kQuietPeriod.count());
}

void FlushCodeCaches(v8::Isolate* isolate) {
  auto* queue = IsolateState::ForExisting<CodeCacheQueueState>(isolate);
  if (queue == nullptr) {
    return;
  }
  while (!queue->pending.empty()) {
    PendingCodeCache item = std::move(queue->pending.front());
    queue->pending.pop_front();
    CreateAndPostWrite(isolate, item);
  }
}

}  // namespace

void QueueCodeCache(v8::Isolate* isolate,
                    v8::Local<v8::UnboundModuleScript> script,
                    CodeCacheEntry entry) {
  PendingCodeCache item;
  item.module.Reset(isolate, script);
  item.entry = std::move(entry);
  Enqueue(isolate, std::move(item));
}

void QueueCodeCache(v8::Isolate* isolate, v8::Local<v8::UnboundScript> script,
                    CodeCacheEntry entry) {
  PendingCodeCache item;
  item.script.Reset(isolate, script);
  item.entry = std::move(entry);
  Enqueue(isolate, std::move(item));
}

void QueueCodeCache(v8::Isolate* isolate, v8::Local<v8::Function> function,
                    CodeCacheEntry entry) {
  PendingCodeCache item;
  item.function.Reset(isolate, function);
  item.entry = std::move(entry);
  Enqueue(isolate, std::move(item));
}

void NotifyAppBackgrounded(const std::shared_ptr<RuntimeLiveness>& liveness) {
  if (liveness == nullptr) {
    return;
  }
  v8::Isolate* isolate = liveness->isolate();
  liveness->Post([isolate] {
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolateScope(isolate);
    FlushCodeCaches(isolate);
  });
}

void NotifyAppBackgrounded(v8::Isolate* isolate) {
  std::shared_ptr<Loop> loop = platform::LoopFor(isolate);
  if (loop != nullptr) {
    loop->PostInternal([isolate]() { FlushCodeCaches(isolate); });
  }
}

}  // namespace nativescript::common::loader
