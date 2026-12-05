#include "ns/http/ModuleFetch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "http/Internal.h"
#include "ns/Platform.h"
#include "ns/Trace.h"
#include "ns/http/ModuleTransport.h"

// Everything here is process-wide and reached from any thread: isolate
// threads, transport callback threads, the core's fetch and timer threads, and
// an inspector's socket thread. Process-lifetime objects are leaked so nothing
// is destroyed under a thread still running at exit.

namespace nativescript::common::http {

using platform::TraceCategory;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

namespace {

// ── Timing ──────────────────────────────────────────────────────────────────

// Debug builds talk to dev servers that transform cold modules on demand,
// measured at 5-9 s; release builds fetch opt-in remote modules that should
// fail fast. Both are idle timeouts, not bounds on the whole response.
std::atomic<int64_t> g_debugTimeoutMs{30000};
std::atomic<int64_t> g_releaseTimeoutMs{5000};
// Long enough for a transient hiccup to pass, short against any timeout.
std::atomic<int64_t> g_retryDelayMs{120};
// How long the synchronous fallback waits past the attempt timeout: an idle
// timeout lets a trickling response outlast it, and this keeps the blocked
// thread's wait finite regardless.
std::atomic<int64_t> g_syncWaitMarginMs{5000};

milliseconds RetryDelay() { return milliseconds(g_retryDelayMs.load()); }
milliseconds SyncWaitMargin() {
  return milliseconds(g_syncWaitMarginMs.load());
}

// ── Config and cache switch ─────────────────────────────────────────────────

struct LoaderState {
  explicit LoaderState(HttpLoaderConfig loaderConfig)
      : config(std::move(loaderConfig)),
        allowlist(
            RemoteModuleAllowlistFromConfig(config.remoteModuleAllowlist)),
        cacheSetting(config.moduleHttpCacheAtStartup) {}

  const HttpLoaderConfig config;
  const RemoteModuleAllowlist allowlist;

