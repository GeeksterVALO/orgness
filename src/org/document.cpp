#include "org/document.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "org/sparse_filter.hpp"
#include "util/babel.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <sstream>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace orgness::org {

namespace {

char ToLowerChar(char c) {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

char ToUpperChar(char c) {
  return static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
}

}  // namespace

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (ToLowerChar(a[i]) != ToLowerChar(b[i])) {
      return false;
    }
  }
  return true;
}

std::string ToUpperAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    out.push_back(ToUpperChar(c));
  }
  return out;
}

const OrgNode* OrgDocument::Find(std::string_view id) const {
  auto it = nodes.find(std::string(id));
  if (it == nodes.end()) {
    return nullptr;
  }
  return &it->second;
}

OrgNode* OrgDocument::Find(std::string_view id) {
  auto it = nodes.find(std::string(id));
  if (it == nodes.end()) {
    return nullptr;
  }
  return &it->second;
}

std::optional<std::string_view> OrgDocument::GetFileKeyword(
    std::string_view key) const {
  for (const auto& [k, v] : file_keywords) {
    if (EqualsIgnoreCaseAscii(k, key)) {
      return std::string_view(v);
    }
  }
  return std::nullopt;
}

std::string_view OrgDocument::NodeRawSlice(const OrgNode& node) const {
  if (node.own_start_byte >= raw_source.size() ||
      node.own_end_byte <= node.own_start_byte) {
    return {};
  }
  size_t end = std::min(node.own_end_byte, raw_source.size());
  while (end > node.own_start_byte) {
    const size_t nl = raw_source.rfind('\n', end - 1);
    const size_t ls =
        (nl == std::string::npos || nl < node.own_start_byte) ? node.own_start_byte
                                                              : nl + 1;
    bool blank = true;
    for (size_t i = ls; i < end; ++i) {
      const char c = raw_source[i];
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
        blank = false;
        break;
      }
    }
    if (!blank) {
      break;
    }
    end = (nl == std::string::npos || nl < node.own_start_byte)
              ? node.own_start_byte
              : nl;
  }
  while (end > node.own_start_byte &&
         (raw_source[end - 1] == '\r' || raw_source[end - 1] == '\n')) {
    --end;
  }
  return std::string_view(raw_source).substr(node.own_start_byte,
                                             end - node.own_start_byte);
}

bool OrgDocument::HasAnyMergeEdges() const {
  for (const auto& [id, node] : nodes) {
    (void)id;
    if (!GetMergeParents(node).empty()) {
      return true;
    }
  }
  return false;
}

std::string_view NodeKindLabel(NodeKind kind) {
  switch (kind) {
    case NodeKind::System:
      return "SYSTEM";
    case NodeKind::User:
      return "USER";
    case NodeKind::Assistant:
      return "ASSISTANT";
    case NodeKind::Step:
      return "STEP";
    case NodeKind::Tool:
      return "TOOL";
    case NodeKind::Merge:
      return "MERGE";
    case NodeKind::Summary:
      return "SUMMARY";
    case NodeKind::Raw:
      return "";
  }
  return "";
}

NodeStatus ParseNodeStatus(std::string_view value) {
  if (EqualsIgnoreCaseAscii(value, "running")) {
    return NodeStatus::Running;
  }
  if (EqualsIgnoreCaseAscii(value, "awaiting_approval") ||
      EqualsIgnoreCaseAscii(value, "waiting")) {
    return NodeStatus::AwaitingApproval;
  }
  if (EqualsIgnoreCaseAscii(value, "done")) {
    return NodeStatus::Done;
  }
  if (EqualsIgnoreCaseAscii(value, "cancelled") ||
      EqualsIgnoreCaseAscii(value, "canceled")) {
    return NodeStatus::Cancelled;
  }
  if (EqualsIgnoreCaseAscii(value, "error")) {
    return NodeStatus::Error;
  }
  return NodeStatus::None;
}

std::string_view NodeStatusLabel(NodeStatus status) {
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
      return "";
  }
  return "";
}

std::optional<std::string_view> GetProperty(const OrgNode& node,
                                            std::string_view key) {
  for (const auto& [k, v] : node.properties) {
    if (EqualsIgnoreCaseAscii(k, key)) {
      return std::string_view(v);
    }
  }
  return std::nullopt;
}

bool HasTag(const OrgNode& node, std::string_view tag) {
  for (const auto& t : node.tags) {
    if (t == tag) {
      return true;
    }
  }
  return false;
}

namespace {

std::string NormalizeHeadingKey(std::string_view sv) {
  std::string collapsed;
  collapsed.reserve(sv.size());
  bool in_ws = true;
  for (char c : sv) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!in_ws) {
        collapsed.push_back(' ');
        in_ws = true;
      }
    } else {
      collapsed.push_back(c);
      in_ws = false;
    }
  }
  if (!collapsed.empty() && collapsed.back() == ' ') {
    collapsed.pop_back();
  }
  return FoldCaseUtf8(collapsed);
}

std::string_view RawHeadingWithoutStarsOrTags(const OrgDocument& doc,
                                              const OrgNode& node) {
  const std::string_view slice = doc.NodeRawSlice(node);
  const size_t nl = slice.find('\n');
  std::string_view line =
      (nl == std::string_view::npos) ? slice : slice.substr(0, nl);
  while (!line.empty() && line.front() == '*') {
    line.remove_prefix(1);
  }
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
    line.remove_prefix(1);
  }
  while (!line.empty() &&
         (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  if (!node.tags.empty() && line.size() >= 3 && line.back() == ':') {
    size_t pos = line.size();
    while (pos > 0 && line[pos - 1] != ' ' && line[pos - 1] != '\t') {
      --pos;
    }
    if (line[pos] == ':') {
      line = line.substr(0, pos);
    }
  }
  return line;
}

std::string_view StrippedHeadingTitle(const OrgDocument& doc,
                                      const OrgNode& node) {
  std::string_view t(node.title);
  while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) {
    t.remove_prefix(1);
  }
  if (const std::string_view kw = ExtractTodoKeyword(doc, node); !kw.empty()) {
    t.remove_prefix(kw.size());
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) {
      t.remove_prefix(1);
    }
  }
  if (t.size() >= 4 && t[0] == '[' && t[1] == '#' &&
      std::isalpha(static_cast<unsigned char>(t[2])) && t[3] == ']' &&
      (t.size() == 4 || t[4] == ' ' || t[4] == '\t')) {
    t.remove_prefix(4);
  }
  return t;
}

}  // namespace

std::string FindHeadingByLinkTarget(const OrgDocument& doc,
                                    std::string_view heading_query) {
  while (!heading_query.empty() && heading_query.front() == '*') {
    heading_query.remove_prefix(1);
  }
  const std::string want = NormalizeHeadingKey(heading_query);
  if (want.empty()) {
    return {};
  }
  std::vector<std::string> order;
  order.reserve(doc.nodes.size());
  std::unordered_set<std::string> visited;
  std::function<void(const std::string&)> dfs = [&](const std::string& id) {
    if (!visited.insert(id).second) {
      return;
    }
    const auto* node = doc.Find(id);
    if (!node) {
      return;
    }
    order.push_back(node->id);
    for (const auto& cid : node->children) {
      dfs(cid);
    }
  };
  for (const auto& rid : doc.root_ids) {
    dfs(rid);
  }
  for (const auto& id : order) {
    if (const auto* node = doc.Find(id);
        node && NormalizeHeadingKey(RawHeadingWithoutStarsOrTags(doc, *node)) ==
                    want) {
      return id;
    }
  }
  for (const auto& id : order) {
    if (const auto* node = doc.Find(id);
        node && NormalizeHeadingKey(StrippedHeadingTitle(doc, *node)) == want) {
      return id;
    }
  }
  return {};
}

std::vector<std::string> GetMergeParents(const OrgNode& node) {
  const auto prop = GetProperty(node, "MERGE_FROM");
  if (!prop.has_value()) {
    return {};
  }
  std::vector<std::string> out;
  size_t i = 0;
  const std::string_view sv = *prop;
  while (i < sv.size()) {
    while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i]))) {
      ++i;
    }
    const size_t start = i;
    while (i < sv.size() && !std::isspace(static_cast<unsigned char>(sv[i]))) {
      ++i;
    }
    if (i > start) {
      out.emplace_back(sv.substr(start, i - start));
    }
  }
  return out;
}

bool IsDialogueNode(const OrgNode& node) {
  return node.kind == NodeKind::User || node.kind == NodeKind::Assistant ||
         node.kind == NodeKind::Merge || node.kind == NodeKind::System ||
         node.kind == NodeKind::Summary;
}

bool StartsNewThread(const OrgNode& node) {
  const auto prop = GetProperty(node, "THREAD");
  if (!prop.has_value()) {
    return false;
  }
  std::string_view sv = *prop;
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1);
  }
  return EqualsIgnoreCaseAscii(sv, "new");
}

bool HasDialogueChild(const OrgDocument& doc, std::string_view parent_id) {
  const OrgNode* parent = doc.Find(parent_id);
  if (!parent) {
    return false;
  }
  for (const auto& cid : parent->children) {
    const OrgNode* child = doc.Find(cid);
    if (child && IsDialogueNode(*child)) {
      return true;
    }
  }
  return false;
}

bool HasFollowingDialogueSibling(const OrgDocument& doc, std::string_view id) {
  const OrgNode* node = doc.Find(id);
  if (!node || node->parent_id.empty()) {
    return false;
  }
  const OrgNode* parent = doc.Find(node->parent_id);
  if (!parent) {
    return false;
  }
  const auto it =
      std::find(parent->children.begin(), parent->children.end(), node->id);
  if (it == parent->children.end()) {
    return false;
  }
  for (auto next = std::next(it); next != parent->children.end(); ++next) {
    const OrgNode* sib = doc.Find(*next);
    if (!sib || !IsDialogueNode(*sib)) {
      continue;
    }
    if (StartsNewThread(*sib)) {
      return false;
    }
    return true;
  }
  return false;
}

std::string ContextParentId(const OrgDocument& doc, std::string_view id) {
  const OrgNode* node = doc.Find(id);
  if (!node || node->parent_id.empty()) {
    return {};
  }
  if (!IsDialogueNode(*node) || StartsNewThread(*node)) {
    return node->parent_id;
  }
  const OrgNode* parent = doc.Find(node->parent_id);
  if (!parent) {
    return {};
  }
  const auto it =
      std::find(parent->children.begin(), parent->children.end(), node->id);
  if (it == parent->children.end() || it == parent->children.begin()) {
    return node->parent_id;
  }
  size_t i = static_cast<size_t>(it - parent->children.begin());
  while (i > 0) {
    --i;
    const OrgNode* sib = doc.Find(parent->children[i]);
    if (!sib || !IsDialogueNode(*sib)) {
      continue;
    }
    const bool skip_running_assistant =
        sib->kind == NodeKind::Assistant && sib->status == NodeStatus::Running;
    const bool skip_peer_assistant =
        node->kind == NodeKind::Assistant && sib->kind == NodeKind::Assistant;
    if (skip_running_assistant || skip_peer_assistant) {
      if (StartsNewThread(*sib)) {
        return node->parent_id;
      }
      continue;
    }
    return sib->id;
  }
  return node->parent_id;
}

