#ifndef NATIVESCRIPT_COMMON_TESTS_FAKE_PLATFORM_H_
#define NATIVESCRIPT_COMMON_TESTS_FAKE_PLATFORM_H_

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "ns/LoaderConfig.h"
#include "ns/http/ModuleTransport.h"

// The host tests' stand-in for a runtime's platform functions (ns/Platform.h,
// ns/AppFiles.h, ns/LoaderConfig.h, ns/http/ModuleTransport.h).
namespace fake_platform {

namespace http = nativescript::common::http;

// Calls to platform::ApplyThreadPriority and platform::RunJob.
extern std::atomic<int> threadPriorityCalls;
extern std::atomic<int> runJobCalls;

// Called by platform::RunJob on the pool thread before each job, once the
// pool has taken the job off its queue. Empty to remove.
void SetRunJobHook(std::function<void()> hook);

// Every Log() and enabled Trace() message, in order.
std::vector<std::string> LoggedMessages();
std::vector<std::string> TracedMessages();
void ClearMessages();
void SetTraceEnabled(bool enabled);

// Returned by platform::ReadHttpLoaderConfig() from the next read on.
void SetConfig(const http::HttpLoaderConfig& config);

// What platform::LoaderSnapshot() copies. Set it before the code under test
// runs.
nativescript::common::LoaderConfig& MutableLoaderConfig();

// The app files platform::Stat and platform::ReadFile serve, by logical path.
// A file set unreadable stats normally and fails every read. Stat reports
// every directory above a file as a directory.
void SetFile(const std::string& path, std::string contents,
             std::string freshnessToken, bool readable = true);
// Something Stat reports as not a regular file, and ReadFile cannot read.
void SetDirectory(const std::string& path);
void RemoveFile(const std::string& path);
void ClearFiles();
extern std::atomic<int> statCalls;
extern std::atomic<int> readCalls;

class FakeTransport : public http::ModuleTransport {
 public:
  using Responder =
      std::function<http::AttemptOutcome(const http::AttemptRequest&)>;

  const char* Name() const override { return "fake"; }
  http::AttemptOutcome FetchBlocking(
      const http::AttemptRequest& request) override;
  bool SchedulesItself() const override { return schedulesItself; }
  // Answers on a thread of its own.
  void FetchAsync(http::AttemptRequest request,
                  std::function<void(http::AttemptOutcome)> done) override;
  bool PostDelayed(std::chrono::milliseconds delay,
                   std::function<void()> task) override {
    postDelayedCalls++;
    return http::ModuleTransport::PostDelayed(delay, std::move(task));
  }
  http::CacheOpResult ClearAll() override;
  http::CacheOpResult ClearOrigin(const std::string& origin) override;
  void OnFetchThreadStart() override { threadStarts++; }
  void OnFetchThreadExit() override { threadExits++; }

  // Forgets every request and clear, and answers 200 text/javascript.
  void Reset();
  std::vector<http::AttemptRequest> Requests();
  std::vector<std::string> ClearedOrigins();

  std::atomic<bool> schedulesItself{false};
  std::atomic<bool> throwFromFetchAsync{false};
  std::atomic<int> clearAllCalls{0};
  std::atomic<int> postDelayedCalls{0};
  std::atomic<int> threadStarts{0};
  std::atomic<int> threadExits{0};
  http::CacheOpResult clearResult;

  // Called for every attempt, on the thread that performs it.
  void SetResponder(Responder responder);

 private:
  http::AttemptOutcome Respond(const http::AttemptRequest& request);

  std::mutex mutex_;
  Responder responder_;
  std::vector<http::AttemptRequest> requests_;
  std::vector<std::string> clearedOrigins_;
};

FakeTransport& Transport();

// A 2xx JavaScript response that arrived from `url`.
http::AttemptOutcome Ok(const std::string& url, const std::string& body);

}  // namespace fake_platform

#endif  // NATIVESCRIPT_COMMON_TESTS_FAKE_PLATFORM_H_