  std::mutex cacheMutex;
  bool cacheSetting;
  std::set<uint64_t> cacheDisabledBy;
};

std::mutex& StateMutex() {
  static auto* mutex = new std::mutex();
  return *mutex;
}

std::atomic<LoaderState*> g_state{nullptr};

// Reads the platform config on first use, so the startup cache setting is
// in place before any setter can run.
LoaderState& State() {
  LoaderState* state = g_state.load(std::memory_order_acquire);
  if (state != nullptr) {
    return *state;
  }
  std::lock_guard<std::mutex> lock(StateMutex());
  state = g_state.load(std::memory_order_relaxed);
  if (state == nullptr) {
    state = new LoaderState(platform::ReadHttpLoaderConfig());
    g_state.store(state, std::memory_order_release);
  }
  return *state;
}

milliseconds PolicyTimeout() {
  return milliseconds(State().config.isDebug ? g_debugTimeoutMs.load()
                                             : g_releaseTimeoutMs.load());
}

// ── Gate ────────────────────────────────────────────────────────────────────

const char* const kBlockedPrefix =
    "HTTP import blocked: remote module loading is not allowed for ";

void Block(const std::string& url, ModuleFetchResult& result) {
  result.status = 403;
  result.failureReason = kBlockedPrefix + url;
  Tracef(TraceCategory::kEsm, "[http-esm][security][blocked] %s", url.c_str());
}

std::atomic<bool> g_reportedMissingFinalUrl{false};

// The gate again, for the URL a redirect ended at. A transport that cannot
// report it fails closed while an allowlist is in force. That only bites in
// release builds, so the omission is logged in every build.
bool RedirectTargetAllowed(const std::string& url,
                           const AttemptOutcome& outcome) {
  if (outcome.finalUrl.empty() && !g_reportedMissingFinalUrl.exchange(true)) {
    Logf(
        "NativeScript: the %s module transport did not report the final URL "
        "of %s; release builds with a remote module allowlist refuse such "
        "responses",
        platform::HttpTransport().Name(), url.c_str());
  }
  const LoaderState& state = State();
  if (state.config.isDebug || !state.allowlist.inForce ||
      outcome.finalUrl == url) {
    return true;
  }
  if (outcome.finalUrl.empty()) {
    return false;
  }
  const std::string finalUrl =
      platform::NormalizeHttpModuleUrl(outcome.finalUrl);
  return !finalUrl.empty() &&
         RemoteUrlAllowedByAllowlist(finalUrl, state.allowlist);
}

// ── Attempts ────────────────────────────────────────────────────────────────

const char* const kUserAgent = "NativeScript-HTTP-ESM";

AttemptRequest MakeRequest(const std::string& url, FetchPath path,
                           milliseconds timeout, bool useCache) {
  AttemptRequest request;
  request.url = url;
  request.path = path;
  request.timeout = timeout;
  request.useCache = useCache;
  request.headers = {
      {"Accept", "application/javascript, text/javascript, */*;q=0.1"},
      // Bodies are compiled as received, and a transparent decoder would hide
      // a truncated compressed body behind a short but "complete" one.
      {"Accept-Encoding", "identity"},
      {"User-Agent", kUserAgent},
  };
  if (!useCache) {
    request.headers.push_back({"Cache-Control", "no-cache"});
    request.headers.push_back({"Pragma", "no-cache"});
  }
  return request;
}

AttemptOutcome TransportThrew(const std::string& url, const char* what) {
  Logf("[http-loader][fetch] %s transport threw fetching %s: %s",
       platform::HttpTransport().Name(), url.c_str(), what);
  AttemptOutcome outcome;
  outcome.errorDescription = what;
  return outcome;
}

AttemptOutcome FetchBlocking(const AttemptRequest& request) {
  try {
    return platform::HttpTransport().FetchBlocking(request);
  } catch (const std::exception& e) {
    return TransportThrew(request.url, e.what());
  } catch (...) {
    return TransportThrew(request.url, "unknown exception");
  }
}

// A response's Clear-Site-Data takes effect before the fetch is reported, so
// nothing requested from then on can come from the cleared cache. It clears
// the final response's origin, and the origin the fetch was issued for when
// that differs: the carrier is stored under the latter after a cross-origin
// redirect, and left there it would replay from the cache and clear again on
// every hit. Each origin once.
void ApplyClearSiteData(const std::string& url, bool useCache,
                        const AttemptOutcome& outcome) {
  if (outcome.clearSiteData.empty()) {
    return;
  }
  try {
    if (!ClearSiteDataClearsCache(outcome.clearSiteData)) {
      return;
    }
    const std::string responseOrigin = platform::HttpUrlOrigin(
        outcome.finalUrl.empty() ? url : outcome.finalUrl);
    std::vector<std::string> origins{responseOrigin};
    if (useCache) {
      const std::string fetchingOrigin = platform::HttpUrlOrigin(url);
      if (fetchingOrigin != responseOrigin) {
        origins.push_back(fetchingOrigin);
      }
    }
    for (const std::string& origin : origins) {
      if (origin.empty()) {
        continue;
      }
      const CacheOpResult cleared =
          platform::HttpTransport().ClearOrigin(origin);
      if (!cleared.ok) {
        Logf(
            "NativeScript: could not apply Clear-Site-Data from a module "
            "response: %s",
            cleared.error.c_str());
      }
    }
  } catch (...) {
    Logf(
        "NativeScript: could not apply Clear-Site-Data from a module "
        "response");
  }
}

// The verdict on an attempt that will not be retried.
void JudgeOutcome(const std::string& url, AttemptOutcome& outcome,
                  ModuleFetchResult& result) {
  if (outcome.malformedUrl) {
    result.failureReason =
        "HTTP import failed: " + url + " (malformed request URL)";
    return;
  }
  if (outcome.arrived && !RedirectTargetAllowed(url, outcome)) {
    const std::string target =
        outcome.finalUrl.empty() ? "<unreported>" : outcome.finalUrl;
    result.status = 403;
    result.failureReason =
        kBlockedPrefix + target + " (redirected from " + url + ")";
    Tracef(TraceCategory::kEsm,
           "[http-esm][security][blocked] %s (redirected from %s)",
           target.c_str(), url.c_str());
    return;
  }
  ClassifyModuleResponse(url, outcome.arrived, outcome.status,
                         outcome.contentType, outcome.body, result);
}

bool IsTransportError(const AttemptOutcome& outcome) {
  return !outcome.arrived && !outcome.malformedUrl && !outcome.waitExpired;
}

uint64_t ElapsedMs(steady_clock::time_point since) {
  const auto elapsed = steady_clock::now() - since;
  return elapsed.count() > 0
             ? static_cast<uint64_t>(
                   std::chrono::duration_cast<milliseconds>(elapsed).count())
             : 0;
}

// ── Synchronous fallback ────────────────────────────────────────────────────

// Coarse on purpose, summarized once per kFetchSyncSummaryEvery fetches:
// mostly "fast" (<10 ms) means kept-alive connections are reused; mostly
// "slow" (>=100 ms) means handshakes or large bodies.
std::atomic<size_t> g_fetchSyncCount{0};
std::atomic<uint64_t> g_fetchSyncTotalMs{0};
std::atomic<size_t> g_fetchSyncFast{0};
std::atomic<size_t> g_fetchSyncMedium{0};
std::atomic<size_t> g_fetchSyncSlow{0};
constexpr size_t kFetchSyncSummaryEvery = 100;

void RecordSyncFetchTime(uint64_t fetchMs) {
  g_fetchSyncTotalMs.fetch_add(fetchMs, std::memory_order_relaxed);
  if (fetchMs < 10) {
    g_fetchSyncFast.fetch_add(1, std::memory_order_relaxed);
  } else if (fetchMs < 100) {
    g_fetchSyncMedium.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_fetchSyncSlow.fetch_add(1, std::memory_order_relaxed);
  }
  const size_t syncCount =
      g_fetchSyncCount.fetch_add(1, std::memory_order_relaxed) + 1;
  if (syncCount % kFetchSyncSummaryEvery == 0) {
    const uint64_t totalMs = g_fetchSyncTotalMs.load(std::memory_order_relaxed);
    Tracef(TraceCategory::kEsm,
           "[http-loader][fetch-sync][summary] count=%lu avg=%llums "
           "fast(<10ms)=%lu medium=%lu slow(>=100ms)=%lu",
           static_cast<unsigned long>(syncCount),
           static_cast<unsigned long long>(totalMs / syncCount),
           static_cast<unsigned long>(
               g_fetchSyncFast.load(std::memory_order_relaxed)),
           static_cast<unsigned long>(
               g_fetchSyncMedium.load(std::memory_order_relaxed)),
           static_cast<unsigned long>(
               g_fetchSyncSlow.load(std::memory_order_relaxed)));
  }
}

AttemptOutcome SyncAttempt(const std::string& url, milliseconds timeout,
                           bool useCache) {
  AttemptRequest request =
      MakeRequest(url, FetchPath::kSynchronousFallback, timeout, useCache);
  request.waitBound = timeout + SyncWaitMargin();
  const auto start = steady_clock::now();
  AttemptOutcome outcome = FetchBlocking(request);
  ApplyClearSiteData(url, useCache, outcome);
  if (outcome.waitExpired) {
    Logf(
        "NativeScript: synchronous module fetch of %s got no response within "
        "%.0fs",
        url.c_str(), std::chrono::duration<double>(request.waitBound).count());
    return outcome;
  }
  const uint64_t fetchMs = ElapsedMs(start);
  RecordSyncFetchTime(fetchMs);
  if (!outcome.arrived) {
    Tracef(TraceCategory::kEsm,
           "[http-loader][fetch-error] url=%s %s status=%d bodyEmpty=%d "
           "ms=%llu",
           url.c_str(), outcome.errorDescription.c_str(), outcome.status,
           outcome.body.empty() ? 1 : 0,
           static_cast<unsigned long long>(fetchMs));
  }
  return outcome;
}

// ── Asynchronous fetches ────────────────────────────────────────────────────

struct AsyncFetch {
  std::string url;
  ModuleFetchDeadline deadline;
  bool useCache = true;
  ModuleFetchHostClass hostClass = ModuleFetchHostClass::kRemote;
  steady_clock::time_point start;
  std::function<void(ModuleFetchResult)> completion;
};
using AsyncFetchPtr = std::shared_ptr<AsyncFetch>;

// The timeout for an attempt starting now, or nullopt once `deadline` has
// passed. Rounded up: a sub-millisecond remainder must not become 0, which
// some HTTP stacks read as no timeout at all.
std::optional<milliseconds> AttemptTimeout(
    const ModuleFetchDeadline& deadline) {
  const milliseconds policy = PolicyTimeout();
  if (!deadline) {
    return policy;
  }
  const auto now = steady_clock::now();
  if (now >= *deadline) {
    return std::nullopt;
  }
  return std::min(policy, std::chrono::ceil<milliseconds>(*deadline - now));
}

bool RetryFitsDeadline(const ModuleFetchDeadline& deadline) {
  return !deadline || *deadline - steady_clock::now() > RetryDelay();
}

// One retry, for a transport error on the first attempt, while the deadline
// still fits the delay. The retry clamps to whatever remains when it starts.
bool WantsRetry(const AsyncFetch& fetch, int attempt,
                const AttemptOutcome& outcome) {
  if (attempt > 0 || !IsTransportError(outcome)) {
    return false;
  }
  if (!RetryFitsDeadline(fetch.deadline)) {
    Tracef(TraceCategory::kEsm,
           "[http-loader][fetch-async] no budget left to retry %s",
           fetch.url.c_str());
    return false;
  }
  Tracef(TraceCategory::kEsm,
         "[http-loader][fetch-async] retrying %s after transport error: %s",
         fetch.url.c_str(),
         outcome.errorDescription.empty() ? "<no description>"
                                          : outcome.errorDescription.c_str());
  return true;
}

ModuleFetchResult DeadlineExceeded(const std::string& url) {
  ModuleFetchResult result;
  result.failureReason =
      "HTTP import failed: " + url + " (module graph fetch deadline exceeded)";
  return result;
}

ModuleFetchResult InternalError(const std::string& url) {
  ModuleFetchResult result;
  result.failureReason =
      "HTTP import failed: " + url + " (internal error handling the response)";
  return result;
}

// Settles `fetch`. Its completion is released here, so whatever it captured
// is destroyed on this thread whichever thread holds the last reference.
void Deliver(const AsyncFetchPtr& fetch, int attempt,
             ModuleFetchResult result) {
  if (!result.ok) {
    Tracef(TraceCategory::kEsm,
           "[http-loader][fetch-async][reject] attempt=%d %s", attempt,
           result.failureReason.c_str());
  } else {
    Tracef(TraceCategory::kFetch,
           "[http-loader][fetch][async] %s bytes=%lu "
           "ms=%llu",
           fetch->url.c_str(), static_cast<unsigned long>(result.body.size()),
           static_cast<unsigned long long>(ElapsedMs(fetch->start)));
  }
  std::function<void(ModuleFetchResult)> completion =
      std::move(fetch->completion);
  fetch->completion = nullptr;
  try {
    completion(std::move(result));
  } catch (const std::exception& e) {
    Logf("NativeScript: module fetch completion threw for %s: %s",
         fetch->url.c_str(), e.what());
  } catch (...) {
    Logf("NativeScript: module fetch completion threw for %s",
         fetch->url.c_str());
  }
}

// ── Retry timer, for transports that schedule themselves ────────────────────

class DelayedTasks {
 public:
  // False when the task could not be scheduled; it then never runs.
  bool Post(milliseconds delay, std::function<void()> task) {
    try {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!started_) {
        std::thread([this] { Run(); }).detach();
        started_ = true;
      }
      tasks_.emplace(steady_clock::now() + delay, std::move(task));
    } catch (...) {
      return false;
    }
    wake_.notify_one();
    return true;
  }

