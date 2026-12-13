#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "org/document.hpp"

namespace orgness::ui {

struct VisibleRow {
  std::string id;
  int depth = 0;
  bool has_children = false;
  bool collapsed = false;
  bool in_active_path = false;
  bool is_direct_merge_source = false;
  bool is_search_match = false;
  int mark_index = 0;  // 1-based; 0 when unmarked.
};

struct ActiveSets {
  std::unordered_set<std::string> ancestors;
  std::unordered_set<std::string> direct_merge_sources;
};

struct VisibleTarget {
  int visible_index = 0;
  bool via_ancestor = false;
};

class TreeState {
 public:
  explicit TreeState(org::OrgDocument& doc);

  void RebuildVisible();

  const std::vector<VisibleRow>& Visible() const { return visible_; }
  int SelectedIndex() const { return selected_index_; }
  std::string SelectedId() const;
  const org::OrgNode* SelectedNode() const;

  int ScrollY() const { return scroll_y_; }
  void SetScrollY(int y, int viewport_rows);
  void EnsureVisible(int viewport_rows);

  bool SelectIndex(int index);
  bool SelectId(std::string_view id);
  bool RevealAndSelect(std::string_view id);
  bool Move(int delta);

  bool CollapseOrParent();
  bool ExpandOrFirstChild();
  bool ToggleFold();
  void GlobalFoldCycle();

  void ToggleMark();
  void ClearMarks();
  const std::vector<std::string>& MarkedIds() const { return marked_ids_; }

  void SetSearch(std::string query);
  void ClearSearch();
  bool NextMatch(int delta);
  const std::string& SearchQuery() const { return search_query_; }
  int MatchCount() const { return static_cast<int>(search_match_ids_.size()); }
  int CurrentMatchOrdinal() const;  // 1-based, or 0 if none / not on a match.

  ActiveSets ComputeActiveSets(std::string_view node_id) const;
  std::vector<std::string> BuildThreadPath(std::string_view node_id) const;
  std::optional<VisibleTarget> FindVisibleTargetRow(
      std::string_view target_id) const;

 private:
  void ExpandAncestors(std::string_view node_id);
  void JumpToMatch(std::string_view node_id);
  void RecomputeSearchMatches();
  void RefreshRowFlags();
  std::string NearestVisibleId(std::string_view id) const;

  org::OrgDocument& doc_;
  std::vector<VisibleRow> visible_;
  std::unordered_map<std::string, int> index_by_id_;
  std::string selected_id_;
  int selected_index_ = 0;
  int scroll_y_ = 0;
  int global_fold_stage_ = 0;
  std::vector<std::string> marked_ids_;
  std::string search_query_;
  std::vector<std::string> search_match_ids_;
};

}  // namespace orgness::ui