namespace {

std::atomic<uint64_t> g_id_seq{1};

std::string EncodeBase36(uint64_t v) {
  static constexpr char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  if (v == 0) return "0";
  std::string out;
  while (v > 0) {
    out.push_back(kDigits[v % 36]);
    v /= 36;
  }
  std::reverse(out.begin(), out.end());
  return out;
}

std::string SanitizeSingleLine(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    if (c == '\r' || c == '\n') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) {
    out.erase(out.begin());
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) {
    out.pop_back();
  }
  return out;
}

std::string FormatHeadlineLine(const OrgNode& node) {
  std::string line(static_cast<size_t>(std::max(1, node.level)), '*');
  line.push_back(' ');
  const std::string_view kind = NodeKindLabel(node.kind);
  if (!kind.empty()) {
    line += kind;
    if (!node.title.empty()) {
      line.push_back(' ');
    }
  }
  line += node.title;
  if (!node.tags.empty()) {
    line += " :";
    for (const auto& t : node.tags) {
      line += t;
      line.push_back(':');
    }
  }
  return line;
}

std::string FormatNewNodeRaw(
    const OrgNode& node,
    const std::vector<std::pair<std::string, std::string>>& props,
    std::string_view body) {
  std::string out = FormatHeadlineLine(node);
  out += "\n:PROPERTIES:\n";
  for (const auto& [k, v] : props) {
    out.push_back(':');
    out += k;
    out += ": ";
    out += v;
    out.push_back('\n');
  }
  out += ":END:";
  if (!body.empty()) {
    out.push_back('\n');
    out.append(body);
  }
  return out;
}

void RebuildRawSourceWithOverrides(
    OrgDocument& doc,
    const std::unordered_map<std::string, std::string>& overrides) {
  std::string next;
  next.reserve(doc.raw_source.size() + 256);

  size_t preamble_count = doc.preamble_lines.size();
  while (preamble_count > 0) {
    const auto& l = doc.preamble_lines[preamble_count - 1];
    if (l.find_first_not_of(" \t\r") != std::string::npos) {
      break;
    }
    --preamble_count;
  }
  for (size_t i = 0; i < preamble_count; ++i) {
    next += doc.preamble_lines[i];
    next.push_back('\n');
  }

  std::vector<std::tuple<std::string, size_t, size_t>> new_spans;
  new_spans.reserve(doc.nodes.size());
  std::unordered_set<std::string> visited;

  std::function<void(const std::string&)> emit = [&](const std::string& id) {
    if (!visited.insert(id).second) {
      return;
    }
    const auto* node = doc.Find(id);
    if (!node) {
      return;
    }
    std::string_view slice;
    auto oit = overrides.find(id);
    if (oit != overrides.end()) {
      slice = oit->second;
    } else {
      slice = doc.NodeRawSlice(*node);
    }
    if (!next.empty()) {
      if (next.back() != '\n') {
        next.push_back('\n');
      }
      next.push_back('\n');
    }
    const size_t start = next.size();
    next.append(slice);
    const size_t end = next.size();
    new_spans.emplace_back(id, start, end);
    for (const auto& cid : node->children) {
      emit(cid);
    }
  };

  for (const auto& rid : doc.root_ids) {
    emit(rid);
  }
  if (!next.empty() && next.back() != '\n') {
    next.push_back('\n');
  }

  doc.raw_source = std::move(next);
  for (const auto& [id, start, end] : new_spans) {
    if (auto* node = doc.Find(id)) {
      node->own_start_byte = start;
      node->own_end_byte = end;
    }
  }
}

std::string ReplaceFirstLine(std::string_view slice,
                             std::string_view new_first_line) {
  const size_t nl = slice.find('\n');
  if (nl == std::string_view::npos) {
    return std::string(new_first_line);
  }
  std::string out(new_first_line);
  out.append(slice.substr(nl));
  return out;
}

std::string ShiftLeadingStars(std::string_view slice, int new_level) {
  size_t stars = 0;
  while (stars < slice.size() && slice[stars] == '*') {
    ++stars;
  }
  std::string out(static_cast<size_t>(std::max(1, new_level)), '*');
  out.append(slice.substr(stars));
  return out;
}

std::vector<std::string>* SiblingVectorFor(OrgDocument& doc,
                                           std::string_view parent_id) {
  if (parent_id.empty()) {
    return &doc.root_ids;
  }
  auto* parent = doc.Find(parent_id);
  return parent ? &parent->children : nullptr;
}

void ShiftSubtreeLevels(
    OrgDocument& doc,
    const std::string& root_id,
    int delta,
    std::unordered_map<std::string, std::string>& overrides,
    std::unordered_set<std::string>& visited) {
  if (!visited.insert(root_id).second) {
    return;
  }
  auto* node = doc.Find(root_id);
  if (!node) {
    return;
  }
  node->level = std::max(1, node->level + delta);
  overrides.emplace(node->id,
                    ShiftLeadingStars(doc.NodeRawSlice(*node), node->level));
  for (const auto& cid : node->children) {
    ShiftSubtreeLevels(doc, cid, delta, overrides, visited);
  }
}

std::string InsertIdProperty(std::string_view slice, std::string_view new_id) {
  const size_t first_nl = slice.find('\n');
  if (first_nl == std::string_view::npos) {
    return std::string(slice) + "\n:PROPERTIES:\n:ID: " + std::string(new_id) +
           "\n:END:";
  }
  size_t after_prefix = first_nl + 1;
  if (const auto leading = FindLeadingPlanningLine(slice)) {
    if (leading->line_end_incl_nl >= slice.size()) {
      return std::string(slice.substr(0, leading->line_end_excl_nl)) +
             "\n:PROPERTIES:\n:ID: " + std::string(new_id) + "\n:END:";
    }
    after_prefix = leading->line_end_incl_nl;
  }
  const size_t line2_end = slice.find('\n', after_prefix);
  std::string_view line2 =
      (line2_end == std::string_view::npos)
          ? slice.substr(after_prefix)
          : slice.substr(after_prefix, line2_end - after_prefix);
  while (!line2.empty() &&
         (line2.front() == ' ' || line2.front() == '\t')) {
    line2.remove_prefix(1);
  }
  while (!line2.empty() &&
         (line2.back() == ' ' || line2.back() == '\t' || line2.back() == '\r')) {
    line2.remove_suffix(1);
  }
  if (EqualsIgnoreCaseAscii(line2, ":PROPERTIES:") &&
      line2_end != std::string_view::npos) {
    std::string out(slice.substr(0, line2_end + 1));
    out += ":ID: ";
    out.append(new_id);
    out.push_back('\n');
    out.append(slice.substr(line2_end + 1));
    return out;
  }
  std::string out(slice.substr(0, after_prefix));
  out += ":PROPERTIES:\n:ID: ";
  out.append(new_id);
  out += "\n:END:\n";
  out.append(slice.substr(after_prefix));
  return out;
}

std::string InsertNodeAt(
    OrgDocument& doc,
    std::string_view parent_id,
    size_t insert_pos,
    int level,
    NodeKind kind,
    std::string_view title,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_props) {
  OrgNode node;
  node.id = GenerateNodeId(doc);
  node.level = std::max(1, level);
  node.kind = kind;
  node.title = SanitizeSingleLine(title);
  node.body = std::string(body);
  node.parent_id = std::string(parent_id);
  node.properties.emplace_back("ID", node.id);
  for (const auto& kv : extra_props) {
    node.properties.push_back(kv);
    if (EqualsIgnoreCaseAscii(kv.first, "STATUS")) {
      node.status = ParseNodeStatus(kv.second);
    }
  }

  const std::string raw = FormatNewNodeRaw(node, node.properties, body);
  const std::string id = node.id;
  doc.nodes.emplace(id, std::move(node));

  if (parent_id.empty()) {
    const size_t pos = std::min(insert_pos, doc.root_ids.size());
    doc.root_ids.insert(doc.root_ids.begin() + static_cast<ptrdiff_t>(pos), id);
  } else if (auto* parent = doc.Find(parent_id)) {
    parent->collapsed = false;
    const size_t pos = std::min(insert_pos, parent->children.size());
    parent->children.insert(
        parent->children.begin() + static_cast<ptrdiff_t>(pos), id);
  }

  RebuildRawSourceWithOverrides(doc, {{id, raw}});
  return id;
}

}  // namespace

std::string GenerateNodeId(const OrgDocument& doc) {
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const std::string ts = EncodeBase36(static_cast<uint64_t>(std::max<int64_t>(0, now_ms)));
  for (;;) {
    const uint64_t seq = g_id_seq.fetch_add(1, std::memory_order_relaxed);
    std::string candidate = "n-" + ts + "-" + EncodeBase36(seq);
    if (!doc.nodes.contains(candidate)) {
      return candidate;
    }
  }
}

void RebuildRawSource(OrgDocument& doc) {
  RebuildRawSourceWithOverrides(doc, {});
}

bool EnsurePersistentId(OrgDocument& doc,
                        std::string_view id,
                        std::string& out_id) {
  auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  if (const auto existing = GetProperty(*node, "ID");
      existing.has_value() && !existing->empty()) {
    out_id = node->id;
    return true;
  }
  const std::string old_id = node->id;
  const std::string new_id = GenerateNodeId(doc);
  const std::string updated_raw = InsertIdProperty(doc.NodeRawSlice(*node), new_id);
  const std::string parent_id = node->parent_id;
  const std::vector<std::string> children = node->children;

  auto handle = doc.nodes.extract(old_id);
  if (handle.empty()) {
    return false;
  }
  handle.key() = new_id;
  handle.mapped().id = new_id;
  handle.mapped().properties.insert(handle.mapped().properties.begin(),
                                    {"ID", new_id});
  doc.nodes.insert(std::move(handle));

  auto& siblings =
      parent_id.empty() ? doc.root_ids : doc.nodes[parent_id].children;
  for (auto& s : siblings) {
    if (s == old_id) {
      s = new_id;
    }
  }
  for (const auto& cid : children) {
    if (auto* child = doc.Find(cid)) {
      child->parent_id = new_id;
    }
  }
  RebuildRawSourceWithOverrides(doc, {{new_id, updated_raw}});
  out_id = new_id;
  return true;
}

std::string AddChildNode(
    OrgDocument& doc,
    std::string_view parent_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_props) {
  if (parent_id.empty()) {
    return InsertNodeAt(doc, {}, doc.root_ids.size(), 1, kind, title, body,
                        extra_props);
  }
  const auto* parent = doc.Find(parent_id);
  if (!parent) {
    return {};
  }
  return InsertNodeAt(doc, parent_id, parent->children.size(), parent->level + 1,
                      kind, title, body, extra_props);
}

