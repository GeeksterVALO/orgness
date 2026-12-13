#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "llm/config.hpp"
#include "llm/types.hpp"

namespace orgness::llm {

class LlmProvider {
 public:
  virtual ~LlmProvider() = default;

  virtual TurnResult StreamTurn(
      const ResolvedConfig& config,
      std::string_view api_key,
      std::string_view system_prompt,
      const std::vector<Message>& messages,
      const std::vector<ToolSpec>& tools,
      const std::function<bool()>& cancelled,
      const std::function<void(const StreamEvent&)>& on_event) = 0;
};

std::unique_ptr<LlmProvider> MakeProvider(WireProtocol protocol);

using ProviderFactory =
    std::function<std::unique_ptr<LlmProvider>(WireProtocol)>;

// Exposed for focused unit tests of request JSON encoding.
nlohmann::json BuildOpenAiRequestJson(const ResolvedConfig& config,
                                      std::string_view system_prompt,
                                      const std::vector<Message>& messages,
                                      const std::vector<ToolSpec>& tools,
                                      bool include_stream_options = true);

nlohmann::json BuildAnthropicRequestJson(const ResolvedConfig& config,
                                         std::string_view system_prompt,
                                         const std::vector<Message>& messages,
                                         const std::vector<ToolSpec>& tools);

}  // namespace orgness::llm
