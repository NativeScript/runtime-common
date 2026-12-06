#include "ns/loader/CodeCache.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>

#include "loader/CodeCacheFormat.h"
#include "ns/LoaderConfig.h"
#include "ns/Thread.h"

namespace nativescript::common::loader {

namespace {

constexpr char kMagic[4] = {'N', 'S', 'C', 'C'};

void PutU32(std::string& out, uint32_t value) {
  for (int i = 0; i < 4; i++) {
    out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  }
}

void PutU64(std::string& out, uint64_t value) {
  for (int i = 0; i < 8; i++) {
    out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  }
}

uint32_t GetU32(const uint8_t* bytes) {
  uint32_t value = 0;
  for (int i = 3; i >= 0; i--) {
    value = (value << 8) | bytes[i];
  }
  return value;
}

uint64_t GetU64(const uint8_t* bytes) {
  uint64_t value = 0;
  for (int i = 7; i >= 0; i--) {
    value = (value << 8) | bytes[i];
  }
  return value;
}

uint64_t Fnv1a64(std::string_view text) {
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 0x100000001b3ULL;
  }
  return hash;
}

bool ReadFully(int fd, void* dst, size_t length) {
  auto* out = static_cast<uint8_t*>(dst);
  while (length > 0) {
    const ssize_t got = read(fd, out, length);
    if (got < 0 && errno == EINTR) {
      continue;
    }
    if (got <= 0) {
      return false;
    }
    out += got;
    length -= static_cast<size_t>(got);
  }
  return true;
}

bool WriteFully(int fd, const void* src, size_t length) {
  const auto* in = static_cast<const uint8_t*>(src);
  while (length > 0) {
    const ssize_t put = write(fd, in, length);
    if (put < 0 && errno == EINTR) {
      continue;
    }
    if (put <= 0) {
      return false;
    }
    in += put;
    length -= static_cast<size_t>(put);
  }
  return true;
}

bool IsDirectory(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// mkdir -p, creating only the missing tail: an app may not be allowed to
// mkdir, or even stat, the ancestors it was given. Another thread or process
// may create a component concurrently.
bool MakeDirectories(const std::string& dir) {
  if (dir.empty() || mkdir(dir.c_str(), 0700) == 0) {
    return true;
  }
  if (errno == EEXIST) {
    return IsDirectory(dir);
  }
  if (errno != ENOENT) {
    return false;
  }
  const size_t slash = dir.rfind('/');
  if (slash == std::string::npos || slash == 0 ||
      !MakeDirectories(dir.substr(0, slash))) {
    return false;
  }
  return (mkdir(dir.c_str(), 0700) == 0 || errno == EEXIST) && IsDirectory(dir);
}

// Whether a file of `kind` may record `format`. False for an unknown kind.
bool FormatFits(CodeCacheKind kind, uint32_t format) {
  switch (kind) {
    case CodeCacheKind::kEsModule:
      return format == static_cast<uint32_t>(ModuleFormat::kEsModule) ||
             format == static_cast<uint32_t>(ModuleFormat::kCommonJs);
    case CodeCacheKind::kClassicScript:
    case CodeCacheKind::kCommonJsFunction:
      return format == static_cast<uint32_t>(ModuleFormat::kNone);
  }
  return false;
}

// The open cache file positioned at its payload, or -1 when it is not a cache
// for exactly `entry`, in `entry.format` unless `anyFormat`. `format` is the
// one it records. Every length is checked against the expected values and
// the file's size before anything is allocated from it.
int OpenValidated(const CodeCacheEntry& entry, bool anyFormat,
                  uint32_t& payloadLength, ModuleFormat& format) {
  const int fd = open(entry.file.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return -1;
  }
  struct stat st;
  uint8_t fixed[kCodeCacheFixedHeaderBytes];
  CodeCacheHeader header;
  bool valid = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
               ReadFully(fd, fixed, sizeof(fixed)) &&
               DecodeCodeCacheFixedHeader(fixed, header) &&
               header.version == kCodeCacheFormatVersion &&
               header.kind == static_cast<uint32_t>(entry.kind) &&
               header.keyLength == entry.key.size() &&
               header.tokenLength == entry.source.freshnessToken.size() &&
               header.sourceSize == entry.source.size &&
               header.payloadLength <= INT_MAX &&
               static_cast<uint64_t>(st.st_size) ==
                   kCodeCacheFixedHeaderBytes +
                       static_cast<uint64_t>(header.keyLength) +
                       header.tokenLength + header.payloadLength;
  if (valid) {
    const bool marker =
        header.format == static_cast<uint32_t>(ModuleFormat::kCommonJs);
    valid = FormatFits(entry.kind, header.format) &&
            (header.payloadLength == 0) == marker &&
            (anyFormat || header.format == static_cast<uint32_t>(entry.format));
  }
  if (valid) {
    std::string tail(entry.key.size() + entry.source.freshnessToken.size(),
                     '\0');
    valid = ReadFully(fd, tail.data(), tail.size()) &&
            std::string_view(tail).substr(0, entry.key.size()) == entry.key &&
            std::string_view(tail).substr(entry.key.size()) ==
                entry.source.freshnessToken;
  }
  if (!valid) {
    close(fd);
    return -1;
  }
  payloadLength = header.payloadLength;
  format = static_cast<ModuleFormat>(header.format);
  return fd;
}

struct WriteJob {
  CodeCacheEntry entry;
  std::unique_ptr<uint8_t[]> payload;
  size_t length = 0;
};

void RunWriteJob(const WriteJob& job) {
  if (SourceUnchanged(job.entry.sourcePath, job.entry.source)) {
    WriteCodeCache(job.entry, job.payload.get(), job.length);
  }
}

// One utility-priority thread that writes caches in the order they were
// posted. Never destroyed: its thread waits on it for the life of the process.
class Writer {
 public:
  static Writer& Shared() {
    static Writer* writer = new Writer();
    return *writer;
  }

  void Post(WriteJob job) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!started_) {
        started_ = StartThread(
            ThreadSpec{"ns-cache-write", 0, ThreadPriority::kUtility},
            [this] { Run(); });
      }
      if (started_) {
        jobs_.push_back(std::move(job));
        ready_.notify_one();
        return;
      }
    }
    RunWriteJob(job);
  }

 private:
  [[noreturn]] void Run() {
    for (;;) {
      WriteJob job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [this] { return !jobs_.empty(); });
        job = std::move(jobs_.front());
        jobs_.pop_front();
      }
      platform::RunJob([&job] { RunWriteJob(job); });
    }
  }

  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<WriteJob> jobs_;
  bool started_ = false;
};

}  // namespace

