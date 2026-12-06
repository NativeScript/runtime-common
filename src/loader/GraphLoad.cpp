#include "ns/loader/GraphLoad.h"

#include <v8-external-memory-accounter.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <unordered_set>
#include <utility>

#include "loader/CompilePool.h"
#include "loader/GraphLoadInternal.h"
#include "loader/LoaderStateInternal.h"
#include "ns/AppFiles.h"
#include "ns/Deadline.h"
#include "ns/JsError.h"
#include "ns/Loop.h"
#include "ns/Platform.h"
#include "ns/RuntimeAccess.h"
#include "ns/Trace.h"
#include "ns/V8Flags.h"
#include "ns/V8Helpers.h"
#include "ns/loader/CodeCacheQueue.h"
#include "ns/loader/FileCompile.h"
#include "ns/loader/LoaderState.h"
#include "ns/loader/ModuleIdentity.h"
#include "ns/loader/ModuleRegistry.h"

// Threads and handoffs. Every arrow names who owns what across it and how
// loader::Quiesce cancels it.
//
// 1. Transport -> isolate: an HTTP fetch completion. The transport thread
//    holds the walk, the ticket and the token; none owns V8 state. It posts
//    through the token, which refuses once closed and drops a task it ran
//    after closing.
// 2. Transport -> pool: a large HTTP body. Enter() before the pool post,
//    Leave() after the job released everything; the ticket's raw pointers
//    into GraphLoaderState are used only in between. Quiesce discards queued
//    jobs and waits for running ones before destroying the V8 tasks.
// 3. Pool -> isolate: the stream or file completion, posted through the token
//    from inside the section, so the loop cannot have been released yet.
// 4. Isolate -> pool: a file job, under the same section rule as 2.
// 5. Parked walks: isolate -> isolate through the token, when the outermost
//    SyncModuleLoadScope closes.
//
// Quiesce first stops the walks on the isolate's thread (contexts reset, jobs
// superseded, parked walks dropped), and only then closes the token. So a
// task the token refuses, wherever it is destroyed, never holds the last
// reference to anything with a V8 handle.
namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;
using Clock = std::chrono::steady_clock;

// Smaller bodies compile on the isolate's thread: for them the hop to the
// pool costs more than the compile it moves.
constexpr size_t kOffThreadCompileThresholdBytes = 32 * 1024;
// A file with a fresh code cache moves off the isolate's thread only from
// this size: deserializing costs about 1 to 2.5 ms per MB there, so below it
// the hop costs the walk more latency than the isolate's thread saves.
constexpr size_t kOffThreadCacheConsumeThresholdBytes = 256 * 1024;
constexpr double kDefaultPumpedTimeoutSeconds = 60.0;
// How long Quiesce waits for background compiles once the loop that would
// serve their GC requests has stopped.
constexpr std::chrono::seconds kUnservedDrainLimit{10};
constexpr std::chrono::milliseconds kUnservedCollectionInterval{100};

std::atomic<int> g_walksRunning{0};

struct Counters {
  std::atomic<uint64_t> finalized{0};
  std::atomic<uint64_t> discarded{0};
  std::atomic<uint64_t> fellBack{0};
  std::atomic<int64_t> running{0};
  std::atomic<uint64_t> teardownWaits{0};
};
Counters g_counters;

}  // namespace

// Thread discipline: everything but the constant fields is read and written
// on the isolate's thread only. The walk owns no V8 state (its context is in
// GraphLoaderState::walkContexts), so its last reference may drop anywhere.
struct AsyncGraphLoad {
  v8::Isolate* isolate = nullptr;
  uint64_t seq = 0;
  std::string rootKey;
  std::unordered_set<std::string> visited;
  int pendingFetches = 0;
  // Part of pendingFetches.
  int pendingHttpFetches = 0;
  bool failed = false;
  bool completed = false;
  // Set by Quiesce.
  bool killed = false;
  std::string failureMessage;
  size_t fetchedCount = 0;
  size_t compiledCount = 0;
  Clock::time_point start;
  http::ModuleFetchDeadline fetchDeadline;
  GraphLoadCompletion onComplete;
  // Counted in g_walksRunning, from its start until it completes or is
  // killed (or, for a runtime that never quiesced, is freed).
  bool running = false;

  ~AsyncGraphLoad() {
    if (running) {
      g_walksRunning.fetch_sub(1, std::memory_order_acq_rel);
    }
  }
};

