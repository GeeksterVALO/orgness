#include <filesystem>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "org/parser.hpp"

using namespace orgness::org;

TEST_CASE("UnescapeOrgLine obeys block vs body rules", "[org][parser]") {
  CHECK(UnescapeOrgLine(",* heading", false) == "* heading");
  CHECK(UnescapeOrgLine(",,** nested", false) == ",** nested");
  CHECK(UnescapeOrgLine("  ,* indented", false) == "  * indented");
  CHECK(UnescapeOrgLine(",**bold**", false) == ",**bold**");
  CHECK(UnescapeOrgLine(",#+TITLE: x", false) == ",#+TITLE: x");
  CHECK(UnescapeOrgLine(", plain text", false) == ", plain text");

  CHECK(UnescapeOrgLine(",* star", true) == "* star");
  CHECK(UnescapeOrgLine(",**bold**", true) == "**bold**");
  CHECK(UnescapeOrgLine(",#+begin_src", true) == "#+begin_src");
  CHECK(UnescapeOrgLine(",,#+end_src", true) == ",#+end_src");
  CHECK(UnescapeOrgLine(", plain text", true) == ", plain text");
}

TEST_CASE("ParseOrg handles preamble, hierarchy, drawers, tools, and tags",
          "[org][parser]") {
  constexpr std::string_view kDoc =
      "#+TITLE: Sample\r\n"
      "#+CUSTOM_KEY: keep-me\r\n"
      "\r\n"
      "* USER Root prompt :alpha:beta:\r\n"
      ":PROPERTIES:\r\n"
      ":ID: u1\r\n"
      ":FIRST: 1\r\n"
      ":SECOND: 2\r\n"
      ":END:\r\n"
      "Hello\r\n"
      ",* escaped bullet\r\n"
      ", normal comma\r\n"
      "\r\n"
      "** ASSISTANT Reply\r\n"
      ":PROPERTIES:\r\n"
      ":ID: a1\r\n"
      ":STATUS: running\r\n"
      ":END:\r\n"
      ":THINKING:\r\n"
      "Inspecting files\r\n"
      ",#+note\r\n"
      ":END:\r\n"
      "Final text\r\n"
      "\r\n"
      "*** TOOL glob\r\n"
      ":PROPERTIES:\r\n"
      ":ID: t1\r\n"
      ":TOOL_NAME: glob\r\n"
      ":END:\r\n"
      "#+begin_src json :type tool_args\r\n"
      "{\"pattern\": \"*.cpp\"}\r\n"
      "#+end_src\r\n"
      "#+begin_example :type tool_result\r\n"
      "a.cpp\r\n"
      "#+end_example\r\n"
      "\r\n"
      "* MERGE Combine\r\n"
      ":PROPERTIES:\r\n"
      ":ID: m1\r\n"
      ":MERGE_FROM: u1 a1\r\n"
      ":END:\r\n"
      "Synthesize.\r\n"
      "\r\n"
      "* Plain note :noexport:\r\n"
      ":EXTRA:\r\n"
      "payload\r\n"
      ":END:\r\n"
      "Body line\r\n";

  const OrgDocument doc = ParseOrg(kDoc);
  CHECK(doc.GetFileKeyword("title") == "Sample");
  CHECK(doc.GetFileKeyword("CUSTOM_KEY") == "keep-me");
  REQUIRE(doc.root_ids.size() == 3);
  CHECK(doc.HasAnyMergeEdges());

  const auto* u1 = doc.Find("u1");
  REQUIRE(u1 != nullptr);
  CHECK(u1->kind == NodeKind::User);
  CHECK(u1->title == "Root prompt");
  CHECK(u1->tags == std::vector<std::string>{"alpha", "beta"});
  REQUIRE(u1->properties.size() == 3);
  CHECK(u1->properties[1].first == "FIRST");
  CHECK(u1->properties[2].first == "SECOND");
  CHECK(u1->body == "Hello\n* escaped bullet\n, normal comma");

  const auto* a1 = doc.Find("a1");
  REQUIRE(a1 != nullptr);
  CHECK(a1->kind == NodeKind::Assistant);
  CHECK(a1->parent_id == "u1");
  CHECK(a1->status == NodeStatus::Running);
  CHECK(a1->thinking == "Inspecting files\n#+note");
  CHECK(a1->body == "Final text");
  // ASSISTANT with direct TOOL child defaults to collapsed when :COLLAPSED: omitted.
  CHECK(a1->collapsed);

  const auto* t1 = doc.Find("t1");
  REQUIRE(t1 != nullptr);
  CHECK(t1->kind == NodeKind::Tool);
  CHECK(t1->tool_args_json == "{\"pattern\": \"*.cpp\"}");
  CHECK(t1->body == "a.cpp");

  const auto* m1 = doc.Find("m1");
  REQUIRE(m1 != nullptr);
  CHECK(m1->kind == NodeKind::Merge);
  CHECK(GetMergeParents(*m1) == std::vector<std::string>{"u1", "a1"});

  const auto* note = doc.Find(doc.root_ids[2]);
  REQUIRE(note != nullptr);
  CHECK(note->kind == NodeKind::Raw);
  CHECK(HasTag(*note, "noexport"));
  CHECK(note->id.starts_with("__line_"));
  REQUIRE(note->extra_drawers.size() == 1);
  CHECK(note->body == "Body line");
}

TEST_CASE("ParseOrg handles duplicate IDs and unclosed blocks safely",
          "[org][parser]") {
  constexpr std::string_view kDoc =
      "* USER First\n"
      ":PROPERTIES:\n"
      ":ID: dup\n"
      ":END:\n"
      "* USER Second\n"
      ":PROPERTIES:\n"
      ":ID: dup\n"
      ":END:\n"
      "#+begin_src cpp\n"
      "int x = 1;\n";

  const OrgDocument doc = ParseOrg(kDoc);
  REQUIRE(doc.root_ids.size() == 2);
  CHECK(doc.root_ids[0] == "dup");
  CHECK(doc.root_ids[1] != "dup");
  const auto* second = doc.Find(doc.root_ids[1]);
  REQUIRE(second != nullptr);
  CHECK(second->body.find("int x = 1;") != std::string::npos);
}

TEST_CASE("ParseOrgFile loads repository examples/demo.org", "[org][parser]") {
  const std::filesystem::path demo =
      std::filesystem::path(ORGNESS_SOURCE_DIR) / "examples" / "demo.org";
  const auto res = ParseOrgFile(demo);
  REQUIRE(res.document.has_value());
  CHECK(res.error.empty());
  CHECK(res.document->Find("n-01") != nullptr);
  CHECK(res.document->Find("n-05") != nullptr);
  CHECK(res.document->Find("n-07") != nullptr);
  CHECK(res.document->HasAnyMergeEdges());
}
