#include "llm/runner.hpp"
#include "llm/instructions.hpp"
#include "llm/web_tools.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <future>
#include <utility>

namespace orgness::llm {

namespace {

constexpr size_t kToolPreviewMaxBytes = 4096;
constexpr size_t kToolModelMaxBytes = 16 * 1024;
constexpr size_t kToolModelHeadBytes = 10 * 1024;
constexpr size_t kToolModelTailBytes = 5 * 1024;
constexpr size_t kTitlePromptUserMaxBytes = 600;
constexpr size_t kTitlePromptReplyMaxBytes = 1200;
constexpr size_t kLiveToolTailMaxBytes = 4096;
constexpr size_t kLiveToolTailMaxLines = 20;
constexpr size_t kMaxParallelReadTools = 4;
constexpr auto kStreamThrottle = std::chrono::milliseconds(60);

bool IsParallelSafeTool(std::string_view name) {
  return name == "read_file" || name == "list_dir" || name == "grep" ||
         name == "org_outline" || name == "org_read_node" ||
         name == "org_get_branch" || name == "memory_read" ||
         name == "web_fetch" || name == "web_search" || name == "bg_output";
}

void AppendLiveTail(std::string& dst, std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  dst.append(chunk);
  if (dst.size() > kLiveToolTailMaxBytes * 2) {
    dst.erase(0, dst.size() - kLiveToolTailMaxBytes);
  }
  // Keep at most kLiveToolTailMaxLines trailing lines.
  size_t nl_count = 0;
  size_t cut = 0;
  for (size_t i = dst.size(); i > 0; --i) {
    if (dst[i - 1] == '\n') {
      ++nl_count;
      if (nl_count > kLiveToolTailMaxLines) {
        cut = i;
        break;
      }
    }
  }
  if (cut > 0) {
    dst.erase(0, cut);
  }
  if (dst.size() > kLiveToolTailMaxBytes) {
    size_t start = dst.size() - kLiveToolTailMaxBytes;
    while (start < dst.size() &&
           (static_cast<unsigned char>(dst[start]) & 0xC0) == 0x80) {
      ++start;
    }
    dst.erase(0, start);
  }
}

std::string TruncateUtf8Prefix(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) {
    return std::string(s);
  }
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  return std::string(s.substr(0, cut));
}

std::string TruncateUtf8Suffix(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) {
    return std::string(s);
  }
  size_t start = s.size() - max_bytes;
  while (start < s.size() &&
         (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80) {
    ++start;
  }
  return std::string(s.substr(start));
}

std::string SanitizeGeneratedTitle(std::string_view raw) {
  size_t pos = 0;
  std::string_view chosen;
  while (pos < raw.size()) {
    const size_t nl = raw.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? raw.size() : nl;
    std::string_view line = raw.substr(pos, end - pos);
    auto is_trim_front = [](char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '#' || c == '*' ||
             c == '-' || c == '"' || c == '\'' || c == '`';
    };
    auto is_trim_back = [](char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '"' || c == '\'' ||
             c == '`' || c == '.' || c == ':';
    };
    while (!line.empty()) {
      if (is_trim_front(line.front())) {
        line.remove_prefix(1);
      } else if (line.starts_with("«")) {
        line.remove_prefix(2);
      } else {
        break;
      }
    }
    while (!line.empty()) {
      if (is_trim_back(line.back())) {
        line.remove_suffix(1);
      } else if (line.ends_with("»")) {
        line.remove_suffix(2);
      } else {
        break;
      }
    }
    if (!line.empty()) {
      chosen = line;
      break;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return std::string(chosen);
}

std::string GenerateTitleWithLlm(LlmProvider& provider,
                                 const ResolvedConfig& base_config,
                                 std::string_view api_key,
                                 std::string_view user_text,
                                 std::string_view reply_text,
                                 const std::function<bool()>& is_cancelled,
                                 Usage& total_usage,
                                 std::string_view run_id) {
  ResolvedConfig cfg = base_config;
  cfg.thinking_budget.reset();
  if (cfg.reasoning_effort.has_value()) {
    cfg.reasoning_effort = "none";
  }
  cfg.temperature = 0.2;
  cfg.max_tokens = 256;

  static constexpr std::string_view kSys =
      "Generate a concise, informative heading title (3 to 7 words) summarizing "
      "the assistant reply in the same language as the conversation. Output "
      "ONLY the plain title text: no quotes, no markdown formatting, no "
      "leading symbols, and no trailing period.";
  Message prompt;
  prompt.role = Role::User;
  if (!user_text.empty()) {
    prompt.text = "Prompt:\n" +
                  TruncateUtf8Prefix(user_text, kTitlePromptUserMaxBytes) +
                  "\n\n";
  }
  prompt.text += "Reply:\n" +
                 TruncateUtf8Prefix(reply_text, kTitlePromptReplyMaxBytes);

  const TurnResult res =
      provider.StreamTurn(cfg, api_key, kSys, {prompt}, {}, is_cancelled,
                          nullptr);
  total_usage.Add(res.usage);
  if (res.stop_reason == StopReason::Error ||
      res.stop_reason == StopReason::Cancelled) {
    util::Log().debug("llm run={} title generation skipped status={} err='{}'",
                      run_id, static_cast<int>(res.stop_reason), res.error);
    return {};
  }
  std::string title = SanitizeGeneratedTitle(res.text);
  util::Log().debug("llm run={} generated title='{}'", run_id, title);
  return title;
}

std::string StripFilePrefix(std::string_view link) {
  if (link.starts_with("file:")) {
    link.remove_prefix(5);
  }
  return std::string(link);
}

void AppendPrefixedPreview(std::string_view text,
                           std::string_view prefix,
                           size_t max_lines,
                           std::vector<std::string>& out) {
  size_t pos = 0;
  size_t added = 0;
  while (pos <= text.size() && added < max_lines) {
    const size_t nl = text.find('\n', pos);
    const bool eof = (nl == std::string_view::npos);
    std::string_view line =
        eof ? text.substr(pos) : text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    std::string row(prefix);
    row += TruncateUtf8Prefix(line, 160);
    if (line.size() > 160) {
      row += "…";
    }
    out.push_back(std::move(row));
    ++added;
    if (eof) {
      return;
    }
    pos = nl + 1;
  }
  if (pos <= text.size()) {
    out.push_back(std::string(prefix) + "…");
  }
}

ApprovalRequest BuildApprovalRequest(uint64_t id,
                                     const std::string& assistant_id,
                                     const ToolCall& tc,
                                     const std::filesystem::path& workspace_dir) {
  ApprovalRequest req;
  req.id = id;
  req.assistant_node_id = assistant_id;
  req.tool_name = tc.name;
  req.workspace_dir = workspace_dir.string();
  const nlohmann::json args =
      tc.arguments_json.empty()
          ? nlohmann::json::object()
          : nlohmann::json::parse(tc.arguments_json, nullptr, false);
  if (args.is_object()) {
    if (tc.name == "run_command" && args.contains("command") &&
        args["command"].is_string()) {
      const std::string& cmd = args["command"].get_ref<const std::string&>();
      req.summary = TruncateUtf8Prefix(cmd, 60);
      AppendPrefixedPreview(cmd, "$ ", 6, req.preview_lines);
      if (args.contains("timeout_sec") && args["timeout_sec"].is_number_integer()) {
        req.preview_lines.push_back(
            "timeout: " + std::to_string(args["timeout_sec"].get<int>()) + "s");
      }
      return req;
    }
    if (tc.name == "edit_file" && args.contains("path") &&
        args["path"].is_string()) {
      req.summary = args["path"].get<std::string>();
      if (args.contains("replace_all") && args["replace_all"].is_boolean() &&
          args["replace_all"].get<bool>()) {
        req.preview_lines.push_back("(replace_all = true)");
      }
      if (args.contains("old_string") && args["old_string"].is_string()) {
        AppendPrefixedPreview(args["old_string"].get_ref<const std::string&>(),
                              "- ", 5, req.preview_lines);
      }
      if (args.contains("new_string") && args["new_string"].is_string()) {
        AppendPrefixedPreview(args["new_string"].get_ref<const std::string&>(),
                              "+ ", 5, req.preview_lines);
      }
      return req;
    }
    if (tc.name == "write_file" && args.contains("path") &&
        args["path"].is_string()) {
      req.summary = args["path"].get<std::string>();
      if (args.contains("content") && args["content"].is_string()) {
        const std::string& c = args["content"].get_ref<const std::string&>();
        req.preview_lines.push_back(std::to_string(c.size()) + " bytes");
        AppendPrefixedPreview(c, "+ ", 8, req.preview_lines);
      }
      return req;
    }
    if (tc.name == "org_schedule") {
      req.summary = args.value("node_id", std::string("current"));
    } else if (tc.name == "org_add_todo") {
      req.summary = args.value("title", std::string("TODO"));
    } else if (tc.name == "org_set_status") {
      req.summary = args.value("node_id", std::string{}) + " -> " +
                    args.value("keyword", std::string{});
    } else if (tc.name == "bg_stop") {
      req.summary = args.value("id", std::string{});
    }
    AppendPrefixedPreview(args.dump(2), "", 8, req.preview_lines);
  } else {
    AppendPrefixedPreview(tc.arguments_json, "", 8, req.preview_lines);
  }
  return req;
}

}  // namespace

RunManager::RunManager(std::function<void()> on_wakeup,
                       ProviderFactory provider_factory)
    : on_wakeup_(std::move(on_wakeup)),
      provider_factory_(provider_factory ? std::move(provider_factory)
                                         : ProviderFactory(MakeProvider)) {
  RegisterReadOnlyOrgTools(tools_);
  RegisterInteractiveAndOrgMutationTools(tools_);
  RegisterFileTools(tools_);
  RegisterMemoryTools(tools_);
  RegisterBgProcessTools(tools_, &bg_processes_);
  RegisterWebTools(tools_, &secret_cache_,
                   [this]() { return GetGlobalConfig(); });
  RegisterSubagentTools(tools_);
}

RunManager::~RunManager() {
  CancelAllAndJoin();
  bg_processes_.StopAll();
  mcp_manager_.ShutdownAll();
}

void RunManager::SyncMcpTools(const GlobalConfig& cfg,
                              std::vector<std::string>* errors_out) {
  mcp_manager_.SyncFromConfig(cfg, tools_, &secret_cache_, errors_out);
}

void RunManager::SetGlobalConfigGetter(std::function<GlobalConfig()> getter) {
  const std::lock_guard<std::mutex> lock(cfg_getter_mu_);
  get_global_config_ = std::move(getter);
}

GlobalConfig RunManager::GetGlobalConfig() {
  std::function<GlobalConfig()> getter;
  {
    const std::lock_guard<std::mutex> lock(cfg_getter_mu_);
    getter = get_global_config_;
  }
  if (getter) {
    return getter();
  }
  return LoadGlobalConfig();
}

bool RunManager::StartRun(RunRequest req) {
  if (req.assistant_node_id.empty() || active_.contains(req.assistant_node_id)) {
    return false;
  }
  auto run = std::make_unique<ActiveRun>();
  run->assistant_node_id = req.assistant_node_id;
  run->parent_run_id = req.parent_run_id;
  ActiveRun* raw = run.get();
  const std::string key = req.assistant_node_id;
  active_.emplace(key, std::move(run));
  raw->worker = std::thread(
      [this, raw, r = std::move(req)]() mutable { WorkerMain(raw, std::move(r)); });
  return true;
}

void RunManager::Notify(ActiveRun* run, bool immediate) {
  if (!on_wakeup_) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  bool should_fire = immediate;
  if (!immediate && (now - run->last_wakeup) >= kStreamThrottle) {
    should_fire = true;
  }
  if (should_fire) {
    run->last_wakeup = now;
    on_wakeup_();
  }
}

bool RunManager::RequestApproval(ActiveRun* run,
                                 const ToolCall& tc,
                                 std::string_view suggested_pattern,
                                 const std::filesystem::path& workspace_dir,
                                 const std::vector<util::HookSpec>& hooks,
                                 const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingApprovalEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(approval_mu_);
    entry = std::make_shared<PendingApprovalEntry>();
    entry->request = BuildApprovalRequest(
        next_approval_id_++, run->assistant_node_id, tc, workspace_dir);
    entry->request.suggested_pattern =
        suggested_pattern.empty() ? tc.name : std::string(suggested_pattern);
    approval_queue_.push_back(entry);
  }
  if (!hooks.empty()) {
    const nlohmann::json payload = {
        {"event", "on_approval"},
        {"assistant_node_id", run->assistant_node_id},
        {"tool", tc.name},
        {"summary", entry->request.summary},
        {"workspace", workspace_dir.string()},
    };
    (void)util::RunHooks(hooks, "on_approval", payload,
                         {{"ORGNESS_TOOL", tc.name},
                          {"ORGNESS_WORKSPACE", workspace_dir.string()},
                          {"ORGNESS_NODE_ID", run->assistant_node_id}});
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = true;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);

  bool approved = false;
  {
    std::unique_lock<std::mutex> lock(approval_mu_);
    approval_cv_.wait(lock, [&]() { return entry->decided || is_cancelled(); });
    if (entry->decided) {
      approved = entry->approved;
    } else {
      entry->cancelled = true;
      auto it = std::find(approval_queue_.begin(), approval_queue_.end(), entry);
      if (it != approval_queue_.end()) {
        approval_queue_.erase(it);
      }
    }
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = false;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);
  return approved;
}

std::optional<ApprovalRequest> RunManager::PendingApproval() {
  const std::lock_guard<std::mutex> lock(approval_mu_);
  while (!approval_queue_.empty() &&
         (approval_queue_.front()->decided ||
          approval_queue_.front()->cancelled)) {
    approval_queue_.pop_front();
  }
  if (approval_queue_.empty()) {
    return std::nullopt;
  }
  return approval_queue_.front()->request;
}

void RunManager::ResolveApproval(uint64_t id, ApprovalDecision decision) {
  {
    const std::lock_guard<std::mutex> lock(approval_mu_);
    for (auto it = approval_queue_.begin(); it != approval_queue_.end(); ++it) {
      if ((*it)->request.id != id) {
        continue;
      }
      (*it)->decided = true;
      (*it)->approved = (decision != ApprovalDecision::Deny);
      if (decision == ApprovalDecision::AllowSession) {
        const std::string tool = (*it)->request.tool_name;
        const std::string pat = (*it)->request.suggested_pattern;
        PolicyRule rule;
        rule.effect = PolicyEffect::Allow;
        rule.tool_glob = tool;
        if (!pat.empty() && pat != tool) {
          rule.arg_globs.push_back(pat);
        }
        session_policy_rules_.push_back(rule);
        // Auto-approve any other queued requests matching the same tool+pattern.
        for (auto& other : approval_queue_) {
          if (!other->decided && other->request.tool_name == tool &&
              (pat == tool || other->request.suggested_pattern == pat)) {
            other->decided = true;
            other->approved = true;
          }
        }
      }
      approval_queue_.erase(
          std::remove_if(approval_queue_.begin(), approval_queue_.end(),
                         [](const auto& e) { return e->decided || e->cancelled; }),
          approval_queue_.end());
      break;
    }
  }
  approval_cv_.notify_all();
}

QuestionAnswer RunManager::RequestQuestion(
    ActiveRun* run,
    QuestionRequest req,
    const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingQuestionEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(question_mu_);
    entry = std::make_shared<PendingQuestionEntry>();
    req.id = next_question_id_++;
    req.assistant_node_id = run->assistant_node_id;
    entry->request = std::move(req);
    question_queue_.push_back(entry);
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = true;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);

