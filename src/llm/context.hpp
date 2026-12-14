#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "llm/config.hpp"
#include "llm/types.hpp"
#include "org/document.hpp"

namespace orgness::llm {

struct ContextResult {
  std::string system_prompt;
  std::vector<Message> messages;
};

struct BranchContextMetrics {
  int64_t last_input_tokens = 0;
  int64_t estimated_tail_tokens = 0;
  int64_t total_input_tokens = 0;
  int64_t total_output_tokens = 0;
  int64_t total_cache_read_tokens = 0;
  int64_t total_cache_write_tokens = 0;
  int context_window = 0;
  std::optional<double> cost_usd;

  int64_t EffectiveContextTokens() const {
    return last_input_tokens + estimated_tail_tokens;
  }
};

// Editor previews can assemble a transcript without touching linked files.
using ImageCollector = std::function<void(std::string_view, std::vector<ImageAttachment>&)>;
ContextResult AssembleContext(const org::OrgDocument& doc,
                              std::string_view target_node_id,
                              bool merge_leaf_only,
                              bool include_org_tools_hint,
                              std::string_view extra_system_prompt = {},
                              const ImageCollector& collect_images = {});

// Assembles an immutable prompt transcript for launching an assistant reply
// under target_node_id. Shared ancestors of MERGE nodes are emitted once in
// document order before diverging <branch> blocks (or source leaves when
// merge_leaf_only is true). Stops dialogue traversal at the nearest SUMMARY
// checkpoint while preserving SYSTEM prompts and :pin: nodes above it.
ContextResult BuildContext(const org::OrgDocument& doc,
                           std::string_view target_node_id,
                           const std::filesystem::path& session_dir,
                           const std::filesystem::path& fallback_dir,
                           bool merge_leaf_only,
                           bool include_org_tools_hint,
                           std::string_view extra_system_prompt = {});

// Computes branch context fill and cumulative estimated cost along the active
// branch ending at node_id.
BranchContextMetrics ComputeBranchContextMetrics(
    const org::OrgDocument& doc,
    std::string_view node_id,
    const ResolvedConfig* resolved_cfg = nullptr);

// Builds a standalone summarization request from an assembled conversation context.
ContextResult BuildCompactionRequest(const ContextResult& conversation_ctx,
                                     std::string_view focus_instruction = {});

}  // namespace orgness::llm
