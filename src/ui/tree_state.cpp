#include "ui/tree_state.hpp"
#include "org/sparse_filter.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>

namespace orgness::ui {

namespace {

bool ContainsFolded(std::string_view haystack, const std::string& needle_low) {
  if (needle_low.empty()) {
    return false;
  }
  return org::FoldCaseUtf8(haystack).find(needle_low) != std::string::npos;
}

}  // namespace

TreeState::TreeState(org::OrgDocument& doc) : doc_(doc) {
  RebuildVisible();
}

void TreeState::RebuildVisible() {
  const std::string prev_id = selected_id_;
  visible_.clear();
  index_by_id_.clear();

  std::unordered_set<std::string> visited;
  std::function<void(const std::string&, int)> dfs = [&](const std::string& id,
                                                         int depth) {
    if (!visited.insert(id).second) {
      return;
    }
    const auto* node = doc_.Find(id);
    if (!node) {
      return;
    }
    VisibleRow row;
    row.id = node->id;
    row.depth = depth;
    row.has_children = !node->children.empty();
    row.collapsed = row.has_children && node->collapsed;
    index_by_id_.emplace(row.id, static_cast<int>(visible_.size()));
    visible_.push_back(std::move(row));
    if (!node->collapsed) {
      for (const auto& cid : node->children) {
        dfs(cid, depth + 1);
      }
    }
  };

  for (const auto& rid : doc_.root_ids) {
    dfs(rid, 0);
  }

  if (visible_.empty()) {
    selected_id_.clear();
    selected_index_ = 0;
    scroll_y_ = 0;
    return;
  }

  const std::string target =
      prev_id.empty() ? visible_.front().id : NearestVisibleId(prev_id);
  auto it = index_by_id_.find(target);
  if (it != index_by_id_.end()) {
    selected_index_ = it->second;
  } else {
    selected_index_ =
        std::clamp(selected_index_, 0, static_cast<int>(visible_.size()) - 1);
  }
  selected_id_ = visible_[selected_index_].id;
  RefreshRowFlags();
}

std::string TreeState::NearestVisibleId(std::string_view id) const {
  std::string cur(id);
  std::unordered_set<std::string> seen;
  while (!cur.empty() && seen.insert(cur).second) {
    if (index_by_id_.contains(cur)) {
      return cur;
    }
    const auto* node = doc_.Find(cur);
    if (!node) {
      break;
    }
    cur = node->parent_id;
  }
  return visible_.empty() ? std::string{} : visible_.front().id;
}

void TreeState::RefreshRowFlags() {
  const ActiveSets active = ComputeActiveSets(selected_id_);
  const std::unordered_set<std::string> matches(search_match_ids_.begin(),
                                                search_match_ids_.end());
  std::unordered_map<std::string, int> mark_map;
  for (size_t i = 0; i < marked_ids_.size(); ++i) {
    mark_map.emplace(marked_ids_[i], static_cast<int>(i) + 1);
  }

  for (auto& row : visible_) {
    row.in_active_path = active.ancestors.contains(row.id);
    row.is_direct_merge_source = active.direct_merge_sources.contains(row.id);
    row.is_search_match = matches.contains(row.id);
    auto mit = mark_map.find(row.id);
    row.mark_index = (mit != mark_map.end()) ? mit->second : 0;
  }
}

std::string TreeState::SelectedId() const {
  return selected_id_;
}

const org::OrgNode* TreeState::SelectedNode() const {
  return doc_.Find(selected_id_);
}

void TreeState::SetScrollY(int y, int viewport_rows) {
  const int max_scroll =
      std::max(0, static_cast<int>(visible_.size()) - std::max(1, viewport_rows));
  scroll_y_ = std::clamp(y, 0, max_scroll);
}

void TreeState::EnsureVisible(int viewport_rows) {
  const int rows = std::max(1, viewport_rows);
  if (selected_index_ < scroll_y_) {
    scroll_y_ = selected_index_;
  } else if (selected_index_ >= scroll_y_ + rows) {
    scroll_y_ = selected_index_ - rows + 1;
  }
  SetScrollY(scroll_y_, rows);
}

bool TreeState::SelectIndex(int index) {
  if (visible_.empty()) {
    return false;
  }
  const int clamped =
      std::clamp(index, 0, static_cast<int>(visible_.size()) - 1);
  if (clamped == selected_index_ && selected_id_ == visible_[clamped].id) {
    return false;
  }
  selected_index_ = clamped;
  selected_id_ = visible_[clamped].id;
  RefreshRowFlags();
  return true;
}

bool TreeState::SelectId(std::string_view id) {
  auto it = index_by_id_.find(std::string(id));
  if (it == index_by_id_.end()) {
    return false;
  }
  return SelectIndex(it->second);
}

bool TreeState::RevealAndSelect(std::string_view id) {
  if (!doc_.Find(id)) {
    return false;
  }
  ExpandAncestors(id);
  selected_id_ = std::string(id);
  RebuildVisible();
  return true;
}

bool TreeState::Move(int delta) {
  return SelectIndex(selected_index_ + delta);
}

bool TreeState::CollapseOrParent() {
  auto* node = doc_.Find(selected_id_);
  if (!node) {
    return false;
  }
  if (!node->children.empty() && !node->collapsed) {
    node->collapsed = true;
    RebuildVisible();
    return true;
  }
  if (!node->parent_id.empty()) {
    return SelectId(node->parent_id);
  }
  return false;
}

bool TreeState::ExpandOrFirstChild() {
  auto* node = doc_.Find(selected_id_);
  if (!node || node->children.empty()) {
    return false;
  }
  if (node->collapsed) {
    node->collapsed = false;
    RebuildVisible();
    return true;
  }
  return SelectId(node->children.front());
}

bool TreeState::ToggleFold() {
  auto* node = doc_.Find(selected_id_);
  if (!node || node->children.empty()) {
    return false;
  }
  node->collapsed = !node->collapsed;
  RebuildVisible();
  return true;
}

void TreeState::GlobalFoldCycle() {
  std::unordered_set<std::string> visited;
  std::function<void(const std::string&, int)> apply = [&](const std::string& id,
                                                           int depth) {
    if (!visited.insert(id).second) {
      return;
    }
    auto* node = doc_.Find(id);
    if (!node) {
      return;
    }
    if (!node->children.empty()) {
      if (global_fold_stage_ == 0) {
        node->collapsed = true;
      } else if (global_fold_stage_ == 1) {
        node->collapsed = (depth >= 1);
      } else {
        node->collapsed = false;
      }
    }
    for (const auto& cid : node->children) {
      apply(cid, depth + 1);
    }
  };

  for (const auto& rid : doc_.root_ids) {
    apply(rid, 0);
  }
  global_fold_stage_ = (global_fold_stage_ + 1) % 3;
  RebuildVisible();
}

void TreeState::ToggleMark() {
  if (selected_id_.empty()) {
    return;
  }
  auto it = std::find(marked_ids_.begin(), marked_ids_.end(), selected_id_);
  if (it != marked_ids_.end()) {
    marked_ids_.erase(it);
  } else {
    marked_ids_.push_back(selected_id_);
  }
  RefreshRowFlags();
}

void TreeState::ClearMarks() {
  if (marked_ids_.empty()) {
    return;
  }
  marked_ids_.clear();
  RefreshRowFlags();
}

void TreeState::RecomputeSearchMatches() {
  search_match_ids_.clear();
  if (search_query_.empty()) {
    return;
  }
  const std::string needle = org::FoldCaseUtf8(search_query_);
  std::unordered_set<std::string> visited;
  std::function<void(const std::string&)> dfs = [&](const std::string& id) {
    if (!visited.insert(id).second) {
      return;
    }
    const auto* node = doc_.Find(id);
    if (!node) {
      return;
    }
    if (ContainsFolded(node->title, needle) ||
        ContainsFolded(node->body, needle) ||
        ContainsFolded(node->id, needle)) {
      search_match_ids_.push_back(node->id);
    }
    for (const auto& cid : node->children) {
      dfs(cid);
    }
  };
  for (const auto& rid : doc_.root_ids) {
    dfs(rid);
  }
}

void TreeState::ExpandAncestors(std::string_view node_id) {
  std::string cur(node_id);
  std::unordered_set<std::string> seen;
  while (!cur.empty() && seen.insert(cur).second) {
    auto* node = doc_.Find(cur);
    if (!node) {
      break;
    }
    if (cur != node_id) {
      node->collapsed = false;
    }
    cur = node->parent_id;
  }
}

void TreeState::JumpToMatch(std::string_view node_id) {
  ExpandAncestors(node_id);
  selected_id_ = std::string(node_id);
  RebuildVisible();
}

void TreeState::SetSearch(std::string query) {
  search_query_ = std::move(query);
  RecomputeSearchMatches();
  if (search_match_ids_.empty()) {
    RefreshRowFlags();
    return;
  }
  if (std::find(search_match_ids_.begin(), search_match_ids_.end(),
                selected_id_) != search_match_ids_.end()) {
    RefreshRowFlags();
    return;
  }
  JumpToMatch(search_match_ids_.front());
}

void TreeState::ClearSearch() {
  if (search_query_.empty() && search_match_ids_.empty()) {
    return;
  }
  search_query_.clear();
  search_match_ids_.clear();
  RefreshRowFlags();
}

bool TreeState::NextMatch(int delta) {
  if (search_match_ids_.empty()) {
    return false;
  }
  const int n = static_cast<int>(search_match_ids_.size());
  auto it = std::find(search_match_ids_.begin(), search_match_ids_.end(),
                      selected_id_);
  int idx = 0;
  if (it != search_match_ids_.end()) {
    const int cur = static_cast<int>(it - search_match_ids_.begin());
    idx = ((cur + delta) % n + n) % n;
  } else if (delta < 0) {
    idx = n - 1;
  }
  JumpToMatch(search_match_ids_[idx]);
  return true;
}

int TreeState::CurrentMatchOrdinal() const {
  auto it = std::find(search_match_ids_.begin(), search_match_ids_.end(),
                      selected_id_);
  if (it == search_match_ids_.end()) {
    return 0;
  }
  return static_cast<int>(it - search_match_ids_.begin()) + 1;
}

ActiveSets TreeState::ComputeActiveSets(std::string_view node_id) const {
  ActiveSets out;
  const auto* start = doc_.Find(node_id);
  if (!start) {
    return out;
  }
  for (const auto& mp : org::GetMergeParents(*start)) {
    if (doc_.Find(mp)) {
      out.direct_merge_sources.insert(mp);
    }
  }

  std::function<void(const std::string&)> walk = [&](const std::string& id) {
    if (!out.ancestors.insert(id).second) {
      return;
    }
    const auto* node = doc_.Find(id);
    if (!node) {
      return;
    }
    const std::string ctx_parent = org::ContextParentId(doc_, id);
    if (!ctx_parent.empty()) {
      walk(ctx_parent);
    }
    for (const auto& mp : org::GetMergeParents(*node)) {
      if (doc_.Find(mp)) {
        walk(mp);
      }
    }
  };
  walk(start->id);
  return out;
}

std::vector<std::string> TreeState::BuildThreadPath(
    std::string_view node_id) const {
  const auto* target = doc_.Find(node_id);
  if (!target) {
    return {};
  }
  std::vector<const org::OrgNode*> chain;
  std::unordered_set<std::string> seen;
  const org::OrgNode* cur = target;
  while (cur && seen.insert(cur->id).second) {
    chain.push_back(cur);
    const std::string ctx_parent = org::ContextParentId(doc_, cur->id);
    cur = ctx_parent.empty() ? nullptr : doc_.Find(ctx_parent);
  }
  std::reverse(chain.begin(), chain.end());

  auto is_excluded = [](const org::OrgNode& n) {
    return n.kind == org::NodeKind::Raw || org::HasTag(n, "noexport");
  };

  std::vector<std::string> out;
  for (size_t i = 0; i < chain.size(); ++i) {
    const org::OrgNode* node = chain[i];
    if (is_excluded(*node)) {
      continue;
    }
    out.push_back(node->id);
    if (node->kind == org::NodeKind::Assistant) {
      const org::OrgNode* next_in_chain =
          (i + 1 < chain.size()) ? chain[i + 1] : nullptr;
      const bool target_is_trace_child =
          next_in_chain && (next_in_chain->kind == org::NodeKind::Step ||
                            next_in_chain->kind == org::NodeKind::Tool);
      std::unordered_set<std::string> raw_seen;
      std::function<void(const std::string&)> append_raw =
          [&](const std::string& rid) {
            if (!raw_seen.insert(rid).second) return;
            const auto* rn = doc_.Find(rid);
            if (!rn || org::HasTag(*rn, "noexport")) return;
            out.push_back(rn->id);
            for (const auto& rcid : rn->children) {
              append_raw(rcid);
            }
          };
      for (const auto& cid : node->children) {
        const auto* child = doc_.Find(cid);
        if (!child || org::HasTag(*child, "noexport")) {
          continue;
        }
        if (child->kind == org::NodeKind::Raw &&
            org::IsPureRawSubtree(doc_, cid)) {
          append_raw(cid);
          continue;
        }
        if (child->kind != org::NodeKind::Step &&
            child->kind != org::NodeKind::Tool) {
          continue;
        }
        if (target_is_trace_child && child->id == next_in_chain->id) {
          break;  // next_in_chain will be emitted on the next iteration.
        }
        out.push_back(child->id);
        if (org::IsToolGroupNode(*child)) {
          for (const auto& gcid : child->children) {
            const auto* gc = doc_.Find(gcid);
            if (gc && gc->kind == org::NodeKind::Tool &&
                !org::HasTag(*gc, "noexport")) {
              out.push_back(gc->id);
            }
          }
        }
      }
    } else if (org::IsToolGroupNode(*node)) {
      const org::OrgNode* next_in_chain =
          (i + 1 < chain.size()) ? chain[i + 1] : nullptr;
      for (const auto& gcid : node->children) {
        const auto* gc = doc_.Find(gcid);
        if (!gc || gc->kind != org::NodeKind::Tool ||
            org::HasTag(*gc, "noexport")) {
          continue;
        }
        if (next_in_chain && gc->id == next_in_chain->id) {
          break;
        }
        out.push_back(gc->id);
      }
    }
  }
  if (out.empty()) {
    out.push_back(target->id);
  }
  return out;
}

std::optional<VisibleTarget> TreeState::FindVisibleTargetRow(
    std::string_view target_id) const {
  std::string cur(target_id);
  std::unordered_set<std::string> seen;
  bool via_ancestor = false;
  while (!cur.empty() && seen.insert(cur).second) {
    auto it = index_by_id_.find(cur);
    if (it != index_by_id_.end()) {
      return VisibleTarget{it->second, via_ancestor};
    }
    const auto* node = doc_.Find(cur);
    if (!node) {
      break;
    }
    cur = node->parent_id;
    via_ancestor = true;
  }
  return std::nullopt;
}

}  // namespace orgness::ui
