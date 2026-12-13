#include "org/parser.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <utility>
#include <vector>

namespace orgness::org {

namespace {

std::string_view TrimLeft(std::string_view sv) {
  size_t i = 0;
  while (i < sv.size() && (sv[i] == ' ' || sv[i] == '\t')) {
    ++i;
  }
  return sv.substr(i);
}

std::string_view TrimRight(std::string_view sv) {
  size_t n = sv.size();
  while (n > 0 && (sv[n - 1] == ' ' || sv[n - 1] == '\t')) {
    --n;
  }
  return sv.substr(0, n);
}

std::string_view Trim(std::string_view sv) {
  return TrimRight(TrimLeft(sv));
}

bool StartsWithIgnoreCaseAscii(std::string_view sv, std::string_view prefix) {
  if (sv.size() < prefix.size()) {
    return false;
  }
  return EqualsIgnoreCaseAscii(sv.substr(0, prefix.size()), prefix);
}

struct ParsedHeading {
  int level = 0;
  NodeKind kind = NodeKind::Raw;
  std::string title;
  std::vector<std::string> tags;
};

bool IsValidTagChar(char c) {
  const unsigned char uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) || c == '_' || c == '@' || c == '#' || c == '%';
}

bool TryParseTags(std::string_view& heading_rest,
                  std::vector<std::string>& out_tags) {
  const std::string_view trimmed = TrimRight(heading_rest);
  if (trimmed.size() < 3 || trimmed.back() != ':') {
    return false;
  }
  size_t pos = trimmed.size();
  while (pos > 0 && trimmed[pos - 1] != ' ' && trimmed[pos - 1] != '\t') {
    --pos;
  }
  // Require whitespace separating heading text from tags (or tags alone).
  const std::string_view token = trimmed.substr(pos);
  if (token.size() < 3 || token.front() != ':' || token.back() != ':') {
    return false;
  }
  std::vector<std::string> parsed;
  size_t cur = 1;
  while (cur < token.size()) {
    const size_t next = token.find(':', cur);
    if (next == std::string_view::npos || next == cur) {
      return false;
    }
    const std::string_view tag = token.substr(cur, next - cur);
    for (char c : tag) {
      if (!IsValidTagChar(c)) {
        return false;
      }
    }
    parsed.emplace_back(tag);
    cur = next + 1;
  }
  if (parsed.empty()) {
    return false;
  }
  heading_rest = TrimRight(trimmed.substr(0, pos));
  out_tags = std::move(parsed);
  return true;
}

NodeKind MatchKeyword(std::string_view word) {
  if (word == "SYSTEM") return NodeKind::System;
  if (word == "USER") return NodeKind::User;
  if (word == "ASSISTANT") return NodeKind::Assistant;
  if (word == "STEP") return NodeKind::Step;
  if (word == "TOOL") return NodeKind::Tool;
  if (word == "SUMMARY") return NodeKind::Summary;
  if (word == "MERGE") return NodeKind::Merge;
  return NodeKind::Raw;
}

std::optional<ParsedHeading> TryParseHeading(std::string_view line) {
  size_t stars = 0;
  while (stars < line.size() && line[stars] == '*') {
    ++stars;
  }
  if (stars == 0 || stars >= line.size() || line[stars] != ' ') {
    return std::nullopt;
  }
  ParsedHeading h;
  h.level = static_cast<int>(stars);
  std::string_view rest = TrimLeft(line.substr(stars + 1));
  TryParseTags(rest, h.tags);
  rest = Trim(rest);

  size_t sep = 0;
  while (sep < rest.size() && rest[sep] != ' ' && rest[sep] != '\t') {
    ++sep;
  }
  const NodeKind kind = MatchKeyword(rest.substr(0, sep));
  h.kind = kind;
  if (kind != NodeKind::Raw) {
    h.title = std::string(Trim(rest.substr(sep)));
  } else {
    h.title = std::string(rest);
  }
  return h;
}

bool TryParseDrawerStart(std::string_view line, std::string& out_name) {
  const std::string_view trimmed = Trim(line);
  if (trimmed.size() < 3 || trimmed.front() != ':' || trimmed.back() != ':') {
    return false;
  }
  const std::string_view inner = trimmed.substr(1, trimmed.size() - 2);
  if (EqualsIgnoreCaseAscii(inner, "END")) {
    return false;
  }
  for (char c : inner) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc) && c != '_' && c != '-') {
      return false;
    }
  }
  out_name = std::string(inner);
  return true;
}

bool IsDrawerEnd(std::string_view line) {
  return EqualsIgnoreCaseAscii(Trim(line), ":END:");
}

bool IsPlanningLine(std::string_view line) {
  const std::string_view t = TrimLeft(line);
  return StartsWithIgnoreCaseAscii(t, "SCHEDULED:") ||
         StartsWithIgnoreCaseAscii(t, "DEADLINE:") ||
         StartsWithIgnoreCaseAscii(t, "CLOSED:");
}

