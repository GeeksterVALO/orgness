#include <catch2/catch_test_macros.hpp>

#include "llm/global_config.hpp"
#include "org/parser.hpp"
#include "ui/session_manager.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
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
           ("orgness_p7_" + std::string(tag) + "_" + std::to_string(now) +
            "_" + std::to_string(::getpid()));
    fs::create_directories(path);
  }
  ~TempDirGuard() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

}  // namespace

TEST_CASE("SessionManager tracks recent.org, lists SESSIONS_DIR, expands templates, and searches across sessions",
          "[phase7][sessions]") {
  TempDirGuard tmp("sess");
  const fs::path recent_org = tmp.path / "state" / "recent.org";
  const fs::path sessions_dir = tmp.path / "sessions";
  const fs::path templates_dir = tmp.path / "templates";
  fs::create_directories(sessions_dir);
  fs::create_directories(templates_dir);

  const fs::path s1 = sessions_dir / "alpha.org";
  const fs::path s2 = sessions_dir / "beta.org";
  {
    std::ofstream(s1)
        << "#+TITLE: Alpha Refactor\n"
        << "* USER Parser Notes\n"
        << ":PROPERTIES:\n:ID: n-a1\n:END:\n"
        << "Need to optimize Кириллица token width.\n";
    std::ofstream(s2)
        << "#+TITLE: Beta Deploy\n"
        << "* USER Kubernetes rollout\n"
        << ":PROPERTIES:\n:ID: n-b1\n:END:\n"
        << "Check pod liveness probes.\n";
  }

  REQUIRE(ui::RecordRecentSession(s1, "Alpha Refactor", "/work/a", recent_org));
  REQUIRE(ui::RecordRecentSession(s2, "Beta Deploy", "/work/b", recent_org));
  // Re-recording s1 moves it to the top without duplicating.
  REQUIRE(ui::RecordRecentSession(s1, "Alpha Refactor", "/work/a", recent_org));

  const auto rec = ui::LoadRecentSessions(recent_org);
  REQUIRE(rec.size() == 2);
  REQUIRE(rec[0].title == "Alpha Refactor");
  REQUIRE(rec[1].title == "Beta Deploy");

  // Extra file in SESSIONS_DIR is discovered and merged without duplicates.
  const fs::path s3 = sessions_dir / "gamma.org";
  {
    std::ofstream(s3) << "#+TITLE: Gamma Research\n* USER Ideas\n";
  }
  const auto all = ui::ListAllSessions(sessions_dir, recent_org);
  REQUIRE(all.size() == 3);
  REQUIRE(all[0].title == "Alpha Refactor");
  REQUIRE(all[2].title == "Gamma Research");

  // Templates discovery + expansion + file creation.
  {
    std::ofstream(templates_dir / "code-review.org")
        << "#+TITLE: {{TITLE}}\n"
        << "#+CWD: {{CWD}}\n"
        << "#+CREATED: {{DATE}}\n"
        << "* SYSTEM\nReview PR thoroughly.\n* USER\n";
  }
  const auto tpls = ui::DiscoverSessionTemplates(templates_dir);
  REQUIRE(tpls.size() == 2);
  REQUIRE(tpls[0].name == "blank");
  REQUIRE(tpls[1].name == "code-review");

  fs::path created;
  std::string err;
  REQUIRE(ui::CreateSessionFromTemplate(tpls[1], sessions_dir, "PR 123 Review",
                                        "/proj/app", "claude-sonnet", created,
                                        &err));
  REQUIRE(fs::exists(created));
  const auto parsed = org::ParseOrgFile(created);
  REQUIRE(parsed.document.has_value());
  REQUIRE(parsed.document->GetFileKeyword("TITLE").value_or("") ==
          "PR 123 Review");
  REQUIRE(parsed.document->GetFileKeyword("CWD").value_or("") == "/proj/app");
  REQUIRE(parsed.document->GetFileKeyword("PROFILE").value_or("") ==
          "claude-sonnet");

  // Cross-session search (ASCII + Cyrillic case folding).
  const auto hits_cy = ui::SearchAcrossSessions("КИРИЛЛИЦА", {s1, s2, s3});
  REQUIRE(hits_cy.size() == 1);
  REQUIRE(hits_cy[0].node_id == "n-a1");
  REQUIRE(hits_cy[0].file_title == "Alpha Refactor");

  const auto hits_k8s = ui::SearchAcrossSessions("liveness", {s1, s2, s3});
  REQUIRE(hits_k8s.size() == 1);
  REQUIRE(hits_k8s[0].node_id == "n-b1");
  REQUIRE(hits_k8s[0].file_title == "Beta Deploy");
}
