#include "window.hpp"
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
void TextBlock(QBoxLayout* layout, const S& value, int px, bool code) {
  if (value.isEmpty()) return;
  if (!code) {
    auto* label = Paragraph(value, px, c.soft);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    layout->addWidget(label);
    return;
  }
  auto* box = Frame("tile");
  auto* col = Col(box, 12, 8, 4);
  auto* head = RowIn(col);
  head->addWidget(Label("Код", 13, c.blue, true), 1);
  head->addWidget(
      Btn("Копировать", "copy", [value] { QApplication::clipboard()->setText(value); }));
  Rule(col);
  auto* text = new QPlainTextEdit(value);
  text->setReadOnly(true);
  text->setLineWrapMode(QPlainTextEdit::NoWrap);
  text->setStyleSheet(
      "font-family: Consolas,'DejaVu Sans Mono',monospace;font-size:" + Number(px - 2) + "px;");
  text->setFixedHeight(text->fontMetrics().lineSpacing() * qMin(18, text->blockCount()) + 28);
  col->addWidget(text);
  layout->addWidget(box);
}
void Body(QBoxLayout* layout, S text, int px) {
  QStringList parts;
  S end;
  auto finish = [&] {
    TextBlock(layout, parts.join('\n').trimmed(), px, !end.isEmpty());
    parts.clear();
  };
  for (auto line : text.split('\n')) {
    S marker = line.trimmed().toLower();
    if (end.isEmpty() && (marker.startsWith("#+begin_src") || marker.startsWith("```"))) {
      finish();
      end = marker.startsWith("#+") ? "#+end_src" : "```";
    } else if (!end.isEmpty() && marker == end) {
      finish();
      end.clear();
    } else
      parts << line;
  }
  finish();
}
}  // namespace

QWidget* Window::Sidebar() {
  auto* frame = Frame("rail");
  auto* layout = Col(frame, 12, 14, 12);
  auto* head = RowIn(layout);
  auto* heading = Label("Структура файла", 16, c.text, true);
  heading->setObjectName("outlineHeading");
  head->addWidget(heading, 1);
  head->addWidget(IconBtn("left", "Свернуть дерево", "hideTree", [this] { Toggle(0); }));
  search_ = Named(new QLineEdit, "search");
  search_->setClearButtonEnabled(true);
  search_->setPlaceholderText("Поиск по документу    Ctrl+F");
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
  layout->addWidget(Btn("Расписание", "agenda", [this] { Agenda(); }, "secondary"));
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
  if (session.Editable() && !path.empty()) path.pop_back();
  if (path.empty()) {
    auto title = session.doc.GetFileKeyword("TITLE");
    body->addWidget(Label(title ? Q(*title) : session.Name(), px + 9, c.text, true, true));
    if (!session.Node()) {
      Body(body, Q(session.doc.raw_source), px);
      body->addWidget(Btn("+ Первый ход", "first", [this] { NewTurn(false); }, "secondary"));
    } else {
      body->addWidget(Paragraph(
          "Текст выбранного узла можно изменить в редакторе ниже. Ctrl+B создаёт отдельную ветку.",
          px, c.muted));
    }
    body->addStretch();
  }
  if (path.size() > 2) {
    auto* history = Frame("card");
    auto* items = Col(history, 10, 7, 5);
    auto* toggle = Btn("›   История   ·   " + Number(int(path.size() - 2)), "history", {}, "item");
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
      row->addWidget(Btn("Перейти", "jump", [this, id = node.id] { Select(id, true); }));
    if (!node.title.empty())
      body->addWidget(
          Label(Q(node.title), node.kind == Kind::Assistant ? px + 9 : px + 1, c.text, true, true));
    if (!node.thinking.empty()) {
      auto* toggle = Btn("Рассуждение", "thinking", {}, "secondary");
      auto* thought = Paragraph(Q(node.thinking), px - 1, c.muted);
      body->addWidget(toggle);
      body->addWidget(thought);
      thought->hide();
      connect(toggle, &QPushButton::clicked, thought,
              [thought] { thought->setVisible(thought->isHidden()); });
    }
    Body(body, Q(node.body), px);
    if (i + 1 < path.size()) Rule(body);
  }
  if (session.Node() && !session.Editable())
    body->addWidget(
        Btn("Продолжить диалог    Ctrl+N", "newTurn", [this] { NewTurn(false); }, "primary"));
  body->addStretch();
  return page;
}

