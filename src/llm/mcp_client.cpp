#include "llm/mcp_client.hpp"

#include "llm/sse.hpp"
#include "org/document.hpp"
#include "util/log.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#ifdef _WIN32
#include <sstream>
#else
#include <fcntl.h>
#include <poll.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace orgness::llm {

namespace {

std::once_flag g_mcp_init_once;
constexpr size_t kMaxHttpRespBytes = 2 * 1024 * 1024;

void EnsureMcpRuntimeInit() {
  std::call_once(g_mcp_init_once, [] {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    curl_global_init(CURL_GLOBAL_DEFAULT);
  });
}

#ifndef _WIN32
void CloseFdSafe(int& fd) {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}
#endif

std::string ToLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

#ifndef _WIN32
bool WriteAllFd(int fd, std::string_view data) {
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}
#endif

struct McpHttpBuf {
  std::string body;
  std::string content_type;
  std::string session_id;
  const std::function<bool()>* cancelled = nullptr;
};

size_t McpWriteCb(char* ptr, size_t size, size_t nmemb, void* ud) {
  auto* b = static_cast<McpHttpBuf*>(ud);
  const size_t total = size * nmemb;
  if (b->cancelled && *b->cancelled && (*b->cancelled)()) {
    return 0;
  }
  if (b->body.size() < kMaxHttpRespBytes) {
    const size_t take = std::min(kMaxHttpRespBytes - b->body.size(), total);
    b->body.append(ptr, take);
  }
  return total;
}

size_t McpHeaderCb(char* ptr, size_t size, size_t nmemb, void* ud) {
  auto* b = static_cast<McpHttpBuf*>(ud);
  const size_t total = size * nmemb;
  std::string_view line(ptr, total);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.remove_suffix(1);
  }
  const size_t colon = line.find(':');
  if (colon != std::string_view::npos) {
    const std::string_view key = line.substr(0, colon);
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
      val.remove_prefix(1);
    }
    if (org::EqualsIgnoreCaseAscii(key, "content-type")) {
      b->content_type = ToLowerAscii(val);
    } else if (org::EqualsIgnoreCaseAscii(key, "mcp-session-id")) {
      b->session_id = std::string(val);
    }
  }
  return total;
}

int McpProgressCb(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* b = static_cast<McpHttpBuf*>(ud);
  return (b->cancelled && *b->cancelled && (*b->cancelled)()) ? 1 : 0;
}

}  // namespace

std::string SanitizeMcpToken(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if (std::isalnum(c) || c == '_' || c == '-') {
      out.push_back(static_cast<char>(c));
    } else if (c == ' ' || c == '.' || c == '/' || c == ':') {
      if (!out.empty() && out.back() != '_') {
        out.push_back('_');
      }
    }
  }
  while (!out.empty() && out.back() == '_') {
    out.pop_back();
  }
  if (out.empty()) {
    out = "server";
  }
  return out;
}

std::vector<McpServerConfig> ParseMcpServerConfigs(const GlobalConfig& cfg) {
  std::vector<McpServerConfig> out;
  for (const auto& entry : cfg.mcp_servers) {
    McpServerConfig sc;
    sc.name = entry.name;
    if (const auto cmd = entry.Get("COMMAND")) {
      sc.command = std::string(*cmd);
    }
    if (const auto url = entry.Get("URL")) {
      sc.url = std::string(*url);
    }
    if (const auto tr = entry.Get("TRANSPORT")) {
      if (org::EqualsIgnoreCaseAscii(*tr, "http") ||
          org::EqualsIgnoreCaseAscii(*tr, "streamable-http")) {
        sc.transport = McpTransport::Http;
      } else {
        sc.transport = McpTransport::Stdio;
      }
    } else {
      sc.transport =
          (!sc.url.empty() && sc.command.empty()) ? McpTransport::Http
                                                  : McpTransport::Stdio;
    }
    if (sc.transport == McpTransport::Stdio && sc.command.empty()) {
      continue;
    }
    if (sc.transport == McpTransport::Http && sc.url.empty()) {
      continue;
    }
    if (const auto key_cmd = entry.Get("READ_API_KEY_COMMAND")) {
      sc.read_api_key_command = std::string(*key_cmd);
    }
    if (const auto app = entry.Get("APPROVAL")) {
      if (org::EqualsIgnoreCaseAscii(*app, "readonly")) {
        sc.approval = McpApprovalPolicy::ReadOnly;
      } else if (org::EqualsIgnoreCaseAscii(*app, "auto")) {
        sc.approval = McpApprovalPolicy::Auto;
      } else {
        sc.approval = McpApprovalPolicy::Ask;
      }
    }
    if (const auto t = entry.Get("TIMEOUT")) {
      const int v = std::atoi(std::string(*t).c_str());
      if (v > 0) {
        sc.timeout_sec = std::clamp(v, 2, 120);
      }
    }
    out.push_back(std::move(sc));
  }
  return out;
}

