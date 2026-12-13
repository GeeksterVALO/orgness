#include "llm/config.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace orgness::llm {

namespace {

constexpr size_t kMaxSecretStdoutBytes = 8 * 1024;
constexpr size_t kMaxSecretStderrBytes = 4 * 1024;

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

void DrainFd(int fd, std::string& out, size_t max_bytes, bool& eof) {
  char buf[1024];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      if (out.size() < max_bytes) {
        const size_t take = std::min(max_bytes - out.size(),
                                     static_cast<size_t>(n));
        out.append(buf, take);
      }
      continue;
    }
    if (n == 0) {
      eof = true;
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }
    eof = true;
    break;
  }
}

void SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

void CloseFd(int& fd) {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

bool ExtractFirstSecretLine(std::string_view raw,
                            std::string& out_key,
                            std::string& out_error) {
  const size_t nl = raw.find('\n');
  std::string_view line = (nl == std::string_view::npos) ? raw : raw.substr(0, nl);
  while (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    out_error = "api key command returned empty output";
    return false;
  }
  for (unsigned char c : line) {
    if (c < 0x20 || c == 0x7f) {
      out_error = "api key command output contains control characters";
      return false;
    }
  }
  out_key.assign(line);
  return true;
}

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

bool SecretCache::Resolve(std::string_view command,
                          const std::function<bool()>& cancelled,
                          std::string& out_key,
                          std::string& out_error,
                          int timeout_ms) {
  out_key.clear();
  out_error.clear();
  const std::string cmd(TrimWs(command));
  if (cmd.empty()) {
    util::Log().debug("secret: empty command, skipping authorization");
    return true;
  }
  {
    const std::lock_guard<std::mutex> lock(mu_);
    if (const auto it = cache_.find(cmd); it != cache_.end()) {
      out_key = it->second;
      util::Log().debug("secret: cache hit cmd='{}' len={}", cmd,
                        out_key.size());
      return true;
    }
  }
  util::Log().debug("secret: exec cmd='{}'", cmd);
  if (cancelled && cancelled()) {
    out_error = "cancelled";
    return false;
  }

  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (::pipe(out_pipe) != 0) {
    out_error = "failed to create pipe for api key command";
    return false;
  }
  if (::pipe(err_pipe) != 0) {
    CloseFd(out_pipe[0]);
    CloseFd(out_pipe[1]);
    out_error = "failed to create stderr pipe for api key command";
    return false;
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    CloseFd(out_pipe[0]);
    CloseFd(out_pipe[1]);
    CloseFd(err_pipe[0]);
    CloseFd(err_pipe[1]);
    out_error = "failed to fork api key command";
    return false;
  }
  if (pid == 0) {
    (void)::setpgid(0, 0);
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    (void)::dup2(out_pipe[1], STDOUT_FILENO);
    (void)::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);
    char sh[] = "/bin/sh";
    char flag[] = "-c";
    std::string cmd_copy = cmd;
    char* argv[] = {sh, flag, cmd_copy.data(), nullptr};
    ::execv("/bin/sh", argv);
    ::_exit(127);
  }

  (void)::setpgid(pid, pid);
  CloseFd(out_pipe[1]);
  CloseFd(err_pipe[1]);
  SetNonBlocking(out_pipe[0]);
  SetNonBlocking(err_pipe[0]);

  std::string stdout_buf;
  std::string stderr_buf;
  bool out_eof = false;
  bool err_eof = false;
  bool waited = false;
  bool timed_out = false;
  bool was_cancelled = false;
  int status = 0;

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::max(100, timeout_ms));
  while (!out_eof || !err_eof || !waited) {
    if ((cancelled && cancelled()) && !waited) {
      was_cancelled = true;
      ::kill(-pid, SIGKILL);
      break;
    }
    if (!waited && std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      ::kill(-pid, SIGKILL);
      break;
    }
    struct pollfd pfds[2];
    nfds_t nfds = 0;
    if (!out_eof) {
      pfds[nfds++] = {out_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
    }
    if (!err_eof) {
      pfds[nfds++] = {err_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
    }
    if (nfds > 0) {
      (void)::poll(pfds, nfds, 25);
      if (!out_eof) DrainFd(out_pipe[0], stdout_buf, kMaxSecretStdoutBytes, out_eof);
      if (!err_eof) DrainFd(err_pipe[0], stderr_buf, kMaxSecretStderrBytes, err_eof);
    } else if (!waited) {
      (void)::poll(nullptr, 0, 15);
    }
    if (!waited) {
      const pid_t r = ::waitpid(pid, &status, WNOHANG);
      if (r == pid || r < 0) {
        waited = true;
      }
    }
  }
  CloseFd(out_pipe[0]);
  CloseFd(err_pipe[0]);
  if (!waited) {
    (void)::waitpid(pid, &status, 0);
  }

  if (was_cancelled) {
    out_error = "cancelled";
    util::Log().warn("secret: cancelled cmd='{}'", cmd);
    return false;
  }
  if (timed_out) {
    out_error = "api key command timed out";
    util::Log().error("secret: timed out cmd='{}' timeout_ms={}", cmd,
                      timeout_ms);
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    const std::string_view err_msg = TrimWs(stderr_buf);
    if (!err_msg.empty()) {
      const size_t nl = err_msg.find('\n');
      out_error = "api key command failed: " +
                  std::string(nl == std::string_view::npos
                                  ? err_msg
                                  : err_msg.substr(0, nl));
    } else {
      out_error = "api key command exited with status " +
                  std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
    util::Log().error("secret: failed cmd='{}' err='{}'", cmd, out_error);
    return false;
  }
  std::string key;
  if (!ExtractFirstSecretLine(stdout_buf, key, out_error)) {
    util::Log().error("secret: invalid output cmd='{}' err='{}'", cmd,
                      out_error);
    return false;
  }
  {
    const std::lock_guard<std::mutex> lock(mu_);
    cache_[cmd] = key;
  }
  util::Log().debug("secret: resolved cmd='{}' len={}", cmd, key.size());
  out_key = std::move(key);
  return true;
}

void SecretCache::Invalidate(std::string_view command) {
  const std::string cmd(TrimWs(command));
  const std::lock_guard<std::mutex> lock(mu_);
  cache_.erase(cmd);
}

void SecretCache::Clear() {
  const std::lock_guard<std::mutex> lock(mu_);
  cache_.clear();
}

}  // namespace orgness::llm
