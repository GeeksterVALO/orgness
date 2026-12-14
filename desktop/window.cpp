#include "window.hpp"
#include "source.hpp"
#include "runtime.hpp"

namespace desktop {
Window::Window(QSettings& store) : store_(store) {
  SetEnglish(store.value("english", false).toBool());
  prefs_.Load(store);
  profiles.Load(store);
  session.Reset();
  ResetRuntime();
  c = Colors(prefs_.light);
  setObjectName("window");
  setMinimumSize(550, 440);
  setAcceptDrops(true);
  setStyleSheet(Style());
  auto* layout = Col(this, 0, 0, 0);
  layout->setSizeConstraint(QLayout::SetNoConstraint);
  layout->addWidget(Header());
  splitter_ = Named(new QSplitter(Qt::Horizontal), "panes");
  splitter_->setHandleWidth(3);
  splitter_->setChildrenCollapsible(false);
  layout->addWidget(splitter_, 1);
  for (int i : {0, 1}) {
    holders_[i] = Frame("rail");
    holders_[i]->setMinimumWidth(i ? 294 : 270);
    holders_[i]->setMaximumWidth(i ? 550 : 540);
    Col(holders_[i], 0, 0, 0);
    sides_[i] = Scroll(i ? Frame("rail") : Sidebar());
    holders_[i]->layout()->addWidget(sides_[i]);
  }
  splitter_->addWidget(holders_[0]);
  splitter_->addWidget(Center());
  splitter_->addWidget(holders_[1]);
  splitter_->setStretchFactor(1, 1);
  connect(splitter_, &QSplitter::splitterMoved, this, [this] {
    auto sizes = splitter_->sizes();
    if (sizes[0]) prefs_.tree = sizes[0];
    if (sizes[2]) prefs_.context = sizes[2];
    Store();
  });
  overlay_ = Frame("overlay");
  overlay_->setParent(this);
  overlay_->setStyleSheet("QFrame#overlay{background:rgba(0,0,0,125);}");
  overlay_->hide();
  overlay_->installEventFilter(this);
  auto* foot = Frame("foot");
  auto* tail = Row(foot, 16, 8);
  status_ = Named(Label(""), "status");
  status_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  tail->addWidget(status_, 1);
  tokens_ = Named(Label(""), "tokens");
  tail->addWidget(tokens_);
  layout->addWidget(foot);
  connect(tabs_, &QTabBar::currentChanged, this, [this](int index) {
    if (!loading_ && index >= 0 && size_t(index) < session.tabs.size()) Select(session.tabs[index]);
  });
  connect(tabs_, &QTabBar::tabCloseRequested, this, [this](int index) {
    Flush();
    session.CloseTab(index);
    Refresh();
  });
  connect(editor_, &QPlainTextEdit::textChanged, this, [this] { Changed(); });
  connect(source_, &QPlainTextEdit::textChanged, this, [this] { Changed(); });
  follow_.setSingleShot(true);
  connect(source_, &QPlainTextEdit::cursorPositionChanged, this, [this] {
    if (!loading_ && prefs_.org_mode && !buffer_changed_) follow_.start(120);
  });
  connect(&follow_, &QTimer::timeout, this, [this] {
    if (!prefs_.org_mode || buffer_changed_) return;
    auto last = session.current;
    FollowSource();
    if (last != session.current) {
      FillTree();
      SyncTabs();
      SyncInspector();
    }
  });
  preview_.setSingleShot(true);
  connect(&preview_, &QTimer::timeout, this, [this] {
    Flush();
    FillTree();
    SyncTabs();
    SyncInspector();
    SyncTitle();
  });
  Shortcut(this, "Ctrl+Tab", [this] {
    if (tabs_->count()) tabs_->setCurrentIndex((tabs_->currentIndex() + 1) % tabs_->count());
  });
  Shortcut(this, "Ctrl+Shift+Tab", [this] {
    int count = tabs_->count();
    if (count) tabs_->setCurrentIndex((tabs_->currentIndex() + count - 1) % count);
  });
  WireCommands();
  Shortcut(this, "Ctrl+G", [this] { CancelRun(); });
  Shortcut(this, "Ctrl+Return", [this] { RequestTurn(true); });
  Shortcut(this, "Ctrl+Enter", [this] { RequestTurn(true); });
  Shortcut(this, "Alt+U", [this] { TogglePlan(); });
  Shortcut(this, "Alt+R", [this] { Revert(); });
  Shortcut(this, "Alt+S", [this] { Schedule(); });
  Shortcut(this, "Alt+O", [this] { Agenda(); });
  Shortcut(this, "Alt+K", [this] { EditTag("pin"); });
  Shortcut(this, "Alt+X", [this] { EditTag("noexport"); });
  Shortcut(this, "Alt+M", [this] {
    Flush();
    session.Merge();
    Refresh();
  });
  Shortcut(this, "Alt+H", [this] { Sessions(); });
  Shortcut(this, "Alt+F", [this] {
    if (!SideVisible(0)) Toggle(0);
    search_->setFocus();
  });
  Shortcut(this, "Ctrl+O", [this] { OpenDialog(); });
  Shortcut(this, "Ctrl+P", [this] { Sessions(); });
  Shortcut(this, "Ctrl+S", [this] { SaveFile(); });
  Shortcut(this, "Ctrl+Shift+S", [this] { SaveFile(true); });
  Shortcut(this, "Ctrl+Shift+N", [this] {
    if (CanLeave()) {
      session.Reset();
      ResetState();
    }
  });
  Shortcut(this, "Ctrl+N", [this] { NewTurn(false); });
  Shortcut(this, "Ctrl+B", [this] { NewTurn(true); });
  Shortcut(this, "Ctrl+1", [this] { SetMode(false); });
  Shortcut(this, "Ctrl+2", [this] { SetMode(true); });
  Shortcut(this, "Ctrl+F", [this] {
    if (!SideVisible(0)) Toggle(0);
    search_->setFocus();
    search_->selectAll();
  });
  Shortcut(this, "Ctrl+Shift+L", [this] { theme_->click(); });
  Shortcut(this, "Ctrl+,", [this] { SettingsPage(); });
  Shortcut(this, "Alt+G", [this] { PickProfile(); });
  Shortcut(this, "Alt+Return", [this] { RequestTurn(true); });
  Shortcut(this, "Alt+Enter", [this] { RequestTurn(true); });
  Shortcut(this, "Ctrl+[", [this] { Toggle(0); });
  Shortcut(this, "Ctrl+]", [this] { Toggle(1); });
  Shortcut(this, "Escape", [this] {
    if (drawer_ >= 0)
      HideDrawer();
    else
      search_->clear();
  });
  Shortcut(this, "Alt+Z", [this] { Undo(false); });
  Shortcut(this, "Alt+Shift+Z", [this] { Undo(true); });
  for (auto* child : findChildren<QWidget*>()) child->setProperty("staticUi", true);
  resize(prefs_.window.boundedTo(screen()->availableGeometry().size() - QSize(18, 65)));
  Refresh();
}

QWidget* Window::Header() {
  auto* frame = Frame("bar");
  auto* row = Row(frame, 12, 9, 7);
  auto* menu = Btn(" Orgness", "fileMenu", [this] { Menu(); });
  menu->setIcon(Symbol("logo", c.mint));
  menu->setIconSize({24, 24});
  menu->setStyleSheet("font-weight:700;font-size:17px;padding:4px;");
  row->addWidget(menu);
  file_ = Label("");
  file_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  row->addWidget(file_, 1);
  activity_ = Btn(Ui("Запуски"), "activity", [this] { ShowActivities(); });
  row->addWidget(activity_);
  row->addWidget(Named(Btn(Ui("Сессии"), "sessions", [this] { Sessions(); }), "sessionsButton"));
  auto* open = Named(Btn(Ui("Открыть"), "open", [this] { OpenDialog(); }), "openFile");
  save_ = Btn(Ui("Сохранить"), "save", [this] { SaveFile(); }, "secondary");
  row->addWidget(open);
  row->addWidget(save_);
  profile_ = Btn("", "profile", [this] {
    if (profiles.agent < 0)
      PickProfile();
    else
      SettingsPage();
  });
  row->addWidget(profile_);
  theme_ = IconBtn("sun", Ui("Сменить тему"), "theme", [this] {
    Flush();
    prefs_.light = !prefs_.light;
    Refresh();
    Store();
  });
  settings_ = IconBtn("gear", Ui("Настройки  Ctrl+,"), "settings", [this] { SettingsPage(); });
  row->addWidget(theme_);
  row->addWidget(settings_);
  return frame;
}

QWidget* Window::Center() {
  auto* center = Frame();
  center->setMinimumWidth(420);
  auto* layout = Col(center, 0, 0, 0);
  auto* rail = Frame("bar");
  auto* top = Row(rail, 0, 0, 0);
  tabs_ = Named(new QTabBar, "branches");
  tabs_->setExpanding(false);
  tabs_->setUsesScrollButtons(true);
  tabs_->setDrawBase(false);
  tabs_->setElideMode(Qt::ElideRight);
  tabs_->setIconSize({17, 17});
  tabs_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
  top->addWidget(tabs_, 1);
  top->addWidget(IconBtn("down", Ui("Открытые вкладки"), "tabs", [this] {
    QMenu menu(this);
    for (const auto& id : session.tabs) {
      auto* n = session.doc.Find(id);
      if (n) menu.addAction(Caption(*n), this, [this, id] { Select(id); });
    }
    menu.exec(QCursor::pos());
  }));
  layout->addWidget(rail);
  auto* tools = RowIn(layout, 5);
  tools->setContentsMargins(10, 9, 10, 9);
  left_ = IconBtn("left", Ui("Дерево документа   Ctrl+["), "tree", [this] { Toggle(0); });
  tools->addWidget(left_);
  auto* tile = Frame("tile");
  auto* modes = Row(tile, 3, 3, 2);
  reading_ = Btn(Ui(" Чтение"), "reading", [this] { SetMode(false); }, "mode");
  org_ = Btn(" Org", "org", [this] { SetMode(true); }, "mode");
  for (auto b : {reading_, org_}) {
    b->setCheckable(true);
    modes->addWidget(b);
  }
  tools->addWidget(tile);
  tools->addStretch();
  auto* next = Btn(Ui("+ Ход"), "continue", [this] { NewTurn(false); }, "secondary");
  next->setToolTip(Ui("Продолжить   Ctrl+N"));
  tools->addWidget(next);
  auto* branch = IconBtn("branch", Ui("Новая ветка   Ctrl+B"), "branch", [this] { NewTurn(true); });
  tools->addWidget(branch);
  tools->addWidget(IconBtn("more", Ui("Действия с узлом"), "actions", [this] { NodeMenu(); }));
  right_ = IconBtn("right", Ui("Контекст   Ctrl+]"), "context", [this] { Toggle(1); });
  tools->addWidget(right_);
  Rule(layout);
  stack_ = new QStackedWidget;
  history_ = Named(Scroll(Frame()), "readingPage");
  source_ = Named(new OrgEditor, "source");
  source_->setPlaceholderText(Ui("Введите текст Org или создайте первый ход через Ctrl+N"));
  stack_->addWidget(history_);
  stack_->addWidget(source_);
  layout->addWidget(stack_, 1);
  auto* bottom = RowIn(layout);
  bottom->setContentsMargins(15, 6, 15, 12);
  compose_ = Frame("compose");
  bottom->addWidget(compose_);
  auto* form = Col(compose_, 12, 8, 4);
  auto* header = RowIn(form);
  draft_ = Label("");
  draft_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  header->addWidget(draft_, 1);
  header->addWidget(IconBtn("edit", Ui("Изменить заголовок"), "rename", [this] { Rename(); }));
  editor_ = Named(new QPlainTextEdit, "editor");
  editor_->setPlaceholderText(Ui("Введите сообщение…"));
  editor_->setTabChangesFocus(true);
  form->addWidget(editor_);
  auto* tray = RowIn(form);
  tray->addWidget(
      IconBtn("attach", Ui("Прикрепить файл   Alt+A"), "attach", [this] { Attach(false); }));
  tray->addWidget(Btn(Ui("Контекст"), "preview", [this] { RequestTurn(false); }));
  plan_button_ = Btn(Ui("План"), "plan", [this] { TogglePlan(); }, "mode");
  plan_button_->setCheckable(true);
  plan_button_->setToolTip(Ui("Режим планирования · Alt+U"));
  tray->addWidget(plan_button_);
  tray->addStretch();
  send_ = Btn(Ui(" Отправить"), "send", [this] { RequestTurn(true); }, "primary");
  tray->addWidget(send_);
  return center;
}

void Window::Language() {
  Flush();
  SetEnglish(!English());
  store_.setValue("english", English());
  for (auto* child : findChildren<QWidget*>()) {
    if (!child->property("staticUi").toBool() || child == profile_) continue;
    if (auto* button = qobject_cast<QPushButton*>(child)) {
      button->setText(SwitchLabel(button->text()));
      button->setToolTip(SwitchLabel(button->toolTip()));
    }
    if (auto* label = qobject_cast<QLabel*>(child);
        label && label != file_ && label != draft_ && label != status_ && label != tokens_)
      label->setText(SwitchLabel(label->text()));
  }
  search_->setPlaceholderText(SwitchLabel(search_->placeholderText()));
  source_->setPlaceholderText(SwitchLabel(source_->placeholderText()));
  editor_->setPlaceholderText(SwitchLabel(editor_->placeholderText()));
  Refresh();
}
void Window::Changed() {
  if (loading_) return;
  follow_.stop();
  buffer_changed_ = true;
  FitEditor();
  SyncTitle();
  preview_.start(300);
}
void Window::FollowSource() {
  // The caret uses UTF-16 offsets while OrgDocument stores UTF-8 bytes.
  auto pos = source_->textCursor().position();
  auto byte = size_t(source_->toPlainText().left(pos).toUtf8().size());
  const org::OrgNode* closest = nullptr;
  for (auto& [id, node] : session.doc.nodes) {
    if (node.own_start_byte <= byte && (!closest || node.own_start_byte > closest->own_start_byte))
      closest = &node;
  }
  if (closest) session.Select(closest->id);
}
void Window::Flush() {
  preview_.stop();
  if (!buffer_changed_ && !follow_.isActive()) return;
  follow_.stop();
  if (buffer_changed_)
    session.Edit((prefs_.org_mode ? source_ : editor_)->toPlainText(), prefs_.org_mode);
  if (prefs_.org_mode) FollowSource();
  buffer_changed_ = false;
}
void Window::SyncTitle() {
  auto title = session.Name() + (session.Dirty() || buffer_changed_ ? "  •" : "");
  setWindowTitle(title + " — Orgness");
  file_->setText(title);
  file_->setToolTip(session.filename);
}
void Window::SyncTabs() {
  QSignalBlocker guard(tabs_);
  while (tabs_->count()) tabs_->removeTab(0);
  int active = 0;
  for (const auto& id : session.tabs) {
    auto title = Caption(session.doc.nodes.at(id));
    auto index = tabs_->addTab(Symbol("branch", c.Accent(tabs_->count() % 3)), title.left(28));
    tabs_->setTabToolTip(index, title);
    if (id == session.current) active = index;
  }
  if (!tabs_->count()) tabs_->addTab(Ui("Документ"));
  tabs_->setTabsClosable(tabs_->count() > 1);
  tabs_->setCurrentIndex(active);
}
void Window::Refresh(bool rebuildTree) {
  loading_ = true;
  c = Colors(prefs_.light);
  if (styleSheet() != Style()) setStyleSheet(Style());
  for (auto* button : findChildren<QPushButton*>()) {
    auto key = button->property("symbol").toString();
    if (!key.isEmpty()) button->setIcon(Symbol(key, c.soft));
    if (button->property("testId") == "fileMenu") button->setIcon(Symbol("logo", c.mint));
  }
  theme_->setIcon(Symbol(prefs_.light ? "moon" : "sun", c.soft));
  settings_->setIcon(Symbol("gear", c.soft));
  send_->setIcon(Symbol("enter", c.contrast));
  left_->setIcon(Symbol("left", c.soft));
  right_->setIcon(Symbol("right", c.soft));
  reading_->setIcon(Symbol("book", prefs_.org_mode ? c.muted : c.mint));
  org_->setIcon(Symbol("outline", prefs_.org_mode ? c.mint : c.muted));
  reading_->setChecked(!prefs_.org_mode);
  org_->setChecked(prefs_.org_mode);
  tokens_->setStyleSheet("color:" + c.mint + ";font-size:13px");
  status_->setStyleSheet("color:" + c.soft + ";font-size:13px");
  file_->setStyleSheet("color:" + c.soft + ";font-size:14px");
  draft_->setStyleSheet("font-weight:bold;color:" + c.text);
  SyncTitle();
  SyncTabs();
  if (rebuildTree) FillTree();
  auto* node = session.Node();
  const bool raw = prefs_.org_mode;
  stack_->setCurrentIndex(raw ? 1 : 0);
  compose_->setVisible(!raw && session.Editable() && !runtime_->jobs.contains(session.current));
  send_->setVisible(session.Prompt());
  editor_->setStyleSheet("font-size:" + Number(prefs_.text) + "px;color:" + c.text);
  if (raw) {
    source_->ApplyTheme(prefs_.text - 1);
    auto all = Q(session.doc.raw_source);
    if (source_->toPlainText() != all) source_->setPlainText(all);
    if (node) {
      auto cursor = source_->textCursor();
      cursor.setPosition(
          int(Q(std::string_view(session.doc.raw_source).substr(0, node->own_start_byte)).size()));
      source_->setTextCursor(cursor);
      source_->centerCursor();
    }
  } else {
    Replace(history_, Reading());
    if (node) {
      draft_->setText(Role(node->kind) + "   ·   " + Caption(*node));
      const auto text = session.RawBody();
      if (editor_->toPlainText() != text) editor_->setPlainText(text);
      auto cursor = editor_->textCursor();
      cursor.setPosition(
          qBound(0, positions_.value(Q(session.current), int(text.size())), int(text.size())));
      editor_->setTextCursor(cursor);
      const auto old = offsets_.value(Q(session.current), -1);
      QTimer::singleShot(0, history_->widget(), [this, old] {
        auto* bar = history_->verticalScrollBar();
        bar->setValue(old < 0 ? bar->maximum() : old);
      });
    }
  }
  SyncInspector();
  loading_ = false;
  Fit();
}
void Window::Select(Id id, bool tab) {
  Flush();
  HideDrawer();
  auto key = Q(session.current);
  offsets_[key] = history_->verticalScrollBar()->value();
  positions_[key] = editor_->textCursor().position();
  session.Select(std::move(id), tab);
  Refresh();
}
void Window::SetMode(bool source) {
  Flush();
  prefs_.org_mode = source;
  Refresh();
  Store();
  if (source)
    source_->setFocus();
  else if (session.Editable())
    editor_->setFocus();
}
void Window::FitEditor() {
  const int row = editor_->fontMetrics().lineSpacing();
  int lines = 0;
  for (auto b = editor_->document()->begin(); b.isValid(); b = b.next())
    lines += qMax(1, b.layout()->lineCount());
  editor_->setFixedHeight(row * qBound(2, lines, qMax(2, height() / (row * 5))) + 12);
}
void Window::Fit() {
  if (!overlay_) return;
  const auto [left, right] = Room();
  if (drawer_ >= 0 && (drawer_ ? right : left)) HideDrawer();
  const bool tree = left && prefs_.left, context = right && prefs_.right;
  holders_[0]->setVisible(tree);
  holders_[1]->setVisible(context);
  const int budget = qMax(0, width() - qMax(610, prefs_.text * 35) - 6);
  int l = tree ? qMin(prefs_.tree, budget - (context ? 294 : 0)) : 0;
  int r = context ? qMin(prefs_.context, budget - l) : 0;
  splitter_->setSizes({l, width() - l - r - 3 * (int(tree) + int(context)), r});
  file_->setVisible(width() > 720);
  findChild<QPushButton*>("sessionsButton")->setVisible(width() >= 850);
  findChild<QPushButton*>("openFile")->setVisible(width() >= 700);
  profile_->setMaximumWidth(width() < 720 ? (Busy() ? 90 : 155) : 220);
  profile_->setText(profile_->fontMetrics().elidedText(profile_->toolTip(), Qt::ElideRight,
                                                       profile_->maximumWidth() - 54));
  RefreshActivity();
  PlaceDrawer();
  FitEditor();
  QTimer::singleShot(0, this, [this] {
    FitEditor();
    PlaceDrawer();
  });
}
}  // namespace desktop
