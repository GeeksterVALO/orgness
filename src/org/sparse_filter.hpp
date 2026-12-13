#pragma once

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "org/document.hpp"

namespace orgness::org {

struct FilterTerm {
  enum class Kind { Text, Tag, Status, Role };
  Kind kind = Kind::Text;
  bool negated = false;
  std::string value;  // Folded to lowercase (ASCII + Cyrillic UTF-8).
};

struct SparseQuery {
  std::vector<FilterTerm> terms;
  bool Empty() const { return terms.empty(); }
};

struct SparseTreeResult {
  std::vector<std::string> matched_ids;  // DFS pre-order within scope.
  std::unordered_set<std::string> matched_set;
  std::unordered_set<std::string> folded_ids;
  std::unordered_set<std::string> body_folded_ids;
};

// Fold ASCII and Cyrillic UTF-8 uppercase codepoints to lowercase without
// depending on the process locale.
std::string FoldCaseUtf8(std::string_view input);

std::string_view ExtractTodoKeyword(const OrgDocument& doc,
                                    const OrgNode& node);

SparseQuery ParseSparseQuery(std::string_view input);

SparseTreeResult EvaluateSparseTree(
    const OrgDocument& doc,
    const SparseQuery& query,
    const std::vector<std::string>& scope_root_ids);

}  // namespace orgness::org