std::string AddSiblingNode(
    OrgDocument& doc,
    std::string_view sibling_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_props) {
  const auto* sib = doc.Find(sibling_id);
  if (!sib) {
    return InsertNodeAt(doc, {}, doc.root_ids.size(), 1, kind, title, body,
                        extra_props);
  }
  const std::string parent_id = sib->parent_id;
  const int level = sib->level;
  const auto& list =
      parent_id.empty() ? doc.root_ids : doc.nodes.at(parent_id).children;
  size_t pos = list.size();
  for (size_t i = 0; i < list.size(); ++i) {
    if (list[i] == sibling_id) {
      pos = i + 1;
      break;
    }
  }
  return InsertNodeAt(doc, parent_id, pos, level, kind, title, body,
                      extra_props);
}

std::string AddMergeNode(OrgDocument& doc,
                         const std::vector<std::string>& source_ids,
                         std::string_view title) {
  std::vector<std::string> resolved;
  std::unordered_set<std::string> seen;
  for (const auto& raw_id : source_ids) {
    std::string pid;
    if (EnsurePersistentId(doc, raw_id, pid) && seen.insert(pid).second) {
      resolved.push_back(std::move(pid));
    }
  }
  if (resolved.size() < 2) {
    return {};
  }
  std::string merge_from;
  std::string links_line = "Merged branches:";
  for (size_t i = 0; i < resolved.size(); ++i) {
    if (i > 0) merge_from.push_back(' ');
    merge_from += resolved[i];
    links_line += " [[id:" + resolved[i] + "]]";
  }
  const std::vector<std::pair<std::string, std::string>> props = {
      {"MERGE_FROM", merge_from},
      {"MERGE_MODE", "branch"},
      {"MERGE_INCLUDE_TOOLS", "nil"},
  };
  return InsertNodeAt(doc, {}, doc.root_ids.size(), 1, NodeKind::Merge, title,
                      links_line, props);
}

bool RenameNode(OrgDocument& doc,
                std::string_view id,
                std::string_view new_title) {
  auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  node->title = SanitizeSingleLine(new_title);
  const std::string updated =
      ReplaceFirstLine(doc.NodeRawSlice(*node), FormatHeadlineLine(*node));
  RebuildRawSourceWithOverrides(doc, {{node->id, updated}});
  return true;
}

bool ToggleNodeTag(OrgDocument& doc,
                   std::string_view id,
                   std::string_view tag) {
  auto* node = doc.Find(id);
  if (!node || tag.empty()) {
    return false;
  }
  auto it = std::find(node->tags.begin(), node->tags.end(), tag);
  if (it != node->tags.end()) {
    node->tags.erase(it);
  } else {
    node->tags.emplace_back(tag);
  }
  const std::string updated =
      ReplaceFirstLine(doc.NodeRawSlice(*node), FormatHeadlineLine(*node));
  RebuildRawSourceWithOverrides(doc, {{node->id, updated}});
  return true;
}

bool MoveSubtree(OrgDocument& doc, std::string_view id, int direction) {
  if (direction == 0) {
    return false;
  }
  const auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  auto* siblings = SiblingVectorFor(doc, node->parent_id);
  if (!siblings) {
    return false;
  }
  const auto it = std::find(siblings->begin(), siblings->end(), node->id);
  if (it == siblings->end()) {
    return false;
  }
  const ptrdiff_t idx = it - siblings->begin();
  const ptrdiff_t target = idx + (direction > 0 ? 1 : -1);
  if (target < 0 || target >= static_cast<ptrdiff_t>(siblings->size())) {
    return false;
  }
  std::swap((*siblings)[static_cast<size_t>(idx)],
            (*siblings)[static_cast<size_t>(target)]);
  RebuildRawSource(doc);
  return true;
}

bool PromoteSubtree(OrgDocument& doc, std::string_view id) {
  auto* node = doc.Find(id);
  if (!node || node->level <= 1) {
    return false;
  }
  const std::string node_id = node->id;
  const std::string parent_id = node->parent_id;
  const int new_level = node->level - 1;

  if (!parent_id.empty()) {
    auto* parent = doc.Find(parent_id);
    if (!parent) {
      return false;
    }
    if (new_level <= parent->level) {
      const std::string grand_id = parent->parent_id;
      auto* grand_sibs = SiblingVectorFor(doc, grand_id);
      if (!grand_sibs) {
        return false;
      }
      const auto pit =
          std::find(grand_sibs->begin(), grand_sibs->end(), parent_id);
      if (pit == grand_sibs->end()) {
        return false;
      }
      const auto nit =
          std::find(parent->children.begin(), parent->children.end(), node_id);
      if (nit == parent->children.end()) {
        return false;
      }
      parent->children.erase(nit);
      grand_sibs->insert(pit + 1, node_id);
      node->parent_id = grand_id;
    }
  }

  std::unordered_map<std::string, std::string> overrides;
  std::unordered_set<std::string> visited;
  ShiftSubtreeLevels(doc, node_id, -1, overrides, visited);
  RebuildRawSourceWithOverrides(doc, overrides);
  return true;
}

bool DemoteSubtree(OrgDocument& doc, std::string_view id) {
  auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const std::string node_id = node->id;
  auto* siblings = SiblingVectorFor(doc, node->parent_id);
  if (!siblings) {
    return false;
  }
  const auto it = std::find(siblings->begin(), siblings->end(), node_id);
  if (it == siblings->end() || it == siblings->begin()) {
    return false;
  }
  const std::string prev_id = *(it - 1);
  auto* prev = doc.Find(prev_id);
  if (!prev) {
    return false;
  }
  if (node->level + 1 > prev->level) {
    siblings->erase(it);
    prev->collapsed = false;
    prev->children.push_back(node_id);
    node->parent_id = prev_id;
  }

  std::unordered_map<std::string, std::string> overrides;
  std::unordered_set<std::string> visited;
  ShiftSubtreeLevels(doc, node_id, 1, overrides, visited);
  RebuildRawSourceWithOverrides(doc, overrides);
  return true;
}

namespace {

bool IsPureRawSubtreeImpl(const OrgDocument& doc,
                          std::string_view id,
                          std::unordered_set<std::string>& visited) {
  const auto* node = doc.Find(id);
  if (!node || node->kind != NodeKind::Raw) {
    return false;
  }
  if (!visited.insert(node->id).second) {
    return false;
  }
  for (const auto& cid : node->children) {
    if (!IsPureRawSubtreeImpl(doc, cid, visited)) {
      return false;
    }
  }
  return true;
}

size_t SubtreeNodeCountImpl(const OrgDocument& doc,
                            std::string_view id,
                            std::unordered_set<std::string>& visited) {
  const auto* node = doc.Find(id);
  if (!node || !visited.insert(node->id).second) {
    return 0;
  }
  size_t total = 1;
  for (const auto& cid : node->children) {
    total += SubtreeNodeCountImpl(doc, cid, visited);
  }
  return total;
}

void EraseSubtreeNodes(OrgDocument& doc,
                       const std::string& id,
                       std::unordered_set<std::string>& visited) {
  if (!visited.insert(id).second) {
    return;
  }
  auto it = doc.nodes.find(id);
  if (it == doc.nodes.end()) {
    return;
  }
  const std::vector<std::string> children = std::move(it->second.children);
  doc.nodes.erase(it);
  for (const auto& cid : children) {
    EraseSubtreeNodes(doc, cid, visited);
  }
}

std::string RightmostDescendantId(const OrgDocument& doc,
                                  const std::string& root_id) {
  std::string cur = root_id;
  std::unordered_set<std::string> visited;
  visited.insert(cur);
  while (const auto* node = doc.Find(cur)) {
    if (node->children.empty() || !visited.insert(node->children.back()).second) {
      break;
    }
    cur = node->children.back();
  }
  return cur;
}

std::string TrimTrailingNewlines(std::string_view slice) {
  while (!slice.empty() && slice.back() == '\n') {
    slice.remove_suffix(1);
  }
  return std::string(slice);
}

}  // namespace

bool DeleteSubtree(OrgDocument& doc, std::string_view id) {
  const auto* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const std::string node_id = node->id;
  auto* siblings = SiblingVectorFor(doc, node->parent_id);
  if (!siblings) {
    return false;
  }
  const auto it = std::find(siblings->begin(), siblings->end(), node_id);
  if (it == siblings->end()) {
    return false;
  }
  siblings->erase(it);
  std::unordered_set<std::string> visited;
  EraseSubtreeNodes(doc, node_id, visited);
  RebuildRawSource(doc);
  return true;
}

bool IsPureRawSubtree(const OrgDocument& doc, std::string_view id) {
  std::unordered_set<std::string> visited;
  return IsPureRawSubtreeImpl(doc, id, visited);
}

std::string EditableRegionRoot(const OrgDocument& doc,
                               std::string_view id,
                               std::string_view stop_at_root_id) {
  const auto* start = doc.Find(id);
  if (!start || !IsNodeEditable(start->kind)) {
    return {};
  }
  std::string cur = start->id;
  std::unordered_set<std::string> visited;
  visited.insert(cur);
  while (cur != stop_at_root_id) {
    const auto* node = doc.Find(cur);
    if (!node || node->parent_id.empty() ||
        !visited.insert(node->parent_id).second) {
      break;
    }
    const auto* parent = doc.Find(node->parent_id);
    if (!parent || !IsNodeEditable(parent->kind)) {
      break;
    }
    bool in_leading_raw_prefix = false;
    for (const auto& cid : parent->children) {
      if (!IsPureRawSubtree(doc, cid)) {
        break;
      }
      if (cid == cur) {
        in_leading_raw_prefix = true;
        break;
      }
    }
    if (!in_leading_raw_prefix) {
      break;
    }
    cur = parent->id;
  }
  return cur;
}

size_t LeadingEditableRawChildCount(const OrgDocument& doc,
                                    std::string_view root_id) {
  const auto* root = doc.Find(root_id);
  if (!root || !IsNodeEditable(root->kind)) {
    return 0;
  }
  size_t count = 0;
  for (const auto& cid : root->children) {
    if (!IsPureRawSubtree(doc, cid)) {
      break;
    }
    ++count;
  }
  return count;
}

size_t SubtreeNodeCount(const OrgDocument& doc, std::string_view id) {
  std::unordered_set<std::string> visited;
  return SubtreeNodeCountImpl(doc, id, visited);
}

bool IsNodeEditable(NodeKind kind) {
  switch (kind) {
    case NodeKind::System:
    case NodeKind::User:
    case NodeKind::Merge:
    case NodeKind::Summary:
    case NodeKind::Raw:
      return true;
    case NodeKind::Assistant:
    case NodeKind::Step:
    case NodeKind::Tool:
      return false;
  }
  return false;
}