bool TryParsePropertyLine(std::string_view line,
                          std::string& key,
                          std::string& value) {
  const std::string_view t = Trim(line);
  if (t.size() < 3 || t.front() != ':') {
    return false;
  }
  const size_t close = t.find(':', 1);
  if (close == std::string_view::npos || close == 1) {
    return false;
  }
  key = std::string(t.substr(1, close - 1));
  value = std::string(Trim(t.substr(close + 1)));
  return true;
}

struct BlockHeader {
  std::string kind;
  std::string params;
};

std::optional<BlockHeader> TryParseBlockBegin(std::string_view line) {
  const std::string_view t = Trim(line);
  constexpr std::string_view kPrefix = "#+begin_";
  if (!StartsWithIgnoreCaseAscii(t, kPrefix)) {
    return std::nullopt;
  }
  const std::string_view rest = t.substr(kPrefix.size());
  size_t sep = 0;
  while (sep < rest.size() && rest[sep] != ' ' && rest[sep] != '\t') {
    ++sep;
  }
  if (sep == 0) {
    return std::nullopt;
  }
  BlockHeader bh;
  bh.kind = std::string(rest.substr(0, sep));
  bh.params = std::string(Trim(rest.substr(sep)));
  return bh;
}

bool IsBlockEnd(std::string_view line, std::string_view block_kind) {
  const std::string_view t = Trim(line);
  constexpr std::string_view kPrefix = "#+end_";
  if (!StartsWithIgnoreCaseAscii(t, kPrefix)) {
    return false;
  }
  return EqualsIgnoreCaseAscii(Trim(t.substr(kPrefix.size())), block_kind);
}

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      out.push_back('\n');
    }
    out += lines[i];
  }
  return out;
}

void AppendTextBlock(std::string& target, const std::string& addition) {
  if (addition.empty()) {
    return;
  }
  if (!target.empty() && target.back() != '\n') {
    target.push_back('\n');
  }
  target += addition;
}

void TrimTrailingBlankLines(std::vector<std::string>& lines) {
  while (!lines.empty() && Trim(lines.back()).empty()) {
    lines.pop_back();
  }
}

void RekeyNode(OrgDocument& doc,
               std::vector<std::string>& stack,
               std::string& current_id,
               const std::string& desired_id,
               size_t heading_line) {
  if (desired_id.empty() || desired_id == current_id) {
    return;
  }
  std::string final_id = desired_id;
  if (doc.nodes.contains(final_id)) {
    final_id += "#line_" + std::to_string(heading_line);
  }
  auto handle = doc.nodes.extract(current_id);
  if (handle.empty()) {
    return;
  }
  const std::string parent_id = handle.mapped().parent_id;
  handle.key() = final_id;
  handle.mapped().id = final_id;
  doc.nodes.insert(std::move(handle));

  auto replace_in = [&](std::vector<std::string>& list) {
    for (auto& item : list) {
      if (item == current_id) {
        item = final_id;
      }
    }
  };
  if (parent_id.empty()) {
    replace_in(doc.root_ids);
  } else if (auto* parent = doc.Find(parent_id)) {
    replace_in(parent->children);
  }
  replace_in(stack);
  current_id = final_id;
}

}  // namespace

std::string UnescapeOrgLine(std::string_view line, bool block_mode) {
  const size_t pos = line.find_first_not_of(" \t");
  if (pos == std::string_view::npos || line[pos] != ',') {
    return std::string(line);
  }
  size_t after_commas = pos;
  while (after_commas < line.size() && line[after_commas] == ',') {
    ++after_commas;
  }
  bool should_strip = false;
  if (block_mode) {
    if (after_commas < line.size() &&
        (line[after_commas] == '*' ||
         (after_commas + 1 < line.size() && line[after_commas] == '#' &&
          line[after_commas + 1] == '+'))) {
      should_strip = true;
    }
  } else {
    size_t after_stars = after_commas;
    while (after_stars < line.size() && line[after_stars] == '*') {
      ++after_stars;
    }
    if (after_stars > after_commas && after_stars < line.size() &&
        line[after_stars] == ' ') {
      should_strip = true;
    }
  }
  if (!should_strip) {
    return std::string(line);
  }
  std::string out;
  out.reserve(line.size() - 1);
  out.append(line.substr(0, pos));
  out.append(line.substr(pos + 1));
  return out;
}

