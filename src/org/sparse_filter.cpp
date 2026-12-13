#include "org/sparse_filter.hpp"

#include <cctype>
#include <cstdint>
#include <functional>

namespace orgness::org {

namespace {

bool IsSpaceAscii(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool StartsWithIgnoreCaseAscii(std::string_view sv, std::string_view prefix) {
  return sv.size() >= prefix.size() &&
         EqualsIgnoreCaseAscii(sv.substr(0, prefix.size()), prefix);
}

std::string NormalizeStatusValue(std::string_view raw) {
  std::string folded = FoldCaseUtf8(raw);
  if (folded == "canceled") {
    return "cancelled";
  }
  return folded;
}

std::string_view CanonicalNodeStatus(NodeStatus status) {
  switch (status) {
    case NodeStatus::Running:
      return "running";
    case NodeStatus::AwaitingApproval:
      return "awaiting_approval";
    case NodeStatus::Done:
      return "done";
    case NodeStatus::Cancelled:
      return "cancelled";
    case NodeStatus::Error:
      return "error";
    case NodeStatus::None:
      return {};
  }
  return {};
}

std::string_view RoleFilterLabel(NodeKind kind) {
  if (kind == NodeKind::Raw) {
    return "raw";
  }
  return NodeKindLabel(kind);
}

std::unordered_set<std::string> CollectTodoKeywords(const OrgDocument& doc) {
  std::unordered_set<std::string> keywords = {"TODO", "DONE"};
  for (const auto& [key, val] : doc.file_keywords) {
    if (!EqualsIgnoreCaseAscii(key, "TODO") &&
        !EqualsIgnoreCaseAscii(key, "SEQ_TODO") &&
        !EqualsIgnoreCaseAscii(key, "TYP_TODO")) {
      continue;
    }
    const std::string_view sv(val);
    size_t i = 0;
    while (i < sv.size()) {
      while (i < sv.size() && IsSpaceAscii(sv[i])) {
        ++i;
      }
      const size_t start = i;
      while (i < sv.size() && !IsSpaceAscii(sv[i])) {
        ++i;
      }
      std::string_view tok = sv.substr(start, i - start);
      if (tok.empty() || tok == "|") {
        continue;
      }
      if (const size_t paren = tok.find('('); paren != std::string_view::npos) {
        tok = tok.substr(0, paren);
      }
      if (!tok.empty()) {
        keywords.emplace(tok);
      }
    }
  }
  return keywords;
}

std::string_view ExtractTodoKeywordWithSet(
    const OrgNode& node,
    const std::unordered_set<std::string>& keywords) {
  if (node.kind != NodeKind::Raw || node.title.empty()) {
    return {};
  }
  const std::string_view title(node.title);
  size_t end = 0;
  while (end < title.size() && !IsSpaceAscii(title[end])) {
    ++end;
  }
  const std::string_view first = title.substr(0, end);
  if (!first.empty() && keywords.contains(std::string(first))) {
    return first;
  }
  return {};
}

}  // namespace

std::string FoldCaseUtf8(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    const uint8_t b0 = static_cast<uint8_t>(input[i]);
    if (b0 < 0x80) {
      out.push_back(static_cast<char>(std::tolower(b0)));
      ++i;
      continue;
    }
    if (i + 1 < input.size() && (b0 & 0xE0) == 0xC0) {
      const uint8_t b1 = static_cast<uint8_t>(input[i + 1]);
      const uint32_t cp =
          ((uint32_t(b0) & 0x1F) << 6) | (uint32_t(b1) & 0x3F);
      uint32_t folded = cp;
      if (cp >= 0x0410 && cp <= 0x042F) {  // А..Я -> а..я
        folded = cp + 0x20;
      } else if (cp == 0x0401) {  // Ё -> ё
        folded = 0x0451;
      }
      out.push_back(static_cast<char>(0xC0 | (folded >> 6)));
      out.push_back(static_cast<char>(0x80 | (folded & 0x3F)));
      i += 2;
      continue;
    }
    out.push_back(input[i]);
    ++i;
  }
  return out;
}

std::string_view ExtractTodoKeyword(const OrgDocument& doc,
                                    const OrgNode& node) {
  const auto keywords = CollectTodoKeywords(doc);
  return ExtractTodoKeywordWithSet(node, keywords);
}

SparseQuery ParseSparseQuery(std::string_view input) {
  SparseQuery query;
  size_t i = 0;
  while (i < input.size()) {
    while (i < input.size() && IsSpaceAscii(input[i])) {
      ++i;
    }
    if (i >= input.size()) {
      break;
    }
    bool negated = false;
    if (input[i] == '-') {
      negated = true;
      ++i;
      if (i >= input.size() || IsSpaceAscii(input[i])) {
        continue;
      }
    }
    bool quoted = false;
    std::string raw;
    if (input[i] == '"') {
      quoted = true;
      ++i;
      while (i < input.size() && input[i] != '"') {
        if (input[i] == '\\' && i + 1 < input.size() &&
            (input[i + 1] == '"' || input[i + 1] == '\\')) {
          ++i;
        }
        raw.push_back(input[i++]);
      }
      if (i < input.size() && input[i] == '"') {
        ++i;
      }
    } else {
      while (i < input.size() && !IsSpaceAscii(input[i])) {
        raw.push_back(input[i++]);
      }
    }
    if (raw.empty()) {
      continue;
    }
    if (quoted) {
      query.terms.push_back(
          {FilterTerm::Kind::Text, negated, FoldCaseUtf8(raw)});
      continue;
    }
    const std::string_view sv(raw);
    if (sv.front() == ':') {
      std::string_view tag = sv.substr(1);
      if (!tag.empty() && tag.back() == ':') {
        tag.remove_suffix(1);
      }
      if (!tag.empty()) {
        query.terms.push_back(
            {FilterTerm::Kind::Tag, negated, FoldCaseUtf8(tag)});
      }
    } else if (StartsWithIgnoreCaseAscii(sv, "s:")) {
      const std::string val = NormalizeStatusValue(sv.substr(2));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Status, negated, val});
      }
    } else if (StartsWithIgnoreCaseAscii(sv, "status:")) {
      const std::string val = NormalizeStatusValue(sv.substr(7));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Status, negated, val});
      }
    } else if (StartsWithIgnoreCaseAscii(sv, "r:")) {
      const std::string val = FoldCaseUtf8(sv.substr(2));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Role, negated, val});
      }
    } else if (StartsWithIgnoreCaseAscii(sv, "role:")) {
      const std::string val = FoldCaseUtf8(sv.substr(5));
      if (!val.empty()) {
        query.terms.push_back({FilterTerm::Kind::Role, negated, val});
      }
    } else {
      query.terms.push_back(
          {FilterTerm::Kind::Text, negated, FoldCaseUtf8(sv)});
    }
  }
  return query;
}