size_t NodeHeaderEndOffset(std::string_view slice) {
  const size_t first_nl = slice.find('\n');
  if (first_nl == std::string_view::npos) {
    return slice.size();
  }
  auto trim_line = [](std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
      s.remove_prefix(1);
    }
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
      s.remove_suffix(1);
    }
    return s;
  };
  size_t base_end = first_nl;
  size_t pos = first_nl + 1;
  if (const auto leading = FindLeadingPlanningLine(slice)) {
    base_end = leading->line_end_excl_nl;
    if (leading->line_end_incl_nl >= slice.size()) {
      return base_end;
    }
    pos = leading->line_end_incl_nl;
  }
  size_t nl = slice.find('\n', pos);
  const std::string_view line2 =
      trim_line(nl == std::string_view::npos ? slice.substr(pos)
                                             : slice.substr(pos, nl - pos));
  if (!EqualsIgnoreCaseAscii(line2, ":PROPERTIES:") ||
      nl == std::string_view::npos) {
    return base_end;
  }
  pos = nl + 1;
  while (pos <= slice.size()) {
    nl = slice.find('\n', pos);
    const size_t line_end =
        (nl == std::string_view::npos) ? slice.size() : nl;
    if (EqualsIgnoreCaseAscii(trim_line(slice.substr(pos, line_end - pos)),
                              ":END:")) {
      return line_end;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return base_end;
}

std::string EscapeOrgBodyHeadings(std::string_view raw_body,
                                  int max_escape_level) {
  static constexpr std::string_view kBegin = "#+begin_";
  static constexpr std::string_view kEnd = "#+end_";
  std::string out;
  out.reserve(raw_body.size() + 8);
  std::string open_block_kind;
  size_t pos = 0;
  while (pos <= raw_body.size()) {
    const size_t nl = raw_body.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos)
                                ? raw_body.substr(pos)
                                : raw_body.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
      ++i;
    }
    const std::string_view trimmed = line.substr(i);
    if (open_block_kind.empty()) {
      if (trimmed.size() > kBegin.size() &&
          EqualsIgnoreCaseAscii(trimmed.substr(0, kBegin.size()), kBegin)) {
        size_t k_end = kBegin.size();
        while (k_end < trimmed.size() && trimmed[k_end] != ' ' &&
               trimmed[k_end] != '\t') {
          ++k_end;
        }
        open_block_kind = ToUpperAscii(trimmed.substr(kBegin.size(), k_end - kBegin.size()));
      }
    } else if (trimmed.size() >= kEnd.size() + open_block_kind.size() &&
               EqualsIgnoreCaseAscii(trimmed.substr(0, kEnd.size()), kEnd) &&
               EqualsIgnoreCaseAscii(
                   trimmed.substr(kEnd.size(), open_block_kind.size()),
                   open_block_kind)) {
      const size_t after = kEnd.size() + open_block_kind.size();
      if (after == trimmed.size() || trimmed[after] == ' ' ||
          trimmed[after] == '\t') {
        open_block_kind.clear();
      }
    }

    size_t stars = 0;
    if (open_block_kind.empty() && i == 0) {
      while (stars < line.size() && line[stars] == '*') {
        ++stars;
      }
    }
    if (stars > 0 && static_cast<int>(stars) <= max_escape_level &&
        stars < line.size() && line[stars] == ' ') {
      out.push_back(',');
      out.append(line);
    } else {
      out.append(line);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    out.push_back('\n');
    pos = nl + 1;
  }
  return out;
}

bool IsNodeReadOnly(const OrgDocument& doc, std::string_view id) {
  const OrgNode* cur = doc.Find(id);
  std::unordered_set<std::string> seen;
  while (cur && seen.insert(cur->id).second) {
    if (cur->kind != NodeKind::Raw) {
      return !IsNodeEditable(cur->kind);
    }
    cur = cur->parent_id.empty() ? nullptr : doc.Find(cur->parent_id);
  }
  return false;
}

std::string NestOrgBodyHeadings(std::string_view raw_body, int parent_level) {
  static constexpr std::string_view kBegin = "#+begin_";
  static constexpr std::string_view kEnd = "#+end_";
  const int target_min_level = std::max(1, parent_level) + 1;

  auto update_block_state = [](std::string_view trimmed,
                               std::string& open_block_kind) {
    if (open_block_kind.empty()) {
      if (trimmed.size() > kBegin.size() &&
          EqualsIgnoreCaseAscii(trimmed.substr(0, kBegin.size()), kBegin)) {
        size_t k_end = kBegin.size();
        while (k_end < trimmed.size() && trimmed[k_end] != ' ' &&
               trimmed[k_end] != '\t') {
          ++k_end;
        }
        open_block_kind = ToUpperAscii(
            trimmed.substr(kBegin.size(), k_end - kBegin.size()));
      }
    } else if (trimmed.size() >= kEnd.size() + open_block_kind.size() &&
               EqualsIgnoreCaseAscii(trimmed.substr(0, kEnd.size()), kEnd) &&
               EqualsIgnoreCaseAscii(
                   trimmed.substr(kEnd.size(), open_block_kind.size()),
                   open_block_kind)) {
      const size_t after = kEnd.size() + open_block_kind.size();
      if (after == trimmed.size() || trimmed[after] == ' ' ||
          trimmed[after] == '\t') {
        open_block_kind.clear();
      }
    }
  };

  auto is_managed_role = [](std::string_view line, size_t stars) {
    size_t p = stars;
    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
      ++p;
    }
    size_t e = p;
    while (e < line.size() && line[e] != ' ' && line[e] != '\t') {
      ++e;
    }
    const std::string_view tok = line.substr(p, e - p);
    return EqualsIgnoreCaseAscii(tok, "USER") ||
           EqualsIgnoreCaseAscii(tok, "ASSISTANT") ||
           EqualsIgnoreCaseAscii(tok, "SYSTEM") ||
           EqualsIgnoreCaseAscii(tok, "MERGE") ||
           EqualsIgnoreCaseAscii(tok, "STEP") ||
           EqualsIgnoreCaseAscii(tok, "TOOL");
  };

  auto leading_heading_stars = [](std::string_view line) -> size_t {
    size_t stars = 0;
    while (stars < line.size() && line[stars] == '*') {
      ++stars;
    }
    if (stars > 0 && stars < line.size() &&
        (line[stars] == ' ' || line[stars] == '\t')) {
      return stars;
    }
    return 0;
  };

  size_t min_stars = std::numeric_limits<size_t>::max();
  {
    std::string open_block_kind;
    size_t pos = 0;
    while (pos <= raw_body.size()) {
      const size_t nl = raw_body.find('\n', pos);
      std::string_view line = (nl == std::string_view::npos)
                                  ? raw_body.substr(pos)
                                  : raw_body.substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      size_t i = 0;
      while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
      }
      update_block_state(line.substr(i), open_block_kind);
      if (open_block_kind.empty() && i == 0) {
        const size_t stars = leading_heading_stars(line);
        if (stars > 0 && !is_managed_role(line, stars)) {
          min_stars = std::min(min_stars, stars);
        }
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
  }

  const size_t shift =
      (min_stars != std::numeric_limits<size_t>::max() &&
       static_cast<int>(min_stars) < target_min_level)
          ? static_cast<size_t>(target_min_level - static_cast<int>(min_stars))
          : 0;

  std::string out;
  out.reserve(raw_body.size() + 16);
  std::string open_block_kind;
  size_t pos = 0;
  while (pos <= raw_body.size()) {
    const size_t nl = raw_body.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos)
                                ? raw_body.substr(pos)
                                : raw_body.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
      ++i;
    }
    update_block_state(line.substr(i), open_block_kind);
    if (open_block_kind.empty() && i == 0) {
      const size_t stars = leading_heading_stars(line);
      if (stars > 0) {
        if (is_managed_role(line, stars)) {
          out.push_back(',');
          out.append(line);
        } else {
          out.append(stars + shift, '*');
          out.append(line.substr(stars));
        }
      } else {
        out.append(line);
      }
    } else {
      out.append(line);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    out.push_back('\n');
    pos = nl + 1;
  }
  return out;
}

