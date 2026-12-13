#include <catch2/catch_test_macros.hpp>

#include "llm/config.hpp"
#include "llm/global_config.hpp"
#include "llm/http_stream.hpp"
#include "llm/provider.hpp"
#include "llm/runner.hpp"
#include "org/document.hpp"
#include "org/parser.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(const std::string& tag) {
    dir = std::filesystem::temp_directory_path() /
          ("orgness_test_p1_" + std::to_string(::getpid()) + "_" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

struct MultiResponseHttpServer {
  int listen_fd = -1;
  uint16_t port = 0;
  std::thread thread;
  std::atomic<int> requests{0};

  explicit MultiResponseHttpServer(std::vector<std::string> responses) {
    listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listen_fd >= 0);
    int opt = 1;
    (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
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

    thread = std::thread([this, resps = std::move(responses)]() {
      for (const auto& r : resps) {
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) {
          break;
        }
        requests.fetch_add(1, std::memory_order_relaxed);
        char buf[4096];
        // Drain request headers+body quickly.
        timeval tv{0, 150000};
        (void)::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)::recv(cfd, buf, sizeof(buf), 0);
        size_t sent = 0;
        while (sent < r.size()) {
          const ssize_t n = ::send(cfd, r.data() + sent, r.size() - sent, 0);
          if (n <= 0) {
            break;
          }
          sent += static_cast<size_t>(n);
        }
        ::close(cfd);
      }
      ::close(listen_fd);
      listen_fd = -1;
    });
  }

  ~MultiResponseHttpServer() {
    if (listen_fd >= 0) {
      ::shutdown(listen_fd, SHUT_RDWR);
      ::close(listen_fd);
    }
    if (thread.joinable()) {
      thread.join();
    }
  }
};

class MockToolOffloadProvider final : public orgness::llm::LlmProvider {
 public:
  std::shared_ptr<std::string> captured_tool_msg;
  int call_count = 0;

  explicit MockToolOffloadProvider(std::shared_ptr<std::string> cap)
      : captured_tool_msg(std::move(cap)) {}

  orgness::llm::TurnResult StreamTurn(
      const orgness::llm::ResolvedConfig&,
      std::string_view,
      std::string_view,
      const std::vector<orgness::llm::Message>& messages,
      const std::vector<orgness::llm::ToolSpec>&,
      const std::function<bool()>&,
      const std::function<void(const orgness::llm::StreamEvent&)>&) override {
    ++call_count;
    orgness::llm::TurnResult tr;
    if (call_count == 1) {
      tr.stop_reason = orgness::llm::StopReason::ToolUse;
      tr.tool_calls.push_back({"tc_big", "big_tool", "{}"});
      return tr;
    }
    for (const auto& m : messages) {
      if (m.role == orgness::llm::Role::Tool) {
        *captured_tool_msg = m.text;
      }
    }
    tr.stop_reason = orgness::llm::StopReason::EndTurn;
    tr.text = "done";
    return tr;
  }
};

}  // namespace