McpClient::McpClient(McpServerConfig cfg, SecretCache* secret_cache)
    : cfg_(std::move(cfg)), secret_cache_(secret_cache) {}

McpClient::~McpClient() {
  Close();
}

bool McpClient::Connect(std::string* error_out) {
  EnsureMcpRuntimeInit();
  const std::lock_guard<std::mutex> lock(rpc_mu_);
  if (connected_.load(std::memory_order_acquire)) {
    return true;
  }

  if (cfg_.transport == McpTransport::Stdio) {
#ifdef _WIN32
    stdio_ = win::OpenStdio(cfg_.command, cfg_.timeout_sec);
#else
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
      CloseFdSafe(in_pipe[0]);
      CloseFdSafe(in_pipe[1]);
      CloseFdSafe(out_pipe[0]);
      CloseFdSafe(out_pipe[1]);
      CloseFdSafe(err_pipe[0]);
      CloseFdSafe(err_pipe[1]);
      if (error_out) *error_out = "pipe() failed";
      return false;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
      CloseFdSafe(in_pipe[0]);
      CloseFdSafe(in_pipe[1]);
      CloseFdSafe(out_pipe[0]);
      CloseFdSafe(out_pipe[1]);
      CloseFdSafe(err_pipe[0]);
      CloseFdSafe(err_pipe[1]);
      if (error_out) *error_out = "fork() failed";
      return false;
    }
    if (pid == 0) {
      (void)::setpgid(0, 0);
      (void)::dup2(in_pipe[0], STDIN_FILENO);
      (void)::dup2(out_pipe[1], STDOUT_FILENO);
      (void)::dup2(err_pipe[1], STDERR_FILENO);
      ::close(in_pipe[0]);
      ::close(in_pipe[1]);
      ::close(out_pipe[0]);
      ::close(out_pipe[1]);
      ::close(err_pipe[0]);
      ::close(err_pipe[1]);
      ::execl("/bin/sh", "sh", "-c", cfg_.command.c_str(),
              static_cast<char*>(nullptr));
      ::_exit(127);
    }
    (void)::setpgid(pid, pid);
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    (void)::fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
    const int fl = ::fcntl(out_pipe[0], F_GETFL, 0);
    if (fl >= 0) {
      (void)::fcntl(out_pipe[0], F_SETFL, fl | O_NONBLOCK);
    }
    child_pid_ = pid;
    stdin_fd_ = in_pipe[1];
    stdout_fd_ = out_pipe[0];
    stderr_fd_ = err_pipe[0];
    read_buf_.clear();

    const std::string srv_name = cfg_.name;
    const int efd = stderr_fd_;
    stderr_thread_ = std::thread([srv_name, efd]() {
      char buf[1024];
      std::string line;
      while (true) {
        const ssize_t n = ::read(efd, buf, sizeof(buf));
        if (n > 0) {
          line.append(buf, static_cast<size_t>(n));
          size_t nl = 0;
          while ((nl = line.find('\n')) != std::string::npos) {
            util::Log().debug("mcp[{}] stderr: {}", srv_name,
                              line.substr(0, nl));
            line.erase(0, nl + 1);
          }
        } else if (n < 0 && errno == EINTR) {
          continue;
        } else {
          break;
        }
      }
      if (!line.empty()) {
        util::Log().debug("mcp[{}] stderr: {}", srv_name, line);
      }
      ::close(efd);
    });
    stderr_fd_ = -1;  // Owned by stderr_thread_.
#endif
  }

  const nlohmann::json init_req = {
      {"jsonrpc", "2.0"},
      {"id", next_id_++},
      {"method", "initialize"},
      {"params",
       {
           {"protocolVersion", "2024-11-05"},
           {"capabilities", nlohmann::json::object()},
           {"clientInfo", {{"name", "orgness"}, {"version", "0.1.0"}}},
       }},
  };
  nlohmann::json init_resp;
  if (!SendJsonRpc(init_req, init_resp, {}, error_out)) {
    // Clean up stdio child if initialize failed.
    connected_.store(false, std::memory_order_release);
#ifdef _WIN32
    stdio_.reset();
#else
    if (child_pid_ > 0) {
      CloseFdSafe(stdin_fd_);
      CloseFdSafe(stdout_fd_);
      (void)::kill(-child_pid_, SIGKILL);
      int st = 0;
      while (::waitpid(child_pid_, &st, 0) < 0 && errno == EINTR) {
      }
      child_pid_ = -1;
      if (stderr_thread_.joinable()) stderr_thread_.join();
    }
#endif
    return false;
  }
  if (init_resp.contains("error")) {
    if (error_out) {
      *error_out = "MCP initialize error: " + init_resp["error"].dump();
    }
    return false;
  }
  (void)SendNotification(
      {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
  connected_.store(true, std::memory_order_release);
  util::Log().info("mcp[{}] connected ({})", cfg_.name,
                   cfg_.transport == McpTransport::Http ? "http" : "stdio");
  return true;
}

bool McpClient::SendNotification(const nlohmann::json& notif) {
  if (cfg_.transport == McpTransport::Stdio) {
#ifdef _WIN32
    return stdio_ && stdio_->Transfer(notif.dump(), nullptr, {}, nullptr);
#else
    if (stdin_fd_ < 0) return false;
    return WriteAllFd(stdin_fd_, notif.dump() + "\n");
#endif
  }
  // Best-effort HTTP notification POST.
  nlohmann::json ignored;
  std::string err;
  (void)SendJsonRpcHttp(notif, ignored, {}, &err);
  return true;
}

bool McpClient::SendJsonRpc(const nlohmann::json& req,
                            nlohmann::json& resp_out,
                            const std::function<bool()>& is_cancelled,
                            std::string* error_out) {
  if (cfg_.transport == McpTransport::Stdio) {
    return SendJsonRpcStdio(req, resp_out, is_cancelled, error_out);
  }
  return SendJsonRpcHttp(req, resp_out, is_cancelled, error_out);
}

bool McpClient::SendJsonRpcStdio(const nlohmann::json& req,
                                 nlohmann::json& resp_out,
                                 const std::function<bool()>& is_cancelled,
                                 std::string* error_out) {
#ifdef _WIN32
  std::string line;
  if (!stdio_ || !stdio_->Transfer(req.dump(), &line, is_cancelled, error_out)) return false;
  resp_out = nlohmann::json::parse(line, nullptr, false);
  return resp_out.is_object();
#else
  if (stdin_fd_ < 0 || stdout_fd_ < 0) {
    if (error_out) *error_out = "MCP stdio pipes are closed";
    return false;
  }
  if (!WriteAllFd(stdin_fd_, req.dump() + "\n")) {
    if (error_out) *error_out = "failed writing JSON-RPC request to MCP server";
    return false;
  }
  const auto want_id = req.contains("id") ? req["id"] : nlohmann::json{};
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(cfg_.timeout_sec);
  char buf[4096];

  while (true) {
    // Check already-buffered lines first.
    size_t nl = std::string::npos;
    while ((nl = read_buf_.find('\n')) != std::string::npos) {
      std::string line = read_buf_.substr(0, nl);
      read_buf_.erase(0, nl + 1);
      while (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      auto j = nlohmann::json::parse(line, nullptr, false);
      if (j.is_discarded() || !j.is_object()) continue;
      if (j.contains("id") && j["id"] == want_id) {
        resp_out = std::move(j);
        return true;
      }
    }
    if (is_cancelled && is_cancelled()) {
      if (error_out) *error_out = "cancelled";
      return false;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      if (error_out) {
        *error_out = "MCP server timed out after " +
                     std::to_string(cfg_.timeout_sec) + "s";
      }
      return false;
    }
    struct pollfd pfd{stdout_fd_, POLLIN | POLLHUP | POLLERR, 0};
    const int pr = ::poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR) continue;
      if (error_out) *error_out = "poll() failed reading MCP server";
      return false;
    }
    if (pr == 0) continue;
    const ssize_t n = ::read(stdout_fd_, buf, sizeof(buf));
    if (n > 0) {
      read_buf_.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      if (error_out) *error_out = "MCP server closed stdout unexpectedly";
      return false;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      if (error_out) *error_out = "read() failed on MCP server";
      return false;
    }
  }
#endif
}