std::string GetTrimmedCwdKeyword(const OrgDocument& doc) {
  const auto raw = doc.GetFileKeyword("CWD");
  if (!raw.has_value()) {
    return {};
  }
  std::string_view sv = *raw;
  while (!sv.empty() &&
         (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() &&
         (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
    sv.remove_suffix(1);
  }
  if (sv.size() >= 2 && ((sv.front() == '"' && sv.back() == '"') ||
                         (sv.front() == '\'' && sv.back() == '\''))) {
    sv.remove_prefix(1);
    sv.remove_suffix(1);
  }
  return std::string(sv);
}

std::filesystem::path ResolveSessionCwd(
    const OrgDocument& doc,
    const std::filesystem::path& session_dir,
    const std::filesystem::path& fallback_cwd) {
  std::string raw = GetTrimmedCwdKeyword(doc);
  std::filesystem::path p;
  if (raw.empty()) {
    p = fallback_cwd.empty() ? session_dir : fallback_cwd;
  } else {
    if (raw == "~" || raw.starts_with("~/")) {
      if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        raw = std::string(home) + raw.substr(1);
      }
    }
    p = std::filesystem::path(raw);
    if (p.is_relative()) {
      const auto& base = session_dir.empty() ? fallback_cwd : session_dir;
      if (!base.empty()) {
        p = base / p;
      }
    }
  }
  if (p.empty()) {
    return p;
  }
  p = p.lexically_normal();
  while (p.has_relative_path() &&
         (p.filename().empty() || p.filename() == ".")) {
    const auto parent = p.parent_path();
    if (parent.empty() || parent == p) {
      break;
    }
    p = parent;
  }
  return p;
}

std::string GetNodeRawBody(const OrgDocument& doc, std::string_view id) {
  const auto* node = doc.Find(id);
  if (!node) {
    return {};
  }
  const std::string_view slice = doc.NodeRawSlice(*node);
  const size_t hdr = NodeHeaderEndOffset(slice);
  if (hdr >= slice.size()) {
    return {};
  }
  size_t start = hdr;
  if (slice[start] == '\n') {
    ++start;
  }
  return std::string(slice.substr(start));
}

std::string GetNodeRawSubtreeBody(const OrgDocument& doc,
                                  std::string_view root_id,
                                  size_t consumed_child_count) {
  const auto* root = doc.Find(root_id);
  if (!root) {
    return {};
  }
  const size_t consumed = std::min(consumed_child_count, root->children.size());
  if (consumed == 0) {
    return GetNodeRawBody(doc, root_id);
  }
  const std::string last_id =
      RightmostDescendantId(doc, root->children[consumed - 1]);
  const auto* last_desc = doc.Find(last_id);
  if (!last_desc || root->own_start_byte > doc.raw_source.size()) {
    return GetNodeRawBody(doc, root_id);
  }
  const size_t last_end = std::min(last_desc->own_end_byte, doc.raw_source.size());
  const std::string_view root_slice = doc.NodeRawSlice(*root);
  const size_t abs_hdr =
      std::min(root->own_start_byte + NodeHeaderEndOffset(root_slice), last_end);
  const size_t body_start =
      (abs_hdr < last_end && doc.raw_source[abs_hdr] == '\n') ? abs_hdr + 1
                                                              : abs_hdr;
  return doc.raw_source.substr(body_start, last_end - body_start);
}

bool SetNodeRawBody(OrgDocument& doc,
                    std::string_view id,
                    std::string_view new_raw_body) {
  return SetNodeRawSubtreeBody(doc, id, 0, new_raw_body);
}

bool SetNodeRawSubtreeBody(OrgDocument& doc,
                           std::string_view root_id,
                           size_t consumed_child_count,
                           std::string_view new_raw_body) {
  auto* node = doc.Find(root_id);
  if (!node || !IsNodeEditable(node->kind)) {
    return false;
  }
  const std::string node_id = node->id;
  const int node_level = node->level;
  const size_t consumed = std::min(consumed_child_count, node->children.size());
  const std::string_view slice = doc.NodeRawSlice(*node);
  const size_t hdr = NodeHeaderEndOffset(slice);
  std::string updated(slice.substr(0, hdr));

  // Erase the consumed leading child subtrees before cloning so explicit
  // non-synthetic :ID: properties inside them can be reused without colliding.
  if (consumed > 0) {
    const std::vector<std::string> to_erase(
        node->children.begin(),
        node->children.begin() + static_cast<ptrdiff_t>(consumed));
    node->children.erase(
        node->children.begin(),
        node->children.begin() + static_cast<ptrdiff_t>(consumed));
    std::unordered_set<std::string> erased;
    for (const auto& cid : to_erase) {
      EraseSubtreeNodes(doc, cid, erased);
    }
  }

  // Allow real nested subheadings (level > node_level) while escaping headings
  // at or above node_level so inline editing stays scoped to this subtree.
  std::string escaped = EscapeOrgBodyHeadings(new_raw_body, node_level);
  while (!escaped.empty() && escaped.back() == '\n') {
    escaped.pop_back();
  }
  if (!escaped.empty()) {
    updated.push_back('\n');
    updated.append(escaped);
  }
  const OrgDocument reparsed = ParseOrg(updated);
  if (reparsed.root_ids.empty()) {
    RebuildRawSourceWithOverrides(doc, {{node_id, updated}});
    return true;
  }
  const std::string& reparsed_root_id = reparsed.root_ids.front();
  const auto* rn0 = reparsed.Find(reparsed_root_id);
  if (!rn0) {
    RebuildRawSourceWithOverrides(doc, {{node_id, updated}});
    return true;
  }

  std::unordered_map<std::string, std::string> overrides;
  overrides.emplace(node_id, TrimTrailingNewlines(reparsed.NodeRawSlice(*rn0)));

  static std::atomic<uint64_t> g_inline_synth_seq{1};
  std::vector<std::string> new_direct_children;
  if (!rn0->children.empty()) {
    std::unordered_set<std::string> visited;
    std::function<std::string(const std::string&, const std::string&)> clone =
        [&](const std::string& src_id,
            const std::string& mapped_parent) -> std::string {
      if (!visited.insert(src_id).second) {
        return {};
      }
      const auto* src = reparsed.Find(src_id);
      if (!src) {
        return {};
      }
      std::string mapped_id = src->id;
      if (mapped_id.starts_with("__line_") || doc.nodes.contains(mapped_id)) {
        do {
          mapped_id = "__node_" +
                      std::to_string(
                          g_inline_synth_seq.fetch_add(1, std::memory_order_relaxed));
        } while (doc.nodes.contains(mapped_id));
      }
      OrgNode copy = *src;
      copy.id = mapped_id;
      copy.parent_id = mapped_parent;
      copy.children.clear();
      copy.collapsed = false;
      copy.own_start_byte = 0;
      copy.own_end_byte = 0;
      doc.nodes.emplace(mapped_id, std::move(copy));
      overrides.emplace(mapped_id,
                        TrimTrailingNewlines(reparsed.NodeRawSlice(*src)));
      std::vector<std::string> kids;
      kids.reserve(src->children.size());
      for (const auto& cid : src->children) {
        std::string mk = clone(cid, mapped_id);
        if (!mk.empty()) {
          kids.push_back(std::move(mk));
        }
      }
      doc.nodes[mapped_id].children = std::move(kids);
      return mapped_id;
    };
    new_direct_children.reserve(rn0->children.size());
    for (const auto& cid : rn0->children) {
      std::string mk = clone(cid, node_id);
      if (!mk.empty()) {
        new_direct_children.push_back(std::move(mk));
      }
    }
  }

  if (auto* target = doc.Find(node_id)) {
    target->body = rn0->body;
    target->thinking = rn0->thinking;
    target->extra_drawers = rn0->extra_drawers;
    if (!new_direct_children.empty()) {
      target->children.insert(target->children.begin(),
                              new_direct_children.begin(),
                              new_direct_children.end());
    }
  }
  RebuildRawSourceWithOverrides(doc, overrides);
  return true;
}

std::string AppendNodeLine(OrgDocument& doc,
                           std::string_view id,
                           std::string_view line,
                           std::string_view fallback_title) {
  const std::string clean = SanitizeSingleLine(line);
  if (clean.empty()) {
    return {};
  }
  auto* node = doc.Find(id);
  if (!node) {
    return AddChildNode(doc, {}, NodeKind::User, fallback_title, clean);
  }
  std::string updated(doc.NodeRawSlice(*node));
  if (!updated.empty() && updated.back() != '\n') {
    updated.push_back('\n');
  }
  updated += clean;
  if (!node->body.empty() && node->body.back() != '\n') {
    node->body.push_back('\n');
  }
  node->body += clean;
  const std::string node_id = node->id;
  RebuildRawSourceWithOverrides(doc, {{node_id, updated}});
  return node_id;
}

namespace {

SaveResult WriteFileAtomicRaw(const std::filesystem::path& path,
                              std::string_view content) {
  std::error_code ec;
  const std::filesystem::path parent = path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return {SaveStatus::Error, "cannot create directory: " + ec.message()};
    }
  }

  const std::filesystem::path tmp =
      path.string() + ".orgness.tmp." + std::to_string(::getpid());
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    return {SaveStatus::Error,
            std::string("open failed: ") + std::strerror(errno)};
  }

  size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      const int err = errno;
      ::close(fd);
      ::unlink(tmp.c_str());
      return {SaveStatus::Error,
              std::string("write failed: ") + std::strerror(err)};
    }
    written += static_cast<size_t>(n);
  }

  if (::fsync(fd) != 0) {
    const int err = errno;
    ::close(fd);
    ::unlink(tmp.c_str());
    return {SaveStatus::Error,
            std::string("fsync failed: ") + std::strerror(err)};
  }
  ::close(fd);

  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    const int err = errno;
    ::unlink(tmp.c_str());
    return {SaveStatus::Error,
            std::string("rename failed: ") + std::strerror(err)};
  }
  return {SaveStatus::Ok, ""};
}

std::string CleanUserPath(std::string_view raw) {
  std::string s = SanitizeSingleLine(raw);
  if (s.size() >= 2 && ((s.front() == '\'' && s.back() == '\'') ||
                        (s.front() == '"' && s.back() == '"'))) {
    s = s.substr(1, s.size() - 2);
  }
  if (s == "~" || s.starts_with("~/")) {
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
      s = std::string(home) + s.substr(1);
    }
  }
  return s;
}

std::string SanitizeFilenamePart(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (char c : name) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (c == '/' || c == '\\' || c == '[' || c == ']' || uc < 0x20 ||
        uc == 0x7F) {
      out.push_back('_');
    } else {
      out.push_back(c);
    }
  }
  while (!out.empty() && out.front() == '.') {
    out.erase(out.begin());
  }
  return out.empty() ? std::string("attachment") : out;
}

std::filesystem::path UniqueArtifactTarget(
    const std::filesystem::path& artifacts_dir,
    const std::filesystem::path& source_path) {
  const std::string stem =
      SanitizeFilenamePart(source_path.stem().string());
  std::string ext = source_path.extension().string();
  for (char& c : ext) {
    if (c == '/' || c == '\\' || c == '[' || c == ']') {
      c = '_';
    }
  }
  std::error_code ec;
  std::filesystem::path candidate = artifacts_dir / (stem + ext);
  for (int suffix = 2; std::filesystem::exists(candidate, ec); ++suffix) {
    candidate = artifacts_dir / (stem + "-" + std::to_string(suffix) + ext);
  }
  return candidate;
}

std::string FormatRelativeArtifactLink(const std::filesystem::path& session_path,
                                       const std::filesystem::path& file_path) {
  const std::string dir_name = ArtifactsDirForSession(session_path).filename().string();
  return "file:" + dir_name + "/" + file_path.filename().string();
}

}  // namespace

std::filesystem::path ArtifactsDirForSession(
    const std::filesystem::path& session_path) {
  std::string stem = session_path.stem().string();
  if (stem.empty()) {
    stem = "session";
  }
  const std::filesystem::path parent = session_path.parent_path();
  return parent.empty() ? std::filesystem::path(stem + ".artifacts")
                        : (parent / (stem + ".artifacts"));
}

AttachResult AttachFileToArtifacts(const std::filesystem::path& session_path,
                                   std::string_view raw_source_path) {
  const std::string cleaned = CleanUserPath(raw_source_path);
  if (cleaned.empty()) {
    return {"", "empty path"};
  }
  const std::filesystem::path src(cleaned);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(src, ec)) {
    return {"", "file not found"};
  }
  const std::filesystem::path dir = ArtifactsDirForSession(session_path);
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return {"", "cannot create artifacts dir"};
  }
  // Reuse the file in place when it already resides directly inside .artifacts/.
  const std::filesystem::path same_slot = dir / src.filename();
  if (std::filesystem::exists(same_slot, ec) &&
      std::filesystem::equivalent(src, same_slot, ec)) {
    return {FormatRelativeArtifactLink(session_path, same_slot), ""};
  }
  const std::filesystem::path dst = UniqueArtifactTarget(dir, src);
  if (!std::filesystem::copy_file(src, dst,
                                  std::filesystem::copy_options::none, ec)) {
    return {"", "copy failed: " + ec.message()};
  }
  return {FormatRelativeArtifactLink(session_path, dst), ""};
}

AttachResult WriteBytesToArtifacts(const std::filesystem::path& session_path,
                                   std::string_view prefix,
                                   std::string_view extension,
                                   std::string_view bytes) {
  if (session_path.empty()) {
    return {"", "no file path for media"};
  }
  const std::filesystem::path dir = ArtifactsDirForSession(session_path);
  const std::time_t now = std::time(nullptr);
  std::tm tm_buf{};
  ::localtime_r(&now, &tm_buf);
  char stamp[32];
  std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm_buf);
  const uint64_t seq = g_id_seq.fetch_add(1, std::memory_order_relaxed);
  std::string filename(prefix.empty() ? "artifact" : prefix);
  filename += "-";
  filename += stamp;
  filename += "-";
  filename += std::to_string(seq);
  if (!extension.empty()) {
    if (extension.front() != '.') {
      filename.push_back('.');
    }
    filename.append(extension);
  }
  const std::filesystem::path dst = UniqueArtifactTarget(dir, filename);
  const SaveResult saved = WriteFileAtomicRaw(dst, bytes);
  if (saved.status != SaveStatus::Ok) {
    return {"", saved.error};
  }
  return {FormatRelativeArtifactLink(session_path, dst), ""};
}

AttachResult WriteClipboardPngToArtifacts(
    const std::filesystem::path& session_path,
    std::string_view png_bytes) {
  static constexpr std::string_view kPngSig("\x89PNG\r\n\x1a\n", 8);
  if (png_bytes.size() < kPngSig.size() || !png_bytes.starts_with(kPngSig)) {
    return {"", "no png in clipboard"};
  }
  return WriteBytesToArtifacts(session_path, "clip", "png", png_bytes);
}