TEST_CASE("GlobalConfig parses config.org sections and hot-reloads via cache",
          "[llm][config][phase1]") {
  using namespace orgness::llm;

  const std::string raw =
      "#+LANG: ru\n"
      "#+PROFILE: deepseek-r\n"
      "#+SANDBOX: workspace\n"
      "#+COMPACT_THRESHOLD: 0.75\n\n"
      "* Profiles\n"
      "** deepseek-r\n"
      ":PROPERTIES:\n"
      ":PROVIDER: deepseek\n"
      ":BASE_URL: https://api.deepseek.com/v1\n"
      ":MODEL: deepseek-reasoner\n"
      ":READ_API_KEY_COMMAND: pass show ai/deepseek\n"
      ":CONTEXT_WINDOW: 128000\n"
      ":PRICE_INPUT_PER_1M: 0.28\n"
      ":PRICE_OUTPUT_PER_1M: 0.42\n"
      ":PRICE_CACHE_READ_PER_1M: 0.028\n"
      ":END:\n"
      "** claude-sonnet\n"
      ":PROPERTIES:\n"
      ":PROVIDER: anthropic\n"
      ":MODEL: claude-sonnet-4-5\n"
      ":READ_API_KEY_COMMAND: pass show ai/anthropic\n"
      ":CONTEXT_WINDOW: 200000\n"
      ":END:\n"
      "** hidden-profile :noexport:\n"
      ":PROPERTIES:\n"
      ":MODEL: ignored\n"
      ":END:\n"
      "* Permissions\n"
      "# comment ignored\n"
      "- allow :: read_file\n"
      "- deny :: read_file \"**/.env*\"\n"
      "* WebSearch\n"
      ":PROPERTIES:\n"
      ":PROVIDER: tavily\n"
      ":END:\n"
      "* Hooks\n"
      "** notify\n"
      ":PROPERTIES:\n"
      ":EVENT: on_finish\n"
      ":ASYNC: true\n"
      ":END:\n"
      "* MCP\n"
      "** demo-mcp\n"
      ":PROPERTIES:\n"
      ":TRANSPORT: stdio\n"
      ":COMMAND: echo hi\n"
      ":END:\n";

  const GlobalConfig cfg = ParseGlobalConfig(raw, "/tmp/config.org");
  REQUIRE(cfg.loaded);
  CHECK(cfg.GetDefault("LANG") == "ru");
  CHECK(cfg.GetDefault("PROFILE") == "deepseek-r");
  REQUIRE(cfg.profiles.size() == 2);
  CHECK(cfg.FindProfile("deepseek-r") != nullptr);
  CHECK(cfg.FindProfile("DEEPSEEK-R") != nullptr);
  CHECK(cfg.FindProfile("hidden-profile") == nullptr);
  REQUIRE(cfg.permission_lines.size() == 2);
  CHECK(cfg.GetWebSearchProp("PROVIDER") == "tavily");
  REQUIRE(cfg.hooks.size() == 1);
  CHECK(cfg.hooks[0].name == "notify");
  REQUIRE(cfg.mcp_servers.size() == 1);
  CHECK(cfg.mcp_servers[0].name == "demo-mcp");

  // Hot-reload via GlobalConfigCache.
  ScopedTempDir tmp("cache");
  const auto path = tmp.dir / "config.org";
  GlobalConfigCache cache(path);
  CHECK_FALSE(cache.Get().loaded);
  {
    std::ofstream out(path, std::ios::binary);
    out << raw;
  }
  const auto loaded = cache.Get();
  REQUIRE(loaded.loaded);
  CHECK(loaded.profiles.size() == 2);
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "#+PROFILE: solo\n\n* Profiles\n** solo\n:PROPERTIES:\n:MODEL: m1\n:END:\n";
  }
  const auto reloaded = cache.Get();
  REQUIRE(reloaded.loaded);
  REQUIRE(reloaded.profiles.size() == 1);
  CHECK(reloaded.profiles[0].name == "solo");
}