namespace {

bool IsAscii(const std::string& bytes) {
  const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
  const size_t n = bytes.size();
  size_t i = 0;
  for (; i + sizeof(uint64_t) <= n; i += sizeof(uint64_t)) {
    uint64_t word;
    std::memcpy(&word, p + i, sizeof(word));
    if ((word & 0x8080808080808080ull) != 0) {
      return false;
    }
  }
  for (; i < n; i++) {
    if ((p[i] & 0x80) != 0) {
      return false;
    }
  }
  return true;
}

// A V8 stream skips a leading UTF-8 BOM that the full source string keeps,
// which would shift every position the finalized module reports.
bool StartsWithBom(const std::string& body) {
  return body.size() >= 3 && body.compare(0, 3, "\xEF\xBB\xBF") == 0;
}

bool EndsWith(const std::string& s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

double MsSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

// "message (line L:C)" for a caught exception, or empty.
std::string DescribeCaughtError(v8::Isolate* isolate,
                                v8::Local<v8::Context> context,
                                const v8::TryCatch& tc) {
  if (!tc.HasCaught()) {
    return std::string();
  }
  v8::Local<v8::Message> message = tc.Message();
  if (message.IsEmpty()) {
    return std::string();
  }
  std::string described = ToString(isolate, message->Get());
  const int line = message->GetLineNumber(context).FromMaybe(0);
  if (line > 0) {
    described += " (line " + std::to_string(line) + ":" +
                 std::to_string(message->GetStartColumn()) + ")";
  }
  return described;
}

// A pure-ASCII module body the isolate keeps as an external one-byte string:
// Latin-1 matches the UTF-8 bytes a stream parsed only below 0x80. The bytes
// live outside the V8 heap, so they are charged as external memory for as
// long as the string holds them.
class OwnedAsciiSource : public v8::String::ExternalOneByteStringResource {
 public:
  explicit OwnedAsciiSource(std::string body) : body_(std::move(body)) {}
  const char* data() const override { return body_.data(); }
  size_t length() const override { return body_.size(); }

  // Isolate thread, with the string held by a handle: the increase can run a
  // collection before it returns.
  void Charge(v8::Isolate* isolate) {
    accounter_.Increase(isolate, body_.size());
    charged_ = true;
  }

  // V8 calls it right before Dispose(), possibly on a GC thread or during
  // heap teardown; the decrease is a single atomic update.
  void Unaccount(v8::Isolate* isolate) override {
    if (charged_) {
      accounter_.Decrease(isolate, body_.size());
      charged_ = false;
    }
  }

 private:
  std::string body_;
  v8::ExternalMemoryAccounter accounter_;
  bool charged_ = false;
};

v8::MaybeLocal<v8::String> SourceString(v8::Isolate* isolate, std::string body,
                                        bool ascii) {
  if (body.size() > static_cast<size_t>(v8::String::kMaxLength)) {
    return v8::MaybeLocal<v8::String>();
  }
  if (ascii) {
    auto* resource = new OwnedAsciiSource(std::move(body));
    v8::Local<v8::String> text;
    if (!v8::String::NewExternalOneByte(isolate, resource).ToLocal(&text)) {
      delete resource;
      return v8::MaybeLocal<v8::String>();
    }
    resource->Charge(isolate);
    return text;
  }
  return v8::String::NewFromUtf8(isolate, body.data(),
                                 v8::NewStringType::kNormal,
                                 static_cast<int>(body.size()));
}

v8::ScriptOrigin ModuleScriptOrigin(v8::Local<v8::String> name) {
  return v8::ScriptOrigin(name, 0, 0, false, -1, v8::Local<v8::Value>(), false,
                          false, /*is_module=*/true);
}

void ReadCompileOptions(GraphLoaderState& graph, v8::Isolate* isolate) {
  if (graph.compileOptionsRead) {
    return;
  }
  const std::string& flags = LoaderConfigFor(isolate).v8Flags;
  // Streaming follows --lazy-streaming, not --lazy, so --no-lazy has to be
  // passed to it explicitly.
  graph.eagerCompile = V8FlagsDisableLazyCompile(flags);
  graph.compileStackBytes = BackgroundCompileStackBytes(flags);
  graph.compileOptionsRead = true;
}

v8::ScriptCompiler::CompileOptions StreamOptions(const GraphLoaderState& g) {
  return g.eagerCompile ? v8::ScriptCompiler::kEagerCompile
                        : v8::ScriptCompiler::kNoCompileOptions;
}

std::string HttpKey(v8::Isolate* isolate, const std::string& url) {
  return http::CanonicalizeNormalizedHttpUrlKey(
      url, CanonicalizationConfigFor(isolate));
}

// A registered module that is not errored; empty otherwise.
v8::Local<v8::Module> LiveRegistered(v8::Isolate* isolate,
                                     const std::string& key) {
  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty() && existing->GetStatus() != v8::Module::kErrored) {
    return existing;
  }
  return v8::Local<v8::Module>();
}

// Compiles an HTTP module body and registers it under `key`, never
// instantiating it. With `streamed`, finalizes that compile, which ran on
// exactly `body`. A registered key is returned as it is, without compiling.
// On failure V8's exception is left pending for the caller's TryCatch.
v8::MaybeLocal<v8::Module> CompileHttpModule(v8::Isolate* isolate,
                                             v8::Local<v8::Context> context,
                                             const std::string& key,
                                             std::string body, bool ascii,
                                             StreamedModuleCompile* streamed) {
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    if (streamed != nullptr) {
      g_counters.discarded.fetch_add(1, std::memory_order_relaxed);
    }
    return scope.Escape(existing);
  }
  v8::Local<v8::String> name;
  v8::Local<v8::String> text;
  if (!v8::String::NewFromUtf8(isolate, key.data(), v8::NewStringType::kNormal,
                               static_cast<int>(key.size()))
           .ToLocal(&name) ||
      !SourceString(isolate, std::move(body), ascii).ToLocal(&text)) {
    isolate->ThrowException(v8::Exception::RangeError(
        ToV8String(isolate, "Module too large: " + key)));
    return v8::MaybeLocal<v8::Module>();
  }
  v8::ScriptOrigin origin = ModuleScriptOrigin(name);
  v8::Local<v8::Module> mod;
  bool compiled;
  if (streamed != nullptr) {
    g_counters.finalized.fetch_add(1, std::memory_order_relaxed);
    compiled = v8::ScriptCompiler::CompileModule(
                   context, streamed->source.get(), text, origin)
                   .ToLocal(&mod);
  } else {
    v8::ScriptCompiler::Source source(text, origin);
    compiled =
        v8::ScriptCompiler::CompileModule(isolate, &source).ToLocal(&mod);
  }
  if (!compiled) {
    return v8::MaybeLocal<v8::Module>();
  }
  SetRegisteredModule(isolate, key, mod);
  return scope.Escape(mod);
}

// ── Streamed HTTP compiles ───────────────────────────────────────────────────

// Isolate thread, when the fetch is issued. Null when V8 declines to stream;
// otherwise the compile waits in the state, its stream empty until the
// transport feeds it.
std::shared_ptr<StreamTicket> BeginStreamedCompile(v8::Isolate* isolate,
                                                   GraphLoaderState& graph) {
  ReadCompileOptions(graph, isolate);
  auto compile = std::make_unique<StreamedModuleCompile>();
  auto stream = std::make_unique<BodySourceStream>();
  compile->stream = stream.get();
  compile->source = std::make_unique<v8::ScriptCompiler::StreamedSource>(
      std::move(stream), v8::ScriptCompiler::StreamedSource::UTF8);
  compile->task.reset(v8::ScriptCompiler::StartStreaming(
      isolate, compile->source.get(), v8::ScriptType::kModule,
      StreamOptions(graph)));
  if (compile->task == nullptr) {
    return nullptr;
  }
  auto ticket = std::make_shared<StreamTicket>();
  ticket->id = graph.nextStreamedCompileId++;
  ticket->stackBytes = graph.compileStackBytes;
  ticket->stream = compile->stream;
  ticket->task = compile->task.get();
  graph.streamedCompiles.emplace(ticket->id, std::move(compile));
  return ticket;
}

// Isolate thread: the ticket's compile, now the caller's.
std::unique_ptr<StreamedModuleCompile> TakeStreamedCompile(
    GraphLoaderState& graph, const StreamTicket* ticket) {
  if (ticket == nullptr) {
    return nullptr;
  }
  auto it = graph.streamedCompiles.find(ticket->id);
  if (it == graph.streamedCompiles.end()) {
    return nullptr;
  }
  std::unique_ptr<StreamedModuleCompile> compile = std::move(it->second);
  graph.streamedCompiles.erase(it);
  return compile;
}

bool IsStreamableBody(const http::ModuleFetchResult& result) {
  return result.ok && result.kind == http::ModuleResponseKind::kJavaScript &&
         result.body.size() >= kOffThreadCompileThresholdBytes &&
         !StartsWithBom(result.body);
}

// Transport thread. Runs the ticket's compile on the pool, which then posts
// `completion`. False, having run nothing, when the body is not to be
// streamed; the caller then posts `completion` itself.
bool DispatchStreamedCompile(
    const std::shared_ptr<RuntimeLiveness>& liveness,
    const std::shared_ptr<StreamTicket>& ticket,
    const std::shared_ptr<http::ModuleFetchResult>& result,
    const std::function<void()>& completion) {
  if (!IsStreamableBody(*result) || !liveness->Enter()) {
    return false;
  }
  const bool posted = CompilePool::Shared().Post(
      liveness.get(), ticket->stackBytes,
      [liveness = liveness, ticket = ticket, result = result,
       completion = completion](bool run) mutable {
        if (run && liveness->IsAlive()) {
          const std::string& body = result->body;
          std::unique_ptr<uint8_t[]> chunk(new uint8_t[body.size()]);
          std::memcpy(chunk.get(), body.data(), body.size());
          ticket->ascii = IsAscii(body);
          ticket->stream->Feed(std::move(chunk), body.size());
          g_counters.running.fetch_add(1, std::memory_order_relaxed);
          ticket->task->Run();
          g_counters.running.fetch_sub(1, std::memory_order_relaxed);
          ticket->ran = true;
          liveness->Post(std::move(completion));
        }
        completion = nullptr;
        ticket.reset();
        result.reset();
        const std::shared_ptr<RuntimeLiveness> token = std::move(liveness);
        token->Leave();
      });
  if (!posted) {
    liveness->Leave();
    return false;
  }
  return true;
}