SaveResult WriteFileAtomicSimple(const std::filesystem::path& path,
                                 std::string_view content) {
  return WriteFileAtomicRaw(path, content);
}

SaveResult SaveOrgAtomic(const std::filesystem::path& path,
                         std::string_view content,
                         const std::string& expected_disk_content,
                         bool force) {
  std::error_code ec;
  if (!force && std::filesystem::exists(path, ec)) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return {SaveStatus::Error, "cannot read target before save"};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (ss.str() != expected_disk_content) {
      return {SaveStatus::ExternalConflict, "disk changed"};
    }
  }
  return WriteFileAtomicRaw(path, content);
}

namespace {

bool IsValidPropKey(std::string_view key) {
  if (key.empty()) {
    return false;
  }
  for (unsigned char c : key) {
    if (c <= 0x20 || c == ':' || c == 0x7f) {
      return false;
    }
  }
  return true;
}

void ApplyPropertyUpdates(
    OrgNode& node,
    const std::vector<std::pair<std::string, std::string>>& updates) {
  for (const auto& [raw_k, raw_v] : updates) {
    const std::string key = ToUpperAscii(SanitizeSingleLine(raw_k));
    if (!IsValidPropKey(key)) {
      continue;
    }
    const std::string val = SanitizeSingleLine(raw_v);
    bool updated = false;
    for (auto& [ek, ev] : node.properties) {
      if (EqualsIgnoreCaseAscii(ek, key)) {
        ev = val;
        updated = true;
        break;
      }
    }
    if (!updated) {
      node.properties.emplace_back(key, val);
    }
    if (EqualsIgnoreCaseAscii(key, "STATUS")) {
      node.status = ParseNodeStatus(val);
    } else if (EqualsIgnoreCaseAscii(key, "COLLAPSED")) {
      node.collapsed = EqualsIgnoreCaseAscii(val, "t") || val == "1" ||
                       EqualsIgnoreCaseAscii(val, "true");
    }
  }
}

std::string RebuildNodeHeaderWithProperties(const OrgNode& node,
                                            std::string_view existing_slice) {
  const size_t hdr_end = NodeHeaderEndOffset(existing_slice);
  std::vector<std::pair<std::string, std::string>> props = node.properties;
  bool has_id = false;
  for (const auto& [k, v] : props) {
    (void)v;
    if (EqualsIgnoreCaseAscii(k, "ID")) {
      has_id = true;
      break;
    }
  }
  if (!has_id && !node.id.empty()) {
    props.emplace(props.begin(), "ID", node.id);
  }
  std::string out = FormatHeadlineLine(node);
  if (const auto leading = FindLeadingPlanningLine(existing_slice)) {
    out.push_back('\n');
    out.append(existing_slice.substr(
        leading->line_start, leading->line_end_excl_nl - leading->line_start));
  }
  if (!props.empty()) {
    out += "\n:PROPERTIES:\n";
    for (const auto& [k, v] : props) {
      out.push_back(':');
      out += k;
      if (!v.empty()) {
        out += ": ";
        out += v;
      } else {
        out.push_back(':');
      }
      out.push_back('\n');
    }
    out += ":END:";
  }
  if (hdr_end < existing_slice.size()) {
    if (existing_slice[hdr_end] != '\n') {
      out.push_back('\n');
    }
    out.append(existing_slice.substr(hdr_end));
  }
  return out;
}

std::string FormatManagedNodeFull(const OrgNode& node,
                                  std::string_view thinking,
                                  std::string_view body) {
  std::vector<std::pair<std::string, std::string>> props = node.properties;
  bool has_id = false;
  for (const auto& [k, v] : props) {
    (void)v;
    if (EqualsIgnoreCaseAscii(k, "ID")) {
      has_id = true;
      break;
    }
  }
  if (!has_id && !node.id.empty()) {
    props.emplace(props.begin(), "ID", node.id);
  }
  std::string out = FormatHeadlineLine(node);
  out += "\n:PROPERTIES:\n";
  for (const auto& [k, v] : props) {
    out.push_back(':');
    out += k;
    out += ": ";
    out += v;
    out.push_back('\n');
  }
  out += ":END:";
  if (!thinking.empty()) {
    out += "\n:THINKING:\n";
    std::string esc_t = EscapeOrgBodyHeadings(thinking, node.level);
    while (!esc_t.empty() && esc_t.back() == '\n') {
      esc_t.pop_back();
    }
    out += esc_t;
    out += "\n:END:";
  }
  if (!body.empty()) {
    out.push_back('\n');
    std::string esc_b = (node.kind == NodeKind::Assistant)
                            ? NestOrgBodyHeadings(body, node.level)
                            : EscapeOrgBodyHeadings(body, node.level);
    while (!esc_b.empty() && esc_b.back() == '\n') {
      esc_b.pop_back();
    }
    out += esc_b;
  }
  return out;
}

std::string_view TrimAsciiView(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() &&
         (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
    sv.remove_suffix(1);
  }
  return sv;
}

}  // namespace

std::string GetDocumentPreamble(const OrgDocument& doc) {
  size_t count = doc.preamble_lines.size();
  while (count > 0 &&
         doc.preamble_lines[count - 1].find_first_not_of(" \t\r") ==
             std::string::npos) {
    --count;
  }
  std::string out;
  for (size_t i = 0; i < count; ++i) {
    if (i > 0) {
      out.push_back('\n');
    }
    out += doc.preamble_lines[i];
  }
  return out;
}

void SetDocumentPreamble(OrgDocument& doc, std::string_view new_preamble) {
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos <= new_preamble.size()) {
    const size_t nl = new_preamble.find('\n', pos);
    const bool eof = (nl == std::string_view::npos);
    std::string_view line =
        eof ? new_preamble.substr(pos) : new_preamble.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.emplace_back(line);
    if (eof) {
      break;
    }
    pos = nl + 1;
  }
  while (!lines.empty() &&
         lines.back().find_first_not_of(" \t\r") == std::string::npos) {
    lines.pop_back();
  }

  bool has_heading = false;
  std::vector<std::pair<std::string, std::string>> keywords;
  for (const auto& line : lines) {
    size_t stars = 0;
    while (stars < line.size() && line[stars] == '*') {
      ++stars;
    }
    if (stars > 0 && stars < line.size() && line[stars] == ' ') {
      has_heading = true;
    }
    if (line.size() > 2 && line[0] == '#' && line[1] == '+') {
      const size_t colon = line.find(':', 2);
      if (colon != std::string::npos && colon > 2) {
        const std::string_view key = std::string_view(line).substr(2, colon - 2);
        if (key.find(' ') == std::string_view::npos) {
          keywords.emplace_back(
              ToUpperAscii(key),
              std::string(TrimAsciiView(std::string_view(line).substr(colon + 1))));
        }
      }
    }
  }
  doc.preamble_lines = std::move(lines);
  doc.file_keywords = std::move(keywords);
  RebuildRawSource(doc);
  if (has_heading) {
    doc = ParseOrg(doc.raw_source);
  }
}

bool UpsertFileKeyword(OrgDocument& doc,
                       std::string_view key,
                       std::string_view value) {
  const std::string upper_key = ToUpperAscii(TrimAsciiView(key));
  if (upper_key.empty() || upper_key.find(' ') != std::string::npos) {
    return false;
  }
  const std::string_view val = TrimAsciiView(value);
  std::vector<std::string> lines = doc.preamble_lines;
  while (!lines.empty() &&
         lines.back().find_first_not_of(" \t\r") == std::string::npos) {
    lines.pop_back();
  }
  bool found = false;
  bool changed = false;
  for (auto it = lines.begin(); it != lines.end();) {
    if (it->size() > 2 && (*it)[0] == '#' && (*it)[1] == '+') {
      const size_t colon = it->find(':', 2);
      if (colon != std::string::npos && colon > 2) {
        const std::string_view k = std::string_view(*it).substr(2, colon - 2);
        if (EqualsIgnoreCaseAscii(k, upper_key)) {
          if (val.empty()) {
            it = lines.erase(it);
            changed = true;
            found = true;
            continue;
          }
          const std::string replacement =
              "#+" + upper_key + ": " + std::string(val);
          if (!found) {
            if (*it != replacement) {
              *it = replacement;
              changed = true;
            }
            found = true;
            ++it;
          } else {
            it = lines.erase(it);
            changed = true;
          }
          continue;
        }
      }
    }
    ++it;
  }
  if (!found && !val.empty()) {
    lines.push_back("#+" + upper_key + ": " + std::string(val));
    changed = true;
  }
  if (!changed) {
    return false;
  }
  std::string joined;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      joined.push_back('\n');
    }
    joined += lines[i];
  }
  SetDocumentPreamble(doc, joined);
  return true;
}

size_t RecoverStaleRunningNodes(OrgDocument& doc) {
  std::vector<std::string> stale_ids;
  for (const auto& [id, node] : doc.nodes) {
    if (node.status == NodeStatus::Running ||
        node.status == NodeStatus::AwaitingApproval) {
      stale_ids.push_back(id);
    }
  }
  if (stale_ids.empty()) {
    return 0;
  }
  size_t recovered = 0;
  for (const auto& id : stale_ids) {
    const OrgNode* node = doc.Find(id);
    if (!node) {
      continue;
    }
    const std::string_view title = TrimAsciiView(node->title);
    const bool placeholder_title =
        EqualsIgnoreCaseAscii(title, "THINKING") ||
        EqualsIgnoreCaseAscii(title, "STREAMING") ||
        EqualsIgnoreCaseAscii(title, "WAITING") ||
        EqualsIgnoreCaseAscii(title, "RUNNING");
    if (UpsertNodeProperties(doc, id, {{"STATUS", "cancelled"}})) {
      ++recovered;
    }
    if (placeholder_title) {
      RenameNode(doc, id, "Interrupted");
    }
  }
  return recovered;
}

bool UpsertNodeProperties(
    OrgDocument& doc,
    std::string_view id,
    const std::vector<std::pair<std::string, std::string>>& updates) {
  OrgNode* node = doc.Find(id);
  if (!node || updates.empty()) {
    return false;
  }
  const auto prev_props = node->properties;
  ApplyPropertyUpdates(*node, updates);
  if (node->properties == prev_props) {
    return false;
  }
  const std::string updated_slice =
      RebuildNodeHeaderWithProperties(*node, doc.NodeRawSlice(*node));
  RebuildRawSourceWithOverrides(doc, {{node->id, updated_slice}});
  return true;
}

bool RemoveNodeProperty(OrgDocument& doc,
                        std::string_view id,
                        std::string_view key) {
  OrgNode* node = doc.Find(id);
  const std::string norm = ToUpperAscii(SanitizeSingleLine(key));
  if (!node || norm.empty() || EqualsIgnoreCaseAscii(norm, "ID")) {
    return false;
  }
  const size_t before = node->properties.size();
  node->properties.erase(
      std::remove_if(node->properties.begin(), node->properties.end(),
                     [&](const auto& kv) {
                       return EqualsIgnoreCaseAscii(kv.first, norm);
                     }),
      node->properties.end());
  if (node->properties.size() == before) {
    return false;
  }
  if (EqualsIgnoreCaseAscii(norm, "STATUS")) {
    node->status = NodeStatus::None;
  } else if (EqualsIgnoreCaseAscii(norm, "COLLAPSED")) {
    node->collapsed = false;
  }
  const std::string updated_slice =
      RebuildNodeHeaderWithProperties(*node, doc.NodeRawSlice(*node));
  RebuildRawSourceWithOverrides(doc, {{node->id, updated_slice}});
  return true;
}

