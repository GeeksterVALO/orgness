#include "window.hpp"
#include "blocks.hpp"
#include "runtime.hpp"
#include "org/sparse_filter.hpp"

namespace desktop {
namespace {
S NodeIcon(Kind kind) {
  if (kind == Kind::User) return "person";
  if (kind == Kind::Assistant) return "star";
  if (kind == Kind::Merge) return "logo";
  return "outline";
}
S NodeColor(Kind kind) {
  if (kind == Kind::User) return c.mint;
  if (kind == Kind::Assistant) return c.violet;
  if (kind == Kind::Merge) return c.gold;
  return c.blue;
}
S Prop(const org::OrgNode& node, std::string_view key) {
  auto value = org::GetProperty(node, key);
  return value ? Q(*value) : S();
}
}  // namespace

QWidget* Window::Sidebar() {
  auto* frame = Frame("rail");
  auto* layout = Col(frame, 12, 14, 12);
  auto* head = RowIn(layout);
  auto* heading = Label(Ui("Структура файла"), 16, c.text, true);
  heading->setObjectName("outlineHeading");
  head->addWidget(heading, 1);
  head->addWidget(IconBtn("left", Ui("Свернуть дерево"), "hideTree", [this] { Toggle(0); }));
  search_ = Named(new QLineEdit, "search");
  search_->setClearButtonEnabled(true);
  search_->setPlaceholderText(Ui("Поиск по документу    Ctrl+F"));
  layout->addWidget(search_);
  tree_ = Named(new QTreeWidget, "outline");
  tree_->setHeaderHidden(true);
  tree_->setColumnCount(1);
  tree_->setIndentation(15);
  tree_->setUniformRowHeights(true);
  tree_->setIconSize({17, 17});
  tree_->setContextMenuPolicy(Qt::CustomContextMenu);
  layout->addWidget(tree_, 1);
  auto select = [this](QTreeWidgetItem* item, int) {
    auto id = item->data(0, Qt::UserRole).toString().toStdString();
    QTimer::singleShot(0, this, [this, id] { Select(id, true); });
  };
  connect(tree_, &QTreeWidget::itemClicked, this, select);
  connect(tree_, &QTreeWidget::itemActivated, this, select);
  connect(tree_, &QTreeWidget::customContextMenuRequested, this, [this](QPoint p) {
    if (auto* item = tree_->itemAt(p)) {
      auto id = item->data(0, Qt::UserRole).toString().toStdString();
      Select(id, true);
      NodeMenu();
    }
  });
  connect(tree_, &QTreeWidget::itemCollapsed, this, [this](QTreeWidgetItem* item) {
    if (search_->text().isEmpty()) folded_.insert(item->data(0, Qt::UserRole).toString());
  });
  connect(tree_, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem* item) {
    if (search_->text().isEmpty()) folded_.remove(item->data(0, Qt::UserRole).toString());
  });
  connect(search_, &QLineEdit::textChanged, this, [this] { Filter(); });
  connect(search_, &QLineEdit::returnPressed, this, [this] {
    auto query = org::ParseSparseQuery(search_->text().toStdString());
    auto hits = org::EvaluateSparseTree(session.doc, query, session.doc.root_ids).matched_ids;
    if (hits.empty()) return;
    auto it = std::find(hits.begin(), hits.end(), session.current);
    Select(it == hits.end() || ++it == hits.end() ? hits.front() : *it);
  });
  Rule(layout);
  layout->addWidget(Btn(Ui("Расписание"), "agenda", [this] { Agenda(); }, "secondary"));
  return frame;
}
void Window::FillTree() {
  QSignalBlocker block(tree_);
  tree_->clear();
  auto* title = sides_[0]->findChild<QLabel*>("outlineHeading");
  title->setStyleSheet("font-size:16px;font-weight:bold;color:" + c.text);
  auto path = session.PathToNode();
  std::unordered_set<Id> active(path.begin(), path.end());
  std::function<void(const Id&, QTreeWidgetItem*)> insert = [&](const Id& id,
                                                                QTreeWidgetItem* parent) {
    const auto& n = session.doc.nodes.at(id);
    auto* item = new QTreeWidgetItem(parent);
    S prefix = org::HasTag(n, "pin") ? "◆  " : org::HasTag(n, "noexport") ? "○  " : "";
    auto marked = std::find(session.marks.begin(), session.marks.end(), id);
    if (marked != session.marks.end())
      prefix = Number(int(marked - session.marks.begin() + 1)) + "   " + prefix;
    item->setText(0, prefix + Caption(n));
    item->setToolTip(0, Qt::convertFromPlainText(Caption(n)));
    item->setData(0, Qt::UserRole, Q(id));
    item->setIcon(0, Symbol(NodeIcon(n.kind), NodeColor(n.kind)));
    if (active.contains(id)) item->setForeground(0, QColor(c.text));
    if (id == session.current) tree_->setCurrentItem(item);
    for (const auto& child : n.children) insert(child, item);
    item->setExpanded(!folded_.contains(Q(id)));
  };
  for (const auto& id : session.doc.root_ids) insert(id, tree_->invisibleRootItem());
  Filter();
  if (tree_->currentItem()) tree_->scrollToItem(tree_->currentItem());
}
void Window::Filter() {
  QSignalBlocker block(tree_);
  auto query = org::ParseSparseQuery(search_->text().toStdString());
  QSet<S> keep;
  if (!query.Empty()) {
    for (const auto& id :
         org::EvaluateSparseTree(session.doc, query, session.doc.root_ids).matched_ids) {
      for (auto* n = session.doc.Find(id); n && !keep.contains(Q(n->id));
           n = session.doc.Find(n->parent_id))
        keep.insert(Q(n->id));
    }
  }
  for (QTreeWidgetItemIterator it(tree_); *it; ++it) {
    S key = (*it)->data(0, Qt::UserRole).toString();
    (*it)->setHidden(!query.Empty() && !keep.contains(key));
    (*it)->setExpanded(!query.Empty() || !folded_.contains(key));
  }
}
QWidget* Window::Reading() {
  auto* page = Frame();
  auto* outer = Row(page, 18, 19, 0);
  auto* panel = Frame();
  panel->setMaximumWidth(900);
  outer->addStretch();
  outer->addWidget(panel, 100);
  outer->addStretch();
  auto* body = Col(panel, 3, 2, 14);
  auto path = session.PathToNode();
  const auto px = prefs_.text;
  if (session.Editable() && !path.empty() && !runtime_->jobs.contains(session.current))
    path.pop_back();
  if (path.empty()) {
    auto title = session.doc.GetFileKeyword("TITLE");
    body->addWidget(Label(title ? Q(*title) : session.Name(), px + 9, c.text, true, true));
    if (!session.Node()) {
      Body(body, Q(session.doc.raw_source), px);
      body->addWidget(Btn(Ui("+ Первый ход"), "first", [this] { NewTurn(false); }, "secondary"));
    } else {
      body->addWidget(Paragraph(Ui("Текст выбранного узла можно изменить в редакторе ниже. Ctrl+B "
                                   "создаёт отдельную ветку."),
                                px, c.muted));
    }
    body->addStretch();
  }
  if (path.size() > 2) {
    auto* history = Frame("card");
    auto* items = Col(history, 10, 7, 5);
    auto* toggle =
        Btn(Ui("›   История   ·   ") + Number(int(path.size() - 2)), "history", {}, "item");
    items->addWidget(toggle);
    auto* old = Frame("rail");
    auto* list = Col(old, 10, 8, 14);
    for (size_t i = 0; i < path.size() - 2; i++) {
      const auto& n = session.doc.nodes.at(path[i]);
      list->addWidget(
          Label(Role(n.kind) + "   ·   " + Caption(n), 14, NodeColor(n.kind), true, true));
      Body(list, Q(n.body), px - 1);
    }
    items->addWidget(old);
    old->hide();
    connect(toggle, &QPushButton::clicked, old, [old] { old->setVisible(old->isHidden()); });
    body->addWidget(history);
  }
  for (size_t i = path.size() > 2 ? path.size() - 2 : 0; i < path.size(); i++) {
    auto& node = session.doc.nodes.at(path[i]);
    auto* row = RowIn(body, 11);
    row->addWidget(Glyph(NodeIcon(node.kind), NodeColor(node.kind), 20));
    row->addWidget(Label(Role(node.kind), 15, NodeColor(node.kind), true));
    row->addWidget(Paragraph(Prop(node, "MODEL"), 13, c.muted), 1);
    if (node.id != session.current)
      row->addWidget(Btn(Ui("Перейти"), "jump", [this, id = node.id] { Select(id, true); }));
    if (!node.title.empty())
      body->addWidget(
          Label(Q(node.title), node.kind == Kind::Assistant ? px + 9 : px + 1, c.text, true, true));
    if (!node.thinking.empty()) {
      auto* toggle = Btn(Ui("Рассуждение"), "thinking", {}, "secondary");
      auto* thought = Paragraph(Q(node.thinking), px - 1, c.muted);
      body->addWidget(toggle);
      body->addWidget(thought);
      thought->hide();
      connect(toggle, &QPushButton::clicked, thought,
              [thought] { thought->setVisible(thought->isHidden()); });
    }
    if (auto it = runtime_->jobs.find(node.id); it != runtime_->jobs.end()) {
      auto* output = Named(new QPlainTextEdit(it->second.live), "live");
      output->setReadOnly(true);
      output->setPlaceholderText(Ui("Ожидаем ответ…"));
      output->setMinimumHeight(190);
      body->addWidget(output);
      body->addWidget(Btn(
          Ui("Остановить   Ctrl+G"), "cancelRun", [this, id = node.id] { runtime_->Cancel(id); },
          "secondary"));
    } else {
      Body(body, Q(node.body), px);
      PreviewBody(body, node);
    }
    if (i + 1 < path.size()) Rule(body);
  }
  if (session.Editable()) PreviewBody(body, *session.Node());
  if (session.Node() && !session.Editable() && !runtime_->jobs.contains(session.current))
    body->addWidget(
        Btn(Ui("Продолжить диалог    Ctrl+N"), "newTurn", [this] { NewTurn(false); }, "primary"));
  body->addStretch();
  return page;
}