bool McpClient::SendJsonRpcHttp(const nlohmann::json& req,
                                nlohmann::json& resp_out,
                                const std::function<bool()>& is_cancelled,
                                std::string* error_out) {
  std::string api_key;
  if (!cfg_.read_api_key_command.empty() &&
      !org::EqualsIgnoreCaseAscii(cfg_.read_api_key_command, "none")) {
    if (!secret_cache_) {
      if (error_out) *error_out = "secret cache unavailable for MCP HTTP auth";
      return false;
    }
    std::string kerr;
    if (!secret_cache_->Resolve(cfg_.read_api_key_command, is_cancelled,
                                api_key, kerr)) {
      if (error_out) *error_out = "MCP auth key failed: " + kerr;
      return false;
    }
  }

  CURL* curl = curl_easy_init();
  if (!curl) {
    if (error_out) *error_out = "curl_easy_init failed";
    return false;
  }
  struct Guard {
    CURL* c = nullptr;
    curl_slist* h = nullptr;
    ~Guard() {
      if (h) curl_slist_free_all(h);
      if (c) curl_easy_cleanup(c);
    }
  } guard{curl, nullptr};

  guard.h = curl_slist_append(guard.h, "Content-Type: application/json");
  guard.h = curl_slist_append(
      guard.h, "Accept: application/json, text/event-stream");
  guard.h = curl_slist_append(guard.h, "Expect:");
  if (!api_key.empty()) {
    const std::string auth = "Authorization: Bearer " + api_key;
    guard.h = curl_slist_append(guard.h, auth.c_str());
  }
  if (!http_session_id_.empty()) {
    const std::string sid = "Mcp-Session-Id: " + http_session_id_;
    guard.h = curl_slist_append(guard.h, sid.c_str());
  }

  const std::string post_body = req.dump();
  McpHttpBuf hb;
  hb.cancelled = &is_cancelled;
  char errbuf[CURL_ERROR_SIZE] = {};
  curl_easy_setopt(curl, CURLOPT_URL, cfg_.url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, guard.h);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body.data());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                   static_cast<curl_off_t>(post_body.size()));
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(cfg_.timeout_sec));
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, McpWriteCb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &hb);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, McpHeaderCb);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hb);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, McpProgressCb);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &hb);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

  const CURLcode rc = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  if (!hb.session_id.empty()) {
    http_session_id_ = hb.session_id;
  }
  if (rc != CURLE_OK) {
    if (error_out) {
      *error_out = (errbuf[0] != '\0') ? std::string(errbuf)
                                       : std::string(curl_easy_strerror(rc));
    }
    return false;
  }
  if (status < 200 || status >= 300) {
    if (error_out) {
      *error_out = "MCP HTTP " + std::to_string(status) +
                   (hb.body.empty() ? "" : (": " + hb.body.substr(0, 200)));
    }
    return false;
  }
  // Notifications (no id) may return 202 Accepted with an empty body.
  if (!req.contains("id")) {
    resp_out = nlohmann::json::object();
    return true;
  }

  const auto want_id = req["id"];
  if (hb.content_type.find("text/event-stream") != std::string::npos) {
    bool found = false;
    SseParser sse([&](std::string_view, std::string_view data) {
      if (found || data.empty()) return;
      auto j = nlohmann::json::parse(data, nullptr, false);
      if (j.is_discarded() || !j.is_object()) return;
      if ((j.contains("id") && j["id"] == want_id) ||
          j.contains("result") || j.contains("error")) {
        resp_out = std::move(j);
        found = true;
      }
    });
    sse.Feed(hb.body);
    sse.Finish();
    if (!found) {
      if (error_out) *error_out = "MCP SSE stream contained no JSON-RPC reply";
      return false;
    }
    return true;
  }

  auto j = nlohmann::json::parse(hb.body, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    if (error_out) *error_out = "MCP HTTP server returned invalid JSON";
    return false;
  }
  resp_out = std::move(j);
  return true;
}

