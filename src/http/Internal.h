#ifndef NATIVESCRIPT_COMMON_SRC_HTTP_INTERNAL_H_
#define NATIVESCRIPT_COMMON_SRC_HTTP_INTERNAL_H_

#include <string>

#include "ns/http/ModuleFetch.h"

namespace nativescript::common::http {

// "text/javascript; charset=utf-8" → "text/javascript": parameters stripped,
// trimmed, lowercased.
std::string MimeEssence(const std::string& contentType);

// The HTML spec's JavaScript MIME type essence list.
bool IsJavaScriptMimeEssence(const std::string& essence);

// application/json, text/json, or any `+json` subtype.
bool IsJsonMimeEssence(const std::string& essence);

// Judges one response. `arrived` means a status line arrived and, for a 2xx,
// the whole body; everything else (status, MIME, emptiness) is decided here.
// `body` is moved into `result` on success.
void ClassifyModuleResponse(const std::string& url, bool arrived, int status,
                            const std::string& contentType, std::string& body,
                            ModuleFetchResult& result);

}  // namespace nativescript::common::http

#endif  // NATIVESCRIPT_COMMON_SRC_HTTP_INTERNAL_H_