// ── File jobs ────────────────────────────────────────────────────────────────

// Pool thread, inside the section. Reads the file, then consumes the code
// cache or runs the streamed compile. Leaves `ran` false when neither
// happened, and the isolate's thread then compiles `body` itself.
void RunFileModuleJob(FileModuleJob& job) {
  job.readOk = platform::ReadFile(job.path, job.body);
  if (!job.readOk) {
    return;
  }
  job.ascii = IsAscii(job.body);
  FileModuleCompile& compile = *job.compile;
  if (job.mode == FileModuleJob::Mode::kConsume) {
    job.cacheMatchesBody = SourceUnchanged(job.path, job.cache->source);
    if (!job.cacheMatchesBody) {
      return;
    }
    std::optional<CodeCacheBytes> bytes = LoadCodeCache(*job.cache);
    if (!bytes) {
      return;
    }
    // The isolate is used only to find its heap; the task runs here.
    compile.consumeTask.reset(
        v8::ScriptCompiler::StartConsumingCodeCacheOnBackground(
            job.liveness->isolate(), ToCachedData(std::move(*bytes))));
    if (compile.consumeTask != nullptr) {
      compile.consumeTask->Run();
      job.ran = true;
    }
    return;
  }
  if (compile.streamTask == nullptr || StartsWithBom(job.body)) {
    return;
  }
  std::unique_ptr<uint8_t[]> chunk(new uint8_t[job.body.size()]);
  std::memcpy(chunk.get(), job.body.data(), job.body.size());
  compile.stream->Feed(std::move(chunk), job.body.size());
  compile.streamTask->Run();
  job.ran = true;
}

void OnFileModuleJobCompleted(const std::shared_ptr<FileModuleJob>& job);

// Whether a walk on the calling thread may wait for a file job. Without a
// loop the completion could not be delivered, and off the home thread
// (multithreaded JavaScript) a synchronous wait would hold the Locker the
// loop needs to deliver it.
bool CanWaitForFileJobs(v8::Isolate* isolate) {
  const std::shared_ptr<RuntimeLiveness> liveness = LivenessFor(isolate);
  if (liveness == nullptr) {
    return false;
  }
  std::shared_ptr<Loop> loop = liveness->LockLoop();
  return loop != nullptr && loop->IsOnHomeThread();
}

// Isolate thread. Starts loading the file `resolution` names on the pool and
// records the job under its key, or returns null when the file is to be
// compiled inline: not .mjs (a .js file needs CompileFileModule's
// detection), too small to be worth the hop, or the pool refused it. Callers
// check CanWaitForFileJobs.
std::shared_ptr<FileModuleJob> DispatchFileModuleJob(
    v8::Isolate* isolate, GraphLoaderState& graph,
    const ModuleResolution& resolution) {
  const std::string& path = resolution.path;
  if (!EndsWith(path, ".mjs")) {
    return nullptr;
  }
  const std::optional<FileInfo> info = platform::Stat(path);
  if (!info || !info->isFile || info->size < kOffThreadCompileThresholdBytes) {
    return nullptr;
  }
  std::optional<CodeCacheEntry> cache = CodeCacheEntryFor(
      path, CodeCacheKind::kEsModule, *info, LoaderConfigFor(isolate));
  const bool freshCache = cache && HasFreshCodeCache(*cache);
  if (freshCache && info->size < kOffThreadCacheConsumeThresholdBytes) {
    return nullptr;
  }
  ReadCompileOptions(graph, isolate);

  auto job = std::make_shared<FileModuleJob>();
  job->liveness = LivenessFor(isolate);
  job->signal = graph.fileJobSignal;
  job->path = path;
  job->key = resolution.key;
  job->query = resolution.query;
  job->cache = std::move(cache);

  auto compile = std::make_unique<FileModuleCompile>();
  if (freshCache) {
    job->mode = FileModuleJob::Mode::kConsume;
  } else {
    auto stream = std::make_unique<BodySourceStream>();
    compile->stream = stream.get();
    compile->source = std::make_unique<v8::ScriptCompiler::StreamedSource>(
        std::move(stream), v8::ScriptCompiler::StreamedSource::UTF8);
    // Null when V8 declines to stream; the read still moves off-thread.
    compile->streamTask.reset(v8::ScriptCompiler::StartStreaming(
        isolate, compile->source.get(), v8::ScriptType::kModule,
        StreamOptions(graph)));
  }
  job->compile = compile.get();

  if (!job->liveness->Enter()) {
    return nullptr;
  }
  job->id = graph.nextFileJobId++;
  graph.fileCompiles.emplace(job->id, std::move(compile));
  const bool posted = CompilePool::Shared().Post(
      job->liveness.get(), graph.compileStackBytes, [job](bool run) mutable {
        const std::shared_ptr<RuntimeLiveness> liveness = job->liveness;
        {
          const std::shared_ptr<FileModuleJob> ref = std::move(job);
          if (run && liveness->IsAlive()) {
            RunFileModuleJob(*ref);
            ref->ready.store(true, std::memory_order_release);
            liveness->Post([ref] { OnFileModuleJobCompleted(ref); });
            ref->signal->Notify();
          }
        }
        liveness->Leave();
      });
  if (!posted) {
    graph.fileCompiles.erase(job->id);
    job->liveness->Leave();
    return nullptr;
  }
  graph.fileJobs[job->key] = job;
  return job;
}