void Window::SyncInspector() {
  const auto resolved = profiles.Resolve(session);
  auto profile = profiles.agent >= 0 ? agents[profiles.agent] : Q(resolved.config.profile_name);
  if (profile.isEmpty()) profile = resolved.Ok() ? Q(resolved.config.model) : "Подключить";
  profile_->setIcon(Symbol("down", c.soft));
  profile_->setLayoutDirection(Qt::RightToLeft);
  profile_->setText(
      profile_->fontMetrics().elidedText(profile, Qt::ElideRight, profile_->maximumWidth() - 54));
  profile_->setToolTip(profile);
  const auto stats =
      llm::ComputeBranchContextMetrics(session.doc, session.current, &resolved.config);
  auto count = stats.EffectiveContextTokens();
  auto limit = profiles.agent < 0 ? stats.context_window : 0;
  tokens_->setText("≈ " + S::number(count) + (limit ? " / " + Number(limit) : S()) + " токенов");
  bool high = limit > 0 && count >= limit * resolved.config.compact_threshold;
  tokens_->setStyleSheet("color:" + (high ? c.gold : c.mint) + ";font-size:13px");
  tokens_->setToolTip(high ? "Достигнут порог сжатия. В меню узла можно создать SUMMARY."
                           : "Оценка контекста ветки");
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
  head->addWidget(Label("Контекст запроса", 17, c.text, true, true), 1);
  head->addWidget(IconBtn("right", "Свернуть контекст", "hideContext", [this] { Toggle(1); }));
  auto* navigation = RowIn(list, 1);
  for (int i = 0; i < 3; i++) {
    auto* b = Btn(
        QStringList{"Состав", "Свойства", "Слияние"}[i], "inspect" + Number(i),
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
    list->addWidget(Paragraph("Выберите узел"));
    list->addStretch();
    return pane;
  }
  if (inspector_ == 0) {
    const auto cfg = profiles.Resolve(session);
    auto ctx = session.Context(cfg.config.merge_leaf_only);
    list->addWidget(Label("Сообщений   " + Number(int(ctx.messages.size())), 15, c.text, true));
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
      col->addWidget(Label(bot                         ? "Ассистент"
                           : m.role == llm::Role::Tool ? "Инструмент"
                                                       : "Вы",
                           13, bot ? c.violet : c.mint, true));
      auto t = Q(m.text).simplified();
      col->addWidget(Paragraph(t.size() > 124 ? t.left(123) + "…" : t));
      list->addWidget(item);
    }
    list->addWidget(Btn("Весь запрос", "fullContext", [this] { RequestTurn(false); }, "secondary"));
    if (!ctx.messages.empty())
      list->addWidget(Btn("Сжать контекст…", "compact", [this] { RequestTurn(true, true); }));
    list->addStretch();
  } else if (inspector_ == 1) {
    list->addWidget(Label(Caption(*n), 17, c.text, true, true));
    list->addWidget(Paragraph(Role(n->kind) + "   ·   " + Q(n->id), 13, c.muted));
    list->addWidget(Btn("Выбрать профиль API", "pick", [this] { PickProfile(); }, "secondary"));
    for (auto tag : {"pin", "noexport"}) {
      auto* flag = new QCheckBox(tag == S("pin") ? "Закрепить   :pin:" : "Исключить   :noexport:");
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
                  ? "Отметить узел"
                  : "Снять отметку";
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
    list->addWidget(
        Paragraph("Выберите ещё один узел в дереве. Общая история войдёт один раз.", 14, c.muted));
    auto* merge = Btn(
        "Создать MERGE", "merge",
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
