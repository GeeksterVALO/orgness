#pragma once

#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace orgness::org {

enum class NodeKind {
  System,
  User,
  Assistant,
  Step,
  Tool,
  Merge,
  Summary,
  Raw,
};

enum class NodeStatus {
  None,
  Running,
  AwaitingApproval,
  Done,
  Cancelled,
  Error,
};

struct OrgNode {
  std::string id;
  int level = 1;
  NodeKind kind = NodeKind::Raw;
  std::string title;
  std::vector<std::string> tags;
  std::vector<std::pair<std::string, std::string>> properties;
  std::vector<std::string> extra_drawers;
  std::string thinking;
  std::string body;
  std::string tool_args_json;
  bool collapsed = false;
  NodeStatus status = NodeStatus::None;
  std::string parent_id;
  std::vector<std::string> children;
  size_t own_start_byte = 0;
  size_t own_end_byte = 0;
};

struct OrgDocument {
  std::string raw_source;
  std::vector<std::string> preamble_lines;
  std::vector<std::pair<std::string, std::string>> file_keywords;
  std::vector<std::string> root_ids;
  std::unordered_map<std::string, OrgNode> nodes;

  const OrgNode* Find(std::string_view id) const;
  OrgNode* Find(std::string_view id);

  std::optional<std::string_view> GetFileKeyword(std::string_view key) const;
  std::string_view NodeRawSlice(const OrgNode& node) const;
  bool HasAnyMergeEdges() const;
};

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b);
std::string ToUpperAscii(std::string_view text);

std::string_view NodeKindLabel(NodeKind kind);
bool IsNodeEditable(NodeKind kind);
bool IsNodeReadOnly(const OrgDocument& doc, std::string_view id);
NodeStatus ParseNodeStatus(std::string_view value);
std::string_view NodeStatusLabel(NodeStatus status);

struct ToolNodeRecord {
  std::string tool_call_id;
  std::string tool_name;
  std::string summary;
  std::string args_json;
  std::string output;
  std::string artifact_rel_path;
  bool is_error = false;
  bool truncated = false;
  std::string result_lang;  // Empty -> #+begin_example; e.g. "diff" -> #+begin_src diff.
  bool collapsed = false;
  bool persist_node = false;
  std::string checkpoint_id = {};
};

std::optional<std::string_view> GetProperty(const OrgNode& node,
                                            std::string_view key);
bool HasTag(const OrgNode& node, std::string_view tag);
std::vector<std::string> GetMergeParents(const OrgNode& node);
bool IsDialogueNode(const OrgNode& node);
bool StartsNewThread(const OrgNode& node);
bool HasDialogueChild(const OrgDocument& doc, std::string_view parent_id);
bool HasFollowingDialogueSibling(const OrgDocument& doc, std::string_view id);
std::string ContextParentId(const OrgDocument& doc, std::string_view id);
std::string FindHeadingByLinkTarget(const OrgDocument& doc,
                                    std::string_view heading_query);

std::string GenerateNodeId(const OrgDocument& doc);
void RebuildRawSource(OrgDocument& doc);
bool EnsurePersistentId(OrgDocument& doc,
                        std::string_view id,
                        std::string& out_id);
std::string AddChildNode(
    OrgDocument& doc,
    std::string_view parent_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body = {},
    const std::vector<std::pair<std::string, std::string>>& extra_props = {});
std::string AddSiblingNode(
    OrgDocument& doc,
    std::string_view sibling_id,
    NodeKind kind,
    std::string_view title,
    std::string_view body = {},
    const std::vector<std::pair<std::string, std::string>>& extra_props = {});
std::string AddMergeNode(OrgDocument& doc,
                         const std::vector<std::string>& source_ids,
                         std::string_view title);
bool RenameNode(OrgDocument& doc,
                std::string_view id,
                std::string_view new_title);
bool CycleNodeTodoKeyword(OrgDocument& doc,
                          std::string_view id,
                          std::string* out_new_keyword = nullptr);
bool SetNodeTodoKeyword(OrgDocument& doc,
                        std::string_view id,
                        std::string_view keyword);
bool ToggleNodeTag(OrgDocument& doc, std::string_view id, std::string_view tag);
bool UpsertNodeProperties(
    OrgDocument& doc,
    std::string_view id,
    const std::vector<std::pair<std::string, std::string>>& updates);