// Isolate thread, isolate and `context` entered; the job has finished on the
// pool (`ready`). Compiles and registers its module unless the key was
// invalidated meanwhile or something else registered it first. A compile
// failure is swallowed, as the inline walk's is: the resolver (or the root's
// own load) compiles again and owns the error. Idempotent.
void FinalizeFileModuleJob(v8::Isolate* isolate, v8::Local<v8::Context> context,
                           ModuleLoaderState& state, FileModuleJob& job) {
  if (job.finalized) {
    return;
  }
  job.finalized = true;
  GraphLoaderState& graph = state.graph;
  std::unique_ptr<FileModuleCompile> compile;
  auto compileIt = graph.fileCompiles.find(job.id);
  if (compileIt != graph.fileCompiles.end()) {
    compile = std::move(compileIt->second);
    graph.fileCompiles.erase(compileIt);
  }
  auto jobIt = graph.fileJobs.find(job.key);
  if (jobIt != graph.fileJobs.end() && jobIt->second.get() == &job) {
    graph.fileJobs.erase(jobIt);
  }
  if (job.superseded || compile == nullptr || !job.readOk ||
      !LiveRegistered(isolate, job.key).IsEmpty()) {
    return;
  }

  v8::HandleScope handleScope(isolate);
  v8::TryCatch tc(isolate);
  const std::string url =
      ModuleOrigin(job.path, job.query, LoaderConfigFor(isolate));
  v8::Local<v8::String> name;
  v8::Local<v8::String> text;
  if (!v8::String::NewFromUtf8(isolate, url.data(), v8::NewStringType::kNormal,
                               static_cast<int>(url.size()))
           .ToLocal(&name) ||
      !SourceString(isolate, std::move(job.body), job.ascii).ToLocal(&text)) {
    return;
  }
  job.body = std::string();
  v8::ScriptOrigin origin = ModuleScriptOrigin(name);

  v8::Local<v8::Module> mod;
  bool compiled = false;
  bool cacheConsumed = false;
  if (job.ran && job.mode == FileModuleJob::Mode::kStream) {
    compiled = v8::ScriptCompiler::CompileModule(context, compile->source.get(),
                                                 text, origin)
                   .ToLocal(&mod);
  } else if (job.ran) {
    // V8 records its verdict in the Source's CachedData, so one is required
    // even though the task carries the bytes. A rejected cache falls back to
    // a full compile inside this call.
    v8::ScriptCompiler::Source source(text, origin,
                                      new v8::ScriptCompiler::CachedData(),
                                      compile->consumeTask.release());
    compiled = v8::ScriptCompiler::CompileModule(
                   isolate, &source, v8::ScriptCompiler::kConsumeCodeCache)
                   .ToLocal(&mod);
    cacheConsumed = compiled && !source.GetCachedData()->rejected;
  } else {
    // A consume that did not run on the pool still uses the fresh cache: a
    // consume is several times cheaper than a compile (DESIGN, Q14).
    std::unique_ptr<v8::ScriptCompiler::CachedData> cached;
    if (job.mode == FileModuleJob::Mode::kConsume && job.cacheMatchesBody) {
      if (std::optional<CodeCacheBytes> bytes = LoadCodeCache(*job.cache)) {
        cached = ToCachedData(std::move(*bytes));
      }
    }
    const bool consume = cached != nullptr;
    // The Source owns the cached data.
    v8::ScriptCompiler::Source source(text, origin, cached.release());
    compiled = v8::ScriptCompiler::CompileModule(
                   isolate, &source,
                   consume ? v8::ScriptCompiler::kConsumeCodeCache
                           : v8::ScriptCompiler::kNoCompileOptions)
                   .ToLocal(&mod);
    cacheConsumed = compiled && consume && !source.GetCachedData()->rejected;
  }
  if (!compiled) {
    NS_TRACE(TraceCategory::kEsm,
             "[graph][file-job-compile-fail] %s %s (left to the resolver)",
             job.path.c_str(),
             DescribeCaughtError(isolate, context, tc).c_str());
    return;
  }
  SetRegisteredModule(isolate, job.key, mod, job.path);
  if (!cacheConsumed && job.cache && !state.closing) {
    QueueCodeCache(isolate, mod->GetUnboundModuleScript(),
                   std::move(*job.cache));
  }
}

// ── The walk ─────────────────────────────────────────────────────────────────

void Enqueue(const std::shared_ptr<AsyncGraphLoad>& load,
             ModuleLoaderState& state, const ModuleResolution& resolution);

// The walk's context; empty once it completed or was killed.
v8::Local<v8::Context> WalkContext(v8::Isolate* isolate,
                                   const GraphLoaderState& graph,
                                   const AsyncGraphLoad& load) {
  auto it = graph.walkContexts.find(load.seq);
  return it != graph.walkContexts.end() ? it->second.Get(isolate)
                                        : v8::Local<v8::Context>();
}

bool ShouldParkWalk(const GraphLoaderState& graph, const AsyncGraphLoad& load) {
  return graph.syncLoadDepth > 0 && load.seq < graph.parkWalksBefore;
}

// Enqueues every edge of `mod` the walk can load. `moduleKey` is the key it is
// registered under, which relative specifiers resolve against.
void WalkModuleRequests(const std::shared_ptr<AsyncGraphLoad>& load,
                        ModuleLoaderState& state, v8::Local<v8::Module> mod,
                        const std::string& moduleKey) {
  v8::Isolate* isolate = load->isolate;
  v8::Local<v8::FixedArray> requests = mod->GetModuleRequests();
  const int length = requests->Length();
  for (int i = 0; i < length; i++) {
    v8::Local<v8::ModuleRequest> request =
        requests->Get(i).As<v8::ModuleRequest>();
    if (request.IsEmpty()) {
      continue;
    }
    v8::String::Utf8Value utf8(isolate, request->GetSpecifier());
    if (*utf8 == nullptr) {
      continue;
    }
    const std::string_view spec(*utf8, static_cast<size_t>(utf8.length()));
    // A specifier holding U+0000 is left for the resolver to refuse.
    if (spec.find('\0') != std::string_view::npos) {
      continue;
    }
    const ModuleResolution resolution =
        ResolveModuleSpecifier(isolate, spec, moduleKey);
    if (resolution.kind == ModuleResolution::Kind::kHttp ||
        resolution.kind == ModuleResolution::Kind::kFile) {
      Enqueue(load, state, resolution);
    }
  }
}

void StopCountingWalk(AsyncGraphLoad& load) {
  if (load.running) {
    load.running = false;
    g_walksRunning.fetch_sub(1, std::memory_order_acq_rel);
  }
}

// Runs onComplete exactly once, when nothing is pending.
void MaybeComplete(const std::shared_ptr<AsyncGraphLoad>& load,
                   GraphLoaderState& graph, v8::Local<v8::Context> context) {
  if (load->completed || load->pendingFetches > 0) {
    return;
  }
  load->completed = true;
  StopCountingWalk(*load);
  graph.walkContexts.erase(load->seq);
  v8::Local<v8::Value> exception;
  auto exceptionIt = graph.rootExceptions.find(load->seq);
  if (exceptionIt != graph.rootExceptions.end()) {
    exception = exceptionIt->second.Get(load->isolate);
    graph.rootExceptions.erase(exceptionIt);
  }
  NS_TRACE(TraceCategory::kEsm,
           "[graph][done] root=%s urls=%zu fetched=%zu compiled=%zu ms=%.1f "
           "ok=%d",
           load->rootKey.c_str(), load->visited.size(), load->fetchedCount,
           load->compiledCount, MsSince(load->start), load->failed ? 0 : 1);
  GraphLoadCompletion onComplete = std::move(load->onComplete);
  load->onComplete = nullptr;
  if (onComplete) {
    // Failures already surface through the caller's own channel.
    v8::TryCatch tc(load->isolate);
    onComplete(!load->failed, load->failureMessage, exception, context);
  }
}

void FailRoot(AsyncGraphLoad& load, std::string message,
              const std::string& detail) {
  load.failed = true;
  load.failureMessage = std::move(message);
  if (!detail.empty()) {
    load.failureMessage += " — " + detail;
  }
}

