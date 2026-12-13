#include "llm/policy.hpp"

#include "org/document.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace orgness::llm {

namespace {

namespace fs = std::filesystem;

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

std::string ExpandTilde(std::string_view raw) {
  if (raw == "~" || raw.starts_with("~/")) {
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
      return std::string(home) + std::string(raw.substr(1));
    }
  }
  return std::string(raw);
}

// Glob matcher supporting '*' (any chars except '/'), '**' (any chars incl. '/'),
// and '?' (single char). For command strings (no_slash_split=true), '*' matches
// any character including '/'.
bool MatchGlobImpl(std::string_view pat,
                   std::string_view text,
                   bool star_matches_slash) {
  size_t pi = 0;
  size_t ti = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  bool star_any = false;
  while (ti < text.size()) {
    if (pi + 1 < pat.size() && pat[pi] == '*' && pat[pi + 1] == '*') {
      star_p = pi + 2;
      star_t = ti;
      star_any = true;
      pi += 2;
      if (pi < pat.size() && pat[pi] == '/') {
        ++pi;
        star_p = pi;
      }
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_p = ++pi;
      star_t = ti;
      star_any = star_matches_slash;
    } else if (pi < pat.size() &&
               (pat[pi] == '?' || pat[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (star_p != std::string_view::npos &&
               (star_any || text[star_t] != '/')) {
      ++star_t;
      ti = star_t;
      pi = star_p;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') {
    ++pi;
  }
  return pi == pat.size();
}

bool IsPathUnder(const fs::path& candidate, const fs::path& dir) {
  if (dir.empty()) {
    return false;
  }
  std::error_code ec1, ec2;
  const fs::path c = fs::weakly_canonical(candidate, ec1);
  const fs::path d = fs::weakly_canonical(dir, ec2);
  const std::string cs = (ec1 ? candidate.lexically_normal() : c).generic_string();
  const std::string ds = (ec2 ? dir.lexically_normal() : d).generic_string();
  if (cs == ds) {
    return true;
  }
  return cs.size() > ds.size() && cs.starts_with(ds) && cs[ds.size()] == '/';
}

fs::path ResolveCandidatePath(const fs::path& workspace_dir,
                              std::string_view raw_path) {
  const std::string expanded = ExpandTilde(TrimWs(raw_path));
  fs::path p(expanded);
  if (p.is_relative() && !workspace_dir.empty()) {
    p = workspace_dir / p;
  }
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(p, ec);
  return ec ? p.lexically_normal() : canon;
}

bool IsFilePathTool(std::string_view name) {
  return name == "read_file" || name == "write_file" || name == "edit_file" ||
         name == "list_dir" || name == "grep";
}

bool HasShellChaining(std::string_view cmd) {
  bool in_squote = false;
  bool in_dquote = false;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (c == '\'' && !in_dquote) {
      in_squote = !in_squote;
      continue;
    }
    if (c == '"' && !in_squote) {
      in_dquote = !in_dquote;
      continue;
    }
    if (!in_squote) {
      if (c == ';' || c == '|' || c == '&' || c == '`' || c == '\n' ||
          c == '>' || c == '<') {
        return true;
      }
      if (c == '$' && i + 1 < cmd.size() && cmd[i + 1] == '(') {
        return true;
      }
    }
  }
  return false;
}

std::string ExtractTargetArg(std::string_view tool_name,
                             const nlohmann::json& args,
                             const fs::path& workspace_dir,
                             bool& is_path_arg) {
  is_path_arg = false;
  if (!args.is_object()) {
    return {};
  }
  if (tool_name == "run_command") {
    if (args.contains("command") && args["command"].is_string()) {
      return std::string(TrimWs(args["command"].get_ref<const std::string&>()));
    }
    return {};
  }
  if (IsFilePathTool(tool_name)) {
    is_path_arg = true;
    std::string raw;
    if (args.contains("path") && args["path"].is_string()) {
      raw = args["path"].get<std::string>();
    } else if (args.contains("dir") && args["dir"].is_string()) {
      raw = args["dir"].get<std::string>();
    }
    if (raw.empty()) {
      return workspace_dir.generic_string();
    }
    return ResolveCandidatePath(workspace_dir, raw).generic_string();
  }
  if (tool_name == "web_fetch" && args.contains("url") &&
      args["url"].is_string()) {
    return args["url"].get<std::string>();
  }
  return {};
}

bool RuleMatches(const PolicyRule& rule,
                 std::string_view tool_name,
                 std::string_view target_arg,
                 bool is_path_arg,
                 const fs::path& workspace_dir) {
  if (!MatchGlobImpl(rule.tool_glob, tool_name, /*star_matches_slash=*/true)) {
    return false;
  }
  if (rule.arg_globs.empty()) {
    return true;
  }
  std::string rel_arg;
  if (is_path_arg && !workspace_dir.empty()) {
    std::error_code ec;
    const fs::path ws_canon = fs::weakly_canonical(workspace_dir, ec);
    const fs::path base = ec ? workspace_dir.lexically_normal() : ws_canon;
    const fs::path rel = fs::path(target_arg).lexically_relative(base);
    if (!rel.empty() && !rel.generic_string().starts_with("..")) {
      rel_arg = rel.generic_string();
    }
  }
  for (const auto& raw_pat : rule.arg_globs) {
    const std::string pat = is_path_arg ? ExpandTilde(raw_pat) : raw_pat;
    if (MatchGlobImpl(pat, target_arg, /*star_matches_slash=*/!is_path_arg)) {
      return true;
    }
    if (is_path_arg && !rel_arg.empty() &&
        MatchGlobImpl(pat, rel_arg, /*star_matches_slash=*/false)) {
      return true;
    }
  }
  return false;
}

}  // namespace

PolicyEngine::PolicyEngine(std::vector<PolicyRule> rules)
    : rules_(std::move(rules)) {}

std::vector<PolicyRule> PolicyEngine::ParsePermissionLines(
    const std::vector<std::string>& lines) {
  std::vector<PolicyRule> out;
  for (const auto& raw_line : lines) {
    std::string_view line = TrimWs(raw_line);
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    if (line.starts_with("- ") || line.starts_with("+ ")) {
      line = TrimWs(line.substr(2));
    }
    size_t sep = line.find("::");
    size_t sep_len = 2;
    if (sep == std::string_view::npos) {
      sep = line.find(':');
      sep_len = 1;
    }
    if (sep == std::string_view::npos) {
      continue;
    }
    const std::string_view eff_sv = TrimWs(line.substr(0, sep));
    PolicyEffect effect = PolicyEffect::Ask;
    if (org::EqualsIgnoreCaseAscii(eff_sv, "allow")) {
      effect = PolicyEffect::Allow;
    } else if (org::EqualsIgnoreCaseAscii(eff_sv, "ask")) {
      effect = PolicyEffect::Ask;
    } else if (org::EqualsIgnoreCaseAscii(eff_sv, "deny")) {
      effect = PolicyEffect::Deny;
    } else {
      continue;
    }
    const std::string_view rhs = TrimWs(line.substr(sep + sep_len));
    if (rhs.empty()) {
      continue;
    }
    // Check if RHS has quoted arg globs: `<tool_glob> "arg1", "arg2"`.
    const size_t first_quote = rhs.find('"');
    if (first_quote != std::string_view::npos) {
      const std::string_view tool = TrimWs(rhs.substr(0, first_quote));
      if (tool.empty()) {
        continue;
      }
      PolicyRule rule;
      rule.effect = effect;
      rule.tool_glob.assign(tool);
      size_t pos = first_quote;
      while (pos < rhs.size()) {
        const size_t q1 = rhs.find('"', pos);
        if (q1 == std::string_view::npos) {
          break;
        }
        std::string pat;
        size_t i = q1 + 1;
        while (i < rhs.size() && rhs[i] != '"') {
          if (rhs[i] == '\\' && i + 1 < rhs.size()) {
            ++i;
          }
          pat.push_back(rhs[i++]);
        }
        if (!pat.empty()) {
          rule.arg_globs.push_back(std::move(pat));
        }
        pos = (i < rhs.size()) ? (i + 1) : rhs.size();
      }
      out.push_back(std::move(rule));
      continue;
    }
    // Otherwise comma-separated tool globs: `read_file, list_dir, grep`.
    size_t pos = 0;
    while (pos <= rhs.size()) {
      const size_t comma = rhs.find(',', pos);
      const std::string_view tok = TrimWs(
          (comma == std::string_view::npos) ? rhs.substr(pos)
                                            : rhs.substr(pos, comma - pos));
      if (!tok.empty()) {
        out.push_back({effect, std::string(tok), {}});
      }
      if (comma == std::string_view::npos) {
        break;
      }
      pos = comma + 1;
    }
  }
  return out;
}

PolicyEngine PolicyEngine::FromGlobalConfig(const GlobalConfig& cfg) {
  return PolicyEngine(ParsePermissionLines(cfg.permission_lines));
}

bool PolicyEngine::IsHardDeniedPath(const fs::path& path) {
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(path, ec);
  const fs::path norm = ec ? path.lexically_normal() : canon;

  if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
    const fs::path h(home);
    if (IsPathUnder(norm, h / ".password-store") ||
        IsPathUnder(norm, h / ".ssh") ||
        IsPathUnder(norm, h / ".gnupg")) {
      return true;
    }
  }
  const std::string fname = ToLowerAscii(norm.filename().string());
  if (fname == ".env" ||
      (fname.starts_with(".env.") && fname != ".env.example" &&
       fname != ".env.sample" && fname != ".env.template")) {
    return true;
  }
  return false;
}

std::string PolicyEngine::SuggestApprovalPattern(std::string_view tool_name,
                                                 const nlohmann::json& args) {
  if (tool_name != "run_command" || !args.is_object() ||
      !args.contains("command") || !args["command"].is_string()) {
    return std::string(tool_name);
  }
  const std::string_view cmd = TrimWs(args["command"].get_ref<const std::string&>());
  if (cmd.empty()) {
    return std::string(tool_name);
  }
  if (HasShellChaining(cmd)) {
    return std::string(cmd);
  }
  // Extract first 1-2 safe command tokens (e.g. "cmake --build *", "git status*").
  std::vector<std::string_view> toks;
  size_t pos = 0;
  while (pos < cmd.size() && toks.size() < 3) {
    while (pos < cmd.size() && (cmd[pos] == ' ' || cmd[pos] == '\t')) {
      ++pos;
    }
    const size_t start = pos;
    while (pos < cmd.size() && cmd[pos] != ' ' && cmd[pos] != '\t') {
      ++pos;
    }
    if (pos > start) {
      toks.push_back(cmd.substr(start, pos - start));
    }
  }
  if (toks.empty()) {
    return std::string(tool_name);
  }
  // Never generalize bare shells/interpreters into "sh *" or "python3 *".
  const std::string bin = ToLowerAscii(fs::path(toks[0]).filename().string());
  if (bin == "sh" || bin == "bash" || bin == "zsh" || bin == "rm" ||
      bin == "sudo" || bin == "chmod" || bin == "chown" || bin == "dd" ||
      bin == "curl" || bin == "wget") {
    return std::string(cmd);
  }
  if (toks.size() >= 2 && !toks[1].starts_with('/') &&
      toks[1].find('\'') == std::string_view::npos &&
      toks[1].find('"') == std::string_view::npos) {
    return std::string(toks[0]) + " " + std::string(toks[1]) + "*";
  }
  return std::string(toks[0]) + "*";
}

PolicyDecision PolicyEngine::Evaluate(
    std::string_view tool_name,
    const nlohmann::json& args,
    bool tool_requires_approval,
    const fs::path& workspace_dir,
    bool plan_mode,
    ToolApprovalMode approval_mode,
    const std::vector<PolicyRule>& session_rules) const {
  PolicyDecision dec;
  dec.suggested_pattern = SuggestApprovalPattern(tool_name, args);

  bool is_path_arg = false;
  const std::string target_arg =
      ExtractTargetArg(tool_name, args, workspace_dir, is_path_arg);

  // 1. Hard-coded secret guard.
  if (is_path_arg && !target_arg.empty() && IsHardDeniedPath(target_arg)) {
    dec.effect = PolicyEffect::Deny;
    dec.reason = "blocked by sensitive-path policy: " + target_arg;
    return dec;
  }
  if (tool_name == "run_command" &&
      (target_arg.find(".password-store") != std::string::npos ||
       target_arg.find("pass show") != std::string::npos)) {
    dec.effect = PolicyEffect::Deny;
    dec.reason = "blocked by sensitive-credential command policy";
    return dec;
  }

  // 2. Plan Mode (read-only).
  if (plan_mode && tool_requires_approval) {
    dec.effect = PolicyEffect::Deny;
    dec.reason = "tool blocked in Plan Mode (read-only): " + std::string(tool_name);
    return dec;
  }

  // 3. Scheduled readonly mode.
  if (approval_mode == ToolApprovalMode::Readonly && tool_requires_approval) {
    dec.effect = PolicyEffect::Deny;
    dec.reason = "tool denied by SCHEDULE_TOOLS=readonly: " + std::string(tool_name);
    return dec;
  }

  // 4. Explicit deny rules from config.org always take precedence.
  for (const auto& rule : rules_) {
    if (rule.effect == PolicyEffect::Deny &&
        RuleMatches(rule, tool_name, target_arg, is_path_arg, workspace_dir)) {
      dec.effect = PolicyEffect::Deny;
      dec.reason = "denied by config.org permission rule for " + std::string(tool_name);
      return dec;
    }
  }

  // 5. Dynamic session rules approved during this session.
  for (const auto& rule : session_rules) {
    if (rule.effect == PolicyEffect::Allow &&
        RuleMatches(rule, tool_name, target_arg, is_path_arg, workspace_dir)) {
      dec.effect = PolicyEffect::Allow;
      return dec;
    }
  }

  // 6. Ordered allow/ask rules from config.org (first match wins).
  for (const auto& rule : rules_) {
    if (rule.effect != PolicyEffect::Deny &&
        RuleMatches(rule, tool_name, target_arg, is_path_arg, workspace_dir)) {
      dec.effect = rule.effect;
      return dec;
    }
  }

  // 7. Default fallback.
  if (!tool_requires_approval || approval_mode == ToolApprovalMode::Auto) {
    dec.effect = PolicyEffect::Allow;
  } else {
    dec.effect = PolicyEffect::Ask;
  }
  return dec;
}

}  // namespace orgness::llm
