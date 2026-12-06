#include "V8Host.h"

#include <libplatform/libplatform.h>

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

#include "FakePlatform.h"
#include "ns/AppFiles.h"
#include "ns/IsolateState.h"
#include "ns/JsError.h"
#include "ns/RuntimeAccess.h"
#include "ns/V8Helpers.h"
#include "ns/loader/FileCompile.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleImport.h"
#include "ns/loader/ModuleRegistry.h"

namespace v8host {

std::atomic<int> failures{0};
std::atomic<bool> mainContextEmpty{false};
std::atomic<int> nativeAddonCalls{0};
std::atomic<int> loopDestroyedOffThread{0};
std::atomic<int> tasksDroppedOffThread{0};

namespace {

std::unique_ptr<v8::Platform> g_platform;
v8::ArrayBuffer::Allocator* g_allocator = nullptr;

HostRuntime* RuntimeOf(v8::Isolate* isolate) {
  return static_cast<HostRuntime*>(isolate->GetData(0));
}

bool DeadlinePassed(const ns::Deadline& deadline) {
  return deadline.has_value() && Clock::now() >= *deadline;
}

v8::MaybeLocal<v8::Module> NoImports(v8::Local<v8::Context>,
                                     v8::Local<v8::String>,
                                     v8::Local<v8::FixedArray>,
                                     v8::Local<v8::Module>) {
  return v8::MaybeLocal<v8::Module>();
}

}  // namespace

void Fail(const char* what, const char* file, int line) {
  failures++;
  std::fprintf(stderr, "FAIL %s (%s:%d)\n", what, file, line);
}

HostLoop::HostLoop(v8::Isolate* isolate)
    : isolate_(isolate), home_(std::this_thread::get_id()) {}

HostLoop::~HostLoop() {
  if (std::this_thread::get_id() != home_) {
    loopDestroyedOffThread++;
  }
}

bool HostLoop::PostInternal(std::function<void()> task) {
  return PostInternalDelayed(std::move(task), 0);
}

bool HostLoop::PostInternalDelayed(std::function<void()> task, double delayMs) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopped_) {
    return false;
  }
  Entry entry;
  entry.fn = std::move(task);
  entry.due = Clock::now() +
              std::chrono::microseconds(static_cast<int64_t>(delayMs * 1000));
  queue_.push_back(std::move(entry));
  cv_.notify_all();
  return true;
}

bool HostLoop::PostV8Task(std::unique_ptr<v8::Task> task, bool nestable,
                          double delaySeconds) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopped_) {
    if (std::this_thread::get_id() != home_) {
      tasksDroppedOffThread++;
    }
    return false;
  }
  Entry entry;
  entry.task = std::move(task);
  entry.nestable = nestable;
  entry.due = Clock::now() + std::chrono::microseconds(
                                 static_cast<int64_t>(delaySeconds * 1e6));
  queue_.push_back(std::move(entry));
  cv_.notify_all();
  return true;
}

void HostLoop::RunNestableV8Tasks() { Drain(true); }

void HostLoop::Turn() { Drain(false); }

void HostLoop::WaitForWork(int ms) {
  std::unique_lock<std::mutex> lock(mutex_);
  cv_.wait_for(lock, std::chrono::milliseconds(ms),
               [this] { return !queue_.empty(); });
}

