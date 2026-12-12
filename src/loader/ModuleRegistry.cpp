#include "ns/loader/ModuleRegistry.h"

#include <unordered_set>
#include <utility>

#include "loader/LoaderStateInternal.h"
#include "ns/Trace.h"
#include "ns/loader/LoaderState.h"

namespace nativescript::common::loader {

namespace {

using platform::TraceCategory;

const http::CanonicalizationConfig* CanonicalizationFor(
    const ModuleLoaderState& state) {
  return state.vocabulary.canonicalizationConfigured
             ? &state.vocabulary.canonicalization
             : nullptr;
}

// Removes the module registered under `key`, which is already
// canonical: `keyOrUrl` is only what the caller asked for, for the trace.
void EraseKey(v8::Isolate* isolate, ModuleLoaderState& state,
              const std::string& keyOrUrl, const std::string& key) {
  const char* kind = IsHttpRegistryKey(key) ? "http" : "path";
  if (key != keyOrUrl) {
    NS_TRACE(TraceCategory::kEsm,
             "[resolver][remove:pre] raw=%s key=%s class=%s", keyOrUrl.c_str(),
             key.c_str(), kind);
  } else {
    NS_TRACE(TraceCategory::kEsm, "[resolver][remove:pre] key=%s class=%s",
             key.c_str(), kind);
  }
  SupersedeFileJob(state.graph, key);
  ForgetPendingJson(isolate, state, key);
  ForgetDetectedCommonJsFunction(state, state.registry.FilePathFor(key));
  const size_t before = state.registry.Size();
  if (state.registry.Erase(isolate, key)) {
    if (!IsHttpRegistryKey(key)) {
      NS_TRACE(TraceCategory::kEsm, "[resolver] removing stale module %s",
               key.c_str());
    }
  } else {
    NS_TRACE(TraceCategory::kEsm, "[resolver][remove:miss] key not found (%s)",
             key.c_str());
  }
  NS_TRACE(TraceCategory::kEsm, "[resolver][remove:post] reg %zu->%zu", before,
           state.registry.Size());
}

}  // namespace

v8::Local<v8::Module> FindRegisteredModule(v8::Isolate* isolate,
                                           const std::string& key) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr ? state->registry.Find(isolate, key)
                          : v8::Local<v8::Module>();
}

bool IsModuleRegistered(v8::Isolate* isolate, const std::string& key) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr && state->registry.Contains(key);
}

size_t RegisteredModuleCount(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr ? state->registry.Size() : 0;
}

void SetRegisteredModule(v8::Isolate* isolate, const std::string& key,
                         v8::Local<v8::Module> module, std::string filePath) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state != nullptr) {
    state->registry.Set(isolate, key, module, std::move(filePath));
  }
}

std::string RegistryKeyFor(v8::Isolate* isolate, const std::string& keyOrUrl) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return std::string();
  }
  return state->registry.CanonicalKey(keyOrUrl, LoaderConfigFor(isolate),
                                      CanonicalizationFor(*state));
}

std::string RemoveModuleFromRegistry(v8::Isolate* isolate,
                                     const std::string& keyOrUrl) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr) {
    return std::string();
  }
  std::string key = state->registry.CanonicalKey(
      keyOrUrl, LoaderConfigFor(isolate), CanonicalizationFor(*state));
  EraseKey(isolate, *state, keyOrUrl, key);
  return key;
}

std::string FindKeyForModule(v8::Isolate* isolate,
                             v8::Local<v8::Module> module) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr ? state->registry.FindKey(isolate, module)
                          : std::string();
}

std::string FindKeyForScriptId(v8::Isolate* isolate, int scriptId) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || scriptId == v8::Message::kNoScriptIdInfo) {
    return std::string();
  }
  v8::HandleScope handleScope(isolate);
  return state->registry.FindKeyWhere(
      isolate, [scriptId](v8::Local<v8::Module> module) {
        // ScriptId() aborts for any other module.
        return module->IsSourceTextModule() &&
               module->GetStatus() != v8::Module::kErrored &&
               module->ScriptId() == scriptId;
      });
}

std::string ModuleFilePathForKey(v8::Isolate* isolate, const std::string& key) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return std::string(state != nullptr ? state->registry.FilePathFor(key)
                                      : UnrecordedKeyPath(key));
}

std::vector<std::string> GetLoadedModuleUrls(v8::Isolate* isolate) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr ? state->registry.LoadedUrls()
                          : std::vector<std::string>();
}

void InvalidateModules(v8::Isolate* isolate, v8::Local<v8::Context> context,
                       const std::vector<std::string>& urls) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state == nullptr || urls.empty()) {
    return;
  }
  state->packages.Clear();
  state->requireResolutions.Clear();
  const LoaderConfig& config = LoaderConfigFor(isolate);
  std::unordered_set<std::string> seen;
  std::vector<std::string> keys;
  keys.reserve(urls.size());
  for (const std::string& url : urls) {
    if (url.empty()) {
      continue;
    }
    std::string key =
        state->registry.CanonicalKey(url, config, CanonicalizationFor(*state));
    if (!key.empty() && seen.insert(key).second) {
      keys.push_back(std::move(key));
    }
  }

  // A CommonJS file's import keys (one per query) all wrap its one require
  // cache entry, so they go together: no import may keep the old exports
  // while require() runs the file again.
  std::vector<std::string> paths;
  for (size_t i = 0, named = keys.size(); i < named; ++i) {
    std::string path(state->registry.FilePathFor(keys[i]));
    if (state->requireCache.count(path) == 0) {
      continue;
    }
    for (std::string& sibling : state->registry.KeysRecordedFor(path)) {
      if (seen.insert(sibling).second) {
        keys.push_back(std::move(sibling));
      }
    }
    paths.push_back(std::move(path));
  }

  size_t hits = 0;
  for (const std::string& key : keys) {
    const bool present =
        state->registry.Contains(key) || state->requireCache.count(key) != 0;
    hits += present ? 1 : 0;
    NS_TRACE(TraceCategory::kRegistry, "invalidate %s key=%s",
             present ? "HIT " : "MISS", key.c_str());
    RejectInvalidatedImports(isolate, context, *state, key);
    EraseKey(isolate, *state, key, key);
    state->requireCache.erase(key);
  }
  for (const std::string& path : paths) {
    state->requireCache.erase(path);
  }
  NS_TRACE(TraceCategory::kRegistry,
           "invalidate summary unique=%zu hits=%zu misses=%zu (registry "
           "now=%zu)",
           keys.size(), hits, keys.size() - hits, state->registry.Size());
}

v8::Local<v8::Module> FindRequireFacade(v8::Isolate* isolate,
                                        v8::Local<v8::Module> target) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  return state != nullptr ? state->registry.FindFacade(isolate, target)
                          : v8::Local<v8::Module>();
}

void AddRequireFacade(v8::Isolate* isolate, v8::Local<v8::Module> target,
                      v8::Local<v8::Module> facade) {
  ModuleLoaderState* state = LoaderStateFor(isolate);
  if (state != nullptr) {
    state->registry.AddFacade(isolate, target, facade);
  }
}

}  // namespace nativescript::common::loader
