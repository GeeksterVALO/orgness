#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "llm/global_config.hpp"

namespace orgness::util {

struct HookSpec {
  std::string name;
  std::string event;  // pre_tool | post_tool | on_finish | on_approval | on_schedule
  std::string command;
  bool async = false;
  int timeout_sec = 10;
};

struct HookOutcome {
  bool blocked = false;  // True when a synchronous pre_tool hook exits with status 2.
  std::string message;
};

std::vector<HookSpec> ParseHooksFromConfig(const llm::GlobalConfig& cfg);

// Runs all hooks matching `event`. Passes `payload.dump()` on stdin and exposes
// safe ORGNESS_* metadata env vars (never API keys).
HookOutcome RunHooks(
    const std::vector<HookSpec>& hooks,
    std::string_view event,
    const nlohmann::json& payload,
    const std::vector<std::pair<std::string, std::string>>& extra_env = {});

}  // namespace orgness::util