ns::PumpResult HostLoop::PumpUntil(const ns::Deadline& deadline,
                                   const std::function<bool()>& settled,
                                   ns::PumpMode mode,
                                   const std::function<void(int)>& idle) {
  for (;;) {
    if (TerminationRequested() || isolate_->IsExecutionTerminating() ||
        IsStopped()) {
      return ns::PumpResult::kTerminated;
    }
    if (settled()) {
      return ns::PumpResult::kSettled;
    }
    if (DeadlinePassed(deadline)) {
      return ns::PumpResult::kDeadline;
    }
    if (mode == ns::PumpMode::kNestableOnly) {
      {
        v8::Isolate::SuppressMicrotaskExecutionScope noMicrotasks(isolate_);
        RunNestableV8Tasks();
      }
      if (settled()) {
        continue;
      }
      if (idle) {
        idle(2);
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      continue;
    }
    if (mode == ns::PumpMode::kPlatformWork) {
      Turn();
    } else {
      RunNestableV8Tasks();
    }
    isolate_->PerformMicrotaskCheckpoint();
    if (!settled()) {
      WaitForWork(1);
    }
  }
}

bool HostLoop::IsStopped() {
  std::lock_guard<std::mutex> lock(mutex_);
  return stopped_;
}

bool HostLoop::IsOnHomeThread() const {
  return std::this_thread::get_id() == home_;
}

void HostLoop::Shutdown() {
  std::deque<Entry> dropped;
  std::lock_guard<std::mutex> lock(mutex_);
  stopped_ = true;
  dropped.swap(queue_);
}

void HostLoop::Drain(bool nestableV8Only) {
  size_t budget;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    budget = queue_.size();
  }
  while (budget-- > 0) {
    Entry entry;
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      const auto now = Clock::now();
      for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->due > now ||
            (nestableV8Only && (it->task == nullptr || !it->nestable))) {
          continue;
        }
        entry = std::move(*it);
        queue_.erase(it);
        found = true;
        break;
      }
    }
    if (!found) {
      break;
    }
    v8::Locker locker(isolate_);
    v8::Isolate::Scope isolateScope(isolate_);
    v8::HandleScope handleScope(isolate_);
    v8::Local<v8::Context> context = context_ != nullptr
                                         ? context_->Get(isolate_)
                                         : v8::Local<v8::Context>();
    if (!context.IsEmpty()) {
      v8::Context::Scope contextScope(context);
      Run(entry);
    } else {
      Run(entry);
    }
  }
  // V8's own foreground tasks, where a background compile's GC request
  // waits. A stopped loop runs none.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) {
      return;
    }
  }
  v8::Locker locker(isolate_);
  v8::Isolate::Scope isolateScope(isolate_);
  while (v8::platform::PumpMessageLoop(g_platform.get(), isolate_)) {
  }
}

void HostLoop::Run(Entry& entry) {
  if (entry.task != nullptr) {
    entry.task->Run();
  } else {
    entry.fn();
  }
  isolate_->PerformMicrotaskCheckpoint();
}

void InitializeV8(const std::string& flags) {
  v8::V8::SetFlagsFromString(flags.c_str());
  g_platform = v8::platform::NewDefaultPlatform();
  v8::V8::InitializePlatform(g_platform.get());
  v8::V8::Initialize();
  g_allocator = v8::ArrayBuffer::Allocator::NewDefaultAllocator();
}

v8::Platform* Platform() { return g_platform.get(); }

std::unique_ptr<HostRuntime> NewRuntime() {
  auto rt = std::make_unique<HostRuntime>();
  v8::Isolate::CreateParams params;
  params.array_buffer_allocator = g_allocator;
  rt->isolate = v8::Isolate::New(params);
  rt->isolate->SetData(0, rt.get());
  v8::Locker locker(rt->isolate);
  v8::Isolate::Scope isolateScope(rt->isolate);
  v8::HandleScope handleScope(rt->isolate);
  rt->context.Reset(rt->isolate, v8::Context::New(rt->isolate));
  rt->loop = std::make_shared<HostLoop>(rt->isolate);
  rt->loop->SetContext(&rt->context);
  ns::loader::InstallHostCallbacks(rt->isolate);
  ns::loader::InstallLoader(rt->isolate, ns::platform::LoaderSnapshot());
  return rt;
}

void DestroyRuntime(std::unique_ptr<HostRuntime> rt) {
  {
    v8::Locker locker(rt->isolate);
    v8::Isolate::Scope isolateScope(rt->isolate);
    if (std::getenv("HOST_SHUTDOWN_FIRST") != nullptr) {
      rt->loop->Shutdown();
    }
    ns::loader::Quiesce(rt->isolate);
    rt->loop->Shutdown();
    rt->loop->SetContext(nullptr);
    rt->bag.Close();
    rt->bagClosed = true;
    rt->context.Reset();
    std::weak_ptr<HostLoop> weak = rt->loop;
    rt->loop.reset();
    V8HOST_CHECK(weak.expired(), "the runtime held the loop's last reference");
  }
  rt->isolate->SetData(0, nullptr);
  rt->isolate->Dispose();
}