bool UpdateAssistantNodeInPlace(
    OrgDocument& doc,
    std::string_view id,
    std::string_view title,
    std::string_view thinking,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& prop_updates,
    size_t& out_old_slice_len,
    std::string& out_formatted,
    std::ptrdiff_t& out_delta) {
  OrgNode* node = doc.Find(id);
  if (!node) {
    return false;
  }
  node->title = SanitizeSingleLine(title);
  node->thinking.assign(thinking);
  node->body.assign(body);
  ApplyPropertyUpdates(*node, prop_updates);

  const std::string_view old_slice = doc.NodeRawSlice(*node);
  const size_t start = node->own_start_byte;
  out_old_slice_len = old_slice.size();
  const size_t old_end = start + out_old_slice_len;
  out_formatted = FormatManagedNodeFull(*node, thinking, body);
  out_delta = static_cast<std::ptrdiff_t>(out_formatted.size()) -
              static_cast<std::ptrdiff_t>(out_old_slice_len);

  if (old_end <= doc.raw_source.size()) {
    doc.raw_source.replace(start, out_old_slice_len, out_formatted);
    if (out_delta != 0) {
      for (auto& [nid, n] : doc.nodes) {
        (void)nid;
        if (n.own_start_byte >= old_end) {
          n.own_start_byte = static_cast<size_t>(
              static_cast<std::ptrdiff_t>(n.own_start_byte) + out_delta);
        }
        if (n.own_end_byte >= old_end) {
          n.own_end_byte = static_cast<size_t>(
              static_cast<std::ptrdiff_t>(n.own_end_byte) + out_delta);
        }
      }
    }
  } else {
    RebuildRawSourceWithOverrides(doc, {{node->id, out_formatted}});
  }
  return true;
}

std::string AddStepNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        std::string_view thinking,
                        std::string_view text) {
  const OrgNode* parent = doc.Find(assistant_id);
  if (!parent) {
    return {};
  }
  const int level = parent->level + 1;
  OrgNode node;
  node.id = GenerateNodeId(doc);
  node.level = level;
  node.kind = NodeKind::Step;
  node.title = std::to_string(step_number);
  node.thinking.assign(thinking);
  node.body.assign(text);
  node.parent_id = parent->id;
  node.properties.emplace_back("ID", node.id);

  const std::string raw = FormatManagedNodeFull(node, thinking, text);
  const std::string id = node.id;
  doc.nodes.emplace(id, std::move(node));
  if (OrgNode* p = doc.Find(assistant_id)) {
    p->collapsed = false;
    p->children.push_back(id);
  }
  RebuildRawSourceWithOverrides(doc, {{id, raw}});
  return id;
}

bool IsToolGroupNode(const OrgNode& node) {
  if (node.kind != NodeKind::Tool) {
    return false;
  }
  const auto flag = GetProperty(node, "TOOL_GROUP");
  return flag.has_value() && EqualsIgnoreCaseAscii(*flag, "t");
}

std::string EnsureToolGroupNode(OrgDocument& doc,
                                std::string_view assistant_id,
                                bool* created_out) {
  if (created_out) {
    *created_out = false;
  }
  const OrgNode* parent = doc.Find(assistant_id);
  if (!parent) {
    return {};
  }
  for (const auto& cid : parent->children) {
    if (const OrgNode* child = doc.Find(cid); child && IsToolGroupNode(*child)) {
      return child->id;
    }
  }
  const std::vector<std::pair<std::string, std::string>> props = {
      {"TOOL_GROUP", "t"},
      {"COLLAPSED", "t"},
  };
  const std::string id =
      AddChildNode(doc, assistant_id, NodeKind::Tool, "tools (0)", {}, props);
  if (OrgNode* created = doc.Find(id)) {
    created->collapsed = true;
    if (created_out) {
      *created_out = true;
    }
  }
  return id;
}

std::string AddToolNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        const ToolNodeRecord& rec) {
  const OrgNode* parent = doc.Find(assistant_id);
  if (!parent) {
    return {};
  }
  std::string title = SanitizeSingleLine(rec.tool_name);
  const std::string sum = SanitizeSingleLine(rec.summary);
  if (!sum.empty()) {
    title.push_back(' ');
    title += sum;
  }
  std::vector<std::pair<std::string, std::string>> props = {
      {"STEP", std::to_string(step_number)},
      {"TOOL_CALL_ID", SanitizeSingleLine(rec.tool_call_id)},
      {"TOOL_NAME", SanitizeSingleLine(rec.tool_name)},
      {"TOOL_STATUS", rec.is_error ? "error" : "ok"},
  };
  if (!rec.artifact_rel_path.empty()) {
    props.emplace_back("ARTIFACT", SanitizeSingleLine(rec.artifact_rel_path));
  }
  if (!rec.checkpoint_id.empty()) {
    props.emplace_back("CHECKPOINT", SanitizeSingleLine(rec.checkpoint_id));
  }
  if (rec.collapsed) {
    props.emplace_back("COLLAPSED", "t");
  }
  std::string body = "#+begin_src json :type tool_args\n";
  std::string esc_args = util::EscapeOrgExampleBody(
      rec.args_json.empty() ? std::string_view("{}") : std::string_view(rec.args_json));
  while (!esc_args.empty() && esc_args.back() == '\n') {
    esc_args.pop_back();
  }
  body += esc_args;
  body += "\n#+end_src\n";
  const std::string res_lang = SanitizeSingleLine(rec.result_lang);
  const std::string_view res_type =
      rec.truncated ? "tool_result_preview" : "tool_result";
  if (!res_lang.empty()) {
    body += "#+begin_src " + res_lang + " :type " + std::string(res_type) + "\n";
  } else {
    body += "#+begin_example :type " + std::string(res_type) + "\n";
  }
  if (!rec.output.empty()) {
    std::string esc_out = util::EscapeOrgExampleBody(rec.output);
    while (!esc_out.empty() && esc_out.back() == '\n') {
      esc_out.pop_back();
    }
    body += esc_out;
    body.push_back('\n');
  }
  body += res_lang.empty() ? "#+end_example" : "#+end_src";
  if (!rec.artifact_rel_path.empty()) {
    body += "\nFull output: [[file:" + SanitizeSingleLine(rec.artifact_rel_path) + "]]";
  }
  const std::string id =
      AddChildNode(doc, assistant_id, NodeKind::Tool, title, body, props);
  if (OrgNode* created = doc.Find(id)) {
    created->tool_args_json = rec.args_json;
    if (rec.collapsed) {
      created->collapsed = true;
    }
  }
  return id;
}

bool ParseToolNodeBlocks(const OrgNode& node, ToolNodeRecord& out) {
  out = {};
  if (const auto v = GetProperty(node, "TOOL_CALL_ID")) out.tool_call_id = *v;
  if (const auto v = GetProperty(node, "TOOL_NAME")) out.tool_name = *v;
  if (const auto v = GetProperty(node, "TOOL_STATUS")) {
    out.is_error = EqualsIgnoreCaseAscii(*v, "error");
  }
  if (const auto v = GetProperty(node, "ARTIFACT")) out.artifact_rel_path = *v;
  out.args_json = node.tool_args_json;

  enum class BlockMode { None, Args, ResultExample, ResultSrc };
  BlockMode mode = BlockMode::None;
  std::string args_buf;
  std::string result_buf;
  bool saw_args = false;
  bool saw_result = false;

  const std::string_view text = node.body;
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t nl = text.find('\n', pos);
    const bool eof = (nl == std::string_view::npos);
    std::string_view line =
        eof ? text.substr(pos) : text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    const std::string_view trimmed = TrimAsciiView(line);
    const std::string upper = ToUpperAscii(trimmed);
    if (mode == BlockMode::None) {
      if (upper.starts_with("#+BEGIN_SRC") &&
          upper.find(":TYPE TOOL_ARGS") != std::string::npos) {
        mode = BlockMode::Args;
        saw_args = true;
        args_buf.clear();
      } else if (upper.starts_with("#+BEGIN_SRC") &&
                 (upper.find(":TYPE TOOL_RESULT_PREVIEW") != std::string::npos ||
                  upper.find(":TYPE TOOL_RESULT") != std::string::npos)) {
        mode = BlockMode::ResultSrc;
        saw_result = true;
        if (upper.find(":TYPE TOOL_RESULT_PREVIEW") != std::string::npos) {
          out.truncated = true;
        }
        std::string_view rest = TrimAsciiView(trimmed.substr(11));
        const size_t sp = rest.find_first_of(" \t");
        if (sp != std::string_view::npos && !rest.starts_with(':')) {
          out.result_lang = std::string(rest.substr(0, sp));
        }
        result_buf.clear();
      } else if (upper.starts_with("#+BEGIN_EXAMPLE") &&
                 upper.find(":TYPE TOOL_RESULT_PREVIEW") != std::string::npos) {
        mode = BlockMode::ResultExample;
        saw_result = true;
        out.truncated = true;
        result_buf.clear();
      } else if (upper.starts_with("#+BEGIN_EXAMPLE") &&
                 upper.find(":TYPE TOOL_RESULT") != std::string::npos) {
        mode = BlockMode::ResultExample;
        saw_result = true;
        result_buf.clear();
      }
    } else if (((mode == BlockMode::Args || mode == BlockMode::ResultSrc) &&
                upper.starts_with("#+END_SRC")) ||
               (mode == BlockMode::ResultExample &&
                upper.starts_with("#+END_EXAMPLE"))) {
      mode = BlockMode::None;
    } else {
      std::string& dst = (mode == BlockMode::Args) ? args_buf : result_buf;
      if (!dst.empty()) {
        dst.push_back('\n');
      }
      dst += UnescapeOrgLine(line, /*block_mode=*/true);
    }
    if (eof) {
      break;
    }
    pos = nl + 1;
  }

  if (saw_args) {
    out.args_json = std::move(args_buf);
  }
  if (out.args_json.empty()) {
    out.args_json = "{}";
  }
  if (saw_result) {
    out.output = std::move(result_buf);
  } else {
    out.output = node.body;
    if (!out.artifact_rel_path.empty()) {
      out.truncated = true;
    }
  }
  return !out.tool_name.empty();
}