 private:
  void Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      if (tasks_.empty()) {
        wake_.wait(lock);
        continue;
      }
      const auto due = tasks_.begin()->first;
      if (steady_clock::now() < due) {
        wake_.wait_until(lock, due);
        continue;
      }
      std::function<void()> task = std::move(tasks_.begin()->second);
      tasks_.erase(tasks_.begin());
      lock.unlock();
      try {
        task();
      } catch (...) {
      }
      task = nullptr;
      lock.lock();
    }
  }

  std::mutex mutex_;
  std::condition_variable wake_;
  std::multimap<steady_clock::time_point, std::function<void()>> tasks_;
  bool started_ = false;
};

DelayedTasks& Timer() {
  static auto* timer = new DelayedTasks();
  return *timer;
}

}  // namespace

void ModuleTransport::FetchAsync(AttemptRequest request,
                                 std::function<void(AttemptOutcome)> done) {
  done(FetchBlocking(request));
}

bool ModuleTransport::PostDelayed(milliseconds delay,
                                  std::function<void()> task) {
  return Timer().Post(delay, std::move(task));
}

namespace {

void StartSelfScheduledAttempt(const AsyncFetchPtr& fetch, int attempt);

bool PostRetry(const AsyncFetchPtr& fetch) {
  try {
    return platform::HttpTransport().PostDelayed(
        RetryDelay(), [fetch] { StartSelfScheduledAttempt(fetch, 1); });
  } catch (...) {
    return false;
  }
}

// Runs on the transport's callback thread, or the caller's for an attempt that
// failed inline. A retry, once posted, owns the completion.
void OnSelfScheduledOutcome(const AsyncFetchPtr& fetch, int attempt,
                            AttemptOutcome outcome) {
  ModuleFetchResult result;
  try {
    ApplyClearSiteData(fetch->url, fetch->useCache, outcome);
    if (WantsRetry(*fetch, attempt, outcome) && PostRetry(fetch)) {
      return;
    }
    JudgeOutcome(fetch->url, outcome, result);
  } catch (...) {
    result = InternalError(fetch->url);
  }
  Deliver(fetch, attempt, std::move(result));
}

void StartSelfScheduledAttempt(const AsyncFetchPtr& fetch, int attempt) {
  const std::optional<milliseconds> timeout = AttemptTimeout(fetch->deadline);
  if (!timeout) {
    Deliver(fetch, attempt, DeadlineExceeded(fetch->url));
    return;
  }
  // A transport that throws may or may not have taken the attempt; whichever
  // of it and the throw comes first settles it.
  auto settled = std::make_shared<std::atomic<bool>>(false);
  std::function<void(AttemptOutcome)> done = [fetch, attempt,
                                              settled](AttemptOutcome outcome) {
    if (!settled->exchange(true)) {
      OnSelfScheduledOutcome(fetch, attempt, std::move(outcome));
    }
  };
  AttemptRequest request =
      MakeRequest(fetch->url, FetchPath::kGraphWalk, *timeout, fetch->useCache);
  try {
    platform::HttpTransport().FetchAsync(std::move(request), done);
  } catch (const std::exception& e) {
    done(TransportThrew(fetch->url, e.what()));
  } catch (...) {
    done(TransportThrew(fetch->url, "unknown exception"));
  }
}

// ── Fetch threads, for transports that block ────────────────────────────────

// One queue and thread count per ModuleFetchHostClass, under one mutex.
struct FetchLane {
  std::deque<AsyncFetchPtr> queue;
  size_t threadCount = 0;
};

struct FetchLanes {
  std::mutex mutex;
  FetchLane lanes[2];