  QuestionAnswer ans;
  {
    std::unique_lock<std::mutex> lock(question_mu_);
    question_cv_.wait(lock, [&]() { return entry->answered || is_cancelled(); });
    if (entry->answered) {
      ans = std::move(entry->answer);
    } else {
      entry->cancelled = true;
      ans.cancelled = true;
      auto it = std::find(question_queue_.begin(), question_queue_.end(), entry);
      if (it != question_queue_.end()) {
        question_queue_.erase(it);
      }
    }
  }
  {
    const std::lock_guard<std::mutex> lock(run->mu);
    run->waiting_approval = false;
    run->live_dirty = true;
  }
  Notify(run, /*immediate=*/true);
  return ans;
}

std::optional<QuestionRequest> RunManager::PendingQuestion() {
  const std::lock_guard<std::mutex> lock(question_mu_);
  while (!question_queue_.empty() &&
         (question_queue_.front()->answered ||
          question_queue_.front()->cancelled)) {
    question_queue_.pop_front();
  }
  if (question_queue_.empty()) {
    return std::nullopt;
  }
  return question_queue_.front()->request;
}

void RunManager::ResolveQuestion(uint64_t id, QuestionAnswer answer) {
  {
    const std::lock_guard<std::mutex> lock(question_mu_);
    for (auto& e : question_queue_) {
      if (e->request.id == id) {
        e->answer = std::move(answer);
        e->answered = true;
        break;
      }
    }
    question_queue_.erase(
        std::remove_if(question_queue_.begin(), question_queue_.end(),
                       [](const auto& e) { return e->answered || e->cancelled; }),
        question_queue_.end());
  }
  question_cv_.notify_all();
}