OrgDocument ParseOrg(std::string_view content) {
  OrgDocument doc;
  doc.raw_source.assign(content);

  enum class State {
    Preamble,
    Body,
    Properties,
    ThinkingDrawer,
    ExtraDrawer,
    Block,
  };
  enum class BlockTarget {
    BodyVerbatim,
    ToolArgs,
    ToolResult,
  };

  State state = State::Preamble;
  std::vector<std::string> stack;
  std::string current_id;
  size_t current_heading_line = 0;
  bool allow_properties = false;

  std::vector<std::string> body_lines;
  std::vector<std::string> thinking_lines;
  std::vector<std::string> drawer_lines;
  std::string block_kind;
  std::string block_open_line;
  BlockTarget block_target = BlockTarget::BodyVerbatim;
  std::vector<std::string> block_lines;

  auto flush_open_construct = [&]() {
    auto* node = doc.Find(current_id);
    if (!node) {
      return;
    }
    if (state == State::ThinkingDrawer) {
      AppendTextBlock(node->thinking, JoinLines(thinking_lines));
      thinking_lines.clear();
    } else if (state == State::ExtraDrawer) {
      node->extra_drawers.push_back(JoinLines(drawer_lines));
      drawer_lines.clear();
    } else if (state == State::Block) {
      if (block_target == BlockTarget::ToolArgs) {
        node->tool_args_json = JoinLines(block_lines);
      } else if (block_target == BlockTarget::ToolResult) {
        for (auto& l : block_lines) {
          body_lines.push_back(std::move(l));
        }
      } else {
        body_lines.push_back(block_open_line);
        for (auto& l : block_lines) {
          body_lines.push_back(std::move(l));
        }
      }
      block_lines.clear();
      block_kind.clear();
      block_open_line.clear();
    }
  };

  auto finalize_properties = [&]() {
    auto* node = doc.Find(current_id);
    if (!node) {
      return;
    }
    if (const auto status = GetProperty(*node, "STATUS")) {
      node->status = ParseNodeStatus(*status);
    }
    if (const auto id = GetProperty(*node, "ID")) {
      RekeyNode(doc, stack, current_id, std::string(*id), current_heading_line);
    }
  };

  auto flush_node = [&](size_t end_byte) {
    if (current_id.empty()) {
      return;
    }
    if (state == State::Properties) {
      finalize_properties();
    } else {
      flush_open_construct();
    }
    if (auto* node = doc.Find(current_id)) {
      TrimTrailingBlankLines(body_lines);
      node->body = JoinLines(body_lines);
      node->own_end_byte = std::max(node->own_start_byte, end_byte);
    }
    body_lines.clear();
    current_id.clear();
    allow_properties = false;
  };

  size_t line_start = 0;
  size_t line_no = 0;
  while (line_start <= content.size()) {
    const size_t cur_line_offset = line_start;
    size_t line_end = content.find('\n', line_start);
    const bool at_eof = (line_end == std::string_view::npos);
    if (at_eof) {
      line_end = content.size();
    }
    if (at_eof && line_start == content.size()) {
      break;
    }
    std::string_view line = content.substr(line_start, line_end - line_start);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    ++line_no;
    line_start = at_eof ? content.size() + 1 : line_end + 1;

    if (state == State::Block) {
      if (IsBlockEnd(line, block_kind)) {
        auto* node = doc.Find(current_id);
        if (node) {
          if (block_target == BlockTarget::ToolArgs) {
            node->tool_args_json = JoinLines(block_lines);
          } else if (block_target == BlockTarget::ToolResult) {
            for (auto& l : block_lines) {
              body_lines.push_back(std::move(l));
            }
          } else {
            body_lines.push_back(block_open_line);
            for (auto& l : block_lines) {
              body_lines.push_back(std::move(l));
            }
            body_lines.emplace_back(line);
          }
        }
        block_lines.clear();
        block_kind.clear();
        block_open_line.clear();
        state = State::Body;
      } else {
        block_lines.push_back(UnescapeOrgLine(line, /*block_mode=*/true));
      }
      continue;
    }

    if (state == State::Properties) {
      if (IsDrawerEnd(line)) {
        finalize_properties();
        state = State::Body;
        continue;
      }
      if (TryParseHeading(line).has_value()) {
        // Recover cleanly from an unclosed :PROPERTIES: drawer.
        finalize_properties();
        state = State::Body;
      } else {
        std::string key;
        std::string value;
        if (TryParsePropertyLine(line, key, value)) {
          if (auto* node = doc.Find(current_id)) {
            node->properties.emplace_back(std::move(key), std::move(value));
          }
        }
        continue;
      }
    }

    if (state == State::ThinkingDrawer) {
      if (IsDrawerEnd(line)) {
        if (auto* node = doc.Find(current_id)) {
          AppendTextBlock(node->thinking, JoinLines(thinking_lines));
        }
        thinking_lines.clear();
        state = State::Body;
      } else {
        thinking_lines.push_back(UnescapeOrgLine(line, /*block_mode=*/true));
      }
      continue;
    }

    if (state == State::ExtraDrawer) {
      drawer_lines.emplace_back(line);
      if (IsDrawerEnd(line)) {
        if (auto* node = doc.Find(current_id)) {
          node->extra_drawers.push_back(JoinLines(drawer_lines));
        }
        drawer_lines.clear();
        state = State::Body;
      }
      continue;
    }

    if (auto heading = TryParseHeading(line)) {
      flush_node(cur_line_offset);
      while (!stack.empty()) {
        const auto* top = doc.Find(stack.back());
        if (top && top->level < heading->level) {
          break;
        }
        stack.pop_back();
      }
      OrgNode node;
      node.id = "__line_" + std::to_string(line_no);
      node.level = heading->level;
      node.kind = heading->kind;
      node.title = std::move(heading->title);
      node.tags = std::move(heading->tags);
      node.own_start_byte = cur_line_offset;
      node.own_end_byte = cur_line_offset;
      if (!stack.empty()) {
        node.parent_id = stack.back();
        doc.nodes[node.parent_id].children.push_back(node.id);
      } else {
        doc.root_ids.push_back(node.id);
      }
      current_id = node.id;
      current_heading_line = line_no;
      stack.push_back(current_id);
      doc.nodes.emplace(current_id, std::move(node));
      allow_properties = true;
      state = State::Body;
      continue;
    }

    if (state == State::Preamble) {
      doc.preamble_lines.emplace_back(line);
      if (line.size() > 2 && line[0] == '#' && line[1] == '+') {
        const size_t colon = line.find(':', 2);
        if (colon != std::string_view::npos && colon > 2) {
          const std::string_view key = line.substr(2, colon - 2);
          if (key.find(' ') == std::string_view::npos) {
            doc.file_keywords.emplace_back(
                ToUpperAscii(key), std::string(Trim(line.substr(colon + 1))));
          }
        }
      }
      continue;
    }

    // State::Body
    if (allow_properties && EqualsIgnoreCaseAscii(Trim(line), ":PROPERTIES:")) {
      allow_properties = false;
      state = State::Properties;
      continue;
    }
    if (allow_properties && IsPlanningLine(line)) {
      body_lines.emplace_back(line);
      continue;
    }
    allow_properties = false;

    std::string drawer_name;
    if (TryParseDrawerStart(line, drawer_name)) {
      if (EqualsIgnoreCaseAscii(drawer_name, "THINKING")) {
        thinking_lines.clear();
        state = State::ThinkingDrawer;
      } else {
        drawer_lines.clear();
        drawer_lines.emplace_back(line);
        state = State::ExtraDrawer;
      }
      continue;
    }

    if (auto bh = TryParseBlockBegin(line)) {
      const auto* node = doc.Find(current_id);
      block_kind = std::move(bh->kind);
      block_open_line = std::string(line);
      block_lines.clear();
      block_target = BlockTarget::BodyVerbatim;
      if (node && node->kind == NodeKind::Tool) {
        if (EqualsIgnoreCaseAscii(block_kind, "src") &&
            bh->params.find(":type tool_args") != std::string::npos) {
          block_target = BlockTarget::ToolArgs;
        } else if (EqualsIgnoreCaseAscii(block_kind, "example") &&
                   (bh->params.find(":type tool_result_preview") !=
                        std::string::npos ||
                    bh->params.find(":type tool_result") !=
                        std::string::npos)) {
          block_target = BlockTarget::ToolResult;
        }
      }
      state = State::Block;
      continue;
    }

    const auto* node = doc.Find(current_id);
    if (node && node->kind != NodeKind::Raw) {
      body_lines.push_back(UnescapeOrgLine(line, /*block_mode=*/false));
    } else {
      body_lines.emplace_back(line);
    }
  }

  flush_node(content.size());

  // Resolve initial collapsed state after all children are linked.
  for (auto& [id, node] : doc.nodes) {
    (void)id;
    if (const auto prop = GetProperty(node, "COLLAPSED")) {
      if (EqualsIgnoreCaseAscii(*prop, "t") ||
          EqualsIgnoreCaseAscii(*prop, "true") || *prop == "1") {
        node.collapsed = true;
      } else if (EqualsIgnoreCaseAscii(*prop, "nil") ||
                 EqualsIgnoreCaseAscii(*prop, "false") || *prop == "0") {
        node.collapsed = false;
      }
    } else if (node.kind == NodeKind::Assistant) {
      node.collapsed = std::any_of(
          node.children.begin(), node.children.end(), [&](const auto& cid) {
            const auto* child = doc.Find(cid);
            return child && (child->kind == NodeKind::Step ||
                             child->kind == NodeKind::Tool);
          });
    }
  }

  return doc;
}

ParseFileResult ParseOrgFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {std::nullopt, "cannot open file: " + path.string()};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    return {std::nullopt, "failed reading file: " + path.string()};
  }
  return {ParseOrg(ss.str()), ""};
}

}  // namespace orgness::org