void Window::SyncInspector() {
  const auto resolved = profiles.Resolve(session);
  auto profile = profiles.agent >= 0 ? agents[profiles.agent] : Q(resolved.config.profile_name);
  if (profile.isEmpty()) profile = resolved.Ok() ? Q(resolved.config.model) : Ui("Подключить");
  profile_->setIcon(Symbol("down", c.soft));
  profile_->setLayoutDirection(Qt::RightToLeft);
  profile_->setText(
      profile_->fontMetrics().elidedText(profile, Qt::ElideRight, profile_->maximumWidth() - 54));
  profile_->setToolTip(profile);
  const auto stats =
      llm::ComputeBranchContextMetrics(session.doc, session.current, &resolved.config);
  auto count = stats.EffectiveContextTokens();
  auto limit = profiles.agent < 0 ? stats.context_window : 0;
  tokens_->setText("≈ " + S::number(count) + (limit ? " / " + Number(limit) : S()) +
                   Ui(" токенов"));
  if (stats.cost_usd)
    tokens_->setText(tokens_->text() + "   ·   $" + S::number(*stats.cost_usd, 'f', 4));
  bool high = limit > 0 && count >= limit * resolved.config.compact_threshold;
  tokens_->setStyleSheet("color:" + (high ? c.gold : c.mint) + ";font-size:13px");
  tokens_->setToolTip(high ? Ui("Достигнут порог сжатия. В меню узла можно создать SUMMARY.")
                           : Ui("Оценка контекста ветки"));
  auto* n = session.Node();
  status_->setText(n ? session.Name() + "    ›    " + Role(n->kind) + "    ›    " + Caption(*n)
                     : session.Name());
  status_->setToolTip(session.filename);
  Replace(sides_[1], Inspector());
}
QWidget* Window::Inspector() {
  auto* pane = Frame("rail");
  auto* list = Col(pane, 16, 14, 14);
  auto* head = RowIn(list);
  head->addWidget(Label(Ui("Контекст запроса"), 17, c.text, true, true), 1);
  head->addWidget(IconBtn("right", Ui("Свернуть контекст"), "hideContext", [this] { Toggle(1); }));
  auto* navigation = RowIn(list, 1);
  for (int i = 0; i < 3; i++) {
    auto* b = Btn(
        QStringList{Ui("Состав"), Ui("Свойства"), Ui("Слияние")}[i], "inspect" + Number(i),
        [this, i] {
          Flush();
          inspector_ = i;
          SyncInspector();
        },
        "mode");
    b->setCheckable(true);
    b->setChecked(i == inspector_);
    b->setStyleSheet("font-size:13px;padding:6px 3px;");
    navigation->addWidget(b, 1);
  }
  auto* n = session.Node();
  if (!n) {
    list->addWidget(Paragraph(Ui("Выберите узел")));
    list->addStretch();
    return pane;
  }
  if (inspector_ == 0) {
    const auto cfg = profiles.Resolve(session);
    auto ctx = runtime_->Context(session.current, cfg.config.merge_leaf_only,
                                 prefs_.tools && profiles.agent < 0);
    list->addWidget(Label(Ui("Сообщений   ") + Number(int(ctx.messages.size())), 15, c.text, true));
    if (!ctx.system_prompt.empty()) {
      auto* card = Frame("tile");
      auto* sys = Col(card, 12, 10);
      sys->addWidget(Label("SYSTEM", 13, c.blue, true));
      sys->addWidget(Paragraph(Q(ctx.system_prompt).left(200)));
      list->addWidget(card);
    }
    for (size_t i = 0; i < ctx.messages.size(); i++) {
      const auto& m = ctx.messages[i];
      auto* item = Frame(i + 1 == ctx.messages.size() ? "note" : "rail");
      auto* col = Col(item, 10, 7, 6);
      bool bot = m.role == llm::Role::Assistant;
      col->addWidget(Label(bot                         ? Ui("Ассистент")
                           : m.role == llm::Role::Tool ? Ui("Инструмент")
                                                       : Ui("Вы"),
                           13, bot ? c.violet : c.mint, true));
      for (auto& call : m.tool_calls) {
        auto* name = Label(Q(call.name), 13, c.gold, true, true);
        name->setToolTip(Q(call.arguments_json).left(500).toHtmlEscaped());
        col->addWidget(name);
      }
      auto t = Q(m.text).simplified();
      if (!t.isEmpty()) col->addWidget(Paragraph(t.size() > 124 ? t.left(123) + "…" : t));
      list->addWidget(item);
    }
    if (session.Prompt() && org::ExtractNodePlanning(session.doc, *n).scheduled)
      list->addWidget(Btn(
          runtime_->alarms.contains(session.current) ? Ui("Отключить запуск")
                                                     : Ui("Запуск по расписанию…"),
          "arm", [this] { Arm(); }, "secondary"));
    list->addWidget(
        Btn(Ui("Весь запрос"), "fullContext", [this] { RequestTurn(false); }, "secondary"));
    if (!ctx.messages.empty())
      list->addWidget(Btn(Ui("Сжать контекст…"), "compact", [this] { RequestTurn(true, true); }));
    list->addStretch();
  } else if (inspector_ == 1) {
    list->addWidget(Label(Caption(*n), 17, c.text, true, true));
    list->addWidget(Paragraph(Role(n->kind) + "   ·   " + Q(n->id), 13, c.muted));
    if (session.Editable())
      list->addWidget(
          Btn(Ui("Изменить свойство"), "property", [this] { EditProperty(); }, "secondary"));
    list->addWidget(Btn(Ui("Выбрать профиль API"), "pick", [this] { PickProfile(); }, "secondary"));
    for (auto tag : {"pin", "noexport"}) {
      auto* flag =
          new QCheckBox(tag == S("pin") ? Ui("Закрепить   :pin:") : Ui("Исключить   :noexport:"));
      flag->setChecked(org::HasTag(*n, tag));
      list->addWidget(flag);
      connect(flag, &QCheckBox::clicked, this, [this, tag] { EditTag(tag); });
    }
    for (auto& [key, value] : n->properties) {
      auto label = Q(key).toUpper();
      if (label.contains("KEY") || label.contains("SECRET") || label.contains("TOKEN") ||
          label.contains("PASSWORD"))
        continue;
      list->addWidget(Paragraph(label + "    " + Q(value), 13));
    }
    list->addStretch();
  } else {
    auto& marks = session.marks;
    S title = std::find(marks.begin(), marks.end(), session.current) == marks.end()
                  ? Ui("Отметить узел")
                  : Ui("Снять отметку");
    list->addWidget(Btn(
        title, "mark",
        [this] {
          auto& ids = session.marks;
          if (!std::erase(ids, session.current)) ids.push_back(session.current);
          FillTree();
          SyncInspector();
        },
        "secondary"));
    for (auto& id : marks)
      list->addWidget(Paragraph(Caption(session.doc.nodes.at(id)), 15, c.text));
    list->addWidget(Paragraph(Ui("Выберите ещё один узел в дереве. Общая история войдёт один раз."),
                              14, c.muted));
    auto* merge = Btn(
        Ui("Создать MERGE"), "merge",
        [this] {
          Flush();
          session.Merge();
          inspector_ = 0;
          Refresh();
        },
        "primary");
    merge->setEnabled(marks.size() > 1);
    list->addWidget(merge);
    list->addStretch();
  }
  return pane;
}
}  // namespace desktop