std::string EncodeCodeCacheHeader(const CodeCacheEntry& entry,
                                  size_t payloadLength) {
  const std::string& token = entry.source.freshnessToken;
  if (entry.key.size() > UINT32_MAX || token.size() > UINT32_MAX ||
      payloadLength > UINT32_MAX) {
    return std::string();
  }
  std::string out;
  out.reserve(kCodeCacheFixedHeaderBytes + entry.key.size() + token.size());
  out.append(kMagic, sizeof(kMagic));
  PutU32(out, kCodeCacheFormatVersion);
  PutU32(out, static_cast<uint32_t>(entry.kind));
  PutU32(out, static_cast<uint32_t>(entry.key.size()));
  PutU64(out, entry.source.size);
  PutU32(out, static_cast<uint32_t>(token.size()));
  PutU32(out, static_cast<uint32_t>(payloadLength));
  PutU32(out, static_cast<uint32_t>(entry.format));
  out += entry.key;
  out += token;
  return out;
}

bool DecodeCodeCacheFixedHeader(const uint8_t* bytes, CodeCacheHeader& out) {
  if (std::memcmp(bytes, kMagic, sizeof(kMagic)) != 0) {
    return false;
  }
  out.version = GetU32(bytes + 4);
  out.kind = GetU32(bytes + 8);
  out.keyLength = GetU32(bytes + 12);
  out.sourceSize = GetU64(bytes + 16);
  out.tokenLength = GetU32(bytes + 24);
  out.payloadLength = GetU32(bytes + 28);
  out.format = GetU32(bytes + 32);
  return true;
}

std::string CodeCacheKey(std::string_view logicalPath,
                         std::string_view appRoot) {
  if (!appRoot.empty() && logicalPath.size() > appRoot.size() &&
      logicalPath.substr(0, appRoot.size()) == appRoot &&
      logicalPath[appRoot.size()] == '/') {
    return std::string(logicalPath.substr(appRoot.size() + 1));
  }
  return std::string(logicalPath);
}

std::string CodeCacheFileName(std::string_view key, CodeCacheKind kind) {
  char hex[17];
  std::snprintf(hex, sizeof(hex), "%016llx",
                static_cast<unsigned long long>(Fnv1a64(key)));
  switch (kind) {
    case CodeCacheKind::kClassicScript:
      return std::string(hex) + ".cache";
    case CodeCacheKind::kEsModule:
      return std::string(hex) + ".mcache";
    case CodeCacheKind::kCommonJsFunction:
      return std::string(hex) + ".fcache";
  }
  return std::string();
}