bool McpClient::ListTools(std::vector<McpDiscoveredTool>& out,
                          std::string* error_out) {
  out.clear();
  if (!IsConnected() && !Connect(error_out)) {
    return false;
  }
  const std::lock_guard<std::mutex> lock(rpc_mu_);
  const std::string srv_tok = SanitizeMcpToken(cfg_.name);
  std::string cursor;

  for (int page = 0; page < 16; ++page) {
    nlohmann::json params = nlohmann::json::object();
    if (!cursor.empty()) {
      params["cursor"] = cursor;
    }
    const nlohmann::json req = {
        {"jsonrpc", "2.0"},
        {"id", next_id_++},
        {"method", "tools/list"},
        {"params", params},
    };
    nlohmann::json resp;
    if (!SendJsonRpc(req, resp, {}, error_out)) {
      return false;
    }
    if (resp.contains("error")) {
      if (error_out) {
        *error_out = "MCP tools/list error: " + resp["error"].dump();
      }
      return false;
    }
    if (!resp.contains("result") || !resp["result"].is_object()) {
      break;
    }
    const auto& result = resp["result"];
    if (result.contains("tools") && result["tools"].is_array()) {
      for (const auto& t : result["tools"]) {
        if (!t.is_object()) continue;
        const std::string tname = t.value("name", std::string{});
        if (tname.empty()) continue;
        McpDiscoveredTool dt;
        dt.server_name = cfg_.name;
        dt.tool_name = tname;
        dt.registered_name = "mcp__" + srv_tok + "__" + SanitizeMcpToken(tname);
        dt.description = t.value("description", std::string{});
        if (t.contains("inputSchema") && t["inputSchema"].is_object()) {
          dt.input_schema = t["inputSchema"];
        } else {
          dt.input_schema = {{"type", "object"},
                             {"properties", nlohmann::json::object()}};
        }
        dt.requires_approval = (cfg_.approval == McpApprovalPolicy::Ask);
        out.push_back(std::move(dt));
      }
    }
    cursor = result.value("nextCursor", std::string{});
    if (cursor.empty()) {
      break;
    }
  }
  return true;
}

