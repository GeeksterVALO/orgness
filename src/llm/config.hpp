#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "llm/global_config.hpp"
#include "llm/types.hpp"
#include "org/document.hpp"

namespace orgness::llm {

enum class ToolApprovalMode {
  Ask,
  Readonly,
  Auto,
};

struct ResolvedConfig {
  std::string profile_name;
  std::string provider_name = "openai";
  WireProtocol protocol = WireProtocol::OpenAiChat;
  std::string base_url = "https://api.openai.com/v1";
  std::string model;
  std::string read_api_key_command;
  std::optional<double> temperature;
  std::optional<int> max_tokens;
  std::optional<int> thinking_budget;
  std::optional<std::string> reasoning_effort;
  int max_tool_steps = 0;  // 0 = unlimited.
  bool merge_leaf_only = false;
  ToolApprovalMode schedule_tools = ToolApprovalMode::Ask;
  int context_window = 0;  // 0 = unknown.
  double compact_threshold = 0.80;
  std::optional<double> price_input_per_1m;
  std::optional<double> price_output_per_1m;
  std::optional<double> price_cache_read_per_1m;
  std::optional<double> price_cache_write_per_1m;
  std::string sandbox_mode = "none";  // none | workspace | workspace-offline
};

struct ConfigResult {
  ResolvedConfig config;
  std::string error;

  bool Ok() const { return error.empty(); }
};

// Resolves LLM configuration inheriting along node -> parent -> ... -> root ->
// file preamble #+keywords -> named PROFILE -> global config.org defaults.
// Enforces provider-boundary and endpoint-host scoping so BASE_URL and
// READ_API_KEY_COMMAND never leak across different providers or hosts.
ConfigResult ResolveConfig(const org::OrgDocument& doc,
                           std::string_view node_id,
                           const GlobalConfig* global_cfg = nullptr);

class SecretCache {
 public:
  // Resolves an API key command via `/bin/sh -c <command>` (stdin detached to
  // /dev/null) with an in-memory cache keyed by the exact trimmed command.
  // Empty commands succeed with an empty key (unauthenticated local endpoints).
  bool Resolve(std::string_view command,
               const std::function<bool()>& cancelled,
               std::string& out_key,
               std::string& out_error,
               int timeout_ms = 15000);

  void Invalidate(std::string_view command);
  void Clear();

 private:
  std::mutex mu_;
  std::unordered_map<std::string, std::string> cache_;
};

}  // namespace orgness::llm
