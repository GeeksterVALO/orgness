#pragma once

#include <string>

#include "llm/tools.hpp"
#include "org/document.hpp"

namespace orgness::llm {

inline constexpr int kMaxSubagentDepth = 2;

// Registers the Org-native `invoke_subagent` tool on `registry`.
void RegisterSubagentTools(ToolRegistry& registry);

// Mutates `doc` on the main thread to create a collapsed child subagent branch
// under `req.parent_assistant_id` containing a {USER} prompt node (marked with
// :SUBAGENT: t and optional :THREAD: new / :PROFILE: / :MODE: plan) and its
// running {ASSISTANT} child node.
bool SpawnSubagentBranch(org::OrgDocument& doc,
                         const SubagentRequest& req,
                         std::string& out_user_id,
                         std::string& out_assistant_id,
                         std::string* error_out = nullptr);

}  // namespace orgness::llm