namespace {

bool ApplyNodePlanningUpdate(OrgDocument& doc,
                             std::string_view id,
                             const std::optional<std::string>* new_scheduled,
                             const std::optional<std::string>* new_closed,
                             const std::optional<std::string>* new_deadline = nullptr) {
  OrgNode* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const std::string node_id = node->id;
  const std::string_view slice = doc.NodeRawSlice(*node);
  std::string updated;
  if (const auto span = FindNodePlanningLine(slice)) {
    const std::string_view existing_line = slice.substr(
        span->line_start, span->line_end_excl_nl - span->line_start);
    const std::string rewritten =
        RewritePlanningLine(existing_line, new_scheduled, new_closed, new_deadline);
    if (rewritten == existing_line) {
      return false;
    }
    if (rewritten.empty()) {
      size_t cut_start = span->line_start;
      size_t cut_end = span->line_end_incl_nl;
      if (cut_end >= slice.size() && cut_start > 0 &&
          slice[cut_start - 1] == '\n') {
        --cut_start;
      }
      updated.assign(slice.substr(0, cut_start));
      updated.append(slice.substr(cut_end));
    } else {
      updated.assign(slice.substr(0, span->line_start));
      updated.append(rewritten);
      updated.append(slice.substr(span->line_end_excl_nl));
    }
  } else {
    const std::string rewritten =
        RewritePlanningLine({}, new_scheduled, new_closed, new_deadline);
    if (rewritten.empty()) {
      return false;
    }
    const size_t first_nl = slice.find('\n');
    if (first_nl == std::string_view::npos) {
      updated.assign(slice);
      updated.push_back('\n');
      updated.append(rewritten);
    } else {
      updated.assign(slice.substr(0, first_nl + 1));
      updated.append(rewritten);
      updated.push_back('\n');
      updated.append(slice.substr(first_nl + 1));
    }
  }
  const OrgDocument reparsed = ParseOrg(updated);
  if (!reparsed.root_ids.empty()) {
    if (const OrgNode* rn = reparsed.Find(reparsed.root_ids.front())) {
      node->body = rn->body;
    }
  }
  RebuildRawSourceWithOverrides(doc, {{node_id, std::move(updated)}});
  return true;
}

}  // namespace

bool SetNodeScheduled(OrgDocument& doc,
                      std::string_view id,
                      const std::optional<OrgTimestamp>& scheduled) {
  std::optional<std::string> formatted;
  if (scheduled.has_value()) {
    formatted = FormatOrgTimestamp(*scheduled);
  }
  return ApplyNodePlanningUpdate(doc, id, &formatted, nullptr, nullptr);
}

bool SetNodeDeadline(OrgDocument& doc,
                     std::string_view id,
                     const std::optional<OrgTimestamp>& deadline) {
  std::optional<std::string> formatted;
  if (deadline.has_value()) {
    formatted = FormatOrgTimestamp(*deadline);
  }
  return ApplyNodePlanningUpdate(doc, id, nullptr, nullptr, &formatted);
}

bool CycleNodeTodoKeyword(OrgDocument& doc,
                          std::string_view id,
                          std::string* out_new_keyword) {
  const OrgNode* node = doc.Find(id);
  if (!node || IsNodeReadOnly(doc, node->id)) {
    return false;
  }
  std::vector<std::string> seq;
  for (const auto& [k, v] : doc.file_keywords) {
    if (!EqualsIgnoreCaseAscii(k, "TODO") &&
        !EqualsIgnoreCaseAscii(k, "SEQ_TODO") &&
        !EqualsIgnoreCaseAscii(k, "TYP_TODO")) {
      continue;
    }
    size_t pos = 0;
    while (pos < v.size()) {
      while (pos < v.size() && (v[pos] == ' ' || v[pos] == '\t')) {
        ++pos;
      }
      const size_t start = pos;
      while (pos < v.size() && v[pos] != ' ' && v[pos] != '\t') {
        ++pos;
      }
      if (pos <= start) {
        continue;
      }
      std::string_view tok = std::string_view(v).substr(start, pos - start);
      if (tok == "|") {
        continue;
      }
      if (const size_t lp = tok.find('('); lp != std::string_view::npos) {
        tok = tok.substr(0, lp);
      }
      if (!tok.empty() &&
          std::find(seq.begin(), seq.end(), std::string(tok)) == seq.end()) {
        seq.emplace_back(tok);
      }
    }
  }
  if (seq.empty()) {
    seq = {"TODO", "DONE"};
  }

  const std::string_view title = TrimAsciiView(node->title);
  size_t first_end = 0;
  while (first_end < title.size() && title[first_end] != ' ' &&
         title[first_end] != '\t') {
    ++first_end;
  }
  const std::string_view first_tok = title.substr(0, first_end);
  const std::string_view rest = TrimAsciiView(title.substr(first_end));

  size_t match_idx = seq.size();
  for (size_t i = 0; i < seq.size(); ++i) {
    if (EqualsIgnoreCaseAscii(first_tok, seq[i])) {
      match_idx = i;
      break;
    }
  }

  std::string next_kw;
  std::string next_title;
  if (match_idx == seq.size()) {
    next_kw = seq.front();
    next_title = title.empty() ? next_kw : (next_kw + " " + std::string(title));
  } else if (match_idx + 1 < seq.size()) {
    next_kw = seq[match_idx + 1];
    next_title = rest.empty() ? next_kw : (next_kw + " " + std::string(rest));
  } else {
    next_kw.clear();
    next_title = std::string(rest);
  }
  if (out_new_keyword) {
    *out_new_keyword = next_kw;
  }
  return RenameNode(doc, id, next_title);
}

bool SetNodeTodoKeyword(OrgDocument& doc,
                        std::string_view id,
                        std::string_view keyword) {
  const OrgNode* node = doc.Find(id);
  if (!node || IsNodeReadOnly(doc, node->id)) {
    return false;
  }
  std::vector<std::string> seq = {"TODO", "DONE", "NEXT", "WAIT", "WAITING",
                                  "HOLD", "CANCELLED"};
  for (const auto& [k, v] : doc.file_keywords) {
    if (!EqualsIgnoreCaseAscii(k, "TODO") &&
        !EqualsIgnoreCaseAscii(k, "SEQ_TODO") &&
        !EqualsIgnoreCaseAscii(k, "TYP_TODO")) {
      continue;
    }
    size_t pos = 0;
    while (pos < v.size()) {
      while (pos < v.size() && (v[pos] == ' ' || v[pos] == '\t')) ++pos;
      const size_t start = pos;
      while (pos < v.size() && v[pos] != ' ' && v[pos] != '\t') ++pos;
      if (pos <= start) continue;
      std::string_view tok = std::string_view(v).substr(start, pos - start);
      if (tok == "|") continue;
      if (const size_t lp = tok.find('('); lp != std::string_view::npos) {
        tok = tok.substr(0, lp);
      }
      if (!tok.empty() &&
          std::find(seq.begin(), seq.end(), std::string(tok)) == seq.end()) {
        seq.emplace_back(tok);
      }
    }
  }
  const std::string_view title = TrimAsciiView(node->title);
  size_t first_end = 0;
  while (first_end < title.size() && title[first_end] != ' ' &&
         title[first_end] != '\t') {
    ++first_end;
  }
  const std::string_view first_tok = title.substr(0, first_end);
  std::string_view base = title;
  for (const auto& kw : seq) {
    if (EqualsIgnoreCaseAscii(first_tok, kw)) {
      base = TrimAsciiView(title.substr(first_end));
      break;
    }
  }
  const std::string_view clean_kw = TrimAsciiView(keyword);
  std::string next_title;
  if (clean_kw.empty()) {
    next_title = std::string(base);
  } else {
    const std::string up_kw = ToUpperAscii(clean_kw);
    next_title = base.empty() ? up_kw : (up_kw + " " + std::string(base));
  }
  return RenameNode(doc, id, next_title);
}

bool MarkScheduledNodeTriggered(OrgDocument& doc,
                                std::string_view id,
                                std::chrono::system_clock::time_point now,
                                bool& out_was_repeating) {
  out_was_repeating = false;
  const OrgNode* node = doc.Find(id);
  if (!node) {
    return false;
  }
  const NodePlanning plan = ExtractNodePlanning(doc, *node);
  if (!plan.scheduled || !plan.scheduled->active) {
    return false;
  }
  const OrgTimestamp sched = *plan.scheduled;
  const std::string stamp = FormatOrgTimestamp(
      MakeLocalTimestamp(now, /*active=*/false, /*has_time=*/true));
  if (sched.repeater.Valid()) {
    out_was_repeating = true;
    std::optional<std::string> next_str;
    if (const auto next = AdvanceTimestampPast(sched, now)) {
      next_str = FormatOrgTimestamp(*next);
    } else {
      OrgTimestamp inactive = sched;
      inactive.active = false;
      next_str = FormatOrgTimestamp(inactive);
    }
    ApplyNodePlanningUpdate(doc, id, &next_str, nullptr);
    UpsertNodeProperties(doc, id, {{"LAST_RUN", stamp}});
    return true;
  }
  OrgTimestamp inactive = sched;
  inactive.active = false;
  const std::optional<std::string> inactive_str = FormatOrgTimestamp(inactive);
  const std::optional<std::string> closed_str = stamp;
  ApplyNodePlanningUpdate(doc, id, &inactive_str, &closed_str);
  UpsertNodeProperties(doc, id, {{"LAST_RUN", stamp}});
  if (const OrgNode* updated = doc.Find(id)) {
    if (updated->title == "TODO") {
      RenameNode(doc, id, "DONE");
    } else if (updated->title.starts_with("TODO ")) {
      RenameNode(doc, id, "DONE" + updated->title.substr(4));
    }
  }
  return true;
}

size_t SkipOverdueSchedules(OrgDocument& doc,
                            std::chrono::system_clock::time_point now,
                            std::vector<std::string>* log_lines) {
  std::vector<std::string> ids;
  std::unordered_set<std::string> visited;
  std::function<void(const std::string&)> dfs = [&](const std::string& id) {
    if (!visited.insert(id).second) {
      return;
    }
    const OrgNode* n = doc.Find(id);
    if (!n) {
      return;
    }
    if (IsNodeScheduleEligible(doc, *n)) {
      const NodePlanning plan = ExtractNodePlanning(doc, *n);
      if (plan.scheduled && plan.scheduled->active &&
          plan.scheduled->time_point < now) {
        ids.push_back(n->id);
      }
    }
    for (const auto& cid : n->children) {
      dfs(cid);
    }
  };
  for (const auto& rid : doc.root_ids) {
    dfs(rid);
  }
  size_t count = 0;
  for (const auto& id : ids) {
    const OrgNode* n = doc.Find(id);
    if (!n) {
      continue;
    }
    const NodePlanning plan = ExtractNodePlanning(doc, *n);
    if (!plan.scheduled || !plan.scheduled->active ||
        plan.scheduled->time_point >= now) {
      continue;
    }
    const std::string old_raw = plan.scheduled->raw;
    std::optional<std::string> next_str;
    if (plan.scheduled->repeater.Valid()) {
      if (const auto next = AdvanceTimestampPast(*plan.scheduled, now)) {
        next_str = FormatOrgTimestamp(*next);
      }
    }
    if (!next_str.has_value()) {
      OrgTimestamp inactive = *plan.scheduled;
      inactive.active = false;
      next_str = FormatOrgTimestamp(inactive);
    }
    if (ApplyNodePlanningUpdate(doc, id, &next_str, nullptr)) {
      ++count;
      if (log_lines) {
        log_lines->push_back(id + ": " + old_raw + " -> " + *next_str);
      }
    }
  }
  return count;
}

}  // namespace orgness::org