TEST_CASE("ResolveConfig inherits GlobalConfig profiles with strict provider isolation",
          "[llm][config][phase1]") {
  using namespace orgness::llm;
  using namespace orgness::org;

  const GlobalConfig gcfg = ParseGlobalConfig(
      "#+PROFILE: deepseek-r\n"
      "#+SANDBOX: workspace\n\n"
      "* Profiles\n"
      "** deepseek-r\n"
      ":PROPERTIES:\n"
      ":PROVIDER: deepseek\n"
      ":BASE_URL: https://api.deepseek.com/v1\n"
      ":MODEL: deepseek-reasoner\n"
      ":READ_API_KEY_COMMAND: pass show ai/deepseek\n"
      ":CONTEXT_WINDOW: 128000\n"
      ":PRICE_INPUT_PER_1M: 0.28\n"
      ":PRICE_OUTPUT_PER_1M: 0.42\n"
      ":END:\n"
      "** claude-s\n"
      ":PROPERTIES:\n"
      ":PROVIDER: anthropic\n"
      ":MODEL: claude-sonnet-4-5\n"
      ":READ_API_KEY_COMMAND: pass show ai/anthropic\n"
      ":CONTEXT_WINDOW: 200000\n"
      ":END:\n"
      "** local-ollama\n"
      ":PROPERTIES:\n"
      ":PROVIDER: openai\n"
      ":BASE_URL: http://127.0.0.1:11434/v1\n"
      ":MODEL: qwen2.5-coder\n"
      ":READ_API_KEY_COMMAND: none\n"
      ":END:\n");

  const OrgDocument doc = ParseOrg(
      "* USER Default from global\n"
      ":PROPERTIES:\n"
      ":ID: n1\n"
      ":END:\n"
      "hi\n"
      "** USER Override branch profile\n"
      ":PROPERTIES:\n"
      ":ID: n2\n"
      ":PROFILE: claude-s\n"
      ":TEMPERATURE: 0.25\n"
      ":END:\n"
      "hello\n"
      "** USER Local profile\n"
      ":PROPERTIES:\n"
      ":ID: n3\n"
      ":PROFILE: local-ollama\n"
      ":END:\n"
      "local\n"
      "** USER Bad profile\n"
      ":PROPERTIES:\n"
      ":ID: n4\n"
      ":PROFILE: nonexistent\n"
      ":END:\n"
      "bad\n");

  const auto r1 = ResolveConfig(doc, "n1", &gcfg);
  REQUIRE(r1.Ok());
  CHECK(r1.config.profile_name == "deepseek-r");
  CHECK(r1.config.provider_name == "deepseek");
  CHECK(r1.config.base_url == "https://api.deepseek.com/v1");
  CHECK(r1.config.model == "deepseek-reasoner");
  CHECK(r1.config.read_api_key_command == "pass show ai/deepseek");
  CHECK(r1.config.context_window == 128000);
  CHECK(r1.config.sandbox_mode == "workspace");
  REQUIRE(r1.config.price_input_per_1m.has_value());
  CHECK(*r1.config.price_input_per_1m == 0.28);

  const auto r2 = ResolveConfig(doc, "n2", &gcfg);
  REQUIRE(r2.Ok());
  CHECK(r2.config.profile_name == "claude-s");
  CHECK(r2.config.provider_name == "anthropic");
  CHECK(r2.config.protocol == WireProtocol::AnthropicMessages);
  CHECK(r2.config.base_url == "https://api.anthropic.com");
  CHECK(r2.config.model == "claude-sonnet-4-5");
  CHECK(r2.config.read_api_key_command == "pass show ai/anthropic");
  CHECK(r2.config.context_window == 200000);
  REQUIRE(r2.config.temperature.has_value());
  CHECK(*r2.config.temperature == 0.25);

  const auto r3 = ResolveConfig(doc, "n3", &gcfg);
  REQUIRE(r3.Ok());
  CHECK(r3.config.base_url == "http://127.0.0.1:11434/v1");
  CHECK(r3.config.read_api_key_command.empty());

  const auto r4 = ResolveConfig(doc, "n4", &gcfg);
  CHECK_FALSE(r4.Ok());
  CHECK(r4.error.find("nonexistent") != std::string::npos);
}