  FetchLane& For(ModuleFetchHostClass hostClass) {
    return lanes[hostClass == ModuleFetchHostClass::kLoopback ? 0 : 1];
  }
};

FetchLanes& Lanes() {
  static auto* lanes = new FetchLanes();
  return *lanes;
}

// The retry sleeps on the fetch thread, holding its slot for the delay.
void RunLaneFetch(const AsyncFetchPtr& fetch) {
  ModuleFetchResult result;
  int attempt = 0;
  try {
    std::optional<milliseconds> timeout = AttemptTimeout(fetch->deadline);
    AttemptOutcome outcome;
    if (timeout) {
      outcome = FetchBlocking(MakeRequest(fetch->url, FetchPath::kGraphWalk,
                                          *timeout, fetch->useCache));
      ApplyClearSiteData(fetch->url, fetch->useCache, outcome);
      if (WantsRetry(*fetch, attempt, outcome)) {
        std::this_thread::sleep_for(RetryDelay());
        attempt = 1;
        timeout = AttemptTimeout(fetch->deadline);
        if (timeout) {
          outcome = FetchBlocking(MakeRequest(fetch->url, FetchPath::kGraphWalk,
                                              *timeout, fetch->useCache));
          ApplyClearSiteData(fetch->url, fetch->useCache, outcome);
        }
      }
    }
    if (timeout) {
      JudgeOutcome(fetch->url, outcome, result);
    } else {
      result = DeadlineExceeded(fetch->url);
    }
  } catch (...) {
    result = InternalError(fetch->url);
  }
  Deliver(fetch, attempt, std::move(result));
}

// A fetch thread runs its own fetch and then drains its lane, so per-thread
// setup is paid once per thread and the cap bounds threads, not just sockets.
// The exit check and the decrement are ONE critical section: a producer that
// queues always observes, and is observed by, a thread that has not exited, so
// nothing queued is stranded behind a thread on its way out.
void FetchThreadMain(AsyncFetchPtr fetch) {
  ModuleTransport& transport = platform::HttpTransport();
  try {
    transport.OnFetchThreadStart();
  } catch (...) {
  }
  FetchLanes& lanes = Lanes();
  FetchLane& lane = lanes.For(fetch->hostClass);
  for (;;) {
    RunLaneFetch(fetch);
    std::lock_guard<std::mutex> lock(lanes.mutex);
    if (lane.queue.empty()) {
      lane.threadCount--;
      break;
    }
    fetch = std::move(lane.queue.front());
    lane.queue.pop_front();
  }
  try {
    transport.OnFetchThreadExit();
  } catch (...) {
  }
}

void FailSpawn(const AsyncFetchPtr& fetch) {
  ModuleFetchResult failed;
  failed.failureReason = "Could not fetch " + fetch->url +
                         ": the runtime could not start a fetch thread";
  Tracef(TraceCategory::kEsm, "[http-loader][fetch-async][spawn-fail] %s",
         fetch->url.c_str());
  Deliver(fetch, 0, std::move(failed));
}

void StartLaneFetch(const AsyncFetchPtr& fetch) {
  const size_t cap = ModuleFetchConcurrency(fetch->hostClass);
  FetchLanes& lanes = Lanes();
  FetchLane& lane = lanes.For(fetch->hostClass);
  {
    std::lock_guard<std::mutex> lock(lanes.mutex);
    if (lane.threadCount >= cap) {
      lane.queue.push_back(fetch);
      return;
    }
    lane.threadCount++;
  }

  try {
    std::thread(FetchThreadMain, fetch).detach();
    return;
  } catch (...) {
  }

  // A counted slot with no thread behind it: if it was the last, nothing is
  // left to drain the queue, so what waits there fails now instead of never.
  std::deque<AsyncFetchPtr> orphaned;
  {
    std::lock_guard<std::mutex> lock(lanes.mutex);
    lane.threadCount--;
    if (lane.threadCount == 0) {
      orphaned.swap(lane.queue);
    }
  }
  FailSpawn(fetch);
  for (const AsyncFetchPtr& orphan : orphaned) {
    FailSpawn(orphan);
  }
}

}  // namespace

