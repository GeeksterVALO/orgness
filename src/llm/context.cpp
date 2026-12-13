#include "llm/context.hpp"
#include "llm/policy.hpp"
#include "org/schedule.hpp"
#include "util/file_kind.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace orgness::llm {

namespace {

constexpr size_t kMaxImageBytes = 10 * 1024 * 1024;
constexpr size_t kMaxImagesPerMessage = 4;

std::string Base64Encode(std::string_view bytes) {
  static constexpr char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= bytes.size()) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8) |
        static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 2]));
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back(kTab[(v >> 6) & 0x3F]);
    out.push_back(kTab[v & 0x3F]);
    i += 3;
  }
  const size_t rem = bytes.size() - i;
  if (rem == 1) {
    const uint32_t v =
        static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16;
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8);
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back(kTab[(v >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

bool IsSupportedVisionMime(std::string_view mime) {
  return mime == "image/png" || mime == "image/jpeg" || mime == "image/webp" ||
         mime == "image/gif";
}

bool IsExcluded(const org::OrgNode& node) {
  return org::HasTag(node, "noexport");
}

void AppendRawSubtree(const org::OrgDocument& doc,
                      std::string_view id,
                      std::string& out,
                      std::unordered_set<std::string>& visited) {
  if (!visited.insert(std::string(id)).second) {
    return;
  }
  const org::OrgNode* node = doc.Find(id);
  if (!node || node->kind != org::NodeKind::Raw || IsExcluded(*node)) {
    return;
  }
  if (!out.empty()) {
    out += "\n\n";
  }
  out.append(static_cast<size_t>(std::max(1, node->level)), '*');
  if (!node->title.empty()) {
    out.push_back(' ');
    out += node->title;
  }
  if (!node->body.empty()) {
    out.push_back('\n');
    out += node->body;
  }
  for (const auto& cid : node->children) {
    AppendRawSubtree(doc, cid, out, visited);
  }
}

bool TitleDuplicatesBodyLead(std::string_view title, std::string_view body) {
  if (title.empty() || body.empty()) {
    return false;
  }
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    std::string_view line = body.substr(pos, end - pos);
    while (!line.empty() &&
           (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
      line.remove_prefix(1);
    }
    while (!line.empty() &&
           (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.remove_suffix(1);
    }
    if (!line.empty()) {
      constexpr std::string_view kEllipsis = "\xE2\x80\xA6";
      if (title.ends_with(kEllipsis)) {
        const std::string_view prefix =
            title.substr(0, title.size() - kEllipsis.size());
        return !prefix.empty() && line.starts_with(prefix);
      }
      return line == title;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return false;
}

std::string_view StripLeadingPlanningLines(std::string_view body) {
  size_t pos = 0;
  bool stripped = false;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    std::string_view line = body.substr(pos, end - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (!org::IsPlanningLineText(line)) {
      break;
    }
    stripped = true;
    pos = (nl == std::string_view::npos) ? body.size() : (nl + 1);
  }
  if (stripped) {
    while (pos < body.size() && (body[pos] == '\n' || body[pos] == '\r')) {
      ++pos;
    }
  }
  return body.substr(pos);
}

std::string RenderNodeWithRawChildren(const org::OrgDocument& doc,
                                      const org::OrgNode& node) {
  const std::string_view clean_body = StripLeadingPlanningLines(node.body);
  std::string out =
      TitleDuplicatesBodyLead(node.title, clean_body) ? std::string{} : node.title;
  if (!clean_body.empty()) {
    if (!out.empty()) {
      out.push_back('\n');
    }
    out.append(clean_body);
  }
  std::unordered_set<std::string> visited;
  visited.insert(node.id);
  for (const auto& cid : node.children) {
    const org::OrgNode* child = doc.Find(cid);
    if (child && child->kind == org::NodeKind::Raw && !IsExcluded(*child) &&
        org::IsPureRawSubtree(doc, cid)) {
      AppendRawSubtree(doc, cid, out, visited);
    }
  }
  return out;
}

std::string RenderAssistantBodyWithRawChildren(const org::OrgDocument& doc,
                                               const org::OrgNode& node) {
  std::string out = node.body;
  std::unordered_set<std::string> visited;
  visited.insert(node.id);
  for (const auto& cid : node.children) {
    const org::OrgNode* child = doc.Find(cid);
    if (child && child->kind == org::NodeKind::Raw && !IsExcluded(*child) &&
        org::IsPureRawSubtree(doc, cid)) {
      AppendRawSubtree(doc, cid, out, visited);
    }
  }
  return out;
}

void ExtractImageAttachments(std::string_view text,
                             const std::filesystem::path& session_dir,
                             const std::filesystem::path& fallback_dir,
                             std::vector<ImageAttachment>& out) {
  if (out.size() >= kMaxImagesPerMessage) {
    return;
  }
  bool in_block = false;
  std::unordered_set<std::string> seen_paths;
  size_t pos = 0;
  while (pos < text.size() && out.size() < kMaxImagesPerMessage) {
    const size_t nl = text.find('\n', pos);
    const std::string_view line =
        (nl == std::string_view::npos) ? text.substr(pos)
                                       : text.substr(pos, nl - pos);
    std::string_view trimmed = line;
    while (!trimmed.empty() &&
           (trimmed.front() == ' ' || trimmed.front() == '\t')) {
      trimmed.remove_prefix(1);
    }
    const std::string up = org::ToUpperAscii(trimmed);
    if (up.starts_with("#+BEGIN_")) {
      in_block = true;
    } else if (up.starts_with("#+END_")) {
      in_block = false;
    } else if (!in_block) {
      size_t i = 0;
      while (i + 7 < line.size() && out.size() < kMaxImagesPerMessage) {
        if (line[i] == '~' || line[i] == '=' || line[i] == '`') {
          const size_t close = line.find(line[i], i + 1);
          if (close != std::string_view::npos) {
            i = close + 1;
            continue;
          }
        }
        if (line[i] == '[' && line[i + 1] == '[') {
          const size_t close = line.find("]]", i + 2);
          if (close != std::string_view::npos) {
            std::string_view inner = line.substr(i + 2, close - (i + 2));
            if (const size_t split = inner.find("][");
                split != std::string_view::npos) {
              inner = inner.substr(0, split);
            }
            if (inner.starts_with("file:")) {
              const auto probe =
                  util::ProbeFileLink(inner, session_dir, fallback_dir);
              if (probe.kind == util::FileKind::Image &&
                  IsSupportedVisionMime(probe.mime)) {
                const std::string key = probe.path.string();
                std::error_code ec;
                const auto fsz = std::filesystem::file_size(probe.path, ec);
                if (!ec && fsz > 0 && fsz <= kMaxImageBytes &&
                    seen_paths.insert(key).second) {
                  std::ifstream in(probe.path, std::ios::binary);
                  std::string bytes(static_cast<size_t>(fsz), '\0');
                  if (in.read(bytes.data(), static_cast<std::streamsize>(fsz))) {
                    const std::string mime = util::DetectMimeFromBytes(bytes);
                    if (IsSupportedVisionMime(mime)) {
                      out.push_back({mime, Base64Encode(bytes)});
                    }
                  }
                }
              }
            }
            i = close + 2;
            continue;
          }
        }
        ++i;
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
}

void PushMessage(std::vector<Message>& messages, Message msg) {
  if (msg.role == Role::User && msg.tool_call_id.empty() &&
      !messages.empty() && messages.back().role == Role::User &&
      messages.back().tool_call_id.empty()) {
    if (!msg.text.empty()) {
      if (!messages.back().text.empty()) {
        messages.back().text += "\n\n";
      }
      messages.back().text += msg.text;
    }
    for (auto& img : msg.images) {
      if (messages.back().images.size() < kMaxImagesPerMessage) {
        messages.back().images.push_back(std::move(img));
      }
    }
    return;
  }
  messages.push_back(std::move(msg));
}

void AppendAssistantMessages(const org::OrgDocument& doc,
                             const org::OrgNode& node,
                             std::vector<Message>& out) {
  if (IsExcluded(node) || node.status == org::NodeStatus::Running) {
    return;
  }
  struct StepGroup {
    std::string text;
    std::vector<org::ToolNodeRecord> tools;
  };
  std::map<int, StepGroup> steps;
  int fallback_step = 0;
  auto collect_tool = [&](const org::OrgNode& tool_node) {
    org::ToolNodeRecord rec;
    if (!org::ParseToolNodeBlocks(tool_node, rec)) {
      return;
    }
    int key = fallback_step > 0 ? fallback_step : 1;
    if (const auto sp = org::GetProperty(tool_node, "STEP")) {
      const int parsed = std::atoi(std::string(*sp).c_str());
      if (parsed > 0) {
        key = parsed;
      }
    }
    fallback_step = std::max(fallback_step, key);
    if (rec.tool_call_id.empty()) {
      rec.tool_call_id = tool_node.id;
    }
    steps[key].tools.push_back(std::move(rec));
  };
  for (const auto& cid : node.children) {
    const org::OrgNode* child = doc.Find(cid);
    if (!child || IsExcluded(*child)) {
      continue;
    }
    if (child->kind == org::NodeKind::Step) {
      const int num = std::atoi(child->title.c_str());
      const int key = (num > 0) ? num : ++fallback_step;
      fallback_step = std::max(fallback_step, key);
      if (!child->body.empty()) {
        if (!steps[key].text.empty()) {
          steps[key].text.push_back('\n');
        }
        steps[key].text += child->body;
      }
    } else if (org::IsToolGroupNode(*child)) {
      for (const auto& gcid : child->children) {
        const org::OrgNode* gc = doc.Find(gcid);
        if (gc && gc->kind == org::NodeKind::Tool && !IsExcluded(*gc)) {
          collect_tool(*gc);
        }
      }
    } else if (child->kind == org::NodeKind::Tool) {
      collect_tool(*child);
    }
  }

  for (auto& [step_num, grp] : steps) {
    (void)step_num;
    if (grp.tools.empty()) {
      if (!grp.text.empty()) {
        Message am;
        am.role = Role::Assistant;
        am.text = std::move(grp.text);
        PushMessage(out, std::move(am));
      }
      continue;
    }
    Message am;
    am.role = Role::Assistant;
    am.text = std::move(grp.text);
    for (const auto& t : grp.tools) {
      am.tool_calls.push_back({t.tool_call_id, t.tool_name, t.args_json});
    }
    PushMessage(out, std::move(am));
    for (const auto& t : grp.tools) {
      Message tm;
      tm.role = Role::Tool;
      tm.tool_call_id = t.tool_call_id;
      tm.tool_name = t.tool_name;
      tm.is_tool_error = t.is_error;
      tm.text = t.output;
      if (t.truncated && !t.artifact_rel_path.empty() &&
          tm.text.find(t.artifact_rel_path) == std::string::npos) {
        tm.text += "\n[output truncated; full artifact saved at " +
                   t.artifact_rel_path + "]";
      }
      PushMessage(out, std::move(tm));
    }
  }

  const std::string rendered_body = RenderAssistantBodyWithRawChildren(doc, node);
  if (!rendered_body.empty()) {
    Message final_msg;
    final_msg.role = Role::Assistant;
    final_msg.text = rendered_body;
    PushMessage(out, std::move(final_msg));
  }
}

std::vector<std::string> EffectiveParents(const org::OrgDocument& doc,
                                          const org::OrgNode& node) {
  std::vector<std::string> parents;
  std::unordered_set<std::string> seen;
  const std::string ctx_parent = org::ContextParentId(doc, node.id);
  if (!ctx_parent.empty() && doc.Find(ctx_parent) &&
      seen.insert(ctx_parent).second) {
    parents.push_back(ctx_parent);
  }
  for (const auto& mp : org::GetMergeParents(node)) {
    if (doc.Find(mp) && seen.insert(mp).second) {
      parents.push_back(mp);
    }
  }
  return parents;
}

std::string EscapeAttr(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    if (c == '"') {
      out += "&quot;";
    } else if (c == '\r' || c == '\n') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string FormatBranchNodeSnippet(const org::OrgDocument& doc,
                                    const org::OrgNode& node) {
  if (node.kind == org::NodeKind::User || node.kind == org::NodeKind::Merge) {
    return "[USER] " + RenderNodeWithRawChildren(doc, node);
  }
  if (node.kind == org::NodeKind::Assistant) {
    if (node.status == org::NodeStatus::Running) {
      return {};
    }
    const std::string rendered = RenderAssistantBodyWithRawChildren(doc, node);
    if (!rendered.empty()) {
      return "[ASSISTANT] " + rendered;
    }
    if (!node.title.empty()) {
      return "[ASSISTANT] " + node.title;
    }
  }
  return {};
}

}  // namespace

ContextResult BuildContext(const org::OrgDocument& doc,
                           std::string_view target_node_id,
                           const std::filesystem::path& session_dir,
                           const std::filesystem::path& fallback_dir,
                           bool merge_leaf_only,
                           bool include_org_tools_hint,
                           std::string_view extra_system_prompt) {
  ContextResult result;
  const org::OrgNode* target = doc.Find(target_node_id);
  if (!target) {
    return result;
  }

  std::unordered_map<std::string, size_t> doc_order;
  std::unordered_set<std::string> order_seen;
  std::function<void(const std::string&)> assign_order =
      [&](const std::string& id) {
        if (!order_seen.insert(id).second) {
          return;
        }
        doc_order.emplace(id, doc_order.size());
        if (const org::OrgNode* n = doc.Find(id)) {
          for (const auto& cid : n->children) {
            assign_order(cid);
          }
        }
      };
  for (const auto& rid : doc.root_ids) {
    assign_order(rid);
  }

  auto sort_by_order = [&](std::vector<std::string>& ids) {
    std::sort(ids.begin(), ids.end(),
              [&](const std::string& a, const std::string& b) {
                const auto ia = doc_order.find(a);
                const auto ib = doc_order.find(b);
                const size_t oa = (ia == doc_order.end()) ? SIZE_MAX : ia->second;
                const size_t ob = (ib == doc_order.end()) ? SIZE_MAX : ib->second;
                return oa < ob;
              });
  };

  // Full ancestor DAG for SYSTEM inheritance vs active dialogue DAG that stops
  // climbing past non-excluded SUMMARY checkpoints (so :pin: nodes above a
  // summary still survive compaction via <pinned_context>).
  std::function<void(const std::string&, std::unordered_set<std::string>&)>
      collect_reachable_full =
          [&](const std::string& id, std::unordered_set<std::string>& out) {
            if (!out.insert(id).second) {
              return;
            }
            const org::OrgNode* n = doc.Find(id);
            if (!n) {
              return;
            }
            for (const auto& pid : EffectiveParents(doc, *n)) {
              collect_reachable_full(pid, out);
            }
          };

  std::function<void(const std::string&, std::unordered_set<std::string>&)>
      collect_reachable =
          [&](const std::string& id, std::unordered_set<std::string>& out) {
            if (!out.insert(id).second) {
              return;
            }
            const org::OrgNode* n = doc.Find(id);
            if (!n) {
              return;
            }
            if (n->kind == org::NodeKind::Summary && !IsExcluded(*n)) {
              return;
            }
            for (const auto& pid : EffectiveParents(doc, *n)) {
              collect_reachable(pid, out);
            }
          };

  std::unordered_set<std::string> full_ancestor_dag;
  collect_reachable_full(target->id, full_ancestor_dag);
  std::unordered_set<std::string> target_dag;
  collect_reachable(target->id, target_dag);

  // Assemble system prompt: #+SYSTEM: keywords + preceding root SYSTEM nodes +
  // SYSTEM nodes anywhere on target_dag (deduplicated in document order).
  std::vector<std::string> system_parts;
  for (const auto& [k, v] : doc.file_keywords) {
    if (org::EqualsIgnoreCaseAscii(k, "SYSTEM") && !v.empty()) {
      system_parts.push_back(v);
    }
  }
  std::string active_root = target->id;
  {
    std::unordered_set<std::string> seen;
    const org::OrgNode* cur = target;
    while (cur && !cur->parent_id.empty() && seen.insert(cur->id).second) {
      const org::OrgNode* p = doc.Find(cur->parent_id);
      if (!p) break;
      active_root = p->id;
      cur = p;
    }
  }
  std::vector<std::string> system_node_ids;
  std::unordered_set<std::string> sys_seen;
  for (const auto& rid : doc.root_ids) {
    if (rid == active_root) {
      break;
    }
    const org::OrgNode* rn = doc.Find(rid);
    if (rn && rn->kind == org::NodeKind::System && !IsExcluded(*rn) &&
        sys_seen.insert(rid).second) {
      system_node_ids.push_back(rid);
    }
  }
  for (const auto& id : full_ancestor_dag) {
    const org::OrgNode* n = doc.Find(id);
    if (n && n->kind == org::NodeKind::System && !IsExcluded(*n) &&
        sys_seen.insert(id).second) {
      system_node_ids.push_back(id);
    }
  }

  // Collect :pin: nodes: root headings with :pin: apply file-wide, while nested
  // headings with :pin: apply across the active root subtree. :noexport: wins.
  auto is_folded_into_emitted_ancestor = [&](const org::OrgNode& raw_node) {
    if (raw_node.kind != org::NodeKind::Raw || raw_node.parent_id.empty()) {
      return false;
    }
    std::string top_raw = raw_node.id;
    std::unordered_set<std::string> seen;
    seen.insert(raw_node.id);
    const org::OrgNode* cur = doc.Find(raw_node.parent_id);
    while (cur && cur->kind == org::NodeKind::Raw && !IsExcluded(*cur) &&
           seen.insert(cur->id).second) {
      top_raw = cur->id;
      cur = cur->parent_id.empty() ? nullptr : doc.Find(cur->parent_id);
    }
    if (!cur || IsExcluded(*cur)) {
      return false;
    }
    const bool emits_raw_children = (cur->kind == org::NodeKind::User ||
                                     cur->kind == org::NodeKind::Assistant ||
                                     cur->kind == org::NodeKind::Merge ||
                                     cur->kind == org::NodeKind::System);
    return emits_raw_children && target_dag.contains(cur->id) &&
           org::IsPureRawSubtree(doc, top_raw);
  };

  std::vector<std::string> pinned_node_ids;
  std::unordered_set<std::string> pinned_seen;
  auto record_pinned_node = [&](const org::OrgNode& n) -> bool {
    if (IsExcluded(n) || !org::HasTag(n, "pin")) {
      return false;
    }
    if (n.kind == org::NodeKind::System) {
      sys_seen.insert(n.id);
      if (std::find(system_node_ids.begin(), system_node_ids.end(), n.id) ==
          system_node_ids.end()) {
        system_node_ids.push_back(n.id);
      }
      return true;
    }
    if (n.kind != org::NodeKind::User && n.kind != org::NodeKind::Merge &&
        n.kind != org::NodeKind::Assistant && n.kind != org::NodeKind::Raw) {
      return false;
    }
    if (n.kind == org::NodeKind::Assistant &&
        n.status == org::NodeStatus::Running) {
      return false;
    }
    if (n.kind != org::NodeKind::Raw && target_dag.contains(n.id)) {
      return true;
    }
    if (is_folded_into_emitted_ancestor(n)) {
      return true;
    }
    if (pinned_seen.insert(n.id).second) {
      pinned_node_ids.push_back(n.id);
    }
    return true;
  };

  for (const auto& rid : doc.root_ids) {
    if (rid == active_root) {
      continue;
    }
    if (const org::OrgNode* rn = doc.Find(rid)) {
      record_pinned_node(*rn);
    }
  }
  std::unordered_set<std::string> pin_visit;
  std::function<void(const std::string&, bool)> walk_active_pins =
      [&](const std::string& id, bool covered_by_pinned_raw) {
        if (!pin_visit.insert(id).second) {
          return;
        }
        const org::OrgNode* n = doc.Find(id);
        if (!n) {
          return;
        }
        bool emits_raw = false;
        if (!covered_by_pinned_raw && record_pinned_node(*n)) {
          emits_raw = (n->kind == org::NodeKind::User ||
                       n->kind == org::NodeKind::Merge ||
                       n->kind == org::NodeKind::System ||
                       n->kind == org::NodeKind::Raw);
        }
        for (const auto& cid : n->children) {
          const org::OrgNode* child = doc.Find(cid);
          const bool child_covered =
              child && !IsExcluded(*child) &&
              child->kind == org::NodeKind::Raw &&
              (covered_by_pinned_raw ||
               (emits_raw && org::IsPureRawSubtree(doc, cid)));
          walk_active_pins(cid, child_covered);
        }
      };
  walk_active_pins(active_root, false);
  sort_by_order(pinned_node_ids);

  sort_by_order(system_node_ids);
  for (const auto& sid : system_node_ids) {
    if (const org::OrgNode* sn = doc.Find(sid)) {
      std::string txt = RenderNodeWithRawChildren(doc, *sn);
      if (!txt.empty()) {
        system_parts.push_back(std::move(txt));
      }
    }
  }
  if (!extra_system_prompt.empty()) {
    system_parts.emplace_back(extra_system_prompt);
  }
  if (include_org_tools_hint) {
    system_parts.push_back(
        "Session graph note: you are replying to node id \"" + target->id +
        "\". You receive the current linear thread and enclosing ancestor "
        "headings; side branches, other root topics, and inline [[id:...]] "
        "references are omitted by default (unless tagged :pin:). Call "
        "org_outline, org_read_node, or org_get_branch when you need context "
        "from other nodes in this .org session; read_file, write_file, "
        "edit_file, list_dir, grep, and run_command operate inside the "
        "workspace directory.");
  }
  for (size_t i = 0; i < system_parts.size(); ++i) {
    if (i > 0) {
      result.system_prompt += "\n\n";
    }
    result.system_prompt += system_parts[i];
  }

  std::unordered_set<std::string> emitted;
  std::unordered_set<std::string> visiting;

  auto emit_single_node = [&](const org::OrgNode& node) {
    if (!emitted.insert(node.id).second || IsExcluded(node)) {
      return;
    }
    if (node.kind == org::NodeKind::User || node.kind == org::NodeKind::Merge) {
      Message m;
      m.role = Role::User;
      m.text = RenderNodeWithRawChildren(doc, node);
      ExtractImageAttachments(m.text, session_dir, fallback_dir, m.images);
      if (!m.text.empty() || !m.images.empty()) {
        PushMessage(result.messages, std::move(m));
      }
    } else if (node.kind == org::NodeKind::Assistant) {
      AppendAssistantMessages(doc, node, result.messages);
    } else if (node.kind == org::NodeKind::Summary) {
      const std::string body = RenderNodeWithRawChildren(doc, node);
      if (!body.empty()) {
        Message sm;
        sm.role = Role::User;
        sm.text = "<conversation_summary>\n" + body + "\n</conversation_summary>";
        PushMessage(result.messages, std::move(sm));
        Message ack;
        ack.role = Role::Assistant;
        ack.text = "Understood. Continuing from this summary.";
        PushMessage(result.messages, std::move(ack));
      }
    }
  };

  auto resolve_merge_leaf = [&](const org::OrgNode& merge_node) -> bool {
    if (const auto mm = org::GetProperty(merge_node, "MERGE_MODE")) {
      if (org::EqualsIgnoreCaseAscii(*mm, "leaf")) return true;
      if (org::EqualsIgnoreCaseAscii(*mm, "branch")) return false;
    }
    return merge_leaf_only;
  };

  std::function<void(const std::string&)> emit_dag = [&](const std::string& id) {
    if (emitted.contains(id) || !visiting.insert(id).second) {
      return;
    }
    const org::OrgNode* node = doc.Find(id);
    if (!node) {
      visiting.erase(id);
      return;
    }
    if (node->kind == org::NodeKind::Summary && !IsExcluded(*node)) {
      emit_single_node(*node);
      visiting.erase(id);
      return;
    }
    const auto parents = EffectiveParents(doc, *node);
    if (parents.size() <= 1) {
      if (!parents.empty()) {
        emit_dag(parents.front());
      }
      emit_single_node(*node);
      visiting.erase(id);
      return;
    }

    // Multi-parent MERGE node: emit shared ancestors (reachable from >= 2
    // parents) once first in document order for clean prefix deduplication.
    std::vector<std::unordered_set<std::string>> branch_sets(parents.size());
    std::unordered_map<std::string, size_t> reach_count;
    for (size_t i = 0; i < parents.size(); ++i) {
      collect_reachable(parents[i], branch_sets[i]);
      for (const auto& aid : branch_sets[i]) {
        if (!emitted.contains(aid)) {
          reach_count[aid] += 1;
        }
      }
    }
    std::vector<std::string> shared;
    for (const auto& [aid, cnt] : reach_count) {
      if (cnt >= 2) {
        shared.push_back(aid);
      }
    }
    sort_by_order(shared);
    for (const auto& sid : shared) {
      if (const org::OrgNode* sn = doc.Find(sid)) {
        if (EffectiveParents(doc, *sn).size() > 1) {
          emit_dag(sid);
        } else {
          emit_single_node(*sn);
        }
      }
    }

    const bool leaf_only = resolve_merge_leaf(*node);
    std::string branches_text;
    std::vector<ImageAttachment> branch_images;
    for (size_t i = 0; i < parents.size(); ++i) {
      const org::OrgNode* pnode = doc.Find(parents[i]);
      if (!pnode) {
        continue;
      }
      std::string body_acc;
      if (leaf_only) {
        if (!IsExcluded(*pnode)) {
          body_acc = FormatBranchNodeSnippet(doc, *pnode);
          if (pnode->kind == org::NodeKind::User ||
              pnode->kind == org::NodeKind::Merge) {
            ExtractImageAttachments(body_acc, session_dir, fallback_dir,
                                    branch_images);
          }
        }
        for (const auto& aid : branch_sets[i]) {
          emitted.insert(aid);
        }
      } else {
        std::vector<std::string> tail;
        for (const auto& aid : branch_sets[i]) {
          if (!emitted.contains(aid)) {
            tail.push_back(aid);
          }
        }
        sort_by_order(tail);
        for (const auto& tid : tail) {
          emitted.insert(tid);
          const org::OrgNode* tn = doc.Find(tid);
          if (!tn || IsExcluded(*tn)) {
            continue;
          }
          const std::string piece = FormatBranchNodeSnippet(doc, *tn);
          if (!piece.empty()) {
            if (!body_acc.empty()) {
              body_acc += "\n\n";
            }
            body_acc += piece;
            if (tn->kind == org::NodeKind::User ||
                tn->kind == org::NodeKind::Merge) {
              ExtractImageAttachments(piece, session_dir, fallback_dir,
                                      branch_images);
            }
          }
        }
      }
      if (!body_acc.empty()) {
        if (!branches_text.empty()) {
          branches_text += "\n\n";
        }
        branches_text += "<branch id=\"" + EscapeAttr(pnode->id) +
                         "\" title=\"" + EscapeAttr(pnode->title) + "\">\n" +
                         body_acc + "\n</branch>";
      }
    }

    if (!branches_text.empty() || !branch_images.empty()) {
      Message bm;
      bm.role = Role::User;
      bm.text = std::move(branches_text);
      bm.images = std::move(branch_images);
      PushMessage(result.messages, std::move(bm));
    }
    emit_single_node(*node);
    visiting.erase(id);
  };

  if (!pinned_node_ids.empty()) {
    std::string pin_block;
    std::vector<ImageAttachment> pin_images;
    for (const auto& pid : pinned_node_ids) {
      const org::OrgNode* pn = doc.Find(pid);
      if (!pn || IsExcluded(*pn)) {
        continue;
      }
      std::string text;
      if (pn->kind == org::NodeKind::Assistant) {
        text = RenderAssistantBodyWithRawChildren(doc, *pn);
        if (text.empty()) {
          text = pn->title;
        }
      } else {
        text = RenderNodeWithRawChildren(doc, *pn);
      }
      if (pn->kind != org::NodeKind::Assistant) {
        ExtractImageAttachments(text, session_dir, fallback_dir, pin_images);
      }
      if (text.empty()) {
        continue;
      }
      if (!pin_block.empty()) {
        pin_block += "\n\n";
      }
      const std::string_view role = (pn->kind == org::NodeKind::Raw)
                                        ? "NOTE"
                                        : org::NodeKindLabel(pn->kind);
      pin_block += "<pinned id=\"" + EscapeAttr(pn->id) + "\" role=\"" +
                   std::string(role) + "\" title=\"" + EscapeAttr(pn->title) +
                   "\">\n" + text + "\n</pinned>";
    }
    if (!pin_block.empty() || !pin_images.empty()) {
      Message pm;
      pm.role = Role::User;
      pm.text = "<pinned_context>\n" + pin_block + "\n</pinned_context>";
      pm.images = std::move(pin_images);
      PushMessage(result.messages, std::move(pm));
    }
  }

  emit_dag(target->id);
  return result;
}

BranchContextMetrics ComputeBranchContextMetrics(
    const org::OrgDocument& doc,
    std::string_view node_id,
    const ResolvedConfig* resolved_cfg) {
  BranchContextMetrics m;
  if (resolved_cfg) {
    m.context_window = resolved_cfg->context_window;
  }
  const org::OrgNode* cur = doc.Find(node_id);
  if (!cur) {
    return m;
  }

  auto parse_i64_prop = [](const org::OrgNode& n, std::string_view key) -> int64_t {
    const auto raw = org::GetProperty(n, key);
    if (!raw || raw->empty()) {
      return 0;
    }
    char* end = nullptr;
    const std::string s(*raw);
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (end == s.c_str() || v < 0) {
      return 0;
    }
    return static_cast<int64_t>(v);
  };

  std::unordered_set<std::string> visited;
  bool hit_last_input = false;
  bool past_summary = false;
  size_t tail_bytes = 0;

  while (cur && visited.insert(cur->id).second) {
    if (!IsExcluded(*cur)) {
      if (cur->kind == org::NodeKind::Assistant) {
        const int64_t in_tok = parse_i64_prop(*cur, "INPUT_TOKENS");
        const int64_t out_tok = parse_i64_prop(*cur, "OUTPUT_TOKENS");
        const int64_t cr_tok = parse_i64_prop(*cur, "CACHE_READ_TOKENS");
        const int64_t cw_tok = parse_i64_prop(*cur, "CACHE_WRITE_TOKENS");
        m.total_input_tokens += in_tok;
        m.total_output_tokens += out_tok;
        m.total_cache_read_tokens += cr_tok;
        m.total_cache_write_tokens += cw_tok;
        if (!past_summary && !hit_last_input && in_tok > 0) {
          m.last_input_tokens = in_tok + out_tok +
                                ((resolved_cfg &&
                                  resolved_cfg->protocol ==
                                      WireProtocol::AnthropicMessages)
                                     ? (cr_tok + cw_tok)
                                     : 0);
          hit_last_input = true;
        }
      }
      if (!past_summary && !hit_last_input &&
          (cur->kind == org::NodeKind::User ||
           cur->kind == org::NodeKind::Merge ||
           cur->kind == org::NodeKind::Assistant ||
           cur->kind == org::NodeKind::Summary)) {
        tail_bytes += cur->title.size() + cur->body.size();
      }
      if (cur->kind == org::NodeKind::Summary) {
        past_summary = true;
      }
    }
    const std::string next_id = org::ContextParentId(doc, cur->id);
    cur = next_id.empty() ? nullptr : doc.Find(next_id);
  }
  m.estimated_tail_tokens = static_cast<int64_t>((tail_bytes + 3) / 4);

  if (resolved_cfg && (resolved_cfg->price_input_per_1m.has_value() ||
                       resolved_cfg->price_output_per_1m.has_value())) {
    const double pin = resolved_cfg->price_input_per_1m.value_or(0.0);
    const double pout = resolved_cfg->price_output_per_1m.value_or(0.0);
    const double pcr = resolved_cfg->price_cache_read_per_1m.value_or(pin);
    const double pcw = resolved_cfg->price_cache_write_per_1m.value_or(pin);
    int64_t uncached_in = m.total_input_tokens;
    if (resolved_cfg->protocol != WireProtocol::AnthropicMessages) {
      uncached_in = std::max<int64_t>(
          0, m.total_input_tokens - m.total_cache_read_tokens);
    }
    const double usd =
        (static_cast<double>(uncached_in) * pin +
         static_cast<double>(m.total_cache_read_tokens) * pcr +
         static_cast<double>(m.total_cache_write_tokens) * pcw +
         static_cast<double>(m.total_output_tokens) * pout) /
        1'000'000.0;
    m.cost_usd = usd;
  }
  return m;
}

ContextResult BuildCompactionRequest(const ContextResult& conversation_ctx,
                                     std::string_view focus_instruction) {
  ContextResult out;
  out.system_prompt =
      "You are compacting a conversation branch into a durable Org-mode "
      "checkpoint summary that will replace prior turns in context. Be concise "
      "and factual. Preserve exact file paths, symbol names, commands, "
      "decisions, constraints, and unresolved issues. Output clean Org-mode "
      "bullets (no top-level * headings; use '-' lists).";

  std::string transcript;
  for (const auto& msg : conversation_ctx.messages) {
    if (!transcript.empty()) {
      transcript += "\n\n";
    }
    if (msg.role == Role::User) {
      transcript += "[USER]\n" + msg.text;
    } else if (msg.role == Role::Assistant) {
      transcript += "[ASSISTANT]\n" + msg.text;
      for (const auto& tc : msg.tool_calls) {
        transcript += "\n(tool call: " + tc.name + ")";
      }
    } else if (msg.role == Role::Tool) {
      transcript += "[TOOL " + msg.tool_name + "]\n" +
                    msg.text.substr(0, std::min<size_t>(msg.text.size(), 1200));
    }
  }

  std::string prompt =
      "Summarize the conversation below under these short bullet sections:\n"
      "- *Goal* :: what the user is working toward\n"
      "- *Decisions* :: resolved design choices and constraints\n"
      "- *Completed* :: files modified, tests run, and verified facts\n"
      "- *Open / Next* :: remaining tasks or blockers\n";
  if (!focus_instruction.empty()) {
    prompt += "\nExtra focus requested by user: " +
              std::string(focus_instruction) + "\n";
  }
  prompt += "\n<transcript>\n" + transcript + "\n</transcript>";

  Message um;
  um.role = Role::User;
  um.text = std::move(prompt);
  out.messages.push_back(std::move(um));
  return out;
}

}  // namespace orgness::llm