ToolOutput McpClient::CallTool(std::string_view tool_name,
                               const nlohmann::json& arguments,
                               const std::function<bool()>& is_cancelled) {
  std::string err;
  if (!IsConnected() && !Connect(&err)) {
    return {"MCP connect failed (" + cfg_.name + "): " + err, true,
            std::string(tool_name), "", true};
  }
  const std::lock_guard<std::mutex> lock(rpc_mu_);
  const nlohmann::json req = {
      {"jsonrpc", "2.0"},
      {"id", next_id_++},
      {"method", "tools/call"},
      {"params",
       {
           {"name", std::string(tool_name)},
           {"arguments", arguments.is_object() ? arguments
                                               : nlohmann::json::object()},
       }},
  };
  nlohmann::json resp;
  if (!SendJsonRpc(req, resp, is_cancelled, &err)) {
    return {"MCP call failed (" + cfg_.name + "/" + std::string(tool_name) +
                "): " + err,
            true, std::string(tool_name), "", true};
  }
  if (resp.contains("error")) {
    return {"MCP error: " + resp["error"].dump(), true, std::string(tool_name),
            "", true};
  }
  if (!resp.contains("result") || !resp["result"].is_object()) {
    return {resp.dump(), false, std::string(tool_name), "", true};
  }
  const auto& result = resp["result"];
  const bool is_err = result.value("isError", false);
  std::ostringstream ss;
  if (result.contains("content") && result["content"].is_array()) {
    bool first = true;
    for (const auto& item : result["content"]) {
      if (!item.is_object()) continue;
      if (!first) ss << "\n";
      first = false;
      const std::string type = item.value("type", std::string{});
      if (type == "text" && item.contains("text") && item["text"].is_string()) {
        ss << item["text"].get_ref<const std::string&>();
      } else {
        ss << item.dump();
      }
    }
  } else {
    ss << result.dump();
  }
  return {ss.str(), is_err, cfg_.name + "/" + std::string(tool_name), "", true};
}