// ── Public API ──────────────────────────────────────────────────────────────

bool ClearSiteDataClearsCache(const std::vector<std::string>& values) {
  for (const std::string& value : values) {
    size_t start = 0;
    while (start <= value.size()) {
      const size_t comma = value.find(',', start);
      const size_t end = comma == std::string::npos ? value.size() : comma;
      const size_t first = value.find_first_not_of(" \t\r\n", start);
      if (first != std::string::npos && first < end) {
        const size_t last = value.find_last_not_of(" \t\r\n", end - 1);
        const std::string directive = value.substr(first, last - first + 1);
        if (directive == "\"cache\"" || directive == "\"*\"") {
          return true;
        }
      }
      if (comma == std::string::npos) {
        break;
      }
      start = comma + 1;
    }
  }
  return false;
}

size_t ModuleFetchConcurrency(ModuleFetchHostClass hostClass) {
  const size_t index = hostClass == ModuleFetchHostClass::kLoopback ? 0 : 1;
  const size_t configured = State().config.fetchConcurrency[index];
  if (configured > 0) {
    return configured;
  }
  return hostClass == ModuleFetchHostClass::kLoopback ? 6 : 32;
}

bool IsRemoteModulesAllowed() {
  const LoaderState& state = State();
  return state.config.isDebug || state.config.allowRemoteModules;
}

