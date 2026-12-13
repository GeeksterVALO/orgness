#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "llm/config.hpp"
#include "llm/global_config.hpp"
#include "llm/tools.hpp"

namespace orgness::llm {

// Strips scripts/styles/tags from HTML and decodes common entities into clean text.
std::string HtmlToCleanText(std::string_view html);

// Returns true if the URL's host is loopback, link-local, RFC1918 private, or
// resolves to any non-public IP address (SSRF defense).
bool IsBlockedWebUrl(std::string_view url,
                     bool allow_loopback = false,
                     std::string* reason_out = nullptr);

// Registers web_fetch (built-in libcurl) and web_search (Tavily / Brave / SearXNG
// configured under * WebSearch in config.org).
void RegisterWebTools(ToolRegistry& registry,
                      SecretCache* secret_cache,
                      std::function<GlobalConfig()> get_config,
                      bool allow_loopback_for_tests = false);

}  // namespace orgness::llm
