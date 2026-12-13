#pragma once

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "org/document.hpp"

namespace orgness::org {

struct InnerFoldState {
  std::string node_id;
  int rel_line = 0;
  bool folded = false;
};

struct DocSnapshot {
  OrgDocument doc;
  std::string cursor_node_id;
  int cursor_rel_line = 0;
  int scroll_y = 0;
  int offset_in_vp = 0;
  std::unordered_set<std::string> folded_ids;
  std::unordered_set<std::string> body_folded_ids;
  std::vector<InnerFoldState> inner_folds;
  std::vector<std::string> marked_ids;
  std::string narrow_root_id;
  std::unordered_set<std::string> saved_folded_outside_narrow;
  bool thread_mode = false;
  std::string thread_root_target;
};

class DocHistory {
 public:
  explicit DocHistory(size_t max_entries = 128,
                      size_t max_bytes = 32 * 1024 * 1024)
      : max_entries_(max_entries > 0 ? max_entries : 1),
        max_bytes_(max_bytes) {}

  void PushUndo(DocSnapshot before) {
    redo_.clear();
    redo_bytes_ = 0;
    PushBounded(undo_, undo_bytes_, std::move(before));
  }

  std::optional<DocSnapshot> Undo(DocSnapshot current) {
    if (undo_.empty()) {
      return std::nullopt;
    }
    DocSnapshot prev = std::move(undo_.back());
    undo_bytes_ -= EntryBytes(prev);
    undo_.pop_back();
    PushBounded(redo_, redo_bytes_, std::move(current));
    return prev;
  }

  std::optional<DocSnapshot> Redo(DocSnapshot current) {
    if (redo_.empty()) {
      return std::nullopt;
    }
    DocSnapshot next = std::move(redo_.back());
    redo_bytes_ -= EntryBytes(next);
    redo_.pop_back();
    PushBounded(undo_, undo_bytes_, std::move(current));
    return next;
  }

  bool CanUndo() const { return !undo_.empty(); }
  bool CanRedo() const { return !redo_.empty(); }
  size_t UndoCount() const { return undo_.size(); }
  size_t RedoCount() const { return redo_.size(); }

  void Clear() {
    undo_.clear();
    redo_.clear();
    undo_bytes_ = 0;
    redo_bytes_ = 0;
  }

 private:
  static size_t EntryBytes(const DocSnapshot& s) {
    return s.doc.raw_source.size();
  }

  void PushBounded(std::deque<DocSnapshot>& stack,
                   size_t& total_bytes,
                   DocSnapshot entry) {
    total_bytes += EntryBytes(entry);
    stack.push_back(std::move(entry));
    while (stack.size() > max_entries_ ||
           (stack.size() > 1 && total_bytes > max_bytes_)) {
      total_bytes -= EntryBytes(stack.front());
      stack.pop_front();
    }
  }

  size_t max_entries_;
  size_t max_bytes_;
  std::deque<DocSnapshot> undo_;
  std::deque<DocSnapshot> redo_;
  size_t undo_bytes_ = 0;
  size_t redo_bytes_ = 0;
};

}  // namespace orgness::org