// A fetch verdict, delivered through the token. Compiles and registers the
// module, then walks its requests.
void OnFetchCompleted(const std::shared_ptr<AsyncGraphLoad>& load,
                      const std::string& url,
                      const std::shared_ptr<http::ModuleFetchResult>& fetched,
                      const std::shared_ptr<StreamTicket>& ticket) {
  v8::Isolate* isolate = load->isolate;
  v8::Locker locker(isolate);
  v8::Isolate::Scope isolateScope(isolate);
  v8::HandleScope handleScope(isolate);
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || load->killed) {
    return;
  }
  GraphLoaderState& graph = state->graph;
  if (ShouldParkWalk(graph, *load)) {
    graph.parkedWalks.emplace_back([load, url, fetched, ticket] {
      OnFetchCompleted(load, url, fetched, ticket);
    });
    return;
  }
  std::unique_ptr<StreamedModuleCompile> streamed =
      TakeStreamedCompile(graph, ticket.get());
  const bool streamedRan = streamed != nullptr && ticket->ran;
  v8::Local<v8::Context> context = WalkContext(isolate, graph, *load);
  if (context.IsEmpty()) {
    return;
  }
  v8::Context::Scope contextScope(context);

  load->pendingFetches--;
  load->pendingHttpFetches--;
  const std::string key = HttpKey(isolate, url);
  const bool isRoot = key == load->rootKey;

  if (!load->failed) {
    if (!fetched->ok) {
      if (isRoot) {
        FailRoot(*load, fetched->failureReason, std::string());
      } else {
        NS_TRACE(TraceCategory::kEsm,
                 "[graph][dep-fetch-fail] %s (left to the resolver)",
                 fetched->failureReason.c_str());
      }
    } else if (fetched->kind == http::ModuleResponseKind::kJson) {
      load->fetchedCount++;
      v8::TryCatch tc(isolate);
      if (CreateJsonModule(isolate, context, std::move(fetched->body), key, url,
                           std::string())
              .IsEmpty()) {
        const std::string reason = DescribeCaughtError(isolate, context, tc);
        if (isRoot) {
          FailRoot(*load, "JSON module failed to compile: " + url, reason);
          if (tc.HasCaught()) {
            graph.rootExceptions[load->seq].Reset(isolate, tc.Exception());
          }
        } else {
          NS_TRACE(TraceCategory::kEsm,
                   "[graph][dep-json-fail] %s %s (left to the resolver)",
                   url.c_str(), reason.c_str());
        }
      } else {
        load->compiledCount++;
      }
    } else {
      load->fetchedCount++;
      if (!streamedRan && IsStreamableBody(*fetched)) {
        g_counters.fellBack.fetch_add(1, std::memory_order_relaxed);
      }
      v8::Local<v8::Module> mod;
      std::string compileError;
      {
        // Consumed here: this task runs on to a microtask checkpoint, and the
        // text belongs in the walk's own failure channel.
        v8::TryCatch tc(isolate);
        if (!CompileHttpModule(isolate, context, key, std::move(fetched->body),
                               streamedRan && ticket->ascii,
                               streamedRan ? streamed.get() : nullptr)
                 .ToLocal(&mod)) {
          compileError = DescribeCaughtError(isolate, context, tc);
        }
        streamed.reset();
      }
      if (mod.IsEmpty()) {
        if (isRoot) {
          FailRoot(*load, "HTTP import compile failed: " + url, compileError);
        } else {
          NS_TRACE(TraceCategory::kEsm,
                   "[graph][dep-compile-fail] %s %s (left to the resolver)",
                   url.c_str(), compileError.c_str());
        }
      } else {
        load->compiledCount++;
        WalkModuleRequests(load, *state, mod, key);
      }
    }
  }

  MaybeComplete(load, graph, context);
  // Promise jobs onComplete queued (waiters, top-level await) run now, as the
  // synchronous loader's pump would run them.
  isolate->PerformMicrotaskCheckpoint();
}

// A file below the off-thread thresholds, or one the pool cannot take: read,
// compile and register it inline, then keep walking. A failure is swallowed:
// the walk only discovers, and the resolver (or the root's own load) owns the
// error for a module that will not compile.
void CompileLocalModule(const std::shared_ptr<AsyncGraphLoad>& load,
                        ModuleLoaderState& state,
                        v8::Local<v8::Context> context,
                        const ModuleResolution& resolution) {
  v8::Isolate* isolate = load->isolate;
  const std::string& path = resolution.path;
  v8::Local<v8::Module> mod;
  {
    v8::TryCatch tc(isolate);
    bool compiled = false;
    try {
      compiled = CompileFileModule(isolate, context, path,
                                   ModuleOrigin(path, resolution.query,
                                                LoaderConfigFor(isolate)))
                     .ToLocal(&mod);
    } catch (JsError& error) {
      NS_TRACE(TraceCategory::kEsm,
               "[graph][local-compile-fail] %s %s (left to the resolver)",
               path.c_str(), error.what());
      return;
    } catch (Terminated&) {
      return;
    }
    if (!compiled) {
      NS_TRACE(TraceCategory::kEsm,
               "[graph][local-compile-fail] %s %s (left to the resolver)",
               path.c_str(), DescribeCaughtError(isolate, context, tc).c_str());
      return;
    }
  }
  SetRegisteredModule(isolate, resolution.key, mod, path);
  load->compiledCount++;
  WalkModuleRequests(load, state, mod, resolution.key);
}

// The file module `key` that `load` waited for has been finalized: continue
// the walk through it.
void ContinueWalkAfterFileJob(const std::shared_ptr<AsyncGraphLoad>& load,
                              const std::string& key) {
  v8::Isolate* isolate = load->isolate;
  v8::Locker locker(isolate);
  v8::Isolate::Scope isolateScope(isolate);
  v8::HandleScope handleScope(isolate);
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || load->killed || load->completed) {
    return;
  }
  v8::Local<v8::Context> context = WalkContext(isolate, state->graph, *load);
  if (context.IsEmpty()) {
    return;
  }
  v8::Context::Scope contextScope(context);
  load->pendingFetches--;
  if (!load->failed) {
    v8::Local<v8::Module> mod = FindRegisteredModule(isolate, key);
    // Anything past kUninstantiated was linked by someone else, its closure
    // already resolved.
    if (!mod.IsEmpty() && mod->GetStatus() == v8::Module::kUninstantiated) {
      load->compiledCount++;
      WalkModuleRequests(load, *state, mod, key);
    }
  }
  MaybeComplete(load, state->graph, context);
}

// Delivered through the token, from the loop or a synchronous wait's pump.
void OnFileModuleJobCompleted(const std::shared_ptr<FileModuleJob>& job) {
  v8::Isolate* isolate = job->liveness->isolate();
  v8::Locker locker(isolate);
  v8::Isolate::Scope isolateScope(isolate);
  v8::HandleScope handleScope(isolate);
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return;
  }
  // Without a main context the result stays with the job, for the resolver's
  // FinalizeFinishedFileModule; the walks still go on in their own contexts.
  v8::Local<v8::Context> context = platform::MainContext(isolate);
  if (!context.IsEmpty()) {
    v8::Context::Scope contextScope(context);
    FinalizeFileModuleJob(isolate, context, *state, *job);
  } else {
    job->delivered = true;
  }
  std::vector<std::shared_ptr<AsyncGraphLoad>> waiters =
      std::move(job->waiters);
  job->waiters.clear();
  for (const std::shared_ptr<AsyncGraphLoad>& load : waiters) {
    if (ShouldParkWalk(state->graph, *load)) {
      state->graph.parkedWalks.emplace_back(
          [load, key = job->key] { ContinueWalkAfterFileJob(load, key); });
      continue;
    }
    ContinueWalkAfterFileJob(load, job->key);
  }
}

