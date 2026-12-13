#include <catch2/catch_test_macros.hpp>

#include "llm/global_config.hpp"
#include "llm/mcp_client.hpp"
#include "llm/policy.hpp"
#include "llm/runner.hpp"
#include "llm/subagents.hpp"
#include "org/document.hpp"
#include "org/parser.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace orgness;

namespace {

struct TempDirGuard {
  fs::path path;
  explicit TempDirGuard(std::string_view tag) {
    const auto now =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() /
           ("orgness_p6_" + std::string(tag) + "_" + std::to_string(now) +
            "_" + std::to_string(::getpid()));
    fs::create_directories(path);
  }
  ~TempDirGuard() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct MockMcpHttpServer {
  int listen_fd = -1;
  uint16_t port = 0;
  std::atomic<bool> stop{false};
  std::atomic<bool> saw_bearer{false};
  std::atomic<bool> saw_session_id{false};
  std::thread th;

  MockMcpHttpServer() {
    listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listen_fd >= 0);
    int opt = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr),
                          &len) == 0);
    port = ntohs(addr.sin_port);
    REQUIRE(::listen(listen_fd, 8) == 0);

    th = std::thread([this]() {
      while (!stop.load(std::memory_order_acquire)) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        timeval tv{0, 40000};
        if (::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv) <= 0) {
          continue;
        }
        const int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) continue;
        timeval rtv{2, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        std::string raw;
        char buf[4096];
        size_t header_end = std::string::npos;
        size_t content_len = 0;
        while (true) {
          const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
          if (n <= 0) break;
          raw.append(buf, static_cast<size_t>(n));
          if (header_end == std::string::npos) {
            header_end = raw.find("\r\n\r\n");
            if (header_end != std::string::npos) {
              const std::string hdrs = raw.substr(0, header_end);
              if (hdrs.find("Authorization: Bearer secret-mcp-tok") !=
                  std::string::npos) {
                saw_bearer.store(true, std::memory_order_release);
              }
              if (hdrs.find("Mcp-Session-Id: sess-42") != std::string::npos) {
                saw_session_id.store(true, std::memory_order_release);
              }
              const auto cl = hdrs.find("Content-Length:");
              if (cl != std::string::npos) {
                content_len = static_cast<size_t>(
                    std::strtoul(hdrs.c_str() + cl + 15, nullptr, 10));
              }
            }
          }
          if (header_end != std::string::npos &&
              raw.size() >= header_end + 4 + content_len) {
            break;
          }
        }
        std::string body_str =
            (header_end != std::string::npos) ? raw.substr(header_end + 4) : "";
        auto req = nlohmann::json::parse(body_str, nullptr, false);
        std::string resp;
        if (req.is_object()) {
          const std::string method = req.value("method", std::string{});
          if (method == "notifications/initialized") {
            resp =
                "HTTP/1.1 202 Accepted\r\nMcp-Session-Id: sess-42\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n";
          } else if (method == "initialize") {
            nlohmann::json j = {
                {"jsonrpc", "2.0"},
                {"id", req["id"]},
                {"result",
                 {{"protocolVersion", "2024-11-05"},
                  {"capabilities", nlohmann::json::object()},
                  {"serverInfo", {{"name", "mock-http"}, {"version", "1.0"}}}}},
            };
            const std::string jb = j.dump();
            resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                   "Mcp-Session-Id: sess-42\r\nContent-Length: " +
                   std::to_string(jb.size()) + "\r\nConnection: close\r\n\r\n" +
                   jb;
          } else if (method == "tools/list") {
            nlohmann::json j = {
                {"jsonrpc", "2.0"},
                {"id", req["id"]},
                {"result",
                 {{"tools",
                   nlohmann::json::array({{
                       {"name", "ping"},
                       {"description", "Ping over SSE"},
                       {"inputSchema",
                        {{"type", "object"},
                         {"properties", {{"msg", {{"type", "string"}}}}}}},
                   }})}}},
            };
            // Return Streamable HTTP SSE response!
            const std::string sse = "event: message\ndata: " + j.dump() + "\n\n";
            resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                   "Mcp-Session-Id: sess-42\r\nContent-Length: " +
                   std::to_string(sse.size()) + "\r\nConnection: close\r\n\r\n" +
                   sse;
          } else if (method == "tools/call") {
            const std::string msg =
                req["params"]["arguments"].value("msg", std::string("?"));
            nlohmann::json j = {
                {"jsonrpc", "2.0"},
                {"id", req["id"]},
                {"result",
                 {{"content",
                   nlohmann::json::array(
                       {{{"type", "text"}, {"text", "http-pong:" + msg}}})}}},
            };
            const std::string sse = "data: " + j.dump() + "\n\n";
            resp = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                   "Content-Length: " +
                   std::to_string(sse.size()) + "\r\nConnection: close\r\n\r\n" +
                   sse;
          }
        }
        size_t sent = 0;
        while (sent < resp.size()) {
          const ssize_t w =
              ::send(cfd, resp.data() + sent, resp.size() - sent, 0);
          if (w <= 0) break;
          sent += static_cast<size_t>(w);
        }
        ::close(cfd);
      }
    });
  }

  ~MockMcpHttpServer() {
    stop.store(true, std::memory_order_release);
    if (th.joinable()) th.join();
    if (listen_fd >= 0) ::close(listen_fd);
  }
};

