// platform::ParseUrl over ada, for host tests configured with NS_ADA_DIR. A
// runtime implements it the same way over its own copy of ada.

#include <optional>
#include <string>
#include <string_view>

#include "ada.h"
#include "ns/Platform.h"

namespace nativescript::common::platform {

std::optional<UrlParts> ParseUrl(std::string_view input,
                                 std::string_view base) {
  ada::result<ada::url_aggregator> url;
  if (base.empty()) {
    url = ada::parse<ada::url_aggregator>(input, nullptr);
  } else {
    auto baseUrl = ada::parse<ada::url_aggregator>(base, nullptr);
    if (!baseUrl) {
      return std::nullopt;
    }
    url = ada::parse<ada::url_aggregator>(input, &baseUrl.value());
  }
  if (!url) {
    return std::nullopt;
  }
  UrlParts parts;
  parts.href = std::string(url->get_href());
  parts.protocol = std::string(url->get_protocol());
  parts.host = std::string(url->get_host());
  parts.pathname = std::string(url->get_pathname());
  if (url->has_search()) {
    const std::string_view search = url->get_search();
    parts.query =
        search.empty() ? std::string() : std::string(search.substr(1));
  }
  return parts;
}

}  // namespace nativescript::common::platform