int Finish() {
  V8HOST_CHECK(loopDestroyedOffThread.load() == 0,
               "a loop was destroyed off its home thread");
  if (failures.load() > 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures.load());
    return 1;
  }
  std::printf("passed\n");
  return 0;
}

}  // namespace v8host

namespace nativescript::common::platform {

IsolateStateBag* StateBag(v8::Isolate* isolate) {
  v8host::HostRuntime* rt = v8host::RuntimeOf(isolate);
  return rt != nullptr && !rt->bagClosed ? &rt->bag : nullptr;
}

v8::Local<v8::Context> MainContext(v8::Isolate* isolate) {
  v8host::HostRuntime* rt = v8host::RuntimeOf(isolate);
  if (rt == nullptr || v8host::mainContextEmpty.load()) {
    return v8::Local<v8::Context>();
  }
  return rt->context.Get(isolate);
}

std::shared_ptr<Loop> LoopFor(v8::Isolate* isolate) {
  v8host::HostRuntime* rt = v8host::RuntimeOf(isolate);
  return rt != nullptr ? rt->loop : nullptr;
}

// A Node-API name "host-addon", and any path with a ".node" extension: an
// addon whose exports record the request and the module object it got.
// "host-addon-fails" and "fails.node" throw; "host-addon-silent" fails
// without an exception.
std::optional<v8::MaybeLocal<v8::Value>> RequireNativeAddon(
    v8::Local<v8::Context> context, const std::string& request,
    v8::Local<v8::Object> module) {
  v8host::nativeAddonCalls++;
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (request == "host-addon-silent") {
    return v8::MaybeLocal<v8::Value>();
  }
  const bool named = request == "host-addon" || request == "host-addon-fails";
  const bool path = request.size() > 5 &&
                    request.compare(request.size() - 5, 5, ".node") == 0;
  if (!named && !path) {
    return std::nullopt;
  }
  if (request == "host-addon-fails" ||
      request.find("fails.node") != std::string::npos) {
    isolate->ThrowException(
        v8::Exception::Error(ToV8String(isolate, "addon boom: " + request)));
    return v8::MaybeLocal<v8::Value>();
  }
  v8::Local<v8::Object> exports = v8::Object::New(isolate);
  static_cast<void>(exports->CreateDataProperty(
      context, ToV8String(isolate, "request"), ToV8String(isolate, request)));
  static_cast<void>(exports->CreateDataProperty(
      context, ToV8String(isolate, "module"),
      module.IsEmpty() ? v8::Local<v8::Value>(v8::Null(isolate))
                       : v8::Local<v8::Value>(module)));
  return v8::MaybeLocal<v8::Value>(exports);
}

// One builtin, ns:test, exporting `builtin` and a frozen default holding it.
v8::MaybeLocal<v8::Module> BuiltinModule(v8::Local<v8::Context> context,
                                         const std::string& specifier) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  if (specifier != "ns:test") {
    isolate->ThrowException(v8::Exception::Error(
        ToV8String(isolate, "No such built-in module: " + specifier)));
    return v8::MaybeLocal<v8::Module>();
  }
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::Module> existing =
      loader::FindRegisteredModule(isolate, specifier);
  if (!existing.IsEmpty()) {
    return scope.Escape(existing);
  }
  v8::ScriptOrigin origin(ToV8String(isolate, specifier), 0, 0, false, -1,
                          v8::Local<v8::Value>(), false, false, true);
  v8::ScriptCompiler::Source source(
      ToV8String(isolate,
                 "export const builtin = 42;"
                 " export default Object.freeze({ builtin });"),
      origin);
  v8::Local<v8::Module> module;
  v8::Local<v8::Value> evaluation;
  if (!v8::ScriptCompiler::CompileModule(isolate, &source).ToLocal(&module) ||
      !module->InstantiateModule(context, v8host::NoImports).FromMaybe(false) ||
      !module->Evaluate(context).ToLocal(&evaluation)) {
    return v8::MaybeLocal<v8::Module>();
  }
  loader::SetRegisteredModule(isolate, specifier, module);
  return scope.Escape(module);
}

}  // namespace nativescript::common::platform