TEST_CASE("HttpPostSse retries 429/503 with Retry-After and stops immediately on 401 or cancel",
          "[llm][http][phase1]") {
  using namespace orgness::llm;

  // 429 + 503 + 200 OK SSE.
  {
    MultiResponseHttpServer srv({
        "HTTP/1.1 429 Too Many Requests\r\n"
        "Retry-After: 0\r\n"
        "Content-Length: 4\r\n"
        "Connection: close\r\n\r\n"
        "rate",
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Content-Length: 4\r\n"
        "Connection: close\r\n\r\n"
        "busy",
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Connection: close\r\n\r\n"
        "data: {\"ok\":true}\n\n",
    });
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(srv.port) + "/v1/chat";
    req.body = "{}";
    req.retry = {3, 20, 100};
    std::string got;
    const auto resp = HttpPostSse(
        req, [] { return false; },
        [&](std::string_view, std::string_view data) { got = std::string(data); });
    CHECK(resp.status_code == 200);
    CHECK(resp.attempts == 3);
    CHECK(got == "{\"ok\":true}");
    CHECK(srv.requests.load() == 3);
  }

  // Non-retryable 401 stops after 1 attempt.
  {
    MultiResponseHttpServer srv({
        "HTTP/1.1 401 Unauthorized\r\n"
        "Content-Length: 4\r\n"
        "Connection: close\r\n\r\n"
        "nope",
    });
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(srv.port) + "/v1/chat";
    req.body = "{}";
    req.retry = {3, 20, 100};
    const auto resp = HttpPostSse(req, [] { return false; }, nullptr);
    CHECK(resp.status_code == 401);
    CHECK(resp.attempts == 1);
    CHECK(srv.requests.load() == 1);
  }

  // Cancellation aborts promptly during Retry-After backoff.
  {
    MultiResponseHttpServer srv({
        "HTTP/1.1 429 Too Many Requests\r\n"
        "Retry-After: 5\r\n"
        "Content-Length: 4\r\n"
        "Connection: close\r\n\r\n"
        "slow",
    });
    std::atomic<bool> cancel{false};
    std::thread killer([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      cancel.store(true);
    });
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(srv.port) + "/v1/chat";
    req.body = "{}";
    req.retry = {3, 500, 10000};
    const auto t0 = std::chrono::steady_clock::now();
    const auto resp = HttpPostSse(req, [&] { return cancel.load(); }, nullptr);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    killer.join();
    CHECK(resp.cancelled);
    CHECK(ms < 1500);
  }
}

TEST_CASE("BuildAnthropicRequestJson adds prompt caching breakpoints and parses cache_write_tokens",
          "[llm][anthropic][phase1]") {
  using namespace orgness::llm;

  ResolvedConfig cfg;
  cfg.protocol = WireProtocol::AnthropicMessages;
  cfg.model = "claude-sonnet-4-5";
  std::vector<Message> msgs = {
      {Role::User, "first", {}, {}, {}, {}, false},
      {Role::Assistant, "ans", {}, {}, {}, {}, false},
      {Role::User, "second", {}, {}, {}, {}, false},
  };
  std::vector<ToolSpec> tools = {
      {"read_file", "Read a file", nlohmann::json::object(), false},
  };
  const auto j = BuildAnthropicRequestJson(cfg, "be concise", msgs, tools);
  REQUIRE(j["system"].is_array());
  REQUIRE(j["system"].size() == 1);
  CHECK(j["system"][0]["text"] == "be concise");
  CHECK(j["system"][0]["cache_control"]["type"] == "ephemeral");
  REQUIRE(j["tools"].size() == 1);
  CHECK(j["tools"][0]["cache_control"]["type"] == "ephemeral");
  REQUIRE(j["messages"].size() == 3);
  CHECK(j["messages"][1]["content"].back()["cache_control"]["type"] == "ephemeral");

  // Loopback Anthropic SSE with cache_creation_input_tokens.
  const std::string sse =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/event-stream\r\n"
      "Connection: close\r\n\r\n"
      "event: message_start\n"
      "data: {\"type\":\"message_start\",\"message\":{\"usage\":{"
      "\"input_tokens\":50,\"cache_read_input_tokens\":100,"
      "\"cache_creation_input_tokens\":200}}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,"
      "\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
      "event: message_delta\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
      "\"usage\":{\"output_tokens\":7}}\n\n";
  MultiResponseHttpServer srv({sse});
  cfg.base_url = "http://127.0.0.1:" + std::to_string(srv.port);
  auto provider = MakeProvider(WireProtocol::AnthropicMessages);
  const auto res = provider->StreamTurn(cfg, "k", "sys", msgs, {},
                                        [] { return false; }, nullptr);
  CHECK(res.text == "ok");
  CHECK(res.usage.input_tokens == 50);
  CHECK(res.usage.cache_read_tokens == 100);
  CHECK(res.usage.cache_write_tokens == 200);
  CHECK(res.usage.output_tokens == 7);
}