ToolOutput RunManager::RequestOrgMutation(
    ActiveRun* run,
    OrgMutationRequest req,
    const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingOrgMutationEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(org_mut_mu_);
    entry = std::make_shared<PendingOrgMutationEntry>();
    req.id = next_org_mut_id_++;
    req.assistant_node_id = run->assistant_node_id;
    entry->request = std::move(req);
    org_mut_queue_.push_back(entry);
  }
  Notify(run, /*immediate=*/true);

  ToolOutput out;
  {
    std::unique_lock<std::mutex> lock(org_mut_mu_);
    org_mut_cv_.wait(lock, [&]() { return entry->resolved || is_cancelled(); });
    if (entry->resolved) {
      out = std::move(entry->output);
    } else {
      entry->cancelled = true;
      out = ToolOutput{"cancelled", true, "org_mutation", "", true};
      auto it = std::find(org_mut_queue_.begin(), org_mut_queue_.end(), entry);
      if (it != org_mut_queue_.end()) {
        org_mut_queue_.erase(it);
      }
    }
  }
  return out;
}

std::vector<OrgMutationRequest> RunManager::DrainOrgMutations() {
  std::vector<OrgMutationRequest> out;
  const std::lock_guard<std::mutex> lock(org_mut_mu_);
  for (auto& e : org_mut_queue_) {
    if (!e->dispatched && !e->resolved && !e->cancelled) {
      e->dispatched = true;
      out.push_back(e->request);
    }
  }
  return out;
}