bool RemoveNodeProperty(OrgDocument& doc,
                        std::string_view id,
                        std::string_view key);
bool UpdateAssistantNodeInPlace(
    OrgDocument& doc,
    std::string_view id,
    std::string_view title,
    std::string_view thinking,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& prop_updates,
    size_t& out_old_slice_len,
    std::string& out_formatted,
    std::ptrdiff_t& out_delta);
std::string AddStepNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        std::string_view thinking,
                        std::string_view text);
bool IsToolGroupNode(const OrgNode& node);
std::string EnsureToolGroupNode(OrgDocument& doc,
                                std::string_view assistant_id,
                                bool* created_out = nullptr);
std::string AddToolNode(OrgDocument& doc,
                        std::string_view assistant_id,
                        int step_number,
                        const ToolNodeRecord& rec);
bool ParseToolNodeBlocks(const OrgNode& node, ToolNodeRecord& out);
bool MoveSubtree(OrgDocument& doc, std::string_view id, int direction);
bool PromoteSubtree(OrgDocument& doc, std::string_view id);
bool DemoteSubtree(OrgDocument& doc, std::string_view id);
bool DeleteSubtree(OrgDocument& doc, std::string_view id);
bool IsPureRawSubtree(const OrgDocument& doc, std::string_view id);
std::string EditableRegionRoot(const OrgDocument& doc,
                               std::string_view id,
                               std::string_view stop_at_root_id = {});
size_t LeadingEditableRawChildCount(const OrgDocument& doc,
                                    std::string_view root_id);
size_t SubtreeNodeCount(const OrgDocument& doc, std::string_view id);
size_t NodeHeaderEndOffset(std::string_view node_raw_slice);
std::string EscapeOrgBodyHeadings(
    std::string_view raw_body,
    int max_escape_level = std::numeric_limits<int>::max());
std::string NestOrgBodyHeadings(std::string_view raw_body, int parent_level);
std::string GetDocumentPreamble(const OrgDocument& doc);
void SetDocumentPreamble(OrgDocument& doc, std::string_view new_preamble);
bool UpsertFileKeyword(OrgDocument& doc,
                       std::string_view key,
                       std::string_view value);
size_t RecoverStaleRunningNodes(OrgDocument& doc);
std::string GetTrimmedCwdKeyword(const OrgDocument& doc);
std::filesystem::path ResolveSessionCwd(
    const OrgDocument& doc,
    const std::filesystem::path& session_dir,
    const std::filesystem::path& fallback_cwd);
std::string GetNodeRawBody(const OrgDocument& doc, std::string_view id);
std::string GetNodeRawSubtreeBody(const OrgDocument& doc,
                                  std::string_view root_id,
                                  size_t consumed_child_count);
bool SetNodeRawBody(OrgDocument& doc,
                    std::string_view id,
                    std::string_view new_raw_body);
bool SetNodeRawSubtreeBody(OrgDocument& doc,
                           std::string_view root_id,
                           size_t consumed_child_count,
                           std::string_view new_raw_body);
std::string AppendNodeLine(OrgDocument& doc,
                           std::string_view id,
                           std::string_view line,
                           std::string_view fallback_title = "Media");

struct AttachResult {
  std::string relative_link;  // Prefixed with "file:".
  std::string error;
};

std::filesystem::path ArtifactsDirForSession(
    const std::filesystem::path& session_path);
AttachResult AttachFileToArtifacts(const std::filesystem::path& session_path,
                                   std::string_view raw_source_path);
AttachResult WriteBytesToArtifacts(const std::filesystem::path& session_path,
                                   std::string_view prefix,
                                   std::string_view extension,
                                   std::string_view bytes);
AttachResult WriteClipboardPngToArtifacts(
    const std::filesystem::path& session_path,
    std::string_view png_bytes);

enum class SaveStatus {
  Ok,
  ExternalConflict,
  Error,
};

struct SaveResult {
  SaveStatus status = SaveStatus::Error;
  std::string error;
};

SaveResult WriteFileAtomicSimple(const std::filesystem::path& path,
                                 std::string_view content);
SaveResult SaveOrgAtomic(const std::filesystem::path& path,
                         std::string_view content,
                         const std::string& expected_disk_content,
                         bool force = false);

}  // namespace orgness::org