TEST_CASE("RunManager offloads >16KB tool outputs to session artifacts with head+tail preview",
          "[llm][runner][phase1]") {
  using namespace orgness::llm;
  using namespace orgness::org;

  ScopedTempDir tmp("offload");
  const auto sess = tmp.dir / "chat.org";
  auto captured = std::make_shared<std::string>();
  RunManager mgr(
      [] {},
      [captured](WireProtocol) {
        return std::make_unique<MockToolOffloadProvider>(captured);
      });
  const std::string big =
      "HEAD_MARKER\n" + std::string(24000, 'x') + "\nTAIL_MARKER";
  mgr.Tools().Register(
      {"big_tool", "Returns huge output", nlohmann::json::object(), false},
      [big](const nlohmann::json&, const ToolContext&) {
        return ToolOutput{big, false, "big", "", /*persist_node=*/false};
      });

  RunRequest req;
  req.assistant_node_id = "a1";
  req.target_node_id = "u1";
  req.config.model = "mock";
  req.context.messages.push_back({Role::User, "run", {}, {}, {}, {}, false});
  req.session_path = sess;
  req.generate_title = false;
  req.record_tool_artifacts = false;
  REQUIRE(mgr.StartRun(std::move(req)));

  bool finished = false;
  std::string artifact_rel;
  for (int i = 0; i < 200 && !finished; ++i) {
    for (const auto& u : mgr.DrainUpdates()) {
      for (const auto& step : u.completed_steps) {
        for (const auto& rec : step.tools) {
          artifact_rel = rec.artifact_rel_path;
        }
      }
      if (u.final_state.has_value()) {
        finished = true;
      }
    }
    if (!finished) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  REQUIRE(finished);
  REQUIRE_FALSE(artifact_rel.empty());
  CHECK(captured->find("HEAD_MARKER") != std::string::npos);
  CHECK(captured->find("TAIL_MARKER") != std::string::npos);
  CHECK(captured->find(artifact_rel) != std::string::npos);
  CHECK(captured->find("read_file") != std::string::npos);

  const auto artifact_abs = sess.parent_path() / artifact_rel;
  REQUIRE(std::filesystem::exists(artifact_abs));
  std::ifstream in(artifact_abs, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  CHECK(ss.str() == big);
}

TEST_CASE("UpsertFileKeyword and RecoverStaleRunningNodes mutate OrgDocument cleanly",
          "[org][phase1]") {
  using namespace orgness::org;

  OrgDocument doc = ParseOrg(
      "#+TITLE: Demo\n"
      "#+CWD: /tmp\n\n"
      "* USER Hi\n"
      ":PROPERTIES:\n"
      ":ID: u1\n"
      ":END:\n"
      "hi\n"
      "* ASSISTANT THINKING\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":STATUS: running\n"
      ":END:\n"
      "* ASSISTANT Real title\n"
      ":PROPERTIES:\n"
      ":ID: a2\n"
      ":STATUS: waiting\n"
      ":END:\n"
      "partial body\n");

  REQUIRE(UpsertFileKeyword(doc, "PROFILE", "deepseek-r"));
  CHECK(doc.GetFileKeyword("PROFILE") == "deepseek-r");
  REQUIRE(UpsertFileKeyword(doc, "PROFILE", "claude-s"));
  CHECK(doc.GetFileKeyword("PROFILE") == "claude-s");
  CHECK_FALSE(UpsertFileKeyword(doc, "PROFILE", "claude-s"));
  REQUIRE(UpsertFileKeyword(doc, "PROFILE", ""));
  CHECK_FALSE(doc.GetFileKeyword("PROFILE").has_value());

  const size_t n = RecoverStaleRunningNodes(doc);
  CHECK(n == 2);
  REQUIRE(doc.Find("a1") != nullptr);
  CHECK(doc.Find("a1")->status == NodeStatus::Cancelled);
  CHECK(doc.Find("a1")->title == "Interrupted");
  REQUIRE(doc.Find("a2") != nullptr);
  CHECK(doc.Find("a2")->status == NodeStatus::Cancelled);
  CHECK(doc.Find("a2")->title == "Real title");
  CHECK(RecoverStaleRunningNodes(doc) == 0);
}