void RunManager::ResolveOrgMutation(uint64_t id, ToolOutput output) {
  {
    const std::lock_guard<std::mutex> lock(org_mut_mu_);
    for (auto& e : org_mut_queue_) {
      if (e->request.id == id) {
        e->output = std::move(output);
        e->resolved = true;
        break;
      }
    }
    org_mut_queue_.erase(
        std::remove_if(org_mut_queue_.begin(), org_mut_queue_.end(),
                       [](const auto& e) { return e->resolved || e->cancelled; }),
        org_mut_queue_.end());
  }
  org_mut_cv_.notify_all();
}

ToolOutput RunManager::RequestSubagent(
    ActiveRun* run,
    SubagentRequest req,
    const std::function<bool()>& is_cancelled) {
  std::shared_ptr<PendingSubagentEntry> entry;
  {
    const std::lock_guard<std::mutex> lock(subagent_mu_);
    entry = std::make_shared<PendingSubagentEntry>();
    req.id = next_subagent_id_++;
    req.parent_assistant_id = run->assistant_node_id;
    entry->request = std::move(req);
    subagent_queue_.push_back(entry);
  }
  Notify(run, /*immediate=*/true);

  ToolOutput out;
  {
    std::unique_lock<std::mutex> lock(subagent_mu_);
    subagent_cv_.wait(lock, [&]() { return entry->resolved || is_cancelled(); });
    if (entry->resolved) {
      out = std::move(entry->output);
    } else {
      entry->cancelled = true;
      out = ToolOutput{"subagent cancelled", true, "invoke_subagent", "", true};
      auto it = std::find(subagent_queue_.begin(), subagent_queue_.end(), entry);
      if (it != subagent_queue_.end()) {
        subagent_queue_.erase(it);
      }
    }
  }
  return out;
}

std::vector<SubagentRequest> RunManager::DrainSubagentSpawns() {
  std::vector<SubagentRequest> out;
  const std::lock_guard<std::mutex> lock(subagent_mu_);
  for (auto& e : subagent_queue_) {
    if (!e->dispatched && !e->resolved && !e->cancelled) {
      e->dispatched = true;
      out.push_back(e->request);
    }
  }
  return out;
}

void RunManager::ResolveSubagent(uint64_t id, ToolOutput output) {
  {
    const std::lock_guard<std::mutex> lock(subagent_mu_);
    for (auto& e : subagent_queue_) {
      if (e->request.id == id) {
        e->output = std::move(output);
        e->resolved = true;
        break;
      }
    }
    subagent_queue_.erase(
        std::remove_if(subagent_queue_.begin(), subagent_queue_.end(),
                       [](const auto& e) { return e->resolved || e->cancelled; }),
        subagent_queue_.end());
  }
  subagent_cv_.notify_all();
}

