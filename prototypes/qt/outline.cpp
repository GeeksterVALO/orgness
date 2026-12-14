#include "widgets.hpp"

#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>

namespace orgness::preview {
namespace {

QWidget* OutlineBar(const View& view) {
  auto* bar = Panel("panel");
  bar->setFixedWidth(258);
  auto* list = Column(bar, 5);
  list->setContentsMargins(14, 24, 14, 18);
  auto label = [list](const QString& name) {
    auto* text = Text(name, "caption");
    text->setContentsMargins(12, 12, 0, 4);
    list->addWidget(text);
  };
  auto* file = Text("atlas.org", "title");
  file->setContentsMargins(12, 0, 0, 4);
  list->addWidget(file);
  for (int i = 0; i < Count; ++i) {
    const auto id = static_cast<NodeId>(i);
    if (id == Brief) label("ДОКУМЕНТ");
    if (id == AskA) label("ВЕТКА  A");
    if (id == AskB) label("ВЕТКА  B");
    if (id == Merge) label("СЛИЯНИЕ");
    const auto& node = Get(id);
    auto* row = Row(nullptr, 0);
    if (node.role == Role::Assistant) row->addSpacing(18);
    auto* button = Button("  " + node.title, id == view.selected ? "active" : "node",
                          [select = view.select, id] { select(id); });
    button->setIcon(Draw(Symbol(node.role), Ink(view.colors, node.role)));
    button->setProperty("target", i);
    button->setMinimumHeight(39);
    row->addWidget(button, 1);
    list->addLayout(row);
  }
  list->addStretch();
  auto* summary = Text("7 узлов    /    2 ветки", "muted");
  summary->setContentsMargins(12, 0, 0, 0);
  list->addWidget(summary);
  return bar;
}

QWidget* SourceBlock(const View& view, NodeId id) {
  const auto& node = Get(id);
  const bool active = view.selected == id;
  auto* block = Panel("block");
  const auto color = Ink(view.colors, node.role);
  if (active) {
    block->setStyleSheet(QString("QWidget#block {background: %1; border-left: 3px solid %2;}")
                             .arg(view.colors.tint, color));
  }
  auto* content = Column(block, 8);
  content->setContentsMargins(20, 12, 22, 18);
  auto* line = Row(nullptr, 10);
  const QString stars = id == Brief || id == Merge ? "*" : "**";
  auto* heading = Button(stars + "  {" + RoleName(node.role) + "}  " + node.title, "source",
                         [select = view.select, id] { select(id); });
  heading->setStyleSheet(QString("QPushButton {color: %1; padding: 3px 1px; "
                                 "font-family: 'DejaVu Sans Mono'; font-size: 15px; "
                                 "font-weight: 700;}").arg(color));
  line->addWidget(heading);
  line->addStretch();
  line->addWidget(Text(node.time, "small"));
  content->addLayout(line);

  if (id == AskB) content->addWidget(Text(":THREAD: new", "small"));
  auto* body = Text(node.body, "prose");
  body->setWordWrap(true);
  body->setTextInteractionFlags(Qt::TextSelectableByMouse);
  content->addWidget(body);
  if (!node.code.isEmpty()) {
    auto* code = Panel("code");
    auto* parts = Column(code, 6);
    parts->setContentsMargins(15, 11, 15, 11);
    parts->addWidget(Text(id == AnswerA ? "#+begin_src sql" : "#+begin_src cpp", "small"));
    auto* snippet = Text(node.code, "mono");
    snippet->setStyleSheet("color: #ffce90;");
    snippet->setTextInteractionFlags(Qt::TextSelectableByMouse);
    parts->addWidget(snippet);
    parts->addWidget(Text("#+end_src", "small"));
    content->addWidget(code);
  }
  if (id == Merge) {
    auto* links = Row(nullptr, 8);
    for (auto input : node.inputs) links->addWidget(NodeLink(view, input));
    links->addStretch();
    content->addLayout(links);
  }
  return block;
}

}  // namespace

QWidget* Outline(const View& view, QString& draft) {
  auto* root = Panel("canvas");
  auto* row = Row(root);
  row->addWidget(OutlineBar(view));
  auto* divider = Panel("divider");
  divider->setFixedWidth(1);
  row->addWidget(divider);
  auto* work = Column(nullptr, 14);
  work->setContentsMargins(30, 20, 25, 16);
  row->addLayout(work, 1);
  auto* info = Row(nullptr, 10);
  info->addWidget(Text("#+TITLE", "small"));
  info->addWidget(Text("Поиск по заметкам", "title"));
  info->addStretch();
  info->addWidget(Text("ORG    /    UTF-8", "small"));
  work->addLayout(info);
  auto* scroll = new QScrollArea;
  scroll->setWidgetResizable(true);
  auto* document = Panel("canvas");
  auto* blocks = Column(document, 5);
  std::array<QWidget*, Count> sections{};
  for (int i = 0; i < Count; ++i) {
    sections[i] = SourceBlock(view, static_cast<NodeId>(i));
    blocks->addWidget(sections[i]);
  }
  blocks->addStretch();
  scroll->setWidget(document);
  work->addWidget(scroll, 1);
  work->addWidget(Draft(view.selected, draft, view.colors));
  QTimer::singleShot(0, scroll, [scroll, sections, id = view.selected] {
    const int bottom = sections[id]->geometry().bottom();
    const int available = scroll->viewport()->height();
    // Keep an answer with its question when the whole pair fits.
    int start = id;
    if (bottom < available) start = 0;
    else if (Get(id).role == Role::Assistant &&
             bottom - sections[id - 1]->y() < available) start = id - 1;
    scroll->verticalScrollBar()->setValue(sections[start]->y());
  });
  return root;
}

}  // namespace orgness::preview
