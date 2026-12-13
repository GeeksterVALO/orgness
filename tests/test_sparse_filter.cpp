#include <catch2/catch_test_macros.hpp>

#include "org/parser.hpp"
#include "org/sparse_filter.hpp"

using namespace orgness::org;

TEST_CASE("ParseSparseQuery handles prefixes, negation, quotes, and UTF-8 folding",
          "[org][sparse]") {
  const SparseQuery q = ParseSparseQuery(
      "  :Urgent :demo: s:CANCELED status:error r:Assistant "
      "-:noexport \"exact phrase\" \":literal\" \\\"Привет\\\" Елка Ёлка : s: - ");
  REQUIRE(q.terms.size() == 11);

  CHECK(q.terms[0].kind == FilterTerm::Kind::Tag);
  CHECK_FALSE(q.terms[0].negated);
  CHECK(q.terms[0].value == "urgent");

  CHECK(q.terms[1].kind == FilterTerm::Kind::Tag);
  CHECK(q.terms[1].value == "demo");

  CHECK(q.terms[2].kind == FilterTerm::Kind::Status);
  CHECK(q.terms[2].value == "cancelled");

  CHECK(q.terms[3].kind == FilterTerm::Kind::Status);
  CHECK(q.terms[3].value == "error");

  CHECK(q.terms[4].kind == FilterTerm::Kind::Role);
  CHECK(q.terms[4].value == "assistant");

  CHECK(q.terms[5].kind == FilterTerm::Kind::Tag);
  CHECK(q.terms[5].negated);
  CHECK(q.terms[5].value == "noexport");

  CHECK(q.terms[6].kind == FilterTerm::Kind::Text);
  CHECK(q.terms[6].value == "exact phrase");

  CHECK(q.terms[7].kind == FilterTerm::Kind::Text);
  CHECK(q.terms[7].value == ":literal");

  CHECK(q.terms[8].kind == FilterTerm::Kind::Text);
  CHECK(q.terms[8].value == "\\\"привет\\\"");

  CHECK(q.terms[9].value == "елка");
  CHECK(q.terms[10].value == "ёлка");

  // Unclosed quote and negated quote stay usable during live typing.
  const SparseQuery live = ParseSparseQuery("-\"foo bar\" \"unclosed tail");
  REQUIRE(live.terms.size() == 2);
  CHECK(live.terms[0].negated);
  CHECK(live.terms[0].value == "foo bar");
  CHECK_FALSE(live.terms[1].negated);
  CHECK(live.terms[1].value == "unclosed tail");

  // Escaped quote inside quoted phrase.
  const SparseQuery esc = ParseSparseQuery("\"say \\\"hi\\\"\"");
  REQUIRE(esc.terms.size() == 1);
  CHECK(esc.terms[0].value == "say \"hi\"");
}

TEST_CASE("ExtractTodoKeyword supports default and file #+TODO keywords for Raw nodes",
          "[org][sparse]") {
  const OrgDocument doc = ParseOrg(
      "#+TODO: NEXT(n) WAITING(w) | CANCELLED(c)\n"
      "* TODO Default open\n"
      ":PROPERTIES:\n:ID: t1\n:END:\n"
      "* DONE Default closed\n"
      ":PROPERTIES:\n:ID: t2\n:END:\n"
      "* WAITING Custom wait\n"
      ":PROPERTIES:\n:ID: t3\n:END:\n"
      "* USER TODO list for tomorrow\n"
      ":PROPERTIES:\n:ID: u1\n:END:\n"
      "* Plain heading\n"
      ":PROPERTIES:\n:ID: r1\n:END:\n");

  CHECK(ExtractTodoKeyword(doc, *doc.Find("t1")) == "TODO");
  CHECK(ExtractTodoKeyword(doc, *doc.Find("t2")) == "DONE");
  CHECK(ExtractTodoKeyword(doc, *doc.Find("t3")) == "WAITING");
  CHECK(ExtractTodoKeyword(doc, *doc.Find("u1")).empty());
  CHECK(ExtractTodoKeyword(doc, *doc.Find("r1")).empty());
}

