#include "llm/config.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <unordered_set>
#include <vector>

namespace orgness::llm {

namespace {


std::string_view TrimWs(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

std::string ToLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string StripTrailingSlashes(std::string_view url) {
  while (!url.empty() && url.back() == '/') {
    url.remove_suffix(1);
  }
  return std::string(url);
}

std::string DefaultBaseUrl(WireProtocol protocol) {
  return (protocol == WireProtocol::AnthropicMessages)
             ? "https://api.anthropic.com"
             : "https://api.openai.com/v1";
}

// Extracts scheme://authority (lowercased) to guard against leaking credentials
// across distinct endpoint hosts when a branch overrides BASE_URL.
std::string UrlOrigin(std::string_view url) {
  const size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return ToLowerAscii(url);
  }
  const size_t host_start = scheme_end + 3;
  size_t host_end = url.find_first_of("/?#", host_start);
  if (host_end == std::string_view::npos) {
    host_end = url.size();
  }
  return ToLowerAscii(url.substr(0, host_end));
}

bool HasHttpScheme(std::string_view url) {
  if (url.size() <= 7) {
    return false;
  }
  const std::string low = ToLowerAscii(url.substr(0, 8));
  return low.starts_with("https://") || low.starts_with("http://");
}

std::optional<double> ParseDouble(std::string_view sv) {
  const std::string s(TrimWs(sv));
  if (s.empty()) {
    return std::nullopt;
  }
  char* end = nullptr;
  errno = 0;
  const double v = std::strtod(s.c_str(), &end);
  if (errno != 0 || end != s.c_str() + s.size() || !std::isfinite(v)) {
    return std::nullopt;
  }
  return v;
}

std::optional<int> ParseInt(std::string_view sv) {
  const std::string s(TrimWs(sv));
  if (s.empty()) {
    return std::nullopt;
  }
  char* end = nullptr;
  errno = 0;
  const long v = std::strtol(s.c_str(), &end, 10);
  if (errno != 0 || end != s.c_str() + s.size()) {
    return std::nullopt;
  }
  return static_cast<int>(v);
}

struct ScopeLayer {
  std::function<std::optional<std::string_view>(std::string_view)> get;
};


}  // namespace

ConfigResult ResolveConfig(const org::OrgDocument& doc,
                           std::string_view node_id,
                           const GlobalConfig* global_cfg) {
  // Layers ordered from nearest (target node) to broadest (global config.org).
  std::vector<ScopeLayer> layers;
  ConfigResult res;

  auto maybe_append_profile = [&](std::optional<std::string_view> raw_prof) -> bool {
    if (!raw_prof.has_value()) {
      return true;
    }
    const std::string_view pname = TrimWs(*raw_prof);
    if (pname.empty() || org::EqualsIgnoreCaseAscii(pname, "none")) {
      return true;
    }
    if (res.config.profile_name.empty()) {
      res.config.profile_name.assign(pname);
    }
    if (global_cfg == nullptr) {
      return true;
    }
    const ConfigEntry* prof = global_cfg->FindProfile(pname);
    if (!prof) {
      res.error = "unknown PROFILE: " + std::string(pname);
      return false;
    }
    layers.push_back({[prof](std::string_view key) { return prof->Get(key); }});
    return true;
  };

  std::unordered_set<std::string> seen;
  const org::OrgNode* cur = doc.Find(node_id);
  while (cur && seen.insert(cur->id).second) {
    const org::OrgNode* captured = cur;
    layers.push_back({[captured](std::string_view key) {
      return org::GetProperty(*captured, key);
    }});
    if (!maybe_append_profile(org::GetProperty(*captured, "PROFILE"))) {
      return res;
    }
    cur = cur->parent_id.empty() ? nullptr : doc.Find(cur->parent_id);
  }
  layers.push_back({[&doc](std::string_view key) {
    return doc.GetFileKeyword(key);
  }});
  if (!maybe_append_profile(doc.GetFileKeyword("PROFILE"))) {
    return res;
  }
  if (global_cfg != nullptr && global_cfg->loaded) {
    layers.push_back({[global_cfg](std::string_view key) {
      return global_cfg->GetDefault(key);
    }});
    if (!maybe_append_profile(global_cfg->GetDefault("PROFILE"))) {
      return res;
    }
  }

  auto lookup = [&](std::string_view key, size_t max_layer_inclusive,
                    size_t* found_layer = nullptr)
      -> std::optional<std::string_view> {
    const size_t limit = std::min(max_layer_inclusive + 1, layers.size());
    for (size_t i = 0; i < limit; ++i) {
      if (const auto raw = layers[i].get(key)) {
        const std::string_view trimmed = TrimWs(*raw);
        if (!trimmed.empty()) {
          if (found_layer) {
            *found_layer = i;
          }
          return trimmed;
        }
      }
    }
    return std::nullopt;
  };

  const size_t last = layers.size() - 1;

  // 1. Resolve PROVIDER and find the furthest layer sharing that same provider
  //    (skipping intermediate layers that do not redeclare PROVIDER).
  size_t provider_layer = last;
  if (const auto prov = lookup("PROVIDER", last, &provider_layer)) {
    res.config.provider_name = ToLowerAscii(*prov);
  } else {
    res.config.provider_name = "openai";
  }
  res.config.protocol = (res.config.provider_name == "anthropic")
                            ? WireProtocol::AnthropicMessages
                            : WireProtocol::OpenAiChat;

  size_t provider_scope_end = last;
  for (size_t i = provider_layer + 1; i < layers.size(); ++i) {
    if (const auto anc_prov = layers[i].get("PROVIDER")) {
      const std::string_view t = TrimWs(*anc_prov);
      if (!t.empty() && !org::EqualsIgnoreCaseAscii(t, res.config.provider_name)) {
        provider_scope_end = i - 1;
        break;
      }
    }
  }
  // If a branch/profile set a non-default provider while trailing broader layers
  // never declared PROVIDER, prevent inheriting an unlabelled OpenAI BASE_URL /
  // key command from those trailing layers.
  if (res.config.provider_name != "openai") {
    while (provider_scope_end > provider_layer &&
           !layers[provider_scope_end].get("PROVIDER").has_value()) {
      --provider_scope_end;
    }
  }

  // 2. Resolve BASE_URL strictly within the active provider boundary.
  size_t base_url_layer = provider_scope_end;
  if (const auto url = lookup("BASE_URL", provider_scope_end, &base_url_layer)) {
    res.config.base_url = StripTrailingSlashes(*url);
  } else {
    res.config.base_url = DefaultBaseUrl(res.config.protocol);
  }
  const std::string active_origin = UrlOrigin(res.config.base_url);

  // Stop inheriting READ_API_KEY_COMMAND if an ancestor declares a different
  // BASE_URL host within the same provider.
  size_t key_scope_end = provider_scope_end;
  for (size_t i = base_url_layer + 1; i <= provider_scope_end; ++i) {
    if (const auto anc_url = layers[i].get("BASE_URL")) {
      const std::string_view t = TrimWs(*anc_url);
      if (!t.empty() && UrlOrigin(StripTrailingSlashes(t)) != active_origin) {
        key_scope_end = i - 1;
        break;
      }
    }
  }
  if (active_origin != UrlOrigin(DefaultBaseUrl(res.config.protocol))) {
    while (key_scope_end > base_url_layer &&
           !layers[key_scope_end].get("BASE_URL").has_value()) {
      --key_scope_end;
    }
  }

  // 3. Resolve READ_API_KEY_COMMAND within key_scope_end.
  if (const auto cmd = lookup("READ_API_KEY_COMMAND", key_scope_end)) {
    if (!org::EqualsIgnoreCaseAscii(*cmd, "none")) {
      res.config.read_api_key_command = std::string(*cmd);
    }
  }

  // 4. Resolve model and generation parameters.
  if (const auto model = lookup("MODEL", last)) {
    res.config.model = std::string(*model);
  }
  if (const auto temp = lookup("TEMPERATURE", last)) {
    const auto parsed = ParseDouble(*temp);
    if (!parsed || *parsed < 0.0 || *parsed > 2.0) {
      res.error = "invalid TEMPERATURE (expected 0.0..2.0)";
      return res;
    }
    res.config.temperature = *parsed;
  }
  if (const auto mt = lookup("MAX_TOKENS", last)) {
    const auto parsed = ParseInt(*mt);
    if (!parsed || *parsed <= 0) {
      res.error = "invalid MAX_TOKENS (expected positive integer)";
      return res;
    }
    res.config.max_tokens = *parsed;
  }
  if (const auto tb = lookup("THINKING_BUDGET", last)) {
    const auto parsed = ParseInt(*tb);
    if (!parsed || *parsed < 0) {
      res.error = "invalid THINKING_BUDGET (expected non-negative integer)";
      return res;
    }
    if (*parsed > 0) {
      res.config.thinking_budget = *parsed;
    }
  }
  if (const auto re = lookup("REASONING_EFFORT", last)) {
    const std::string low = ToLowerAscii(*re);
    if (low != "none" && low != "minimal" && low != "low" && low != "medium" &&
        low != "high" && low != "xhigh" && low != "max") {
      res.error =
          "invalid REASONING_EFFORT (expected none, minimal, low, medium, "
          "high, xhigh, or max)";
      return res;
    }
    res.config.reasoning_effort = low;
  }
  if (const auto ms = lookup("MAX_TOOL_STEPS", last)) {
    const auto parsed = ParseInt(*ms);
    if (!parsed || *parsed < 0) {
      res.error =
          "invalid MAX_TOOL_STEPS (expected non-negative integer; 0 = unlimited)";
      return res;
    }
    res.config.max_tool_steps = *parsed;
  }
  if (const auto mm = lookup("MERGE_MODE", last)) {
    if (org::EqualsIgnoreCaseAscii(*mm, "leaf")) {
      res.config.merge_leaf_only = true;
    } else if (org::EqualsIgnoreCaseAscii(*mm, "branch")) {
      res.config.merge_leaf_only = false;
    } else {
      res.error = "invalid MERGE_MODE (expected branch or leaf)";
      return res;
    }
  }
  if (const auto st = lookup("SCHEDULE_TOOLS", last)) {
    if (org::EqualsIgnoreCaseAscii(*st, "ask")) {
      res.config.schedule_tools = ToolApprovalMode::Ask;
    } else if (org::EqualsIgnoreCaseAscii(*st, "readonly")) {
      res.config.schedule_tools = ToolApprovalMode::Readonly;
    } else if (org::EqualsIgnoreCaseAscii(*st, "auto")) {
      res.config.schedule_tools = ToolApprovalMode::Auto;
    } else {
      res.error = "invalid SCHEDULE_TOOLS (expected ask, readonly, or auto)";
      return res;
    }
  }
  if (const auto cw = lookup("CONTEXT_WINDOW", last)) {
    const auto parsed = ParseInt(*cw);
    if (!parsed || *parsed < 0) {
      res.error = "invalid CONTEXT_WINDOW (expected non-negative integer)";
      return res;
    }
    res.config.context_window = *parsed;
  }
  if (const auto ct = lookup("COMPACT_THRESHOLD", last)) {
    const auto parsed = ParseDouble(*ct);
    if (!parsed || *parsed <= 0.1 || *parsed > 0.99) {
      res.error = "invalid COMPACT_THRESHOLD (expected 0.1..0.99)";
      return res;
    }
    res.config.compact_threshold = *parsed;
  }
  auto parse_price = [&](std::string_view key,
                         std::optional<double>& out_field) -> bool {
    if (const auto raw = lookup(key, last)) {
      const auto parsed = ParseDouble(*raw);
      if (!parsed || *parsed < 0.0) {
        res.error = "invalid " + std::string(key) + " (expected >= 0)";
        return false;
      }
      out_field = *parsed;
    }
    return true;
  };
  if (!parse_price("PRICE_INPUT_PER_1M", res.config.price_input_per_1m) ||
      !parse_price("PRICE_OUTPUT_PER_1M", res.config.price_output_per_1m) ||
      !parse_price("PRICE_CACHE_READ_PER_1M",
                   res.config.price_cache_read_per_1m) ||
      !parse_price("PRICE_CACHE_WRITE_PER_1M",
                   res.config.price_cache_write_per_1m)) {
    return res;
  }
  if (const auto sb = lookup("SANDBOX", last)) {
    const std::string low = ToLowerAscii(*sb);
    if (low != "none" && low != "workspace" && low != "workspace-offline") {
      res.error =
          "invalid SANDBOX (expected none, workspace, or workspace-offline)";
      return res;
    }
    res.config.sandbox_mode = low;
  }

  if (res.config.model.empty()) {
    res.error = "MODEL is not set (add #+MODEL:, #+PROFILE:, or press Alt+G)";
    return res;
  }
  if (!HasHttpScheme(res.config.base_url)) {
    res.error = "invalid BASE_URL (expected http:// or https://)";
    return res;
  }
  return res;
}


}  // namespace orgness::llm
