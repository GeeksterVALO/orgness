#include <catch2/catch_test_macros.hpp>

#include "llm/global_config.hpp"
#include "llm/policy.hpp"
#include "llm/runner.hpp"
#include "llm/sandbox.hpp"
#include "llm/tools.hpp"
#include "util/checkpoints.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;

struct ScopedTempDir {
  fs::path dir;
  explicit ScopedTempDir(const std::string& tag) {
    dir = fs::temp_directory_path() /
          ("orgness_test_p3_" + std::to_string(::getpid()) + "_" + tag);
    fs::remove_all(dir);
    fs::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string ReadAll(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

TEST_CASE("PolicyEngine enforces sensitive paths, config.org rules, Plan Mode, and narrow patterns",
          "[llm][policy][phase3]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("policy");
  {
    std::ofstream out(tmp.dir / ".env");
    out << "SECRET=123\n";
  }
  {
    std::ofstream out(tmp.dir / ".env.example");
    out << "SECRET=\n";
  }
  std::error_code ec;
  fs::create_symlink(tmp.dir / ".env", tmp.dir / "innocent.txt", ec);

  const GlobalConfig gcfg = ParseGlobalConfig(
      "* Permissions\n"
      "- allow :: read_file, list_dir\n"
      "- allow :: run_command \"git status*\", \"cmake --build *\"\n"
      "- deny  :: run_command \"rm -rf *\"\n");
  const PolicyEngine pol = PolicyEngine::FromGlobalConfig(gcfg);

  // Built-in hard-deny protects .env even via symlink, while .env.example stays readable.
  CHECK(pol.Evaluate("read_file", {{"path", ".env"}}, false, tmp.dir, false,
                     ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("read_file", {{"path", "innocent.txt"}}, false, tmp.dir,
                     false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("read_file", {{"path", ".env.example"}}, false, tmp.dir,
                     false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);

  // Command pattern matching from config.org.
  CHECK(pol.Evaluate("run_command", {{"command", "git status -sb"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("run_command", {{"command", "cmake --build build -j4"}},
                     true, tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);
  CHECK(pol.Evaluate("run_command", {{"command", "rm -rf /tmp/foo"}}, true,
                     tmp.dir, false, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("run_command", {{"command", "python3 script.py"}}, true,
                     tmp.dir, false, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Ask);

  // Plan Mode blocks mutating tools even if allow-listed, allows read-only.
  CHECK(pol.Evaluate("run_command", {{"command", "git status"}}, true, tmp.dir,
                     /*plan_mode=*/true, ToolApprovalMode::Auto)
            .effect == PolicyEffect::Deny);
  CHECK(pol.Evaluate("read_file", {{"path", ".env.example"}}, false, tmp.dir,
                     /*plan_mode=*/true, ToolApprovalMode::Ask)
            .effect == PolicyEffect::Allow);

  // Narrow approval pattern suggestions avoid generalizing shells or chained commands.
  CHECK(PolicyEngine::SuggestApprovalPattern(
            "run_command", {{"command", "cmake --build build -j4"}}) ==
        "cmake --build*");
  CHECK(PolicyEngine::SuggestApprovalPattern(
            "run_command", {{"command", "git status && rm -rf /"}}) ==
        "git status && rm -rf /");
  CHECK(PolicyEngine::SuggestApprovalPattern("edit_file", {{"path", "a.cpp"}}) ==
        "edit_file");
}

TEST_CASE("Bubblewrap sandbox isolates writes to workspace and hides outside writes",
          "[llm][sandbox][phase3]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("bwrap");
  const fs::path ws = tmp.dir / "ws";
  const fs::path outside = tmp.dir / "outside";
  fs::create_directories(ws);
  fs::create_directories(outside);

  if (!IsBubblewrapAvailable()) {
    WARN("bwrap not installed; skipping live sandbox execution");
    return;
  }

  ToolRegistry reg;
  RegisterFileTools(reg);

  ToolContext ctx(nullptr, "n1", {}, ws, [] { return false; }, "workspace");
  // Writing inside workspace succeeds.
  const auto ok_res = reg.Execute(
      "run_command", R"({"command":"echo hello > inside.txt && cat inside.txt"})",
      ctx);
  CHECK_FALSE(ok_res.is_error);
  CHECK(ok_res.content.find("hello") != std::string::npos);
  CHECK(fs::exists(ws / "inside.txt"));

  // Writing outside workspace fails because / is mounted read-only.
  const std::string bad_cmd =
      "echo nope > '" + (outside / "escape.txt").string() + "'";
  const auto deny_res = reg.Execute(
      "run_command", nlohmann::json({{"command", bad_cmd}}).dump(), ctx);
  CHECK(deny_res.is_error);
  CHECK_FALSE(fs::exists(outside / "escape.txt"));
}

TEST_CASE("File checkpoints save snapshots, detect manual conflicts, and revert cleanly",
          "[util][checkpoints][phase3]") {
  using namespace orgness::llm;
  using namespace orgness::util;

  ScopedTempDir tmp("cp");
  const fs::path ws = tmp.dir / "ws";
  const fs::path sess = tmp.dir / "session.org";
  fs::create_directories(ws);

  ToolRegistry reg;
  RegisterFileTools(reg);
  ToolContext ctx(nullptr, "n1", sess, ws, [] { return false; });

  // 1. write_file creates a brand-new file -> revert deletes it.
  const auto w_res = reg.Execute(
      "write_file", R"({"path":"hello.txt","content":"v1\n"})", ctx);
  REQUIRE_FALSE(w_res.is_error);
  REQUIRE_FALSE(w_res.checkpoint_id.empty());
  CHECK(ReadAll(ws / "hello.txt") == "v1\n");

  // 2. edit_file modifies it -> revert restores v1.
  const auto e_res = reg.Execute(
      "edit_file",
      R"({"path":"hello.txt","old_string":"v1","new_string":"v2"})", ctx);
  REQUIRE_FALSE(e_res.is_error);
  REQUIRE_FALSE(e_res.checkpoint_id.empty());
  CHECK(ReadAll(ws / "hello.txt") == "v2\n");

  // Simulate manual user edit -> non-forced revert reports Conflict.
  {
    std::ofstream out(ws / "hello.txt", std::ios::binary | std::ios::trunc);
    out << "manual-change\n";
  }
  const auto conf = RevertFileCheckpoint(sess, ws, e_res.checkpoint_id, false);
  CHECK(conf.status == RevertResult::Status::Conflict);
  CHECK(ReadAll(ws / "hello.txt") == "manual-change\n");

  // Forced revert restores v1.
  const auto rev1 = RevertFileCheckpoint(sess, ws, e_res.checkpoint_id, true);
  CHECK(rev1.status == RevertResult::Status::Ok);
  CHECK(ReadAll(ws / "hello.txt") == "v1\n");

  // Reverting creation checkpoint deletes the created file.
  const auto rev0 = RevertFileCheckpoint(sess, ws, w_res.checkpoint_id, false);
  CHECK(rev0.status == RevertResult::Status::Ok);
  CHECK_FALSE(fs::exists(ws / "hello.txt"));
}