bool IsRemoteUrlAllowed(const std::string& url) {
  const LoaderState& state = State();
  if (state.config.isDebug) {
    return true;
  }
  return state.config.allowRemoteModules &&
         RemoteUrlAllowedByAllowlist(url, state.allowlist);
}

bool HttpFetchModule(const std::string& url, ModuleFetchResult& result) {
  result = ModuleFetchResult();
  if (!IsRemoteUrlAllowed(url)) {
    Block(url, result);
    return false;
  }

  const auto start = steady_clock::now();
  const bool useCache = ModuleHttpCacheEnabled();
  const milliseconds timeout = PolicyTimeout();
  AttemptOutcome outcome = SyncAttempt(url, timeout, useCache);
  if (IsTransportError(outcome)) {
    // An HTTP status is an answer, so only a transport error is retried, and
    // an expired wait already blocked this thread longer than an attempt may
    // take.
    Tracef(TraceCategory::kEsm,
           "[http-loader] retrying %s after initial fetch error", url.c_str());
    std::this_thread::sleep_for(RetryDelay());
    outcome = SyncAttempt(url, timeout, useCache);
  }

  JudgeOutcome(url, outcome, result);
  if (outcome.waitExpired) {
    const auto waited = std::chrono::duration_cast<std::chrono::seconds>(
        timeout + SyncWaitMargin());
    result.ok = false;
    result.body.clear();
    result.failureReason = "HTTP import failed: " + url +
                           " (no response within " +
                           std::to_string(waited.count()) + "s)";
  }

  if (!result.ok) {
    Tracef(TraceCategory::kEsm, "[http-loader][fetch-sync][reject] %s",
           result.failureReason.c_str());
    return false;
  }
  Tracef(TraceCategory::kEsm,
         "[http-loader] fetched status=%d content-type=%s bytes=%llu",
         result.status,
         result.contentType.empty() ? "<none>" : result.contentType.c_str(),
         static_cast<unsigned long long>(result.body.size()));
  Tracef(TraceCategory::kFetch,
         "[http-loader][fetch][network] %s bytes=%lu ms=%llu", url.c_str(),
         static_cast<unsigned long>(result.body.size()),
         static_cast<unsigned long long>(ElapsedMs(start)));
  return true;
}