SparseTreeResult EvaluateSparseTree(
    const OrgDocument& doc,
    const SparseQuery& query,
    const std::vector<std::string>& scope_root_ids) {
  SparseTreeResult result;
  if (query.Empty()) {
    return result;
  }

  bool has_text_term = false;
  for (const auto& term : query.terms) {
    if (term.kind == FilterTerm::Kind::Text) {
      has_text_term = true;
      break;
    }
  }
  const auto todo_keywords = CollectTodoKeywords(doc);

  auto eval_node = [&](const OrgNode& node) -> std::pair<bool, bool> {
    std::string head_low;
    std::string body_low;
    if (has_text_term) {
      const std::string_view slice = doc.NodeRawSlice(node);
      const size_t nl = slice.find('\n');
      head_low = FoldCaseUtf8(
          nl == std::string_view::npos ? slice : slice.substr(0, nl));
      body_low = FoldCaseUtf8(GetNodeRawBody(doc, node.id));
    }
    bool matched_in_body = false;
    for (const auto& term : query.terms) {
      bool hit = false;
      switch (term.kind) {
        case FilterTerm::Kind::Tag:
          for (const auto& tag : node.tags) {
            if (EqualsIgnoreCaseAscii(tag, term.value)) {
              hit = true;
              break;
            }
          }
          break;
        case FilterTerm::Kind::Status: {
          const std::string_view canonical = CanonicalNodeStatus(node.status);
          if (!canonical.empty() && canonical == term.value) {
            hit = true;
          } else if (const auto tool_st = GetProperty(node, "TOOL_STATUS");
                     tool_st && NormalizeStatusValue(*tool_st) == term.value) {
            hit = true;
          } else if (const auto kw =
                         ExtractTodoKeywordWithSet(node, todo_keywords);
                     !kw.empty() && FoldCaseUtf8(kw) == term.value) {
            hit = true;
          }
          break;
        }
        case FilterTerm::Kind::Role:
          hit = EqualsIgnoreCaseAscii(RoleFilterLabel(node.kind), term.value);
          break;
        case FilterTerm::Kind::Text: {
          const bool in_head = head_low.find(term.value) != std::string::npos;
          const bool in_body = body_low.find(term.value) != std::string::npos;
          hit = in_head || in_body;
          if (!term.negated && !in_head && in_body) {
            matched_in_body = true;
          }
          break;
        }
      }
      const bool pass = term.negated ? !hit : hit;
      if (!pass) {
        return {false, false};
      }
    }
    return {true, matched_in_body};
  };

  std::unordered_set<std::string> visited;
  std::function<bool(const std::string&)> dfs =
      [&](const std::string& id) -> bool {
    if (!visited.insert(id).second) {
      return false;
    }
    const auto* node = doc.Find(id);
    if (!node) {
      return false;
    }
    const auto [matched, matched_in_body] = eval_node(*node);
    if (matched) {
      result.matched_ids.push_back(node->id);
      result.matched_set.insert(node->id);
    }
    bool has_matching_desc = false;
    for (const auto& cid : node->children) {
      if (dfs(cid)) {
        has_matching_desc = true;
      }
    }
    if (!matched && !has_matching_desc) {
      result.folded_ids.insert(node->id);
    } else if (matched && matched_in_body) {
      // Leave section and its own body visible; non-matching children remain
      // collapsed in folded_ids.
    } else if (has_matching_desc) {
      result.body_folded_ids.insert(node->id);
    } else {
      result.folded_ids.insert(node->id);
    }
    return matched || has_matching_desc;
  };

  for (const auto& rid : scope_root_ids) {
    dfs(rid);
  }
  return result;
}

}  // namespace orgness::org