class ScriptedProvider : public llm::LlmProvider {
 public:
  using StepFn = std::function<llm::TurnResult(
      const llm::ResolvedConfig& cfg,
      const std::vector<llm::Message>& messages,
      const std::function<bool()>& is_cancelled)>;

  explicit ScriptedProvider(StepFn fn) : fn_(std::move(fn)) {}

  llm::TurnResult StreamTurn(
      const llm::ResolvedConfig& cfg,
      std::string_view,
      std::string_view,
      const std::vector<llm::Message>& messages,
      const std::vector<llm::ToolSpec>&,
      const std::function<bool()>& is_cancelled,
      const std::function<void(const llm::StreamEvent&)>&) override {
    return fn_(cfg, messages, is_cancelled);
  }

 private:
  StepFn fn_;
};

}  // namespace

TEST_CASE("MCP client works over stdio and Streamable HTTP (SSE) with PolicyEngine",
          "[phase6][mcp]") {
  TempDirGuard tmp("mcp");
  const fs::path py_srv = tmp.path / "mock_mcp.py";
  {
    std::ofstream out(py_srv);
    out << "import json, sys\n"
        << "for line in sys.stdin:\n"
        << "    line = line.strip()\n"
        << "    if not line: continue\n"
        << "    req = json.loads(line)\n"
        << "    m = req.get('method', '')\n"
        << "    if 'id' not in req: continue\n"
        << "    rid = req['id']\n"
        << "    if m == 'initialize':\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'result':{'protocolVersion':'2024-11-05','capabilities':{}}}\n"
        << "    elif m == 'tools/list':\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'result':{'tools':[{'name':'echo','description':'Echo text','inputSchema':{'type':'object','properties':{'text':{'type':'string'}}}}]}}\n"
        << "    elif m == 'tools/call':\n"
        << "        txt = req['params']['arguments'].get('text', '')\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'result':{'content':[{'type':'text','text':'stdio:' + txt}]}}\n"
        << "    else:\n"
        << "        resp = {'jsonrpc':'2.0','id':rid,'error':{'code':-32601,'message':'unknown'}}\n"
        << "    sys.stdout.write(json.dumps(resp) + '\\n')\n"
        << "    sys.stdout.flush()\n";
  }

  MockMcpHttpServer http_srv;

  const std::string cfg_org =
      "* MCP\n"
      "** local-stdio\n"
      ":PROPERTIES:\n"
      ":TRANSPORT: stdio\n"
      ":COMMAND: python3 \"" +
      py_srv.string() +
      "\"\n"
      ":APPROVAL: readonly\n"
      ":END:\n"
      "** remote-http\n"
      ":PROPERTIES:\n"
      ":TRANSPORT: http\n"
      ":URL: http://127.0.0.1:" +
      std::to_string(http_srv.port) +
      "/mcp\n"
      ":READ_API_KEY_COMMAND: echo secret-mcp-tok\n"
      ":APPROVAL: ask\n"
      ":END:\n"
      "* Permissions\n"
      "- deny: mcp__remote-http__*\n";

  const llm::GlobalConfig gcfg = llm::ParseGlobalConfig(cfg_org);
  llm::McpManager mgr;
  llm::ToolRegistry reg;
  llm::SecretCache sc;
  std::vector<std::string> errs;
  mgr.SyncFromConfig(gcfg, reg, &sc, &errs);
  REQUIRE(errs.empty());

  // Both MCP tools discovered with proper approval flags.
  REQUIRE_FALSE(reg.RequiresApproval("mcp__local-stdio__echo"));
  REQUIRE(reg.RequiresApproval("mcp__remote-http__ping"));

  llm::ToolContext ctx;
  const auto r1 =
      reg.Execute("mcp__local-stdio__echo", R"({"text":"hi-mcp"})", ctx);
  REQUIRE_FALSE(r1.is_error);
  REQUIRE(r1.content == "stdio:hi-mcp");

  const auto r2 =
      reg.Execute("mcp__remote-http__ping", R"({"msg":"sse42"})", ctx);
  REQUIRE_FALSE(r2.is_error);
  REQUIRE(r2.content == "http-pong:sse42");
  REQUIRE(http_srv.saw_bearer.load());
  REQUIRE(http_srv.saw_session_id.load());

  // PolicyEngine denies mcp__remote-http__* while allowing readonly local-stdio.
  const auto policy = llm::PolicyEngine::FromGlobalConfig(gcfg);
  const auto d_allow = policy.Evaluate(
      "mcp__local-stdio__echo", nlohmann::json::object(), false, tmp.path,
      false, llm::ToolApprovalMode::Ask, {});
  REQUIRE(d_allow.effect == llm::PolicyEffect::Allow);
  const auto d_deny = policy.Evaluate(
      "mcp__remote-http__ping", nlohmann::json::object(), true, tmp.path, false,
      llm::ToolApprovalMode::Auto, {});
  REQUIRE(d_deny.effect == llm::PolicyEffect::Deny);

  mgr.ShutdownAll();
}