std::optional<CodeCacheEntry> CodeCacheEntryFor(std::string_view logicalPath,
                                                CodeCacheKind kind,
                                                const FileInfo& source,
                                                const LoaderConfig& config) {
  if (!config.codeCacheEnabled || config.codeCacheDir.empty() ||
      !source.isFile || source.freshnessToken.empty()) {
    return std::nullopt;
  }
  CodeCacheEntry entry;
  entry.key = CodeCacheKey(logicalPath, config.appRoot);
  const std::string name = CodeCacheFileName(entry.key, kind);
  if (name.empty()) {
    return std::nullopt;
  }
  entry.file = config.codeCacheDir + "/" + name;
  entry.sourcePath = std::string(logicalPath);
  entry.kind = kind;
  switch (kind) {
    case CodeCacheKind::kEsModule:
      entry.format = ModuleFormat::kEsModule;
      break;
    case CodeCacheKind::kClassicScript:
    case CodeCacheKind::kCommonJsFunction:
      entry.format = ModuleFormat::kNone;
      break;
  }
  entry.source = source;
  return entry;
}

bool HasFreshCodeCache(const CodeCacheEntry& entry) {
  uint32_t payloadLength = 0;
  ModuleFormat format = ModuleFormat::kNone;
  const int fd = OpenValidated(entry, false, payloadLength, format);
  if (fd < 0) {
    return false;
  }
  close(fd);
  return true;
}

std::optional<ModuleFormat> FreshModuleFormat(const CodeCacheEntry& entry) {
  uint32_t payloadLength = 0;
  ModuleFormat format = ModuleFormat::kNone;
  const int fd = OpenValidated(entry, true, payloadLength, format);
  if (fd < 0) {
    return std::nullopt;
  }
  close(fd);
  return format;
}

std::optional<CodeCacheBytes> LoadCodeCache(const CodeCacheEntry& entry) {
  uint32_t payloadLength = 0;
  ModuleFormat format = ModuleFormat::kNone;
  const int fd = OpenValidated(entry, false, payloadLength, format);
  if (fd < 0 || payloadLength == 0) {
    if (fd >= 0) {
      close(fd);
    }
    return std::nullopt;
  }
  CodeCacheBytes bytes;
  bytes.data.reset(new uint8_t[payloadLength]);
  bytes.length = static_cast<int>(payloadLength);
  const bool ok = ReadFully(fd, bytes.data.get(), payloadLength);
  close(fd);
  if (!ok) {
    return std::nullopt;
  }
  return bytes;
}

bool WriteCodeCache(const CodeCacheEntry& entry, const uint8_t* payload,
                    size_t length) {
  const bool marker = entry.format == ModuleFormat::kCommonJs;
  if (!FormatFits(entry.kind, static_cast<uint32_t>(entry.format)) ||
      (marker ? payload != nullptr || length != 0
              : payload == nullptr || length == 0 || length > INT_MAX)) {
    return false;
  }
  const std::string header = EncodeCodeCacheHeader(entry, length);
  const size_t slash = entry.file.rfind('/');
  if (header.empty() || slash == std::string::npos ||
      !MakeDirectories(entry.file.substr(0, slash))) {
    return false;
  }
  std::string temp = entry.file + ".XXXXXX";
  const int fd = mkstemp(temp.data());
  if (fd < 0) {
    return false;
  }
  bool ok = WriteFully(fd, header.data(), header.size()) &&
            (marker || WriteFully(fd, payload, length));
  ok = close(fd) == 0 && ok;
  ok = ok && rename(temp.c_str(), entry.file.c_str()) == 0;
  if (!ok) {
    unlink(temp.c_str());
  }
  return ok;
}

bool SourceUnchanged(std::string_view logicalPath, const FileInfo& decided) {
  const std::optional<FileInfo> now = platform::Stat(logicalPath);
  return now && now->isFile == decided.isFile && now->size == decided.size &&
         now->freshnessToken == decided.freshnessToken;
}

void PostCodeCacheWrite(CodeCacheEntry entry,
                        std::unique_ptr<uint8_t[]> payload, size_t length) {
  Writer::Shared().Post(WriteJob{std::move(entry), std::move(payload), length});
}

}  // namespace nativescript::common::loader
