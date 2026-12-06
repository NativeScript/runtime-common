#include "FakePlatform.h"

#include <cctype>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ns/AppFiles.h"
#include "ns/LoaderConfig.h"
#include "ns/Platform.h"
#include "ns/Thread.h"
#include "ns/http/ModuleTransport.h"

namespace {

std::mutex& Mutex() {
  static std::mutex* mutex = new std::mutex();
  return *mutex;
}

std::vector<std::string>& Logged() {
  static auto* messages = new std::vector<std::string>();
  return *messages;
}

std::vector<std::string>& Traced() {
  static auto* messages = new std::vector<std::string>();
  return *messages;
}

bool traceEnabled = true;

nativescript::common::http::HttpLoaderConfig& Config() {
  static auto* config = new nativescript::common::http::HttpLoaderConfig();
  return *config;
}

struct FakeFile {
  std::string contents;
  std::string freshnessToken;
  bool readable = true;
  bool directory = false;
};

// Ordered, so a directory that only holds files is found by prefix.
std::map<std::string, FakeFile, std::less<>>& Files() {
  static auto* files = new std::map<std::string, FakeFile, std::less<>>();
  return *files;
}

nativescript::common::LoaderConfig& LoaderConfigStorage() {
  static auto* config = new nativescript::common::LoaderConfig();
  return *config;
}

std::function<void()>& RunJobHook() {
  static auto* hook = new std::function<void()>();
  return *hook;
}

bool StartsWith(const std::string& s, const char* prefix) {
  return s.rfind(prefix, 0) == 0;
}

}  // namespace

namespace fake_platform {

std::atomic<int> threadPriorityCalls{0};
std::atomic<int> runJobCalls{0};
std::atomic<int> statCalls{0};
std::atomic<int> readCalls{0};

nativescript::common::LoaderConfig& MutableLoaderConfig() {
  return LoaderConfigStorage();
}

void SetFile(const std::string& path, std::string contents,
             std::string freshnessToken, bool readable) {
  std::lock_guard<std::mutex> lock(Mutex());
  Files()[path] =
      FakeFile{std::move(contents), std::move(freshnessToken), readable};
}

void SetDirectory(const std::string& path) {
  std::lock_guard<std::mutex> lock(Mutex());
  Files()[path] = FakeFile{{}, {}, false, true};
}

void RemoveFile(const std::string& path) {
  std::lock_guard<std::mutex> lock(Mutex());
  Files().erase(path);
}

void ClearFiles() {
  std::lock_guard<std::mutex> lock(Mutex());
  Files().clear();
}

std::vector<std::string> LoggedMessages() {
  std::lock_guard<std::mutex> lock(Mutex());
  return Logged();
}

std::vector<std::string> TracedMessages() {
  std::lock_guard<std::mutex> lock(Mutex());
  return Traced();
}

void ClearMessages() {
  std::lock_guard<std::mutex> lock(Mutex());
  Logged().clear();
  Traced().clear();
}

void SetTraceEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(Mutex());
  traceEnabled = enabled;
}

void SetRunJobHook(std::function<void()> hook) {
  std::lock_guard<std::mutex> lock(Mutex());
  RunJobHook() = std::move(hook);
}

void SetConfig(const http::HttpLoaderConfig& config) {
  std::lock_guard<std::mutex> lock(Mutex());
  Config() = config;
}

http::AttemptOutcome Ok(const std::string& url, const std::string& body) {
  http::AttemptOutcome outcome;
  outcome.arrived = true;
  outcome.status = 200;
  outcome.contentType = "text/javascript";
  outcome.body = body;
  outcome.finalUrl = url;
  return outcome;
}

http::AttemptOutcome FakeTransport::Respond(
    const http::AttemptRequest& request) {
  Responder responder;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    requests_.push_back(request);
    responder = responder_;
  }
  return responder(request);
}

http::AttemptOutcome FakeTransport::FetchBlocking(
    const http::AttemptRequest& request) {
  return Respond(request);
}

void FakeTransport::FetchAsync(http::AttemptRequest request,
                               std::function<void(http::AttemptOutcome)> done) {
  if (throwFromFetchAsync) {
    throw std::runtime_error("refused");
  }
  std::thread([this, request = std::move(request), done = std::move(done)] {
    done(Respond(request));
  }).detach();
}

http::CacheOpResult FakeTransport::ClearAll() {
  clearAllCalls++;
  if (!clearResult.ok && clearResult.error == "throw") {
    throw std::runtime_error("disk full");
  }
  return clearResult;
}

http::CacheOpResult FakeTransport::ClearOrigin(const std::string& origin) {
  std::lock_guard<std::mutex> lock(mutex_);
  clearedOrigins_.push_back(origin);
  return http::CacheOpResult{};
}