void RunManager::WorkerMain(ActiveRun* run, RunRequest req) {
  auto is_cancelled = [run]() {
    return run->cancelled.load(std::memory_order_acquire);
  };
  auto finish = [&](org::NodeStatus status, std::string title,
                    std::string thinking, std::string text, Usage usage,
                    std::string error) {
    util::Log().info(
        "llm run={} finished status='{}' text_bytes={} thinking_bytes={} "
        "in_tok={} out_tok={} cache_tok={} err='{}'",
        run->assistant_node_id, org::NodeStatusLabel(status), text.size(),
        thinking.size(), usage.input_tokens, usage.output_tokens,
        usage.cache_read_tokens, error);
    if (!req.hooks.empty()) {
      const nlohmann::json payload = {
          {"event", "on_finish"},
          {"assistant_node_id", run->assistant_node_id},
          {"status", std::string(org::NodeStatusLabel(status))},
          {"title", title},
          {"error", error},
          {"workspace", req.workspace_dir.string()},
          {"session", req.session_path.string()},
          {"input_tokens", usage.input_tokens},
          {"output_tokens", usage.output_tokens},
      };
      (void)util::RunHooks(
          req.hooks, "on_finish", payload,
          {{"ORGNESS_NODE_ID", run->assistant_node_id},
           {"ORGNESS_STATUS", std::string(org::NodeStatusLabel(status))},
           {"ORGNESS_WORKSPACE", req.workspace_dir.string()},
           {"ORGNESS_SESSION", req.session_path.string()}});
    }
    {
      const std::lock_guard<std::mutex> lock(run->mu);
      run->live_dirty = false;
      run->live_tool_output.clear();
      run->final_state =
          RunFinal{status, std::move(title), std::move(thinking),
                   std::move(text), usage, std::move(error)};
      run->finished = true;
    }
    Notify(run, /*immediate=*/true);
  };

  util::Log().info("llm run={} start target={} provider='{}' model='{}' url='{}' msgs={}",
                   run->assistant_node_id, req.target_node_id,
                   req.config.provider_name, req.config.model,
                   req.config.base_url, req.context.messages.size());

  std::string api_key = std::move(req.request_key);
  std::string key_err;
  if (api_key.empty() && !secret_cache_.Resolve(req.config.read_api_key_command, is_cancelled,
                             api_key, key_err)) {
    finish(is_cancelled() ? org::NodeStatus::Cancelled : org::NodeStatus::Error,
           {}, {}, {}, {}, std::move(key_err));
    return;
  }

  auto provider = req.provider_override ? req.provider_override(req.config.protocol)
                                        : provider_factory_(req.config.protocol);
  if (!provider) {
    finish(org::NodeStatus::Error, {}, {}, {}, {},
           "provider factory returned null");
    return;
  }

  std::string last_user_text;
  for (auto it = req.context.messages.rbegin();
       it != req.context.messages.rend(); ++it) {
    if (it->role == Role::User && !it->text.empty()) {
      last_user_text = it->text;
      break;
    }
  }

  std::vector<Message> messages = std::move(req.context.messages);
  std::vector<ToolSpec> specs;
  if (!req.disable_tools) {
    for (auto& sp : tools_.Specs()) {
      if (req.plan_mode && sp.requires_approval) {
        continue;
      }
      specs.push_back(std::move(sp));
    }
  }
  if (req.plan_mode && !req.context.system_prompt.ends_with(kPlanInstruction)) {
    if (!req.context.system_prompt.empty()) req.context.system_prompt += "\n\n";
    req.context.system_prompt += kPlanInstruction;
  }
  ToolContext tool_ctx{req.doc_snapshot, req.target_node_id, req.session_path,
                       req.workspace_dir, is_cancelled,
                       req.config.sandbox_mode};
  tool_ctx.bg_processes = &bg_processes_;
  tool_ctx.on_progress = [this, run](std::string_view chunk) {
    if (chunk.empty()) {
      return;
    }
    bool fire = false;
    {
      const std::lock_guard<std::mutex> lock(run->mu);
      AppendLiveTail(run->live_tool_output, chunk);
      run->live_dirty = true;
      const auto now = std::chrono::steady_clock::now();
      if ((now - run->last_wakeup) >= kStreamThrottle) {
        run->last_wakeup = now;
        fire = true;
      }
    }
    if (fire && on_wakeup_) {
      on_wakeup_();
    }
  };
  tool_ctx.ask_question = [this, run,
                           is_cancelled](const QuestionRequest& q) {
    return RequestQuestion(run, q, is_cancelled);
  };
  tool_ctx.apply_org_mutation = [this, run,
                                 is_cancelled](const OrgMutationRequest& m) {
    return RequestOrgMutation(run, m, is_cancelled);
  };
  tool_ctx.subagent_depth = req.subagent_depth;
  const bool parent_plan_mode = req.plan_mode;
  tool_ctx.invoke_subagent = [this, run, is_cancelled,
                              parent_plan_mode](SubagentRequest s) {
    if (parent_plan_mode) {
      s.readonly = true;
    }
    return RequestSubagent(run, std::move(s), is_cancelled);
  };
  Usage total_usage;

  const int max_steps = req.config.max_tool_steps;
  for (int step = 1; max_steps <= 0 || step <= max_steps; ++step) {
    if (is_cancelled()) {
      finish(org::NodeStatus::Cancelled, {}, {}, {}, total_usage, {});
      return;
    }

    bool step_saw_thinking = false;
    auto on_event = [&](const StreamEvent& ev) {
      if (ev.kind != StreamEvent::Kind::TextDelta &&
          ev.kind != StreamEvent::Kind::ThinkingDelta) {
        return;
      }
      bool fire = false;
      {
        const std::lock_guard<std::mutex> lock(run->mu);
        if (ev.kind == StreamEvent::Kind::ThinkingDelta) {
          if (!step_saw_thinking) {
            run->live_thinking.clear();
            step_saw_thinking = true;
          }
          run->live_thinking += ev.text;
        } else {
          run->live_text += ev.text;
        }
        run->live_dirty = true;
        const auto now = std::chrono::steady_clock::now();
        if ((now - run->last_wakeup) >= kStreamThrottle) {
          run->last_wakeup = now;
          fire = true;
        }
      }
      if (fire && on_wakeup_) {
        on_wakeup_();
      }
    };

    TurnResult turn =
        provider->StreamTurn(req.config, api_key, req.context.system_prompt,
                             messages, specs, is_cancelled, on_event);
    total_usage.Add(turn.usage);

    if (turn.stop_reason == StopReason::Cancelled || is_cancelled()) {
      finish(org::NodeStatus::Cancelled, {}, std::move(turn.thinking),
             std::move(turn.text), total_usage, {});
      return;
    }
    if (turn.stop_reason == StopReason::Error) {
      if ((turn.http_status == 401 || turn.http_status == 403) &&
          !req.config.read_api_key_command.empty()) {
        secret_cache_.Invalidate(req.config.read_api_key_command);
      }
      finish(org::NodeStatus::Error, {}, std::move(turn.thinking),
             std::move(turn.text), total_usage, std::move(turn.error));
      return;
    }
    if (req.disable_tools && turn.stop_reason == StopReason::ToolUse) {
      finish(org::NodeStatus::Error, {}, {}, {}, total_usage, "Tools are disabled for this request");
      return;
    }
    if (turn.stop_reason != StopReason::ToolUse || turn.tool_calls.empty()) {
      std::string title;
      if (req.generate_title && !turn.text.empty() && !is_cancelled()) {
        {
          const std::lock_guard<std::mutex> lock(run->mu);
          run->live_thinking = turn.thinking;
          run->live_text = turn.text;
          run->live_dirty = true;
        }
        Notify(run, /*immediate=*/true);
        title = GenerateTitleWithLlm(*provider, req.config, api_key,
                                     last_user_text, turn.text, is_cancelled,
                                     total_usage, run->assistant_node_id);
      }
      finish(org::NodeStatus::Done, std::move(title), std::move(turn.thinking),
             std::move(turn.text), total_usage, {});
      return;
    }

    // Execute requested tools on the immutable session snapshot.
    CompletedStep completed;
    completed.step_number = step;
    completed.thinking = turn.thinking;
    completed.text = turn.text;

    Message assistant_msg;
    assistant_msg.role = Role::Assistant;
    assistant_msg.thinking = std::move(turn.thinking);
    assistant_msg.text = std::move(turn.text);
    assistant_msg.tool_calls = turn.tool_calls;
    messages.push_back(std::move(assistant_msg));

    const ToolApprovalMode effective_mode =
        req.require_tool_approval ? req.tool_approval_mode
                                  : ToolApprovalMode::Auto;

    auto parse_args = [](const ToolCall& tc) -> nlohmann::json {
      if (tc.arguments_json.empty()) {
        return nlohmann::json::object();
      }
      auto j = nlohmann::json::parse(tc.arguments_json, nullptr, false);
      return j.is_discarded() ? nlohmann::json::object() : std::move(j);
    };

    auto eval_policy = [&](const ToolCall& tc,
                           const nlohmann::json& args_obj) -> PolicyDecision {
      std::vector<PolicyRule> session_rules_snap;
      {
        const std::lock_guard<std::mutex> lock(approval_mu_);
        session_rules_snap = session_policy_rules_;
      }
      return req.policy.Evaluate(
          tc.name, args_obj, tools_.RequiresApproval(tc.name),
          req.workspace_dir, req.plan_mode, effective_mode, session_rules_snap);
    };

    auto run_pre_hook = [&](const ToolCall& tc,
                            const nlohmann::json& args_obj) -> util::HookOutcome {
      if (req.hooks.empty()) {
        return {};
      }
      const nlohmann::json payload = {
          {"event", "pre_tool"},
          {"assistant_node_id", run->assistant_node_id},
          {"tool", tc.name},
          {"args", args_obj},
          {"workspace", req.workspace_dir.string()},
          {"session", req.session_path.string()},
      };
      return util::RunHooks(req.hooks, "pre_tool", payload,
                            {{"ORGNESS_TOOL", tc.name},
                             {"ORGNESS_WORKSPACE", req.workspace_dir.string()},
                             {"ORGNESS_SESSION", req.session_path.string()},
                             {"ORGNESS_NODE_ID", run->assistant_node_id}});
    };

    auto run_post_hook = [&](const ToolCall& tc, const nlohmann::json& args_obj,
                             const ToolOutput& out) {
      if (req.hooks.empty()) {
        return;
      }
      const nlohmann::json payload = {
          {"event", "post_tool"},
          {"assistant_node_id", run->assistant_node_id},
          {"tool", tc.name},
          {"args", args_obj},
          {"is_error", out.is_error},
          {"summary", out.summary},
          {"workspace", req.workspace_dir.string()},
          {"session", req.session_path.string()},
      };
      (void)util::RunHooks(req.hooks, "post_tool", payload,
                           {{"ORGNESS_TOOL", tc.name},
                            {"ORGNESS_WORKSPACE", req.workspace_dir.string()},
                            {"ORGNESS_SESSION", req.session_path.string()},
                            {"ORGNESS_NODE_ID", run->assistant_node_id}});
    };

    auto record_tool_result = [&](const ToolCall& tc, ToolOutput out) {
      util::Log().debug("llm run={} step={} tool='{}' err={} out_bytes={}",
                        run->assistant_node_id, step, tc.name, out.is_error,
                        out.content.size());
      org::ToolNodeRecord rec;
      rec.tool_call_id = tc.id;
      rec.tool_name = tc.name;
      rec.summary = out.summary;
      rec.args_json = tc.arguments_json.empty() ? "{}" : tc.arguments_json;
      rec.result_lang = out.result_lang;
      rec.is_error = out.is_error;
      rec.persist_node = out.persist_node;
      rec.checkpoint_id = out.checkpoint_id;

      std::string model_payload = out.content;
      const bool offload_artifact =
          !req.session_path.empty() &&
          (out.content.size() > kToolModelMaxBytes ||
           (out.content.size() > kToolPreviewMaxBytes &&
            (req.record_tool_artifacts || out.persist_node)));
      if (offload_artifact) {
        const auto saved = org::WriteBytesToArtifacts(
            req.session_path, "tool", "log", out.content);
        if (saved.error.empty() && !saved.relative_link.empty()) {
          rec.artifact_rel_path = StripFilePrefix(saved.relative_link);
        }
      }
      if (out.content.size() > kToolPreviewMaxBytes) {
        rec.truncated = true;
        rec.output = TruncateUtf8Prefix(out.content, kToolPreviewMaxBytes);
      } else {
        rec.output = out.content;
      }
      if (out.content.size() > kToolModelMaxBytes) {
        const std::string head =
            TruncateUtf8Prefix(out.content, kToolModelHeadBytes);
        const std::string tail =
            TruncateUtf8Suffix(out.content, kToolModelTailBytes);
        const size_t omitted =
            out.content.size() > (head.size() + tail.size())
                ? (out.content.size() - head.size() - tail.size())
                : 0;
        model_payload = head + "\n\n[... " + std::to_string(omitted) +
                        " bytes omitted ...]\n\n" + tail;
        if (!rec.artifact_rel_path.empty()) {
          model_payload += "\n[output truncated (" +
                           std::to_string(out.content.size()) +
                           " bytes total); full log saved to " +
                           rec.artifact_rel_path +
                           " — use read_file with offset/limit to inspect]";
        } else {
          model_payload += "\n[output truncated (" +
                           std::to_string(out.content.size()) +
                           " bytes total)]";
        }
      }
      completed.tools.push_back(std::move(rec));

      Message tool_msg;
      tool_msg.role = Role::Tool;
      tool_msg.tool_call_id = tc.id;
      tool_msg.tool_name = tc.name;
      tool_msg.is_tool_error = out.is_error;
      tool_msg.text = std::move(model_payload);
      messages.push_back(std::move(tool_msg));
    };

    for (size_t i = 0; i < turn.tool_calls.size();) {
      if (is_cancelled()) {
        finish(org::NodeStatus::Cancelled, {}, std::move(completed.thinking),
               std::move(completed.text), total_usage, {});
        return;
      }

      // Batch contiguous parallel-safe, policy-Allow read-only tools (up to 4).
      size_t batch_end = i;
      std::vector<nlohmann::json> batch_args;
      while (batch_end < turn.tool_calls.size() &&
             (batch_end - i) < kMaxParallelReadTools &&
             IsParallelSafeTool(turn.tool_calls[batch_end].name)) {
        nlohmann::json parsed = parse_args(turn.tool_calls[batch_end]);
        const PolicyDecision dec = eval_policy(turn.tool_calls[batch_end], parsed);
        if (dec.effect != PolicyEffect::Allow) {
          break;
        }
        batch_args.push_back(std::move(parsed));
        ++batch_end;
      }

      if (batch_end - i >= 2) {
        const size_t n = batch_end - i;
        std::vector<std::optional<ToolOutput>> immediate(n);
        std::vector<std::future<ToolOutput>> futures(n);
        for (size_t k = 0; k < n; ++k) {
          const ToolCall& tc = turn.tool_calls[i + k];
          const auto pre = run_pre_hook(tc, batch_args[k]);
          if (pre.blocked) {
            const auto info = BuildApprovalRequest(
                0, run->assistant_node_id, tc, req.workspace_dir);
            immediate[k] = ToolOutput{pre.message, true, info.summary, "",
                                      /*persist_node=*/true};
          } else {
            futures[k] = std::async(
                std::launch::async,
                [this, &tc, &tool_ctx]() {
                  return tools_.Execute(tc.name, tc.arguments_json, tool_ctx);
                });
          }
        }
        for (size_t k = 0; k < n; ++k) {
          const ToolCall& tc = turn.tool_calls[i + k];
          ToolOutput out =
              immediate[k].has_value() ? std::move(*immediate[k]) : futures[k].get();
          if (!immediate[k].has_value()) {
            run_post_hook(tc, batch_args[k], out);
          }
          record_tool_result(tc, std::move(out));
        }
        i = batch_end;
        continue;
      }

      // Sequential execution for mutating, approval-gated, interactive, or solo calls.
      const ToolCall& tc = turn.tool_calls[i];
      ++i;
      const nlohmann::json parsed_args = parse_args(tc);
      const PolicyDecision pdec = eval_policy(tc, parsed_args);
      ToolOutput out;
      bool executed = false;
      if (pdec.effect == PolicyEffect::Deny) {
        const auto info = BuildApprovalRequest(
            0, run->assistant_node_id, tc, req.workspace_dir);
        util::Log().info("llm run={} step={} tool='{}' denied by policy: {}",
                         run->assistant_node_id, step, tc.name, pdec.reason);
        out = ToolOutput{pdec.reason.empty()
                             ? ("tool denied by policy: " + tc.name)
                             : pdec.reason,
                         true, info.summary, "", /*persist_node=*/true};
      } else {
        bool allowed = true;
        if (pdec.effect == PolicyEffect::Ask) {
          const bool ok = RequestApproval(
              run, tc, pdec.suggested_pattern, req.workspace_dir, req.hooks,
              is_cancelled);
          if (is_cancelled()) {
            finish(org::NodeStatus::Cancelled, {}, std::move(completed.thinking),
                   std::move(completed.text), total_usage, {});
            return;
          }
          if (!ok) {
            allowed = false;
            const auto info = BuildApprovalRequest(
                0, run->assistant_node_id, tc, req.workspace_dir);
            util::Log().info("llm run={} step={} tool='{}' denied by user",
                             run->assistant_node_id, step, tc.name);
            out = ToolOutput{"user denied tool execution: " + tc.name, true,
                             info.summary, "", /*persist_node=*/true};
          }
        }
        if (allowed) {
          const auto pre = run_pre_hook(tc, parsed_args);
          if (pre.blocked) {
            const auto info = BuildApprovalRequest(
                0, run->assistant_node_id, tc, req.workspace_dir);
            util::Log().info("llm run={} step={} tool='{}' blocked by hook: {}",
                             run->assistant_node_id, step, tc.name, pre.message);
            out = ToolOutput{pre.message, true, info.summary, "",
                             /*persist_node=*/true};
          } else {
            {
              const std::lock_guard<std::mutex> lock(run->mu);
              run->live_tool_output.clear();
            }
            out = tools_.Execute(tc.name, tc.arguments_json, tool_ctx);
            executed = true;
            {
              const std::lock_guard<std::mutex> lock(run->mu);
              if (!run->live_tool_output.empty()) {
                run->live_tool_output.clear();
                run->live_dirty = true;
              }
            }
          }
        }
      }
      if (executed) {
        run_post_hook(tc, parsed_args, out);
      }
      record_tool_result(tc, std::move(out));
    }

    {
      const std::lock_guard<std::mutex> lock(run->mu);
      run->pending_steps.push_back(std::move(completed));
      // Retain live_thinking until the next step starts streaming thinking so
      // the :THINKING: drawer does not disappear and reappear between tool calls.
      run->live_text.clear();
      run->live_tool_output.clear();
      run->live_dirty = true;
    }
    Notify(run, /*immediate=*/true);
  }

  finish(org::NodeStatus::Error, {}, {}, {}, total_usage,
         "max tool steps exceeded");
}