TEST_CASE("Org-native invoke_subagent creates collapsed branch, caps depth, and cascades cancel",
          "[phase6][subagent]") {
  TempDirGuard tmp("sub");
  org::OrgDocument doc = org::ParseOrg(
      "* USER Main task\n"
      ":PROPERTIES:\n"
      ":ID: n-u1\n"
      ":END:\n"
      "Delegate research.\n"
      "* ASSISTANT\n"
      ":PROPERTIES:\n"
      ":ID: n-a1\n"
      ":STATUS: running\n"
      ":END:\n");

  // Depth limit check directly on tool handler.
  {
    llm::ToolRegistry reg;
    llm::RegisterSubagentTools(reg);
    llm::ToolContext deep_ctx;
    deep_ctx.subagent_depth = llm::kMaxSubagentDepth;
    const auto res = reg.Execute(
        "invoke_subagent", R"({"role":"Deep","prompt":"nope"})", deep_ctx);
    REQUIRE(res.is_error);
    REQUIRE(res.content.find("maximum subagent nesting depth") !=
            std::string::npos);
  }

  std::string parent_saw_subagent_result;
  std::atomic<int> parent_calls{0};

  auto factory = [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&,
            const std::vector<llm::Message>& msgs,
            const std::function<bool()>&) -> llm::TurnResult {
          llm::TurnResult tr;
          // Detect whether this is the subagent turn or parent turn via prompt text.
          const bool is_sub =
              !msgs.empty() &&
              msgs.back().text.find("Find the answer") != std::string::npos;
          if (is_sub) {
            tr.stop_reason = llm::StopReason::EndTurn;
            tr.text = "Subagent result: 42";
            return tr;
          }
          const int c = parent_calls.fetch_add(1);
          if (c == 0) {
            tr.stop_reason = llm::StopReason::ToolUse;
            tr.tool_calls = {
                {"sub1", "invoke_subagent",
                 R"({"role":"Researcher","prompt":"Find the answer","readonly":true,"context_mode":"isolated"})"},
            };
            return tr;
          }
          for (const auto& m : msgs) {
            if (m.role == llm::Role::Tool && m.tool_call_id == "sub1") {
              parent_saw_subagent_result = m.text;
            }
          }
          tr.stop_reason = llm::StopReason::EndTurn;
          tr.text = "Parent finished with: " + parent_saw_subagent_result;
          return tr;
        });
  };

  llm::RunManager mgr([] {}, factory);

  llm::RunRequest req;
  req.assistant_node_id = "n-a1";
  req.target_node_id = "n-u1";
  req.config.provider_name = "mock";
  req.config.model = "mock-1";
  req.config.read_api_key_command = "echo test-key";
  llm::Message um;
  um.role = llm::Role::User;
  um.text = "Delegate research.";
  req.context.messages.push_back(std::move(um));
  req.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  req.workspace_dir = tmp.path;
  req.generate_title = false;
  req.require_tool_approval = false;

  REQUIRE(mgr.StartRun(std::move(req)));

  std::unordered_map<std::string, uint64_t> active_subs;
  std::string spawned_user_id;
  std::string spawned_asst_id;
  bool parent_done = false;
  std::string parent_final_text;

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (!parent_done && std::chrono::steady_clock::now() < deadline) {
    for (const auto& s : mgr.DrainSubagentSpawns()) {
      std::string uid, aid, err;
      REQUIRE(llm::SpawnSubagentBranch(doc, s, uid, aid, &err));
      spawned_user_id = uid;
      spawned_asst_id = aid;
      llm::RunRequest sreq;
      sreq.assistant_node_id = aid;
      sreq.target_node_id = uid;
      sreq.config.provider_name = "mock";
      sreq.config.model = "mock-1";
      sreq.config.read_api_key_command = "echo test-key";
      llm::Message sm;
      sm.role = llm::Role::User;
      sm.text = s.prompt;
      sreq.context.messages.push_back(std::move(sm));
      sreq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
      sreq.workspace_dir = tmp.path;
      sreq.generate_title = false;
      sreq.plan_mode = s.readonly;
      sreq.subagent_depth = s.depth;
      sreq.parent_run_id = s.parent_assistant_id;
      REQUIRE(mgr.StartRun(std::move(sreq)));
      active_subs[aid] = s.id;
    }
    for (const auto& u : mgr.DrainUpdates()) {
      if (!u.final_state.has_value()) continue;
      if (const auto it = active_subs.find(u.assistant_node_id);
          it != active_subs.end()) {
        mgr.ResolveSubagent(
            it->second,
            llm::ToolOutput{u.final_state->text, false, u.assistant_node_id, "",
                            true});
        active_subs.erase(it);
      } else if (u.assistant_node_id == "n-a1") {
        parent_done = true;
        parent_final_text = u.final_state->text;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  REQUIRE(parent_done);
  REQUIRE(parent_saw_subagent_result == "Subagent result: 42");
  REQUIRE(parent_final_text == "Parent finished with: Subagent result: 42");
  REQUIRE_FALSE(spawned_user_id.empty());
  const org::OrgNode* su = doc.Find(spawned_user_id);
  REQUIRE(su != nullptr);
  REQUIRE(su->collapsed);
  REQUIRE(org::GetProperty(*su, "THREAD").value_or("") == "new");
  REQUIRE(org::GetProperty(*su, "SUBAGENT").value_or("") == "t");
  REQUIRE(org::GetProperty(*su, "MODE").value_or("") == "plan");
  REQUIRE(doc.Find(spawned_asst_id) != nullptr);

  // Verify cascading cancellation from parent to child subagent.
  std::atomic<bool> child_saw_cancel{false};
  auto cancel_factory =
      [&](llm::WireProtocol) -> std::unique_ptr<llm::LlmProvider> {
    return std::make_unique<ScriptedProvider>(
        [&](const llm::ResolvedConfig&,
            const std::vector<llm::Message>& msgs,
            const std::function<bool()>& is_cancelled) -> llm::TurnResult {
          llm::TurnResult tr;
          if (!msgs.empty() && msgs.back().text == "SLOW_CHILD") {
            while (!is_cancelled()) {
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            child_saw_cancel.store(true, std::memory_order_release);
            tr.stop_reason = llm::StopReason::Cancelled;
            return tr;
          }
          tr.stop_reason = llm::StopReason::ToolUse;
          tr.tool_calls = {
              {"subc", "invoke_subagent",
               R"({"role":"Slow","prompt":"SLOW_CHILD"})"},
          };
          return tr;
        });
  };

  llm::RunManager cmgr([] {}, cancel_factory);
  llm::RunRequest preq;
  preq.assistant_node_id = "n-a1";
  preq.target_node_id = "n-u1";
  preq.config.provider_name = "mock";
  preq.config.model = "mock-1";
  preq.config.read_api_key_command = "echo test-key";
  llm::Message pm;
  pm.role = llm::Role::User;
  pm.text = "Spawn slow child";
  preq.context.messages.push_back(std::move(pm));
  preq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
  preq.workspace_dir = tmp.path;
  preq.generate_title = false;
  REQUIRE(cmgr.StartRun(std::move(preq)));

  bool child_started = false;
  const auto cdeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!child_started && std::chrono::steady_clock::now() < cdeadline) {
    for (const auto& s : cmgr.DrainSubagentSpawns()) {
      llm::RunRequest sreq;
      sreq.assistant_node_id = "n-child-c";
      sreq.target_node_id = "n-u1";
      sreq.config.provider_name = "mock";
      sreq.config.model = "mock-1";
      sreq.config.read_api_key_command = "echo test-key";
      llm::Message sm;
      sm.role = llm::Role::User;
      sm.text = s.prompt;
      sreq.context.messages.push_back(std::move(sm));
      sreq.doc_snapshot = std::make_shared<org::OrgDocument>(doc);
      sreq.workspace_dir = tmp.path;
      sreq.generate_title = false;
      sreq.parent_run_id = s.parent_assistant_id;
      REQUIRE(cmgr.StartRun(std::move(sreq)));
      child_started = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE(child_started);
  REQUIRE(cmgr.Cancel("n-a1"));
  cmgr.CancelAllAndJoin();
  REQUIRE(child_saw_cancel.load());
}