void FakeTransport::Reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  requests_.clear();
  clearedOrigins_.clear();
  responder_ = [](const http::AttemptRequest& request) {
    return Ok(request.url, "export {}");
  };
  schedulesItself = false;
  throwFromFetchAsync = false;
  clearAllCalls = 0;
  postDelayedCalls = 0;
  clearResult = http::CacheOpResult{};
}

std::vector<http::AttemptRequest> FakeTransport::Requests() {
  std::lock_guard<std::mutex> lock(mutex_);
  return requests_;
}

std::vector<std::string> FakeTransport::ClearedOrigins() {
  std::lock_guard<std::mutex> lock(mutex_);
  return clearedOrigins_;
}

void FakeTransport::SetResponder(Responder responder) {
  std::lock_guard<std::mutex> lock(mutex_);
  responder_ = std::move(responder);
}

FakeTransport& Transport() {
  static auto* transport = [] {
    auto* t = new FakeTransport();
    t->Reset();
    return t;
  }();
  return *transport;
}

}  // namespace fake_platform

namespace nativescript::common::platform {

void Log(std::string_view message) {
  std::lock_guard<std::mutex> lock(Mutex());
  Logged().emplace_back(message);
}

bool TraceEnabled(TraceCategory) {
  std::lock_guard<std::mutex> lock(Mutex());
  return traceEnabled;
}

void Trace(TraceCategory, std::string_view message) {
  std::lock_guard<std::mutex> lock(Mutex());
  Traced().emplace_back(message);
}

// Enough of WHATWG URL parsing for the tests: http(s) URLs pass through with
// the scheme and host lowercased, anything else is not a URL.
std::string NormalizeHttpModuleUrl(const std::string& input) {
  std::string url = input;
  const size_t schemeEnd = url.find("://");
  if (schemeEnd == std::string::npos) {
    return "";
  }
  const size_t hostEnd = url.find_first_of("/?#", schemeEnd + 3);
  const size_t lowerEnd = hostEnd == std::string::npos ? url.size() : hostEnd;
  for (size_t i = 0; i < lowerEnd; i++) {
    url[i] =
        static_cast<char>(std::tolower(static_cast<unsigned char>(url[i])));
  }
  if (!StartsWith(url, "http://") && !StartsWith(url, "https://")) {
    return "";
  }
  if (hostEnd == std::string::npos) {
    url += "/";
  }
  return url;
}

std::string HttpUrlOrigin(const std::string& url) {
  const std::string normalized = NormalizeHttpModuleUrl(url);
  if (normalized.empty()) {
    return "";
  }
  const size_t schemeEnd = normalized.find("://");
  const size_t hostEnd = normalized.find_first_of("/?#", schemeEnd + 3);
  return normalized.substr(0, hostEnd);
}

}  // namespace nativescript::common::platform

namespace nativescript::common::platform {

http::HttpLoaderConfig ReadHttpLoaderConfig() {
  std::lock_guard<std::mutex> lock(Mutex());
  return Config();
}

http::ModuleTransport& HttpTransport() { return fake_platform::Transport(); }

}  // namespace nativescript::common::platform

namespace nativescript::common::platform {

std::shared_ptr<const LoaderConfig> LoaderSnapshot() {
  return std::make_shared<const LoaderConfig>(LoaderConfigStorage());
}

std::optional<FileInfo> Stat(std::string_view logicalPath) {
  fake_platform::statCalls++;
  std::lock_guard<std::mutex> lock(Mutex());
  auto it = Files().find(logicalPath);
  if (it == Files().end()) {
    const std::string_view dir =
        logicalPath == "/" ? std::string_view() : logicalPath;
    for (auto below = Files().lower_bound(dir);
         below != Files().end() &&
         std::string_view(below->first).substr(0, dir.size()) == dir;
         ++below) {
      if (below->first.size() > dir.size() && below->first[dir.size()] == '/') {
        return FileInfo{false, 0, std::string()};
      }
    }
    return std::nullopt;
  }
  return FileInfo{!it->second.directory, it->second.contents.size(),
                  it->second.freshnessToken};
}

bool ReadFile(std::string_view logicalPath, std::string& out) {
  fake_platform::readCalls++;
  std::lock_guard<std::mutex> lock(Mutex());
  auto it = Files().find(std::string(logicalPath));
  if (it == Files().end() || !it->second.readable) {
    return false;
  }
  out = it->second.contents;
  return true;
}

void ApplyThreadPriority(ThreadPriority) {
  fake_platform::threadPriorityCalls++;
}

void RunJob(const std::function<void()>& job) {
  fake_platform::runJobCalls++;
  std::function<void()> hook;
  {
    std::lock_guard<std::mutex> lock(Mutex());
    hook = RunJobHook();
  }
  if (hook) {
    hook();
  }
  job();
}

}  // namespace nativescript::common::platform