void McpClient::Close() {
  const std::lock_guard<std::mutex> lock(rpc_mu_);
  connected_.store(false, std::memory_order_release);
  http_session_id_.clear();
#ifdef _WIN32
  stdio_.reset();
#else
  CloseFdSafe(stdin_fd_);
  CloseFdSafe(stdout_fd_);
  if (child_pid_ > 0) {
    bool exited = false;
    for (int i = 0; i < 10; ++i) {
      int st = 0;
      const pid_t w = ::waitpid(child_pid_, &st, WNOHANG);
      if (w == child_pid_ || (w < 0 && errno == ECHILD)) {
        exited = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (!exited) {
      (void)::kill(-child_pid_, SIGTERM);
      for (int i = 0; i < 10; ++i) {
        int st = 0;
        const pid_t w = ::waitpid(child_pid_, &st, WNOHANG);
        if (w == child_pid_ || (w < 0 && errno == ECHILD)) {
          exited = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
    }
    if (!exited) {
      (void)::kill(-child_pid_, SIGKILL);
      int st = 0;
      while (::waitpid(child_pid_, &st, 0) < 0 && errno == EINTR) {
      }
    }
    child_pid_ = -1;
  }
  if (stderr_thread_.joinable()) {
    stderr_thread_.join();
  }
#endif
}

McpManager::~McpManager() {
  ShutdownAll();
}

void McpManager::SyncFromConfig(const GlobalConfig& cfg,
                                ToolRegistry& registry,
                                SecretCache* secret_cache,
                                std::vector<std::string>* errors_out) {
  const auto parsed = ParseMcpServerConfigs(cfg);
  const std::lock_guard<std::mutex> lock(mu_);
  if (parsed == last_configs_) {
    return;
  }
  last_configs_ = parsed;

  // Map desired configs by server name.
  std::unordered_map<std::string, McpServerConfig> desired;
  for (const auto& sc : parsed) {
    desired[sc.name] = sc;
  }

  // Close removed or modified clients.
  for (auto it = clients_.begin(); it != clients_.end();) {
    const auto dit = desired.find(it->first);
    if (dit == desired.end() || !(it->second->Config() == dit->second)) {
      it->second->Close();
      it = clients_.erase(it);
    } else {
      ++it;
    }
  }

  // Clear previously registered MCP tools before re-registering current set.
  registry.RemoveIf([](std::string_view name) {
    return name.starts_with("mcp__");
  });

  for (const auto& sc : parsed) {
    std::shared_ptr<McpClient> client;
    if (const auto it = clients_.find(sc.name); it != clients_.end()) {
      client = it->second;
    } else {
      client = std::make_shared<McpClient>(sc, secret_cache);
      clients_[sc.name] = client;
    }
    std::vector<McpDiscoveredTool> tools;
    std::string err;
    if (!client->ListTools(tools, &err)) {
      util::Log().warn("mcp[{}] discovery failed: {}", sc.name, err);
      if (errors_out) {
        errors_out->push_back(sc.name + ": " + err);
      }
      continue;
    }
    for (const auto& t : tools) {
      ToolSpec spec;
      spec.name = t.registered_name;
      spec.description =
          "[MCP " + sc.name + "] " +
          (t.description.empty() ? t.tool_name : t.description);
      spec.input_schema = t.input_schema;
      spec.requires_approval = t.requires_approval;
      const std::string raw_name = t.tool_name;
      registry.Register(
          std::move(spec),
          [client, raw_name](const nlohmann::json& args,
                             const ToolContext& ctx) -> ToolOutput {
            return client->CallTool(raw_name, args, ctx.is_cancelled);
          });
    }
  }
}

void McpManager::ShutdownAll() {
  const std::lock_guard<std::mutex> lock(mu_);
  for (auto& [name, client] : clients_) {
    (void)name;
    client->Close();
  }
  clients_.clear();
  last_configs_.clear();
}

}  // namespace orgness::llm