std::vector<RunUpdate> RunManager::DrainUpdates() {
  std::vector<RunUpdate> updates;
  std::vector<std::string> done_keys;
  for (auto& [key, run] : active_) {
    RunUpdate u;
    u.assistant_node_id = key;
    bool emit = false;
    bool finished = false;
    {
      const std::lock_guard<std::mutex> lock(run->mu);
      if (!run->pending_steps.empty()) {
        u.completed_steps.swap(run->pending_steps);
        emit = true;
      }
      if (run->live_dirty) {
        u.has_live = true;
        u.waiting_approval = run->waiting_approval;
        u.live_thinking = run->live_thinking;
        u.live_text = run->live_text;
        u.live_tool_output = run->live_tool_output;
        run->live_dirty = false;
        emit = true;
      }
      if (run->finished && run->final_state.has_value()) {
        u.final_state = std::move(run->final_state);
        run->final_state.reset();
        finished = true;
        emit = true;
      }
    }
    if (emit) {
      updates.push_back(std::move(u));
    }
    if (finished) {
      done_keys.push_back(key);
    }
  }
  for (const auto& key : done_keys) {
    auto it = active_.find(key);
    if (it != active_.end()) {
      if (it->second->worker.joinable()) {
        it->second->worker.join();
      }
      active_.erase(it);
    }
  }
  return updates;
}

