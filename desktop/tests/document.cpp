#include "session.hpp"
#include "org/parser.hpp"
#include "org/schedule.hpp"
#include "llm/context.hpp"
#include <QCoreApplication>
#include <QTemporaryDir>
#include <iostream>

namespace org = orgness::org;
namespace llm = orgness::llm;

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  QTemporaryDir root;
  if (!root.isValid()) return 1;
  const auto path = desktop::Path(root.filePath("пример с пробелами/запрос.org"));
  auto doc = org::ParseOrg("#+TITLE: Эскиз\n* USER Начало\n:PROPERTIES:\n:ID: q\n:END:\nПривет\n");
  desktop::Session workspace;
  workspace.doc = doc;
  workspace.Select("q");
  auto reply = workspace.AddReply("q", desktop::Kind::Assistant, "Ответ",
                                  {{"MODEL", "test"}, {"STATUS", "done"}});
  size_t previous = 0;
  std::ptrdiff_t offset = 0;
  std::string formatted;
  org::UpdateAssistantNodeInPlace(workspace.doc, reply, "Ответ", {}, "Добрый день",
                                  {{"STATUS", "done"}}, previous, formatted, offset);
  workspace.Select(reply);
  workspace.NewTurn(false);
  doc = workspace.doc;
  auto user = workspace.current;
  if (!org::SetNodeRawBody(doc, user, "Второй вопрос 🌳")) return 2;
  const auto first = doc.raw_source;
  auto save = org::SaveOrgAtomic(path, first, {});
  if (save.status != org::SaveStatus::Ok) {
    std::cerr << save.error << '\n';
    return 3;
  }
  auto parsed = org::ParseOrgFile(path);
  if (!parsed.document || parsed.document->raw_source != first) return 4;
  auto context = llm::AssembleContext(*parsed.document, user, false, false);
  if (context.messages.size() != 3 || context.messages.back().text.find("🌳") == std::string::npos)
    return 5;
  if (org::WriteFileAtomicSimple(path, "external").status != org::SaveStatus::Ok) return 6;
  if (org::SaveOrgAtomic(path, "new", first).status != org::SaveStatus::ExternalConflict ||
      org::ParseOrgFile(path).document->raw_source != "external")
    return 7;
  std::cout << "Unicode, document mutation, context, atomic save and external conflict OK\n";
}