// As the outermost SyncModuleLoadScope closes: hands the walks parked inside
// it back to the loop, as nestable tasks like the completions they came from.
void ReleaseParkedWalks(v8::Isolate* isolate, GraphLoaderState& graph) {
  if (graph.parkedWalks.empty()) {
    return;
  }
  std::vector<std::function<void()>> parked = std::move(graph.parkedWalks);
  graph.parkedWalks.clear();
  const std::shared_ptr<RuntimeLiveness> liveness = LivenessFor(isolate);
  if (liveness == nullptr) {
    return;
  }
  for (std::function<void()>& walk : parked) {
    liveness->Post([isolate, walk = std::move(walk)] {
      v8::Locker locker(isolate);
      v8::Isolate::Scope isolateScope(isolate);
      ModuleLoaderState* state = LoaderStateFor(isolate);
      if (state == nullptr) {
        return;
      }
      // A scope opened since then started after every parked walk.
      if (state->graph.syncLoadDepth > 0) {
        state->graph.parkedWalks.push_back(walk);
        return;
      }
      walk();
    });
  }
}

// Adds one resolved edge to the walk's frontier.
void Enqueue(const std::shared_ptr<AsyncGraphLoad>& load,
             ModuleLoaderState& state, const ModuleResolution& resolution) {
  v8::Isolate* isolate = load->isolate;
  GraphLoaderState& graph = state.graph;
  const bool isHttp = resolution.kind == ModuleResolution::Kind::kHttp;
  // The key the resolver looks the module up by.
  const std::string key =
      isHttp ? HttpKey(isolate, resolution.url) : resolution.key;
  if (!load->visited.insert(key).second) {
    return;
  }

  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    if (existing->GetStatus() != v8::Module::kErrored) {
      // Compiled but never linked (an earlier partial walk): its own
      // requests may not be registered yet.
      if (existing->GetStatus() == v8::Module::kUninstantiated) {
        WalkModuleRequests(load, state, existing, key);
      }
      return;
    }
    RemoveModuleFromRegistry(isolate, key);
  }

  if (!isHttp) {
    // JSON has no imports to discover, and is parsed, not compiled.
    if (EndsWith(resolution.path, ".json")) {
      return;
    }
    // A job is not waited for off the home thread either: the inline compile
    // registers first, and the job's finalize then defers to it.
    v8::Local<v8::Context> context = WalkContext(isolate, graph, *load);
    std::shared_ptr<FileModuleJob> job;
    auto jobIt = graph.fileJobs.find(key);
    if (jobIt != graph.fileJobs.end() && jobIt->second->delivered) {
      if (!context.IsEmpty()) {
        const std::shared_ptr<FileModuleJob> delivered = jobIt->second;
        FinalizeFileModuleJob(isolate, context, state, *delivered);
        v8::Local<v8::Module> mod = LiveRegistered(isolate, key);
        if (!mod.IsEmpty()) {
          load->compiledCount++;
          WalkModuleRequests(load, state, mod, key);
          return;
        }
      }
    } else if (CanWaitForFileJobs(isolate)) {
      job = jobIt != graph.fileJobs.end()
                ? jobIt->second
                : DispatchFileModuleJob(isolate, graph, resolution);
    }
    if (job != nullptr) {
      load->pendingFetches++;
      job->waiters.push_back(load);
      return;
    }
    if (!context.IsEmpty()) {
      CompileLocalModule(load, state, context, resolution);
    }
    return;
  }

  // Without a loop no completion could be delivered: the resolver fetches it.
  const std::shared_ptr<RuntimeLiveness> liveness = LivenessFor(isolate);
  if (liveness == nullptr) {
    return;
  }
  load->pendingFetches++;
  load->pendingHttpFetches++;
  const std::string url = resolution.url;
  std::shared_ptr<StreamTicket> ticket = BeginStreamedCompile(isolate, graph);
  http::FetchModuleBodyAsync(
      url, load->fetchDeadline,
      [load, url, ticket, liveness](http::ModuleFetchResult result) {
        // Any thread.
        if (!liveness->IsAlive()) {
          return;
        }
        auto fetched =
            std::make_shared<http::ModuleFetchResult>(std::move(result));
        std::function<void()> completion = [load, url, fetched, ticket] {
          OnFetchCompleted(load, url, fetched, ticket);
        };
        if (ticket != nullptr &&
            DispatchStreamedCompile(liveness, ticket, fetched, completion)) {
          return;
        }
        liveness->Post(std::move(completion));
      });
}

// The walk's first edge. A file root that is not a regular file, or an
// http(s) root the URL parser rejects, walks nothing: the caller's own load
// reports why. Takes a FromResolution root's strings.
ModuleResolution ResolutionForRoot(v8::Isolate* isolate,
                                   ModuleGraphRoot& root) {
  ModuleResolution resolution;
  if (root.http) {
    resolution.specifier = root.url;
    std::string url = platform::NormalizeHttpModuleUrl(root.url);
    if (!url.empty()) {
      resolution.kind = ModuleResolution::Kind::kHttp;
      resolution.url = std::move(url);
    }
    return resolution;
  }
  if (!root.key.empty()) {
    // A FromResolution root: the resolver has just found the file, so a
    // second Stat would only repeat it.
    resolution.kind = ModuleResolution::Kind::kFile;
    resolution.specifier = root.path;
    resolution.key = std::move(root.key);
    resolution.path = std::move(root.path);
    resolution.query = std::move(root.query);
    return resolution;
  }
  resolution.specifier = root.path;
  // A FilePath root is a native caller's spelling: canonicalized here, so the
  // file is read, cached and reported under the path the resolver gives it.
  std::string path = CanonicalFilePath(root.path, LoaderConfigFor(isolate));
  const std::optional<FileInfo> info = platform::Stat(path);
  if (info && info->isFile) {
    resolution.kind = ModuleResolution::Kind::kFile;
    resolution.key = path;
    resolution.path = std::move(path);
    resolution.query = root.query;
  }
  return resolution;
}

std::shared_ptr<AsyncGraphLoad> BeginModuleGraphLoad(
    v8::Isolate* isolate, v8::Local<v8::Context> context, ModuleGraphRoot root,
    http::ModuleFetchDeadline fetchDeadline, GraphLoadCompletion onComplete) {
  v8::HandleScope handleScope(isolate);
  auto load = std::make_shared<AsyncGraphLoad>();
  load->isolate = isolate;
  load->start = Clock::now();
  load->fetchDeadline = fetchDeadline;
  load->onComplete = std::move(onComplete);
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || state->closing) {
    load->completed = true;
    return load;
  }
  GraphLoaderState& graph = state->graph;
  if (graph.liveness == nullptr) {
    LivenessFor(isolate);
  }
  load->running = true;
  g_walksRunning.fetch_add(1, std::memory_order_acq_rel);
  load->seq = graph.nextWalkSeq++;
  const ModuleResolution rootResolution = ResolutionForRoot(isolate, root);
  if (rootResolution.kind == ModuleResolution::Kind::kHttp) {
    load->rootKey = HttpKey(isolate, rootResolution.url);
  } else if (root.http) {
    load->rootKey = RegistryKeyFor(isolate, root.url);
  } else {
    load->rootKey = rootResolution.kind == ModuleResolution::Kind::kFile
                        ? rootResolution.key
                        : root.key;
  }
  graph.walkContexts[load->seq].Reset(isolate, context);
  graph.loads.erase(
      std::remove_if(graph.loads.begin(), graph.loads.end(),
                     [](const std::weak_ptr<AsyncGraphLoad>& weak) {
                       return weak.expired();
                     }),
      graph.loads.end());
  graph.loads.push_back(load);

  NS_TRACE(TraceCategory::kEsm, "[graph][start] root=%s key=%s",
           rootResolution.specifier.c_str(), load->rootKey.c_str());
  if (rootResolution.kind != ModuleResolution::Kind::kUnresolved) {
    Enqueue(load, *state, rootResolution);
  }
  // A graph of small local files has nothing left pending here.
  MaybeComplete(load, graph, context);
  return load;
}

}  // namespace