void FetchModuleBodyAsync(const std::string& url, ModuleFetchDeadline deadline,
                          std::function<void(ModuleFetchResult)> completion) {
  if (!IsRemoteUrlAllowed(url)) {
    ModuleFetchResult blocked;
    Block(url, blocked);
    completion(std::move(blocked));
    return;
  }

  auto fetch = std::make_shared<AsyncFetch>();
  fetch->url = url;
  fetch->deadline = deadline;
  fetch->useCache = ModuleHttpCacheEnabled();
  fetch->hostClass = ModuleFetchHostClassOf(url);
  fetch->start = steady_clock::now();
  fetch->completion = std::move(completion);

  if (platform::HttpTransport().SchedulesItself()) {
    StartSelfScheduledAttempt(fetch, 0);
  } else {
    StartLaneFetch(fetch);
  }
}

bool ModuleHttpCacheEnabled() {
  LoaderState& state = State();
  std::lock_guard<std::mutex> lock(state.cacheMutex);
  return state.cacheSetting && state.cacheDisabledBy.empty();
}

void SetModuleHttpCacheEnabled(bool enabled) {
  LoaderState& state = State();
  std::lock_guard<std::mutex> lock(state.cacheMutex);
  state.cacheSetting = enabled;
}

void SetModuleHttpCacheDisabledBy(uint64_t holderId, bool disabled) {
  LoaderState& state = State();
  std::lock_guard<std::mutex> lock(state.cacheMutex);
  if (disabled) {
    state.cacheDisabledBy.insert(holderId);
  } else {
    state.cacheDisabledBy.erase(holderId);
  }
}

CacheOpResult ClearModuleHttpCache() {
  try {
    return platform::HttpTransport().ClearAll();
  } catch (const std::exception& e) {
    return CacheOpResult{false, e.what()};
  } catch (...) {
    return CacheOpResult{false, "could not clear the module HTTP cache"};
  }
}

namespace testing {

void SetTiming(const Timing& timing) {
  g_debugTimeoutMs.store(timing.debugTimeout.count());
  g_releaseTimeoutMs.store(timing.releaseTimeout.count());
  g_retryDelayMs.store(timing.retryDelay.count());
  g_syncWaitMarginMs.store(timing.syncWaitMargin.count());
}

void Reset() {
  std::lock_guard<std::mutex> lock(StateMutex());
  delete g_state.exchange(nullptr, std::memory_order_acq_rel);
  g_reportedMissingFinalUrl = false;
}

}  // namespace testing

}  // namespace nativescript::common::http
