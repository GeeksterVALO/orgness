#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "org/parser.hpp"
#include "ui/tree_state.hpp"

using namespace orgness::org;
using namespace orgness::ui;

namespace {

OrgDocument MakeSampleDoc() {
  return ParseOrg(
      "* USER Root\n"
      ":PROPERTIES:\n"
      ":ID: r\n"
      ":END:\n"
      "** ASSISTANT Answer\n"
      ":PROPERTIES:\n"
      ":ID: a\n"
      ":COLLAPSED: nil\n"
      ":END:\n"
      "*** TOOL read\n"
      ":PROPERTIES:\n"
      ":ID: t1\n"
      ":END:\n"
      "file contents\n"
      "*** USER Branch A\n"
      ":PROPERTIES:\n"
      ":ID: ba\n"
      ":END:\n"
      "Привет мир\n"
      "*** USER Branch B\n"
      ":PROPERTIES:\n"
      ":ID: bb\n"
      ":THREAD: new\n"
      ":END:\n"
      "Secret token\n"
      "* MERGE Join\n"
      ":PROPERTIES:\n"
      ":ID: m\n"
      ":MERGE_FROM: ba bb\n"
      ":END:\n"
      "* Note :noexport:\n"
      ":PROPERTIES:\n"
      ":ID: note\n"
      ":END:\n");
}

}  // namespace

TEST_CASE("TreeState navigation, folding, and global cycle", "[ui][tree]") {
  OrgDocument doc = MakeSampleDoc();
  TreeState state(doc);

  REQUIRE(state.Visible().size() == 7);
  CHECK(state.SelectedId() == "r");

  CHECK(state.Move(1));
  CHECK(state.SelectedId() == "a");

  // Collapse 'a' hides t1, ba, bb.
  CHECK(state.CollapseOrParent());
  CHECK(state.Visible().size() == 4);
  CHECK(state.SelectedId() == "a");

  // FindVisibleTargetRow maps hidden child 'ba' onto visible ancestor 'a'.
  const auto target = state.FindVisibleTargetRow("ba");
  REQUIRE(target.has_value());
  CHECK(target->via_ancestor);
  CHECK(state.Visible()[target->visible_index].id == "a");

  // Second CollapseOrParent jumps to parent 'r'.
  CHECK(state.CollapseOrParent());
  CHECK(state.SelectedId() == "r");

  // ExpandOrFirstChild moves straight to first child when already expanded.
  CHECK(state.ExpandOrFirstChild());
  CHECK(state.SelectedId() == "a");
  // Then expands 'a'.
  CHECK(state.ExpandOrFirstChild());
  CHECK(state.Visible().size() == 7);

  // Global fold cycle: collapse all -> 2 levels -> expand all.
  state.GlobalFoldCycle();
  CHECK(state.Visible().size() == 3);
  CHECK(state.SelectedId() == "r");

  state.GlobalFoldCycle();
  CHECK(state.Visible().size() == 4);  // r, a, m, note

  state.GlobalFoldCycle();
  CHECK(state.Visible().size() == 7);
}

TEST_CASE("TreeState marks renumber sequentially on toggle", "[ui][tree]") {
  OrgDocument doc = MakeSampleDoc();
  TreeState state(doc);

  REQUIRE(state.SelectId("ba"));
  state.ToggleMark();
  REQUIRE(state.SelectId("bb"));
  state.ToggleMark();
  CHECK(state.MarkedIds() == std::vector<std::string>{"ba", "bb"});

  REQUIRE(state.SelectId("ba"));
  state.ToggleMark();
  CHECK(state.MarkedIds() == std::vector<std::string>{"bb"});
  const auto idx = state.FindVisibleTargetRow("bb")->visible_index;
  CHECK(state.Visible()[idx].mark_index == 1);
}