ModuleGraphRoot ModuleGraphRoot::FilePath(const std::string& path) {
  ModuleGraphRoot root;
  root.path = path;
  return root;
}

ModuleGraphRoot ModuleGraphRoot::HttpUrl(const std::string& url) {
  ModuleGraphRoot root;
  root.http = true;
  root.url = url;
  return root;
}

ModuleGraphRoot ModuleGraphRoot::FromResolution(
    const ModuleResolution& resolution) {
  ModuleGraphRoot root;
  if (resolution.kind == ModuleResolution::Kind::kHttp) {
    root.http = true;
    root.url = resolution.url;
  } else if (resolution.kind == ModuleResolution::Kind::kFile) {
    root.path = resolution.path;
    root.key = resolution.key;
    root.query = resolution.query;
  }
  return root;
}

void StartModuleGraphLoad(v8::Isolate* isolate, v8::Local<v8::Context> context,
                          ModuleGraphRoot root,
                          http::ModuleFetchDeadline fetchDeadline,
                          GraphLoadCompletion onComplete) {
  BeginModuleGraphLoad(isolate, context, std::move(root), fetchDeadline,
                       std::move(onComplete));
}

SyncModuleLoadScope::SyncModuleLoadScope(v8::Isolate* isolate)
    : isolate_(isolate) {
  if (ModuleLoaderState* state = LoaderStateFor(isolate)) {
    if (state->graph.syncLoadDepth++ == 0) {
      state->graph.parkWalksBefore = state->graph.nextWalkSeq;
    }
  }
}

SyncModuleLoadScope::~SyncModuleLoadScope() {
  ModuleLoaderState* state = LoaderStateFor(isolate_);
  if (state != nullptr && --state->graph.syncLoadDepth == 0) {
    ReleaseParkedWalks(isolate_, state->graph);
  }
}

bool RunModuleGraphLoadPumped(v8::Isolate* isolate,
                              v8::Local<v8::Context> context,
                              const ModuleGraphRoot& root,
                              double timeoutSeconds) {
  if (timeoutSeconds <= 0.0) {
    timeoutSeconds = kDefaultPumpedTimeoutSeconds;
  }
  // One deadline for the wait and for every fetch the walk issues, taken
  // before the walk starts: local modules compile inline inside it.
  const Deadline deadline = DeadlineAfterSeconds(timeoutSeconds);
  auto done = std::make_shared<bool>(false);
  SyncModuleLoadScope syncLoad(isolate);
  const std::shared_ptr<AsyncGraphLoad> load = BeginModuleGraphLoad(
      isolate, context, root, deadline,
      [done](bool, const std::string&, v8::Local<v8::Value>,
             v8::Local<v8::Context>) { *done = true; });
  ModuleLoaderState* state = LoaderStateFor(isolate);
  // A closing loader starts no walk, and its completion never runs.
  if (state == nullptr || state->closing) {
    return *done;
  }
  const std::shared_ptr<RuntimeLiveness> liveness = LivenessFor(isolate);
  if (liveness == nullptr) {
    return *done;
  }
  // The loop the walk's completions are posted to.
  std::shared_ptr<Loop> loop = liveness->LockLoop();
  if (loop == nullptr) {
    return *done;
  }
  // Off the home thread the caller holds the Locker the loop needs, so
  // nothing that is still pending can land during a wait.
  if (!loop->IsOnHomeThread()) {
    return *done && !loop->TerminationRequested() &&
           !isolate->IsExecutionTerminating();
  }
  const std::shared_ptr<FileJobSignal> signal = state->graph.fileJobSignal;
  const char* rootName = root.http ? root.url.c_str() : root.path.c_str();

  // Completions are nestable V8 tasks on the isolate's loop, which the pumps
  // run directly. With an HTTP fetch outstanding the wait takes platform
  // slices, which also run the timers or worker replies a fetch may depend
  // on. While only file loads are outstanding it sleeps on their signal,
  // which keeps timers and promise jobs out of a synchronous require(). A
  // landed file can reveal HTTP edges, so the mode is chosen again each time
  // the other one's condition flips. The first pump runs even when the walk
  // completed inline: termination outranks completion, and success would send
  // the caller on to evaluate on an isolate told to stop.
  for (;;) {
    PumpResult result;
    if (load->pendingHttpFetches > 0) {
      result = loop->PumpUntil(
          deadline, [&] { return *done || load->pendingHttpFetches == 0; },
          PumpMode::kPlatformWork);
    } else {
      // Sampled before each drain, so a completion posted during it ends the
      // next wait at once.
      uint64_t seen = signal->Generation();
      result = loop->PumpUntil(
          deadline, [&] { return *done || load->pendingHttpFetches > 0; },
          PumpMode::kNestableOnly,
          [&](int waitMs) {
            signal->WaitForChange(seen, std::chrono::milliseconds(waitMs));
            seen = signal->Generation();
          });
    }
    if (result == PumpResult::kTerminated) {
      NS_TRACE(TraceCategory::kEsm, "[graph][pumped][terminated] root=%s",
               rootName);
      return false;
    }
    if (result == PumpResult::kDeadline || *done) {
      break;
    }
  }
  if (!*done) {
    NS_TRACE(TraceCategory::kEsm,
             "[graph][pumped][timeout] root=%s after %.1fs (the synchronous "
             "loader takes over)",
             rootName, timeoutSeconds);
  }
  return *done;
}

bool HasPendingGraphWork() {
  return g_walksRunning.load(std::memory_order_acquire) > 0;
}

bool HasPendingGraphWork(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return false;
  }
  for (const std::weak_ptr<AsyncGraphLoad>& weak : state->graph.loads) {
    const std::shared_ptr<AsyncGraphLoad> load = weak.lock();
    if (load != nullptr && load->running) {
      return true;
    }
  }
  return false;
}

