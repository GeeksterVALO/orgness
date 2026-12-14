#pragma once
#include "storage.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "org/doc_history.hpp"
#include "ui/tree_state.hpp"
#include "llm/context.hpp"
#include <QFileInfo>
#include <QStringList>
#include <QSet>
#include <algorithm>
#include <functional>

namespace desktop {
namespace org = orgness::org;
namespace llm = orgness::llm;
using Doc = org::OrgDocument;
using Id = std::string;
using Kind = org::NodeKind;
using S = QString;
inline S Q(std::string_view s) {
  return S::fromUtf8(s.data(), qsizetype(s.size()));
}
inline S Caption(const org::OrgNode& n) {
  S text = Q(n.title).trimmed();
  if (text.isEmpty()) text = Q(n.body).simplified().left(70);
  if (text.isEmpty()) text = Q(org::NodeKindLabel(n.kind));
  return text.isEmpty() ? "Без названия" : text;
}
inline S Role(Kind kind) {
  if (kind == Kind::User) return "Вы";
  if (kind == Kind::Assistant) return "Ассистент";
  if (kind == Kind::Raw) return "Раздел";
  return Q(org::NodeKindLabel(kind));
}

class Session {
 public:
  Doc doc;
  Id current;
  std::vector<Id> tabs, marks;
  S filename;
  org::DocHistory history;
  bool Dirty() const { return doc.raw_source != clean_; }
  auto Node() const { return doc.Find(current); }
  bool Editable() const { return Node() && !org::IsNodeReadOnly(doc, current); }
  bool Prompt() const {
    return Node() && (Node()->kind == Kind::User || Node()->kind == Kind::Merge);
  }
  S Name() const { return filename.isEmpty() ? "Без имени.org" : QFileInfo(filename).fileName(); }
  void Reset() {
    doc = org::ParseOrg("#+TITLE: Новая сессия\n");
    current = org::AddChildNode(doc, {}, Kind::User, "");
    filename.clear();
    disk_.clear();
    bom_ = crlf_ = false;
    Ready();
  }
  S Open(const S& file) {
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) return f.errorString();
    const auto bytes = f.readAll();
    if (f.error() != QFile::NoError) return f.errorString();
    auto input = bytes;
    const bool bom = input.startsWith("\xef\xbb\xbf");
    if (bom) input.remove(0, 3);
    if (input.contains('\0') || QString::fromUtf8(input).toUtf8() != input)
      return "Нужен текстовый файл в UTF-8.";
    crlf_ = input.contains("\r\n");
    bom_ = bom;
    input.replace("\r\n", "\n");
    doc = org::ParseOrg(input.toStdString());
    disk_ = bytes.toStdString();
    filename = QFileInfo(file).absoluteFilePath();
    current = LastNode();
    Ready();
    return {};
  }
  org::SaveResult Save(const S& file, bool overwrite = false) {
    auto absolute = QFileInfo(file).absoluteFilePath();
    auto path = Path(absolute);
    const bool same = absolute == filename;
    if (same && !overwrite && !QFileInfo::exists(absolute))
      return {org::SaveStatus::ExternalConflict, "Файл удалён или перемещён"};
    QByteArray bytes = QByteArray::fromStdString(doc.raw_source);
    if (crlf_) bytes.replace("\n", "\r\n");
    if (bom_) bytes.prepend("\xef\xbb\xbf");
    auto result =
        org::SaveOrgAtomic(path, bytes.toStdString(), same ? disk_ : std::string{}, overwrite);
    if (result.status == org::SaveStatus::Ok) {
      filename = absolute;
      disk_ = bytes.toStdString();
      clean_ = doc.raw_source;
    }
    return result;
  }
  void Select(Id id, bool newTab = false) {
    if (!doc.Find(id)) return;
    if (std::find(tabs.begin(), tabs.end(), id) == tabs.end()) {
      auto old = std::find(tabs.begin(), tabs.end(), current);
      if (newTab || old == tabs.end())
        tabs.push_back(id);
      else
        *old = id;
    }
    current = std::move(id);
  }
  void CloseTab(int index) {
    if (tabs.size() <= 1 || index < 0 || size_t(index) >= tabs.size()) return;
    auto old = tabs[index];
    tabs.erase(tabs.begin() + index);
    if (old == current) current = tabs[std::min(size_t(index), tabs.size() - 1)];
  }
  void Normalize() {
    auto invalid = [this](const Id& id) { return !doc.Find(id); };
    std::erase_if(tabs, invalid);
    std::erase_if(marks, invalid);
    if (!Node()) current = tabs.empty() ? LastNode() : tabs.back();
    if (Node()) Select(current, true);
  }
  bool Modify(std::function<void()> operation) {
    auto before = Snapshot();
    operation();
    Normalize();
    if (doc.raw_source == before.doc.raw_source) return false;
    history.PushUndo(std::move(before));
    return true;
  }
  void Restore(bool redo) {
    auto state = redo ? history.Redo(Snapshot()) : history.Undo(Snapshot());
    if (!state) return;
    doc = std::move(state->doc);
    current = state->cursor_node_id;
    marks = std::move(state->marked_ids);
    Normalize();
  }
  void NewTurn(bool branch) {
    Modify([&] {
      Id id;
      if (!Node())
        id = org::AddChildNode(doc, {}, Kind::User, "");
      else if (!branch && !Node()->parent_id.empty() && org::IsDialogueNode(*Node()) &&
               !org::HasFollowingDialogueSibling(doc, current))
        id = org::AddSiblingNode(doc, current, Kind::User, "");
      else {
        std::vector<std::pair<Id, Id>> props;
        if (org::HasDialogueChild(doc, current)) props.emplace_back("THREAD", "new");
        id = org::AddChildNode(doc, current, Kind::User, "", "", props);
      }
      Select(id, branch);
    });
  }
  void Merge() {
    if (marks.size() < 2) return;
    Modify([&] {
      for (auto& id : marks) {
        Id actual;
        if (!org::EnsurePersistentId(doc, id, actual)) return;
        if (actual != id) {
          std::replace(tabs.begin(), tabs.end(), id, actual);
          if (current == id) current = actual;
          id = actual;
        }
      }
      auto id = org::AddMergeNode(doc, marks, "Сравнить ответы");
      if (!id.empty()) {
        Select(id, true);
        marks.clear();
      }
    });
  }
  void Respond(const S& response, const S& model, const S& reasoning = {}) {
    Modify([&] {
      const bool child = Node()->parent_id.empty() ||
                         org::HasFollowingDialogueSibling(doc, current) ||
                         org::HasDialogueChild(doc, current);
      auto id =
          child ? org::AddChildNode(doc, current, Kind::Assistant, "Ответ", "", {{"THREAD", "new"}})
                : org::AddSiblingNode(doc, current, Kind::Assistant, "Ответ");
      size_t previous = 0;
      std::ptrdiff_t offset = 0;
      std::string formatted;
      org::UpdateAssistantNodeInPlace(
          doc, id, "Ответ", reasoning.toStdString(), response.toStdString(),
          {{"MODEL", model.toStdString()}, {"STATUS", "done"}}, previous, formatted, offset);
      Select(id, child);
    });
  }
  void Summarize(const S& text, const S& model) {
    Modify([&] {
      Id anchor;
      if (!org::EnsurePersistentId(doc, current, anchor)) return;
      std::replace(tabs.begin(), tabs.end(), current, anchor);
      std::replace(marks.begin(), marks.end(), current, anchor);
      current = anchor;
      auto id = org::AddChildNode(doc, anchor, Kind::Summary, "Итог ветки",
                                  org::EscapeOrgBodyHeadings(text.toStdString()),
                                  {{"STATUS", "done"},
                                   {"COMPACTED_UP_TO", anchor},
                                   {"MODEL", model.toStdString()},
                                   {"THREAD", "new"}});
      Select(id, true);
    });
  }
  std::vector<Id> PathToNode() {
    if (!Node()) return {};
    auto ids = orgness::ui::TreeState(doc).BuildThreadPath(current);
    if (ids.empty() || ids.back() != current) ids.push_back(current);
    return ids;
  }
  S RawBody() const {
    S text = Q(org::GetNodeRawBody(doc, current));
    while (text.endsWith('\n')) text.chop(1);
    return text;
  }
  void Edit(const S& value, bool source) {
    if (source) {
      if (value == Q(doc.raw_source)) return;
      Modify([&] { doc = org::ParseOrg(value.toStdString()); });
    } else if (Editable() && value != RawBody()) {
      // Reading edits one body only. Structural edits belong in the Org view.
      Modify([&] {
        org::SetNodeRawBody(doc, current, org::EscapeOrgBodyHeadings(value.toStdString()));
      });
    }
  }
  llm::ContextResult Context(bool leaf = false) const {
    return llm::AssembleContext(doc, current, leaf, false);
  }

 private:
  Id clean_, disk_;
  bool bom_ = false, crlf_ = false;
  void Ready() {
    clean_ = doc.raw_source;
    history.Clear();
    marks.clear();
    tabs.clear();
    if (Node()) tabs.push_back(current);
  }
  Id LastNode() const {
    if (doc.root_ids.empty()) return {};
    auto id = doc.root_ids.back();
    while (true) {
      const auto& node = doc.nodes.at(id);
      auto child = std::find_if(node.children.rbegin(), node.children.rend(), [&](const Id& key) {
        return org::IsDialogueNode(doc.nodes.at(key));
      });
      if (child != node.children.rend())
        id = *child;
      else if (node.kind == Kind::Raw && !node.children.empty())
        id = node.children.back();
      else
        break;
    }
    return id;
  }
  org::DocSnapshot Snapshot() const {
    org::DocSnapshot result;
    result.doc = doc;
    result.cursor_node_id = current;
    result.marked_ids = marks;
    return result;
  }
};
}  // namespace desktop