TEST_CASE("TreeState ComputeActiveSets tracks merges and resists cycles",
          "[ui][tree]") {
  OrgDocument doc = ParseOrg(
      "* MERGE One\n"
      ":PROPERTIES:\n"
      ":ID: m1\n"
      ":MERGE_FROM: m2\n"
      ":END:\n"
      "* MERGE Two\n"
      ":PROPERTIES:\n"
      ":ID: m2\n"
      ":MERGE_FROM: m1\n"
      ":END:\n");
  TreeState state(doc);
  const ActiveSets active = state.ComputeActiveSets("m1");
  CHECK(active.ancestors.contains("m1"));
  CHECK(active.ancestors.contains("m2"));
  CHECK(active.direct_merge_sources.contains("m2"));
}

TEST_CASE("TreeState BuildThreadPath keeps trace tools and skips sibling branches",
          "[ui][tree]") {
  OrgDocument doc = MakeSampleDoc();
  TreeState state(doc);

  CHECK(state.BuildThreadPath("bb") ==
        std::vector<std::string>{"r", "a", "t1", "bb"});
  // Selecting a :noexport: raw node falls back to showing that node alone.
  CHECK(state.BuildThreadPath("note") == std::vector<std::string>{"note"});
}

TEST_CASE("TreeState search folds ASCII and Cyrillic case and expands ancestors",
          "[ui][tree]") {
  OrgDocument doc = MakeSampleDoc();
  doc.Find("a")->collapsed = true;
  TreeState state(doc);
  REQUIRE(state.Visible().size() == 4);

  state.SetSearch("привет");
  CHECK(state.MatchCount() == 1);
  CHECK(state.CurrentMatchOrdinal() == 1);
  CHECK(state.SelectedId() == "ba");
  CHECK_FALSE(doc.Find("a")->collapsed);

  state.SetSearch("branch");
  CHECK(state.MatchCount() == 2);
  CHECK(state.SelectedId() == "ba");
  CHECK(state.NextMatch(1));
  CHECK(state.SelectedId() == "bb");
  CHECK(state.NextMatch(-1));
  CHECK(state.SelectedId() == "ba");

  state.ClearSearch();
  CHECK(state.MatchCount() == 0);
}

TEST_CASE("TreeState follows linear sibling context and respects THREAD new barrier",
          "[ui][tree]") {
  OrgDocument doc = ParseOrg(
      "* Topic\n"
      ":PROPERTIES:\n"
      ":ID: top\n"
      ":END:\n"
      "** USER Q1\n"
      ":PROPERTIES:\n"
      ":ID: q1\n"
      ":END:\n"
      "** ASSISTANT A1\n"
      ":PROPERTIES:\n"
      ":ID: a1\n"
      ":END:\n"
      "*** USER Branch A\n"
      ":PROPERTIES:\n"
      ":ID: ba\n"
      ":END:\n"
      "*** ASSISTANT Reply A\n"
      ":PROPERTIES:\n"
      ":ID: aa\n"
      ":END:\n"
      "*** USER Branch B\n"
      ":PROPERTIES:\n"
      ":ID: bb\n"
      ":THREAD: new\n"
      ":END:\n"
      "*** ASSISTANT Reply B\n"
      ":PROPERTIES:\n"
      ":ID: ab\n"
      ":END:\n"
      "** Note\n"
      ":PROPERTIES:\n"
      ":ID: raw\n"
      ":END:\n"
      "** USER Q2\n"
      ":PROPERTIES:\n"
      ":ID: q2\n"
      ":END:\n");
  TreeState state(doc);
  CHECK(state.BuildThreadPath("q2") ==
        std::vector<std::string>{"q1", "a1", "q2"});
  CHECK(state.BuildThreadPath("aa") ==
        std::vector<std::string>{"q1", "a1", "ba", "aa"});
  CHECK(state.BuildThreadPath("ab") ==
        std::vector<std::string>{"q1", "a1", "bb", "ab"});

  const ActiveSets active_b = state.ComputeActiveSets("ab");
  CHECK(active_b.ancestors.contains("ab"));
  CHECK(active_b.ancestors.contains("bb"));
  CHECK(active_b.ancestors.contains("a1"));
  CHECK(active_b.ancestors.contains("q1"));
  CHECK(active_b.ancestors.contains("top"));
  CHECK_FALSE(active_b.ancestors.contains("ba"));
  CHECK_FALSE(active_b.ancestors.contains("aa"));
  CHECK_FALSE(active_b.ancestors.contains("raw"));
}