bool RunManager::Cancel(std::string_view assistant_node_id) {
  auto it = active_.find(std::string(assistant_node_id));
  if (it == active_.end()) {
    return false;
  }
  std::unordered_set<std::string> targets;
  targets.emplace(assistant_node_id);
  bool added = true;
  while (added) {
    added = false;
    for (const auto& [key, run] : active_) {
      if (!targets.contains(key) && !run->parent_run_id.empty() &&
          targets.contains(run->parent_run_id)) {
        targets.insert(key);
        added = true;
      }
    }
  }
  for (const auto& id : targets) {
    if (auto hit = active_.find(id); hit != active_.end()) {
      hit->second->cancelled.store(true, std::memory_order_release);
    }
  }
  {
    const std::lock_guard<std::mutex> lock(approval_mu_);
  }
  approval_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(question_mu_);
  }
  question_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(org_mut_mu_);
  }
  org_mut_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(subagent_mu_);
  }
  subagent_cv_.notify_all();
  return true;
}

bool RunManager::IsRunning(std::string_view assistant_node_id) const {
  return active_.contains(std::string(assistant_node_id));
}

size_t RunManager::ActiveCount() const {
  return active_.size();
}

void RunManager::CancelAllAndJoin() {
  for (auto& [key, run] : active_) {
    (void)key;
    run->cancelled.store(true, std::memory_order_release);
  }
  {
    const std::lock_guard<std::mutex> lock(approval_mu_);
  }
  approval_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(question_mu_);
  }
  question_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(org_mut_mu_);
  }
  org_mut_cv_.notify_all();
  {
    const std::lock_guard<std::mutex> lock(subagent_mu_);
  }
  subagent_cv_.notify_all();
  for (auto& [key, run] : active_) {
    (void)key;
    if (run->worker.joinable()) {
      run->worker.join();
    }
  }
  active_.clear();
}

}  // namespace orgness::llm