v8::MaybeLocal<v8::Module> LoadHttpModuleForUrl(v8::Isolate* isolate,
                                                v8::Local<v8::Context> context,
                                                const std::string& url) {
  if (LoaderStateFor(isolate) == nullptr) {
    return v8::MaybeLocal<v8::Module>();
  }
  v8::EscapableHandleScope scope(isolate);
  const std::string key = HttpKey(isolate, url);
  NS_TRACE(TraceCategory::kEsm, "[http-esm][load][begin] request=%s key=%s",
           url.c_str(), key.c_str());
  v8::Local<v8::Module> existing = FindRegisteredModule(isolate, key);
  if (!existing.IsEmpty()) {
    if (existing->GetStatus() != v8::Module::kErrored) {
      return scope.Escape(existing);
    }
    RemoveModuleFromRegistry(isolate, key);
  }

  // The walk did not discover this URL, so the module is about to be fetched
  // with the thread blocked for a whole round trip. That is a bug, not a mode,
  // so it is logged in every build.
  Logf(
      "NativeScript: module graph walk missed %s — falling back to a blocking "
      "synchronous fetch. This should not happen; please report it.",
      url.c_str());

  http::ModuleFetchResult fetched;
  if (!http::HttpFetchModule(url, fetched)) {
    // The reason names the URL and the cause; a resolve callback that returns
    // empty must leave an exception.
    isolate->ThrowException(
        v8::Exception::Error(ToV8String(isolate, fetched.failureReason)));
    return v8::MaybeLocal<v8::Module>();
  }
  if (fetched.kind == http::ModuleResponseKind::kJson) {
    v8::Local<v8::Module> json;
    if (!CreateJsonModule(isolate, context, std::move(fetched.body), key, url,
                          std::string())
             .ToLocal(&json)) {
      return v8::MaybeLocal<v8::Module>();
    }
    return scope.Escape(json);
  }
  v8::TryCatch tc(isolate);
  v8::Local<v8::Module> mod;
  if (!CompileHttpModule(isolate, context, key, std::move(fetched.body),
                         /*ascii=*/false, nullptr)
           .ToLocal(&mod)) {
    if (tc.HasCaught()) {
      tc.ReThrow();
    } else {
      isolate->ThrowException(v8::Exception::Error(
          ToV8String(isolate, "HTTP import compile failed: " + url)));
    }
    return v8::MaybeLocal<v8::Module>();
  }
  return scope.Escape(mod);
}

v8::Local<v8::Module> FinalizeFinishedFileModule(v8::Isolate* isolate,
                                                 v8::Local<v8::Context> context,
                                                 const std::string& key) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return v8::Local<v8::Module>();
  }
  auto it = state->graph.fileJobs.find(key);
  if (it == state->graph.fileJobs.end() ||
      !it->second->ready.load(std::memory_order_acquire)) {
    return v8::Local<v8::Module>();
  }
  v8::EscapableHandleScope scope(isolate);
  const std::shared_ptr<FileModuleJob> job = it->second;
  FinalizeFileModuleJob(isolate, context, *state, *job);
  v8::Local<v8::Module> mod = LiveRegistered(isolate, key);
  return mod.IsEmpty() ? mod : scope.Escape(mod);
}

std::shared_ptr<RuntimeLiveness> LivenessFor(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return nullptr;
  }
  GraphLoaderState& graph = state->graph;
  if (state->closing) {
    return graph.liveness;
  }
  std::shared_ptr<Loop> loop = platform::LoopFor(isolate);
  if (graph.liveness == nullptr) {
    if (loop != nullptr) {
      graph.liveness = std::make_shared<RuntimeLiveness>(isolate, loop);
    }
    return graph.liveness;
  }
  // Work posted through the token would go to a loop nobody runs.
  if (loop != nullptr && graph.liveness->LockLoop() != loop) {
    Logf(
        "NativeScript: the isolate's event loop was replaced after the module "
        "loader first used it. Install the loader after the runtime's final "
        "loop exists.");
    std::abort();
  }
  return graph.liveness;
}

StreamedCompileStats GetStreamedCompileStats() {
  StreamedCompileStats stats;
  stats.finalized = g_counters.finalized.load(std::memory_order_relaxed);
  stats.discarded = g_counters.discarded.load(std::memory_order_relaxed);
  stats.fellBack = g_counters.fellBack.load(std::memory_order_relaxed);
  stats.running = g_counters.running.load(std::memory_order_relaxed);
  stats.teardownWaits =
      g_counters.teardownWaits.load(std::memory_order_relaxed);
  return stats;
}

void SupersedeFileJob(GraphLoaderState& graph, const std::string& key) {
  auto it = graph.fileJobs.find(key);
  if (it != graph.fileJobs.end()) {
    it->second->superseded = true;
    graph.fileJobs.erase(it);
  }
}

void QuiesceGraphLoads(v8::Isolate* isolate, ModuleLoaderState& state) {
  GraphLoaderState& graph = state.graph;
  // Before the token closes, so that nothing it refuses holds a V8 handle.
  for (const std::weak_ptr<AsyncGraphLoad>& weak : graph.loads) {
    if (std::shared_ptr<AsyncGraphLoad> load = weak.lock()) {
      load->killed = true;
      StopCountingWalk(*load);
    }
  }
  graph.loads.clear();
  graph.walkContexts.clear();
  graph.rootExceptions.clear();
  for (auto& entry : graph.fileJobs) {
    entry.second->superseded = true;
    entry.second->waiters.clear();
  }
  graph.fileJobs.clear();
  graph.parkedWalks.clear();

  if (graph.liveness != nullptr) {
    RuntimeLiveness* liveness = graph.liveness.get();
    std::shared_ptr<Loop> loop = liveness->LockLoop();
    // No JavaScript may run here: the runtime is half torn down. A terminated
    // isolate can still hold microtasks, which a task's checkpoint would run,
    // and a V8 task that calls into JS gets an exception instead.
    v8::Isolate::SuppressMicrotaskExecutionScope noMicrotasks(isolate);
    v8::Isolate::DisallowJavascriptExecutionScope noJs(
        isolate,
        v8::Isolate::DisallowJavascriptExecutionScope::THROW_ON_FAILURE);
    std::optional<Clock::time_point> unservedSince;
    Clock::time_point lastCollection;
    const bool waited = liveness->CloseAndDrain(
        [isolate, liveness, &loop, &unservedSince, &lastCollection] {
          CompilePool::Shared().Discard(liveness);
          if (loop != nullptr && !loop->IsStopped()) {
            loop->RunNestableV8Tasks();
            return;
          }
          // A stopped loop runs no V8 task, and a background compile may be
          // waiting for the GC that V8 posted to it: any full GC on this
          // thread releases it.
          const Clock::time_point now = Clock::now();
          if (!unservedSince) {
            unservedSince = now;
            Logf(
                "NativeScript: loader::Quiesce ran after the event loop "
                "stopped; collecting garbage on this thread for the "
                "background compiles it waits for. Quiesce before the loop "
                "shuts down.");
          }
          // Spaced out: a full GC every round would starve the compile it
          // waits for.
          if (now - lastCollection >= kUnservedCollectionInterval) {
            isolate->LowMemoryNotification();
            lastCollection = Clock::now();
          }
          if (now - *unservedSince > kUnservedDrainLimit) {
            Logf(
                "NativeScript: loader::Quiesce gave up after %.0f s waiting "
                "for background compiles with the event loop stopped",
                std::chrono::duration<double>(kUnservedDrainLimit).count());
            std::abort();
          }
        });
    if (waited) {
      g_counters.teardownWaits.fetch_add(1, std::memory_order_relaxed);
    }
  }
  graph.streamedCompiles.clear();
  graph.fileCompiles.clear();
}

}  // namespace nativescript::common::loader