TEST_CASE("EvaluateSparseTree computes matches, smart expansion, and body-folded ancestors",
          "[org][sparse]") {
  const OrgDocument doc = ParseOrg(
      "* USER Root session :demo:\n"
      ":PROPERTIES:\n:ID: root\n:END:\n"
      "long intro paragraph\n"
      "\n"
      "** ASSISTANT Analysis\n"
      ":PROPERTIES:\n:ID: a1\n:STATUS: running\n:END:\n"
      "checking timeout carefully\n"
      "\n"
      "*** TOOL run_cmd\n"
      ":PROPERTIES:\n:ID: tool1\n:TOOL_STATUS: error\n:END:\n"
      "exit code 1\n"
      "\n"
      "** TODO Fix timeout :urgent:\n"
      ":PROPERTIES:\n:ID: todo1\n:END:\n"
      "timeout also mentioned in body\n"
      "\n"
      "** TODO Ignored task :urgent:noexport:\n"
      ":PROPERTIES:\n:ID: todo2\n:END:\n"
      "skip this\n"
      "\n"
      "** Sibling untouched\n"
      ":PROPERTIES:\n:ID: sib\n:END:\n"
      "nothing matching here\n");

  // Direct tags only (no inheritance from :demo: on root).
  const auto demo_res =
      EvaluateSparseTree(doc, ParseSparseQuery(":demo"), doc.root_ids);
  CHECK(demo_res.matched_ids == std::vector<std::string>{"root"});
  CHECK(demo_res.folded_ids.contains("root"));
  CHECK(demo_res.body_folded_ids.empty());

  // Tag AND negated tag.
  const auto urgent_res = EvaluateSparseTree(
      doc, ParseSparseQuery(":urgent -:noexport"), doc.root_ids);
  CHECK(urgent_res.matched_ids == std::vector<std::string>{"todo1"});
  CHECK(urgent_res.body_folded_ids.contains("root"));
  CHECK_FALSE(urgent_res.folded_ids.contains("root"));
  CHECK(urgent_res.folded_ids.contains("a1"));
  CHECK(urgent_res.folded_ids.contains("tool1"));
  CHECK(urgent_res.folded_ids.contains("todo1"));  // Metadata match stays folded.
  CHECK(urgent_res.folded_ids.contains("todo2"));
  CHECK(urgent_res.folded_ids.contains("sib"));

  // Status covers :TOOL_STATUS:, :STATUS:, and TODO keyword.
  const auto err_res =
      EvaluateSparseTree(doc, ParseSparseQuery("s:error"), doc.root_ids);
  CHECK(err_res.matched_ids == std::vector<std::string>{"tool1"});
  CHECK(err_res.body_folded_ids.contains("root"));
  CHECK(err_res.body_folded_ids.contains("a1"));
  CHECK(err_res.folded_ids.contains("tool1"));

  const auto todo_res =
      EvaluateSparseTree(doc, ParseSparseQuery("s:todo"), doc.root_ids);
  CHECK(todo_res.matched_ids == std::vector<std::string>{"todo1", "todo2"});

  const auto role_res =
      EvaluateSparseTree(doc, ParseSparseQuery("r:tool"), doc.root_ids);
  CHECK(role_res.matched_ids == std::vector<std::string>{"tool1"});

  // Smart expansion: a1 matches "timeout" only in body (unfolded, non-matching
  // child tool1 stays folded); todo1 matches in headline and body (stays folded).
  const auto text_res =
      EvaluateSparseTree(doc, ParseSparseQuery("timeout"), doc.root_ids);
  CHECK(text_res.matched_ids == std::vector<std::string>{"a1", "todo1"});
  CHECK(text_res.body_folded_ids.contains("root"));
  CHECK_FALSE(text_res.folded_ids.contains("a1"));
  CHECK_FALSE(text_res.body_folded_ids.contains("a1"));
  CHECK(text_res.folded_ids.contains("tool1"));
  CHECK(text_res.folded_ids.contains("todo1"));
  CHECK(text_res.folded_ids.contains("sib"));

  // Matching ancestor (metadata-only) with matching descendant gets body-folded.
  const auto both_res =
      EvaluateSparseTree(doc, ParseSparseQuery("-r:raw -:demo"), doc.root_ids);
  CHECK(both_res.matched_ids == std::vector<std::string>{"a1", "tool1"});
  CHECK(both_res.body_folded_ids.contains("root"));
  CHECK(both_res.body_folded_ids.contains("a1"));
  CHECK(both_res.folded_ids.contains("tool1"));

  // Scoped evaluation mirrors narrowed subtree.
  const auto scoped_res =
      EvaluateSparseTree(doc, ParseSparseQuery("s:error"), {"a1"});
  CHECK(scoped_res.matched_ids == std::vector<std::string>{"tool1"});
  CHECK_FALSE(scoped_res.body_folded_ids.contains("root"));
  CHECK(scoped_res.body_folded_ids.contains("a1"));
}
