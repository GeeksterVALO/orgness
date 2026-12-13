#include <catch2/catch_test_macros.hpp>

#include "ftxui-org/org_view.hpp"
#include "llm/instructions.hpp"
#include "llm/tools.hpp"

#include <ftxui-kitty/component/event.hpp>
#include <ftxui-kitty/screen/screen.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;

struct ScopedTempDir {
  fs::path dir;
  explicit ScopedTempDir(const std::string& tag) {
    dir = fs::temp_directory_path() /
          ("orgness_test_p4_" + std::to_string(::getpid()) + "_" + tag);
    fs::remove_all(dir);
    fs::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

}  // namespace

TEST_CASE("LoadAgentsInstructions merges global and project AGENTS.org and skips :noexport:",
          "[llm][instructions][phase4]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("agents");
  const fs::path global_agents = tmp.dir / "global_AGENTS.org";
  const fs::path repo = tmp.dir / "repo";
  const fs::path sub = repo / "sub";
  fs::create_directories(repo / ".git");
  fs::create_directories(sub);

  {
    std::ofstream out(global_agents);
    out << "* Global rule\nAlways use C++20.\n"
           "* Secret note :noexport:\nNever send this.\n";
  }
  {
    std::ofstream out(repo / "AGENTS.org");
    out << "* Repo rule\nRun ctest after edits.\n";
  }
  {
    std::ofstream out(sub / "AGENTS.org");
    out << "* Sub rule\nKeep sub independent.\n";
  }

  const std::string txt = LoadAgentsInstructions(sub, global_agents);
  CHECK(txt.find("Always use C++20.") != std::string::npos);
  CHECK(txt.find("Run ctest after edits.") != std::string::npos);
  CHECK(txt.find("Keep sub independent.") != std::string::npos);
  CHECK(txt.find("Never send this.") == std::string::npos);
  CHECK(txt.find("Always use C++20.") < txt.find("Run ctest after edits."));
  CHECK(txt.find("Run ctest after edits.") < txt.find("Keep sub independent."));
}

TEST_CASE("DiscoverSkills finds built-ins and Org skills with project overrides",
          "[llm][skills][phase4]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("skills");
  const fs::path gskills = tmp.dir / "global_skills";
  const fs::path ws = tmp.dir / "ws";
  fs::create_directories(gskills / "audit");
  fs::create_directories(ws / ".orgness" / "skills");

  {
    std::ofstream out(gskills / "review.org");
    out << "#+NAME: review\n#+DESCRIPTION: Global review\n* Checklist\nCheck bugs.\n";
  }
  {
    std::ofstream out(gskills / "audit" / "SKILL.org");
    out << "#+DESCRIPTION: Security audit\n#+MODE: plan\n* Steps\nAudit secrets.\n";
  }
  {
    std::ofstream out(ws / ".orgness" / "skills" / "review.org");
    out << "#+NAME: review\n#+DESCRIPTION: Project review\n* Steps\nCheck C++20.\n";
  }

  const auto skills = DiscoverSkills(ws, gskills);
  auto find_sk = [&](std::string_view name) -> const SkillEntry* {
    for (const auto& s : skills) {
      if (s.name == name) return &s;
    }
    return nullptr;
  };
  REQUIRE(find_sk("plan") != nullptr);
  REQUIRE(find_sk("compact") != nullptr);
  REQUIRE(find_sk("grill-me") != nullptr);
  REQUIRE(find_sk("clear-thread") != nullptr);

  const SkillEntry* rev = find_sk("review");
  REQUIRE(rev != nullptr);
  CHECK(rev->description == "Project review");
  CHECK(rev->body.find("Check C++20.") != std::string::npos);

  const SkillEntry* aud = find_sk("audit");
  REQUIRE(aud != nullptr);
  CHECK(aud->mode == "plan");
  CHECK(aud->body.find("Audit secrets.") != std::string::npos);

  const auto parsed = ParseLeadingSlashCommand("  /grill-me design API");
  REQUIRE(parsed.has_value());
  CHECK(parsed->first == "grill-me");
  CHECK(parsed->second == "design API");
  CHECK_FALSE(ParseLeadingSlashCommand("/usr/bin/env").has_value());
}

TEST_CASE("Memory tools upsert, pin, read, inject snippet, and delete in memory.org",
          "[llm][memory][phase4]") {
  using namespace orgness::llm;

  ScopedTempDir tmp("mem");
  const fs::path mem_path = tmp.dir / "memory.org";
  ToolRegistry reg;
  RegisterMemoryTools(reg, mem_path);
  ToolContext ctx;

  const auto r0 = reg.Execute("memory_read", "{}", ctx);
  CHECK_FALSE(r0.is_error);

  const auto u1 = reg.Execute(
      "memory_upsert",
      R"({"section":"Preferences","title":"Language","content":"Reply in Russian","pin":true})",
      ctx);
  REQUIRE_FALSE(u1.is_error);

  const auto u2 = reg.Execute(
      "memory_upsert",
      R"({"section":"Projects","title":"Build","content":"Use ninja in build/","pin":false})",
      ctx);
  REQUIRE_FALSE(u2.is_error);

  const std::string snippet = LoadMemoryContextSnippet(mem_path, 4096);
  CHECK(snippet.find("Reply in Russian") != std::string::npos);
  CHECK(snippet.find("- Build") != std::string::npos);
  CHECK(snippet.find("Use ninja in build/") == std::string::npos);

  const auto r1 = reg.Execute("memory_read", R"({"query":"ninja"})", ctx);
  CHECK_FALSE(r1.is_error);
  CHECK(r1.content.find("Use ninja in build/") != std::string::npos);

  const auto d1 = reg.Execute("memory_delete", R"({"target":"Build"})", ctx);
  REQUIRE_FALSE(d1.is_error);
  const auto r2 = reg.Execute("memory_read", R"({"query":"ninja"})", ctx);
  CHECK(r2.content.find("no matching") != std::string::npos);
}

TEST_CASE("OrgViewModel inline completion popup triggers on / and @ and inserts on Tab",
          "[ftxui-org][phase4]") {
  using namespace ftxui_org;

  OrgViewModel model;
  model.SetSource("* USER Test\n", false);
  model.SetCompletionProvider([](const CompletionQuery& q) {
    std::vector<CompletionItem> out;
    if (q.trigger == '/') {
      out.push_back({"/grill-me", "interview", "/grill-me "});
      out.push_back({"/plan", "plan mode", "/plan "});
    } else if (q.trigger == '@') {
      out.push_back({"src/main.cpp", "@file", "[[file:src/main.cpp]]"});
    }
    return out;
  });

  const uint32_t body_pos = static_cast<uint32_t>(model.Snapshot().source.size());
  REQUIRE(model.BeginInlineEdit(0, body_pos, body_pos, 80, 10));
  REQUIRE(model.HandleEditEvent(ftxui::Event::Character('/'), 80, 10));
  CHECK(model.HasCompletionPopup());

  // Render popup safely without crashing.
  auto scr = ftxui::Screen::Create(ftxui::Dimension::Fixed(80),
                                   ftxui::Dimension::Fixed(10));
  ftxui::Render(scr, model.Render(80, 10, /*focused=*/true));

  // ArrowDown selects /plan, Tab accepts it.
  REQUIRE(model.HandleEditEvent(ftxui::Event::ArrowDown, 80, 10));
  REQUIRE(model.HandleEditEvent(ftxui::Event::Tab, 80, 10));
  CHECK_FALSE(model.HasCompletionPopup());
  CHECK(model.Snapshot().source.find("/plan ") != std::string::npos);

  // '@' triggers file completion and Return inserts [[file:src/main.cpp]].
  REQUIRE(model.HandleEditEvent(ftxui::Event::Character('@'), 80, 10));
  CHECK(model.HasCompletionPopup());
  REQUIRE(model.HandleEditEvent(ftxui::Event::Return, 80, 10));
  CHECK_FALSE(model.HasCompletionPopup());
  CHECK(model.Snapshot().source.find("[[file:src/main.cpp]]") != std::string::npos);
}
