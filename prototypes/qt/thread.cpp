#include "widgets.hpp"

#include <QScrollArea>

namespace orgness::preview {
namespace {

QWidget* Message(const View& view, NodeId id) {
  const auto& node = Get(id);
  auto* message = Panel("message");
  auto* row = Row(message, 14);
  const auto ink = Ink(view.colors, node.role);
  auto* avatar = Text("");
  avatar->setPixmap(Draw(Symbol(node.role), ink).pixmap(23));
  avatar->setAlignment(Qt::AlignCenter);
  avatar->setFixedSize(40, 40);
  avatar->setStyleSheet(QString("background: %1; border-radius: 20px;")
                            .arg(node.role == Role::User ? "#f5e7d8" :
                                 node.role == Role::Merge ? "#eee6f6" : view.colors.tint));
  row->addWidget(avatar, 0, Qt::AlignTop);
  auto* content = Column(nullptr, 9);
  row->addLayout(content, 1);
  auto* header = Row(nullptr, 10);
  const QString author = node.role == Role::User ? "Вы" :
                         node.role == Role::Merge ? "Слияние" : "Ассистент";
  auto* sender = Button(author, id == view.selected ? "active" : "sender",
                        [id, select = view.select] { select(id); });
  sender->setStyleSheet("QPushButton {padding: 3px 7px; font-weight: 700; color: " + ink + ";}");
  sender->setToolTip("Выбрать узел «" + node.title + "»");
  sender->setProperty("target", int(id));
  header->addWidget(sender);
  header->addWidget(Text(node.time, "muted"));
  header->addStretch();
  content->addLayout(header);
  if (node.role == Role::Assistant) content->addWidget(Text(node.title, "heading"));
  auto* body = Text(node.body, "prose");
  body->setWordWrap(true);
  body->setTextInteractionFlags(Qt::TextSelectableByMouse);
  content->addWidget(body);
  if (!node.code.isEmpty()) content->addWidget(Code(node));
  if (id == Merge) {
    auto* links = Row(nullptr, 8);
    for (auto input : node.inputs) links->addWidget(NodeLink(view, input));
    links->addStretch();
    content->addLayout(links);
  }
  return message;
}

}  // namespace

QWidget* Thread(const View& view, QString& draft) {
  auto* root = Panel("canvas");
  auto* layout = Row(root);
  layout->setContentsMargins(30, 24, 30, 20);
  layout->addStretch();
  auto* sheet = Panel("canvas");
  sheet->setMaximumWidth(820);
  sheet->setMinimumWidth(760);
  layout->addWidget(sheet, 10);
  layout->addStretch();
  auto* page = Column(sheet, 16);
  page->addWidget(Text("ATLAS.ORG     /     ОБСУЖДЕНИЕ", "caption"));
  auto* title = Text(Get(Brief).title);
  title->setStyleSheet("font: bold 34px 'DejaVu Serif';");
  page->addWidget(title);
  auto* options = Row(nullptr, 7);
  const std::array<QString, 4> names{"Задача", "A   На диске", "B   В памяти", "Слияние"};
  const std::array<NodeId, 4> targets{Brief, AnswerA, AnswerB, Result};
  const int branch = view.selected == Brief ? 0 : view.selected <= AnswerA ? 1 :
                     view.selected <= AnswerB ? 2 : 3;
  for (int i = 0; i < 4; ++i) {
    auto* tab = Button(names[i], "branch", [select = view.select, target = targets[i]] {
      select(target);
    });
    tab->setCheckable(true);
    tab->setChecked(i == branch);
    tab->setProperty("target", int(targets[i]));
    options->addWidget(tab);
  }
  options->addStretch();
  if (branch == 1 || branch == 2) {
    auto* compare = Button(" К слиянию", "action", [select = view.select] { select(Merge); });
    compare->setIcon(Draw(Icon::Merge, view.colors.merge));
    options->addWidget(compare);
  }
  page->addLayout(options);
  auto* rule = Panel("divider");
  rule->setFixedHeight(1);
  page->addWidget(rule);
  auto* scroll = new QScrollArea;
  scroll->setWidgetResizable(true);
  auto* dialogue = Panel("canvas");
  auto* messages = Column(dialogue, 25);
  messages->setContentsMargins(0, 6, 12, 4);
  if (branch == 0) {
    messages->addWidget(Message(view, Brief));
    messages->addWidget(Text("ДВЕ ВЕТКИ ОБСУЖДЕНИЯ", "caption"));
    messages->addWidget(NodeLink(view, AskA, "A     "));
    messages->addWidget(NodeLink(view, AskB, "B     "));
  } else {
    const auto answer = targets[branch];
    messages->addWidget(Message(view, Get(answer).inputs.front()));
    messages->addWidget(Message(view, answer));
  }
  messages->addStretch();
  scroll->setWidget(dialogue);
  page->addWidget(scroll, 1);
  page->addWidget(Draft(view.selected, draft, view.colors));
  return root;
}

}  // namespace orgness::preview
